#pragma once

#include "fastmcpp/server/http_socket.hpp"

#include <atomic>
#include <functional>
#include <httplib.h>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fastmcpp::server::detail
{

// cpp-httplib has one listening socket per Server. Share the wrapper's route
// handling and session state across servers, but install a guard per address.
class HttpListeners
{
    struct Listener final : httplib::Server
    {
        std::thread thread;
        std::string host;
        int port = 0;
        HttpSocket socket = INVALID_SOCKET;

        bool inspect(HttpSocket candidate)
        {
            int type = 0, accepting = 0;
#ifdef _WIN32
            using Length = int;
#else
            using Length = socklen_t;
#endif
            Length length = sizeof(type);
            if (::getsockopt(candidate, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type),
                             &length) != 0 ||
                type != SOCK_STREAM)
                return false;
            length = sizeof(accepting);
            if (::getsockopt(candidate, SOL_SOCKET, SO_ACCEPTCONN,
                             reinterpret_cast<char*>(&accepting), &length) != 0 ||
                !accepting)
                return false;
            sockaddr_storage address{};
            length = sizeof(address);
            auto* addr = reinterpret_cast<sockaddr*>(&address);
            if (::getsockname(candidate, addr, &length) != 0 ||
                (addr->sa_family != AF_INET && addr->sa_family != AF_INET6))
                return false;
            char numeric[NI_MAXHOST]{};
            if (::getnameinfo(addr, length, numeric, sizeof(numeric), nullptr, 0, NI_NUMERICHOST) !=
                0)
                return false;
            host = numeric;
            port = ntohs(addr->sa_family == AF_INET
                             ? reinterpret_cast<sockaddr_in*>(addr)->sin_port
                             : reinterpret_cast<sockaddr_in6*>(addr)->sin6_port);
            socket = candidate;
            return port != 0;
        }

        void adopt()
        {
            svr_sock_.store(socket);
        }

        // For a socket we bound ourselves if thread creation fails before
        // listen_after_bind(). Server::stop() only closes a running server.
        void discard_bound_socket()
        {
            const auto fd = svr_sock_.exchange(INVALID_SOCKET);
            if (fd != INVALID_SOCKET)
            {
#ifdef _WIN32
                ::closesocket(fd);
#else
                ::close(fd);
#endif
            }
        }
    };

  public:
    using Configure = std::function<void(httplib::Server&, const std::string&)>;

    bool start(const std::vector<HttpSocket>* sockets, const std::string& host, int port,
               const Configure& configure, std::atomic<bool>& running, std::atomic<int>& bound_port,
               std::string& bound_host)
    {
        if (sockets)
        {
            if (sockets->empty())
                return false;
            std::set<HttpSocket> unique;
            for (const auto socket : *sockets)
            {
                auto item = std::make_unique<Listener>();
                if (!unique.insert(socket).second || !item->inspect(socket))
                    return false;
                listeners_.push_back(std::move(item));
            }
        }
        else
        {
            if (port < 0 || port > 65535)
                return false;
            auto item = std::make_unique<Listener>();
            item->host = host;
            listeners_.push_back(std::move(item));
        }
        for (const auto& listener : listeners_)
            configure(*listener, listener->host);
        auto& first = *listeners_.front();
        if (!sockets)
        {
            first.port = port == 0 ? first.bind_to_any_port(host)
                                   : (first.bind_to_port(host, port) ? port : -1);
            if (first.port <= 0)
            {
                first.discard_bound_socket();
                return false;
            }
        }

        // No thread enters accept until all threads exist. Startup failures
        // therefore leave every caller-supplied handle under caller ownership.
        std::unique_lock<std::mutex> gate(gate_);
        try
        {
            for (const auto& listener : listeners_)
            {
                listener->thread = std::thread(
                    [this, item = listener.get(), &running]
                    {
                        {
                            std::lock_guard<std::mutex> ready(gate_);
                            if (!committed_)
                                return;
                        }
                        item->listen_after_bind();
                        running = false;
                    });
            }
            bound_host = first.host;
        }
        catch (...)
        {
            gate.unlock();
            if (!sockets)
                first.discard_bound_socket();
            join();
            throw;
        }
        if (sockets)
            for (const auto& listener : listeners_)
                listener->adopt();
        bound_port = first.port;
        running = true;
        committed_ = true;
        gate.unlock();

        // Wait for httplib to enter listen_internal before stop() can run.
        // This also avoids creating a real SSE session as a readiness probe.
        for (const auto& listener : listeners_)
            listener->wait_until_ready();
        return true;
    }

    ~HttpListeners()
    {
        if (!committed_)
            return;
        for (const auto& listener : listeners_)
            listener->stop();
        join();
    }

  private:
    void join()
    {
        for (const auto& listener : listeners_)
            if (listener->thread.joinable())
                listener->thread.join();
    }

    std::mutex gate_;
    bool committed_ = false;
    std::vector<std::unique_ptr<Listener>> listeners_;
};

} // namespace fastmcpp::server::detail
