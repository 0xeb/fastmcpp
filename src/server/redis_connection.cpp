#include "redis_connection.hpp"

#include "../internal/pyurl.hpp"
#include "fastmcpp/exceptions.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <memory>
#include <mutex>
#ifdef FASTMCPP_HAS_CURL
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <curl/curl.h>
#endif

namespace fastmcpp::server::event_detail
{
#ifdef FASTMCPP_HAS_CURL
namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Args = std::vector<std::string>;

struct Endpoint
{
    std::string address;
    std::vector<Args> setup;

    explicit Endpoint(const std::string& url)
    {
        namespace py = internal::pyurl;
        const auto parts = py::urlsplit(url);
        const auto host = py::hostname(parts);
        const auto port = py::port(parts).value_or(6379);
        if ((parts.scheme != "redis" && parts.scheme != "rediss") || !host || !port ||
            host->find_first_of(" \\@/?#\0", 0, 7) != std::string::npos || !parts.query.empty() ||
            !parts.fragment.empty())
            throw std::invalid_argument(
                "Expected redis:// or rediss:// with a host, optional port and database");
        const auto target = host->find(':') == std::string::npos ? *host : "[" + *host + "]";
        address = (parts.scheme == "rediss" ? "https://" : "http://") + target + ":" +
                  std::to_string(port) + "/";
        auto user = py::unquote(py::username(parts).value_or(""));
        auto password = py::unquote(py::password(parts).value_or(""));
        if (!user.empty())
            setup.push_back({"AUTH", user, password});
        else if (!password.empty())
            setup.push_back({"AUTH", password});
        if (!parts.path.empty() && parts.path != "/")
        {
            if (parts.path.front() != '/' ||
                parts.path.find_first_not_of("0123456789", 1) != std::string::npos)
                throw std::invalid_argument("Expected a numeric Redis database");
            setup.push_back({"SELECT", parts.path.substr(1)});
        }
    }
};

void check(CURLcode code)
{
    if (code != CURLE_OK)
        throw TransportError(std::string("Redis transport: ") + curl_easy_strerror(code));
}

struct CurlGlobals
{
    CurlGlobals()
    {
        check(curl_global_init(CURL_GLOBAL_DEFAULT));
    }
    ~CurlGlobals()
    {
        curl_global_cleanup();
    }
};

// CONNECT_ONLY gives us a TCP or verified TLS stream. No HTTP requests are
// transmitted. All commands, including AUTH, use length-delimited RESP fields.
class Connection
{
  public:
    explicit Connection(const Endpoint& endpoint)
    {
        static CurlGlobals globals;
        easy_.reset(curl_easy_init());
        poll_.reset(curl_multi_init());
        if (!easy_ || !poll_)
            throw TransportError("Could not initialize Redis transport");
        auto* client = easy_.get();
        check(curl_easy_setopt(client, CURLOPT_URL, endpoint.address.c_str()));
        check(curl_easy_setopt(client, CURLOPT_PROXY, ""));
        check(curl_easy_setopt(client, CURLOPT_CONNECT_ONLY, 1L));
        check(curl_easy_setopt(client, CURLOPT_NOSIGNAL, 1L));
        check(curl_easy_setopt(client, CURLOPT_CONNECTTIMEOUT_MS, 5000L));
        check(curl_easy_setopt(client, CURLOPT_SSL_ENABLE_ALPN, 0L));
        check(curl_easy_perform(client));
        check(curl_easy_getinfo(client, CURLINFO_ACTIVESOCKET, &socket_));
        if (socket_ == CURL_SOCKET_BAD)
            throw TransportError("No socket for Redis connection");
        for (const auto& command : endpoint.setup)
            if (run(command, 0ms) != "OK")
                throw TransportError("Redis connection setup failed");
    }

    Json run(const Args& command, std::chrono::milliseconds block)
    {
        if (block < 0ms || block > std::chrono::hours(24 * 365))
            throw std::invalid_argument("Invalid Redis block timeout");
        deadline_ = Clock::now() + 5s + block;
        std::string wire = "*" + std::to_string(command.size()) + "\r\n";
        for (const auto& arg : command)
            wire += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
        std::size_t offset = 0;
        while (offset < wire.size())
        {
            std::size_t sent = 0;
            const auto status =
                curl_easy_send(easy_.get(), wire.data() + offset, wire.size() - offset, &sent);
            if (status == CURLE_AGAIN)
                wait(CURL_WAIT_POLLOUT);
            else
            {
                check(status);
                if (sent == 0)
                    throw TransportError("Redis connection closed while sending");
                offset += sent;
            }
        }
        buffer_.clear();
        offset_ = 0;
        return reply(0);
    }

  private:
    void wait(short events)
    {
        using namespace std::chrono;
        auto left = duration_cast<milliseconds>(deadline_ - Clock::now());
        if (left <= 0ms)
            throw TransportError("Redis operation timed out");
        curl_waitfd fd{socket_, events, 0};
        int ready = 0;
        if (curl_multi_wait(poll_.get(), &fd, 1, static_cast<int>((std::min)(left, 5000ms).count()),
                            &ready) != CURLM_OK)
            throw TransportError("Redis socket wait failed");
    }

    static constexpr std::size_t limit = 64 * 1024 * 1024;

    void receive()
    {
        while (true)
        {
            char block[16384];
            std::size_t size = 0;
            auto status = curl_easy_recv(easy_.get(), block, sizeof(block), &size);
            if (status == CURLE_AGAIN)
            {
                wait(CURL_WAIT_POLLIN);
                continue;
            }
            check(status);
            if (!size)
                throw TransportError("Redis closed the connection");
            if (size > limit - buffer_.size())
                throw TransportError("Redis reply exceeds 64 MiB");
            buffer_.append(block, size);
            return;
        }
    }

    std::string line()
    {
        std::size_t start = offset_;
        while (true)
        {
            auto end = buffer_.find("\r\n", start);
            if (end != std::string::npos)
            {
                auto text = buffer_.substr(offset_, end - offset_);
                offset_ = end + 2;
                return text;
            }
            start = buffer_.empty() ? 0 : buffer_.size() - 1;
            receive();
        }
    }

    Json reply(int depth)
    {
        if (depth > 16)
            throw TransportError("Redis reply too deeply nested");
        auto token = line();
        if (token.empty())
            throw TransportError("Invalid Redis reply");
        const char kind = token.front();
        if (kind == '+')
            return token.substr(1);
        if (kind == '-')
        {
            // Do not report the command arguments or any credentials.
            auto category = token.substr(1, token.find(' ') - 1);
            if (category.empty() || category.size() > 32 ||
                category.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_") != std::string::npos)
                category = "ERR";
            throw TransportError("Redis command failed: " + category);
        }
        const auto end = token.data() + token.size();
        long long n;
        const auto parsed = std::from_chars(token.data() + 1, end, n);
        if (parsed.ec != std::errc() || parsed.ptr != end)
            throw TransportError("Invalid Redis reply length");
        if (kind == ':')
            return n;
        if (kind != '*' && kind != '$')
            throw TransportError("Unsupported Redis reply");
        if (n == -1)
            return nullptr;
        if (n < 0 || n > static_cast<long long>(limit))
            throw TransportError("Invalid Redis reply length");
        if (kind == '$')
        {
            const auto size = static_cast<std::size_t>(n);
            while (buffer_.size() - offset_ < size + 2)
                receive();
            if (buffer_.compare(offset_ + size, 2, "\r\n") != 0)
                throw TransportError("Invalid Redis bulk reply");
            auto text = buffer_.substr(offset_, size);
            offset_ += size + 2;
            return text;
        }
        if (n > 1000000)
            throw TransportError("Redis reply contains too many entries");
        Json result = Json::array();
        for (long long i = 0; i < n; ++i)
            result.push_back(reply(depth + 1));
        return result;
    }

    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy_{nullptr, &curl_easy_cleanup};
    std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> poll_{nullptr, &curl_multi_cleanup};
    curl_socket_t socket_ = CURL_SOCKET_BAD;
    Clock::time_point deadline_;
    std::string buffer_;
    std::size_t offset_ = 0;
};

struct Pool
{
    explicit Pool(const std::string& url) : endpoint(url) {}

    Json run(const Args& args, std::chrono::milliseconds block)
    {
        std::unique_ptr<Connection> connection;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!idle.empty())
            {
                connection = std::move(idle.back());
                idle.pop_back();
            }
        }
        if (!connection)
            connection = std::make_unique<Connection>(endpoint);
        // No retries on disconnect: an XADD may already have been applied.
        auto result = connection->run(args, block);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (idle.size() < 8)
                idle.push_back(std::move(connection));
        }
        return result;
    }

    Endpoint endpoint;
    std::mutex mutex;
    std::vector<std::unique_ptr<Connection>> idle;
};
} // namespace
#endif

RedisEventLog::Command redis_command(const std::string& url)
{
#ifdef FASTMCPP_HAS_CURL
    return [pool = std::make_shared<Pool>(url)](const Args& args, std::chrono::milliseconds block)
    { return pool->run(args, block); };
#else
    (void)url;
    throw std::invalid_argument(
        "Redis URLs require FASTMCPP_ENABLE_REDIS or another libcurl feature");
#endif
}

} // namespace fastmcpp::server::event_detail
