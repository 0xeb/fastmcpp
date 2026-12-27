#include "fastmcpp/client/curl_transport.hpp"

#ifdef FASTMCPP_HAS_CURL_TRANSPORT

#include "fastmcpp/exceptions.hpp"
#include "http_detail.hpp"

#include <curl/curl.h>
#include <exception>
#include <mutex>
#include <string>
#include <utility>

namespace fastmcpp::client
{
namespace
{

/// One-time global libcurl init, torn down at exit.
///
/// curl_global_init is not thread-safe and must run before any easy handle is
/// created, so it is funnelled through a function-local static.
struct GlobalInit
{
    GlobalInit()
    {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    }
    ~GlobalInit()
    {
        curl_global_cleanup();
    }
};

void ensure_global_init()
{
    static GlobalInit init;
    (void)init;
}

/// RAII for a curl easy handle.
class EasyHandle
{
  public:
    EasyHandle() : handle_(curl_easy_init())
    {
        if (!handle_)
            throw fastmcpp::TransportError("CurlTransport: curl_easy_init failed");
    }

    ~EasyHandle()
    {
        if (handle_)
            curl_easy_cleanup(handle_);
    }

    EasyHandle(const EasyHandle&) = delete;
    EasyHandle& operator=(const EasyHandle&) = delete;

    CURL* get() const noexcept
    {
        return handle_;
    }

  private:
    CURL* handle_ = nullptr;
};

/// RAII for a curl header list.
class HeaderList
{
  public:
    HeaderList() = default;

    ~HeaderList()
    {
        if (list_)
            curl_slist_free_all(list_);
    }

    HeaderList(const HeaderList&) = delete;
    HeaderList& operator=(const HeaderList&) = delete;

    void append(const std::string& header)
    {
        auto* next = curl_slist_append(list_, header.c_str());
        if (!next)
            throw fastmcpp::TransportError("CurlTransport: curl_slist_append failed");
        list_ = next;
    }

    curl_slist* get() const noexcept
    {
        return list_;
    }

  private:
    curl_slist* list_ = nullptr;
};

size_t write_body(char* data, size_t size, size_t nmemb, void* user)
{
    const size_t total = size * nmemb;
    static_cast<std::string*>(user)->append(data, total);
    return total;
}

size_t write_header(char* data, size_t size, size_t nmemb, void* user)
{
    const size_t total = size * nmemb;
    auto* headers = static_cast<std::multimap<std::string, std::string>*>(user);

    std::string line(data, total);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.pop_back();

    const auto colon = line.find(':');
    if (colon != std::string::npos)
    {
        std::string key = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        const auto first = value.find_first_not_of(" \t");
        value = first == std::string::npos ? std::string{} : value.substr(first);
        headers->emplace(std::move(key), std::move(value));
    }
    return total;
}

/// Streaming state shared with the libcurl callbacks.
struct StreamState
{
    const HttpRpcTransport::StreamSink* sink = nullptr;
    StreamCancel* cancel = nullptr;
    CURL* curl = nullptr;
    std::multimap<std::string, std::string> headers;
    bool head_sent = false;
    bool stopped = false;
    std::exception_ptr error;

    /// Report the head once, before the first body byte.
    bool send_head()
    {
        if (head_sent)
            return !stopped;
        head_sent = true;
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (sink->on_head && !sink->on_head(static_cast<int>(status), headers))
            stopped = true;
        return !stopped;
    }
};

size_t stream_body(char* data, size_t size, size_t nmemb, void* user)
{
    auto* state = static_cast<StreamState*>(user);
    const size_t total = size * nmemb;
    // No exception may unwind through libcurl's C frames.
    try
    {
        if (!state->send_head() || state->cancel->cancelled())
            return 0; // A short count aborts the transfer.
        if (state->sink->on_body && !state->sink->on_body(data, total))
        {
            state->stopped = true;
            return 0;
        }
    }
    catch (...)
    {
        state->error = std::current_exception();
        state->stopped = true;
        return 0;
    }
    return total;
}

size_t stream_header(char* data, size_t size, size_t nmemb, void* user)
{
    auto* state = static_cast<StreamState*>(user);
    // A new status line (after a 1xx) starts a fresh header block.
    if (size * nmemb >= 5 && std::string(data, 5) == "HTTP/")
        state->headers.clear();
    return write_header(data, size, nmemb, &state->headers);
}

int stream_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    // Polled about once a second even while idle: lets cancel() take effect.
    return static_cast<StreamState*>(user)->cancel->cancelled() ? 1 : 0;
}

/// Split "https://host/mcp" into the origin and path the base class wants.
std::pair<std::string, std::string> split_endpoint(const std::string& url)
{
    const auto parsed = detail::parse_url_with_path(url);
    return {parsed.base.scheme + "://" + parsed.base.host + ":" + std::to_string(parsed.base.port),
            parsed.path};
}

} // namespace

struct CurlTransport::Impl
{
    long connect_timeout_s = 30;
    long total_timeout_s = 300;
};

CurlTransport::CurlTransport(const std::string& url,
                             std::unordered_map<std::string, std::string> headers, bool verify_ssl)
    : CurlTransport(split_endpoint(url), std::move(headers), verify_ssl)
{
}

CurlTransport::CurlTransport(std::pair<std::string, std::string> endpoint,
                             std::unordered_map<std::string, std::string> headers, bool verify_ssl)
    : HttpRpcTransport(std::move(endpoint.first), std::move(endpoint.second), std::move(headers),
                       verify_ssl),
      impl_(std::make_unique<Impl>())
{
    ensure_global_init();
}

std::unique_ptr<ITransport> CurlTransport::new_session() const
{
    auto fresh = fresh_http_session<CurlTransport>();
    fresh->set_timeouts(std::chrono::seconds(impl_->connect_timeout_s),
                        std::chrono::seconds(impl_->total_timeout_s));
    return fresh;
}

CurlTransport::~CurlTransport() = default;

void CurlTransport::set_timeouts(std::chrono::seconds connect, std::chrono::seconds total)
{
    impl_->connect_timeout_s = static_cast<long>(connect.count());
    impl_->total_timeout_s = static_cast<long>(total.count());
}

std::string CurlTransport::tls_backend()
{
    ensure_global_init();
    const auto* info = curl_version_info(CURLVERSION_NOW);
    if (!info || !info->ssl_version)
        return {};
    return info->ssl_version;
}

HttpResponse CurlTransport::post(const std::string& url, const std::string& path,
                                 const std::unordered_map<std::string, std::string>& headers,
                                 const std::string& body)
{
    return send("POST", url, path, headers, body);
}

HttpResponse CurlTransport::get(const std::string& url, const std::string& path,
                                const std::unordered_map<std::string, std::string>& headers)
{
    return send("GET", url, path, headers, std::string());
}

void CurlTransport::post_stream(const std::string& url, const std::string& path,
                                const std::unordered_map<std::string, std::string>& headers,
                                const std::string& body, const StreamSink& sink,
                                StreamCancel& cancel)
{
    stream("POST", url, path, headers, body, sink, cancel);
}

void CurlTransport::get_stream(const std::string& url, const std::string& path,
                               const std::unordered_map<std::string, std::string>& headers,
                               const StreamSink& sink, StreamCancel& cancel)
{
    stream("GET", url, path, headers, std::string(), sink, cancel);
}

void CurlTransport::stream(const std::string& method, const std::string& url,
                           const std::string& path,
                           const std::unordered_map<std::string, std::string>& headers,
                           const std::string& body, const StreamSink& sink, StreamCancel& cancel)
{
    EasyHandle easy;
    CURL* curl = easy.get();

    HeaderList header_list;
    for (const auto& [key, value] : headers)
        header_list.append(key + ": " + value);
    const std::string target = url + path;

    StreamState state;
    state.sink = &sink;
    state.cancel = &cancel;
    state.curl = curl;

    curl_easy_setopt(curl, CURLOPT_URL, target.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list.get());
    if (method == "POST")
    {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }
    else
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, stream_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, stream_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, impl_->connect_timeout_s);
    // A stream has no total deadline; a silent peer is caught by the low-speed
    // check (the server pings every 15 s).
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, impl_->total_timeout_s);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "fastmcpp");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, verify_ssl() ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, verify_ssl() ? 2L : 0L);

    const CURLcode code = curl_easy_perform(curl);
    if (state.error)
        std::rethrow_exception(state.error);
    if (state.stopped || cancel.cancelled())
        return;
    if (code != CURLE_OK)
        throw fastmcpp::TransportError(std::string("CurlTransport: stream failed: ") +
                                       curl_easy_strerror(code));
    // A response with no body still has a head to report.
    state.send_head();
}

HttpResponse CurlTransport::send(const std::string& method, const std::string& url,
                                 const std::string& path,
                                 const std::unordered_map<std::string, std::string>& headers,
                                 const std::string& body)
{
    EasyHandle easy;
    CURL* curl = easy.get();

    HttpResponse response;

    HeaderList header_list;
    for (const auto& [key, value] : headers)
        header_list.append(key + ": " + value);

    // The origin can change across a redirect, so the target is assembled per
    // call rather than cached at construction.
    const std::string target = url + path;

    curl_easy_setopt(curl, CURLOPT_URL, target.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list.get());
    if (method == "GET")
    {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }
    else
    {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        if (method != "POST")
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, write_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.headers);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, impl_->connect_timeout_s);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, impl_->total_timeout_s);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "fastmcpp");

    // HttpRpcTransport owns the redirect policy for every transport, so libcurl
    // must not follow a 3xx of its own accord: the base needs to see it in order
    // to drop credentials when the origin changes.
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);

    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, verify_ssl() ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, verify_ssl() ? 2L : 0L);

    const CURLcode code = curl_easy_perform(curl);
    if (code != CURLE_OK)
        throw fastmcpp::TransportError(std::string("CurlTransport: request failed: ") +
                                       curl_easy_strerror(code));

    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    response.status = static_cast<int>(status);
    return response;
}

} // namespace fastmcpp::client

#endif // FASTMCPP_HAS_CURL_TRANSPORT
