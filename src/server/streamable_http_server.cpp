#include "fastmcpp/server/streamable_http_server.hpp"

#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/dual_era.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/server/request_notifications.hpp"
#include "fastmcpp/server/subscriptions.hpp"
#include "fastmcpp/telemetry.hpp"
#include "fastmcpp/util/http_methods.hpp"
#include "fastmcpp/util/json.hpp"
#include "http_auth_detail.hpp"
#include "http_listeners.hpp"
#include "running_calls.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <httplib.h>
#include <iomanip>
#include <list>
#include <map>
#include <random>
#include <sstream>

namespace fastmcpp::server
{

namespace
{

// A present MCP-Protocol-Version that is not a handshake revision (an unknown
// value included) routes to the sessionless entry, which then tells the client
// what it serves.
bool routes_to_modern(const httplib::Request& req)
{
    if (!req.has_header("MCP-Protocol-Version"))
        return false;
    return !protocol::is_handshake(req.get_header_value("MCP-Protocol-Version"));
}

std::pair<bool, bool> accept_types(const httplib::Request& req)
{
    std::string header = req.get_header_value("Accept");
    bool has_json = false, has_sse = false;
    size_t start = 0;
    while (start <= header.size())
    {
        size_t comma = header.find(',', start);
        std::string item =
            header.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        item = item.substr(0, item.find(';'));
        size_t b = item.find_first_not_of(" \t");
        size_t e = item.find_last_not_of(" \t");
        item = b == std::string::npos ? std::string() : item.substr(b, e - b + 1);
        std::transform(item.begin(), item.end(), item.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (item == "*/*")
            has_json = has_sse = true;
        if (item == "application/json" || item == "application/*")
            has_json = true;
        if (item == "text/event-stream" || item == "text/*")
            has_sse = true;
        if (comma == std::string::npos)
            break;
        start = comma + 1;
    }
    return {has_json, has_sse};
}

void write_jsonrpc(httplib::Response& res, const Json& msg)
{
    int status = 200;
    if (msg.contains("error") && msg["error"].is_object())
        status = mcp::http_status_for_error(msg["error"].value("code", 0), 200);
    res.status = status;
    res.set_content(msg.dump(), "application/json");
}

/// Collects the notifications a request sends while it is served.
struct CollectedNotifications : std::enable_shared_from_this<CollectedNotifications>
{
    std::mutex mutex;
    std::vector<Json> messages;

    std::shared_ptr<RequestNotifier> notifier(std::optional<std::string> min_log_level)
    {
        auto n = std::make_shared<RequestNotifier>();
        n->min_log_level = std::move(min_log_level);
        n->send = [self = shared_from_this()](const Json& message)
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->messages.push_back(message);
        };
        return n;
    }

    std::vector<Json> take()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return std::move(messages);
    }
};

/// The reply as an event stream after the notifications sent while serving
/// it, when there were any and the client accepts one; plain JSON otherwise.
void write_reply(httplib::Response& res, const Json& reply, std::vector<Json> notifications,
                 bool has_sse)
{
    if (notifications.empty() || !has_sse)
    {
        write_jsonrpc(res, reply);
        return;
    }
    std::string body;
    notifications.push_back(reply);
    for (const auto& message : notifications)
        body += "event: message\r\ndata: " + message.dump() + "\r\n\r\n";
    res.status = 200;
    res.set_header("Cache-Control", "no-cache, no-transform");
    res.set_content(body, "text/event-stream");
}

/// One SSE event as sse-starlette frames it.
std::string sse_frame(const std::optional<std::string>& id, const Json* message,
                      std::optional<int> retry = std::nullopt)
{
    std::string out;
    if (id)
        out += "id: " + *id + "\r\n";
    if (message)
        out += "event: message\r\ndata: " + message->dump() + "\r\n";
    else
        out += "data: \r\n";
    if (retry)
        out += "retry: " + std::to_string(*retry) + "\r\n";
    out += "\r\n";
    return out;
}

/// Protocol 2025-11-25 and later parse a priming event and may be told to
/// reconnect.
bool supports_resumption(const std::string& protocol_version)
{
    return protocol_version >= std::string("2025-11-25");
}

Json error_reply(const Json& message, int code, const std::string& text)
{
    return Json{{"jsonrpc", "2.0"},
                {"id", message.contains("id") ? message["id"] : Json()},
                {"error", {{"code", code}, {"message", text}}}};
}

} // namespace

/// The SSE stream of one request: every message is stored, then written to
/// whichever response is attached (none after close_sse_stream()).
struct StreamableHttpServerWrapper::ResumableStream
{
    std::shared_ptr<EventStoreBase> store;
    std::string stream_id;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::string> frames;
    bool attached{false};
    std::uint64_t generation{0};
    bool finished{false};

    void push(const Json& message, bool final_message)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const std::string id = store->store_event(stream_id, message);
        if (attached)
            frames.push_back(sse_frame(id, &message));
        if (final_message)
            finished = true;
        cv.notify_all();
    }

    /// End the attached response gracefully after what is already queued;
    /// later messages are only stored.
    void detach()
    {
        std::lock_guard<std::mutex> lock(mutex);
        attached = false;
        cv.notify_all();
    }
};

struct StreamableHttpServerWrapper::ResumableRegistry
{
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<EventStoreBase>> stores;
    std::map<std::pair<std::string, std::string>, std::shared_ptr<ResumableStream>> live;
    struct Worker
    {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::list<Worker> workers;

    void reap()
    {
        for (auto it = live.begin(); it != live.end();)
        {
            bool finished = false;
            {
                std::lock_guard<std::mutex> lock(it->second->mutex);
                finished = it->second->finished && !it->second->attached;
            }
            it = finished ? live.erase(it) : std::next(it);
        }
        for (auto it = workers.begin(); it != workers.end();)
        {
            if (it->done->load())
            {
                if (it->thread.joinable())
                    it->thread.join();
                it = workers.erase(it);
            }
            else
                ++it;
        }
    }
};

namespace
{
/// Attach @p stream to @p res: write @p opening, then each frame the stream
/// produces, until its reply went out, it was detached, or another response
/// took it over.
/// @p opening runs under the stream's lock, so no message is stored between
/// the frames it returns and the live ones that follow.
template <typename Stream>
void attach_frames(const std::shared_ptr<Stream>& stream, httplib::Response& res,
                   const std::function<std::vector<std::string>()>& opening)
{
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        // The first response keeps what the request queued before it was
        // wired up; a resumption starts from its own replay.
        std::deque<std::string> early;
        if (stream->generation == 0)
            early.swap(stream->frames);
        ++stream->generation;
        generation = stream->generation;
        // A request that closed its stream before this point is not reopened.
        const bool first = stream->generation == 1;
        stream->attached = !stream->finished && (!first || stream->attached);
        stream->frames.clear();
        for (auto& frame : opening())
            stream->frames.push_back(std::move(frame));
        for (auto& frame : early)
            stream->frames.push_back(std::move(frame));
    }
    res.status = 200;
    res.set_header("Cache-Control", "no-cache, no-transform");
    res.set_header("X-Accel-Buffering", "no");
    res.set_chunked_content_provider(
        "text/event-stream",
        [stream, generation](size_t, httplib::DataSink& sink) -> bool
        {
            std::unique_lock<std::mutex> lock(stream->mutex);
            stream->cv.wait_for(lock, std::chrono::milliseconds(250),
                                [&]
                                {
                                    return !stream->frames.empty() || stream->finished ||
                                           !stream->attached || stream->generation != generation;
                                });
            if (stream->generation != generation)
                return false;
            while (!stream->frames.empty())
            {
                std::string frame = std::move(stream->frames.front());
                stream->frames.pop_front();
                lock.unlock();
                if (!sink.write(frame.data(), frame.size()))
                    return false;
                lock.lock();
                if (stream->generation != generation)
                    return false;
            }
            if (stream->finished || !stream->attached)
            {
                stream->attached = false;
                lock.unlock();
                sink.done();
            }
            return true;
        },
        [stream, generation](bool)
        {
            std::lock_guard<std::mutex> lock(stream->mutex);
            if (stream->generation == generation)
            {
                stream->attached = false;
                stream->frames.clear();
            }
        });
}
} // namespace

void StreamableHttpServerWrapper::handle_modern_post(const httplib::Request& req,
                                                     httplib::Response& res)
{
    auto [has_json, has_sse] = accept_types(req);
    if (!has_json && !has_sse)
    {
        res.status = 406;
        return;
    }

    Json decoded;
    try
    {
        decoded = fastmcpp::util::json::parse(req.body);
    }
    catch (...)
    {
        write_jsonrpc(res, mcp::make_error_response(nullptr, mcp::kParseError, "Parse error"));
        return;
    }

    // A notification POST: accept at a served version, refuse otherwise.
    if (decoded.is_object() && !decoded.contains("id"))
    {
        if (!decoded.contains("method") || !decoded["method"].is_string())
        {
            write_jsonrpc(res, mcp::make_error_response(
                                   nullptr, mcp::kInvalidRequest,
                                   "Body must be a single JSON-RPC request or notification "
                                   "object"));
            return;
        }
        const std::string requested = req.get_header_value("MCP-Protocol-Version");
        if (!protocol::is_modern(requested))
        {
            auto rej = mcp::unsupported_protocol_version(requested);
            write_jsonrpc(res, mcp::make_error_response(nullptr, rej.code, rej.message, rej.data));
            return;
        }
        res.status = 202;
        return;
    }

    // A batch, a posted response, or a malformed request.
    if (!decoded.is_object() || !decoded.contains("method") || !decoded["method"].is_string() ||
        decoded.value("jsonrpc", std::string()) != "2.0" ||
        !(decoded["id"].is_string() || decoded["id"].is_number_integer()))
    {
        write_jsonrpc(res, mcp::make_error_response(
                               nullptr, mcp::kInvalidRequest,
                               "Body must be a single JSON-RPC request or notification object"));
        return;
    }

    // A listen or events/stream response IS a notification stream, never JSON.
    if ((decoded["method"] == "subscriptions/listen" || decoded["method"] == "events/stream") &&
        !has_sse)
    {
        res.status = 406;
        return;
    }

    mcp::HeaderMap headers;
    for (const char* name : {mcp::kProtocolVersionHeader, mcp::kMethodHeader, mcp::kNameHeader})
    {
        if (req.get_header_value_count(name) > 1)
        {
            write_jsonrpc(res, mcp::make_error_response(decoded["id"], mcp::kHeaderMismatch,
                                                        std::string(name) +
                                                            " header appears more than once"));
            return;
        }
        if (req.has_header(name))
            headers[name] = req.get_header_value(name);
    }
    // httplib percent-decodes header values on read, so `Mcp-Name: a%2Fb`
    // arrives as `a/b`. The raw value matched the body when the body value
    // decodes to what httplib produced; compare against the body then.
    if (auto it = headers.find(mcp::kNameHeader);
        it != headers.end() && decoded.contains("params") && decoded["params"].is_object())
    {
        for (const char* key : {"uri", "name"})
        {
            const Json& params = decoded["params"];
            if (!params.contains(key) || !params[key].is_string())
                continue;
            const std::string body_value = params[key].get<std::string>();
            if (it->second != body_value &&
                httplib::detail::decode_url(body_value, false) == it->second)
                it->second = body_value;
        }
    }

    Json reply;
    // Every Mcp-Param-* header, repeats kept, for the handler to check against
    // the arguments. httplib percent-decodes values as it does Mcp-Name, so a
    // value that only matches an argument string once decoded is restored.
    mcp::HeaderList param_headers;
    {
        std::vector<std::string> strings;
        if (decoded.contains("params") && decoded["params"].is_object() &&
            decoded["params"].contains("arguments"))
        {
            std::vector<const Json*> stack{&decoded["params"]["arguments"]};
            while (!stack.empty())
            {
                const Json* node = stack.back();
                stack.pop_back();
                if (node->is_string())
                    strings.push_back(node->get<std::string>());
                else if (node->is_structured())
                    for (const auto& child : *node)
                        stack.push_back(&child);
            }
        }
        for (const auto& [name, value] : req.headers)
        {
            std::string key = name;
            std::transform(key.begin(), key.end(), key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (key.rfind("mcp-param-", 0) != 0)
                continue;
            std::string restored = value;
            if (std::find(strings.begin(), strings.end(), value) == strings.end())
                for (const auto& s : strings)
                    if (mcp::encode_header_value(s) == s &&
                        httplib::detail::decode_url(s, false) == value)
                    {
                        restored = s;
                        break;
                    }
            param_headers.emplace_back(std::move(key), std::move(restored));
        }
    }
    auto collected = std::make_shared<CollectedNotifications>();
    try
    {
        detail::RunningCalls::Call active(*running_calls_, {}, decoded);
        auto result = active.run(
            collected->notifier(requested_log_level(decoded.value("params", Json::object()))),
            [&]
            {
                return mcp::DualEraHandler(handler_, request_state_security_)
                    .enable_listen_streams()
                    .handle_modern(decoded, &headers, &param_headers);
            });
        if (!result)
        {
            res.status = 204;
            return;
        }
        reply = std::move(*result);
    }
    catch (const fastmcpp::NotFoundError& e)
    {
        reply = mcp::make_error_response(decoded["id"], mcp::kMethodNotFound, e.what());
    }
    catch (const fastmcpp::ValidationError& e)
    {
        reply = mcp::make_error_response(decoded["id"], mcp::kInvalidParams, e.what());
    }
    catch (const std::exception& e)
    {
        reply = mcp::make_error_response(decoded["id"], mcp::kInternalError, e.what());
    }
    if (auto stream = claim_listen_stream(reply))
    {
        // Each stream holds a worker for its life. Past the pool's listen share
        // further streams would queue behind it and stall every other request,
        // so refuse them the way the handler refuses past its own limit.
        bool full = false;
        {
            std::lock_guard<std::mutex> lock(listen_mutex_);
            full = listen_active_ >= max_listen_streams();
        }
        if (full)
        {
            stream->abort();
            write_jsonrpc(res, mcp::make_error_response(decoded["id"], mcp::kInternalError,
                                                        "Subscription limit reached"));
            return;
        }
        serve_listen_stream(std::move(stream), req, res);
        return;
    }
    write_reply(res, reply, collected->take(), has_sse);
}

size_t StreamableHttpServerWrapper::max_listen_streams() const
{
    // Keep a quarter of the workers (at least 4) for ordinary requests.
    const size_t reserve = std::max<size_t>(4, worker_threads_ / 4);
    return worker_threads_ > reserve ? worker_threads_ - reserve : 0;
}

void StreamableHttpServerWrapper::serve_listen_stream(std::shared_ptr<ServerStream> stream,
                                                      const httplib::Request& req,
                                                      httplib::Response& res)
{
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        listen_streams_.push_back(stream);
        ++listen_active_;
    }

    res.status = 200;
    res.set_header("Cache-Control", "no-cache, no-transform");
    // No explicit Connection header: httplib owns it (close vs Keep-Alive), and
    // a second one could contradict it. HTTP/1.1 is persistent by default.
    (void)req;
    res.set_header("X-Accel-Buffering", "no");

    struct State
    {
        bool acked{false};
        std::chrono::steady_clock::time_point last_write{std::chrono::steady_clock::now()};
    };
    auto state = std::make_shared<State>();
    const auto ping_interval = listen_ping_interval_;

    res.set_chunked_content_provider(
        "text/event-stream",
        [stream, state, ping_interval](size_t, httplib::DataSink& sink) -> bool
        {
            auto write_frame = [&](const Json& frame)
            {
                const std::string event = "event: message\r\ndata: " + frame.dump() + "\r\n\r\n";
                state->last_write = std::chrono::steady_clock::now();
                return sink.write(event.data(), event.size());
            };
            if (!state->acked)
            {
                state->acked = true;
                if (auto opening = stream->opening_frame())
                    return write_frame(*opening);
            }
            // Short waits keep httplib's liveness and shutdown checks running.
            const auto since = std::chrono::steady_clock::now() - state->last_write;
            auto wait =
                std::chrono::duration_cast<std::chrono::milliseconds>(ping_interval - since);
            wait = std::clamp(wait, std::chrono::milliseconds(0), std::chrono::milliseconds(250));
            Json frame;
            switch (stream->next(frame, wait))
            {
            case ServerStream::Next::Event:
                return write_frame(frame);
            case ServerStream::Next::Final:
                if (!write_frame(frame))
                    return false;
                sink.done();
                return true;
            case ServerStream::Next::Aborted:
                return false;
            case ServerStream::Next::Timeout:
                break;
            }
            if (std::chrono::steady_clock::now() - state->last_write >= ping_interval)
            {
                static const std::string ping = ": ping\r\n\r\n";
                state->last_write = std::chrono::steady_clock::now();
                return sink.write(ping.data(), ping.size());
            }
            return true;
        },
        [this, stream](bool)
        {
            // A dropped client or a shutdown ends the stream abruptly.
            stream->abort();
            {
                std::lock_guard<std::mutex> lock(listen_mutex_);
                --listen_active_;
                listen_streams_.erase(std::remove_if(listen_streams_.begin(), listen_streams_.end(),
                                                     [&](const auto& weak)
                                                     {
                                                         auto s = weak.lock();
                                                         return !s || s == stream;
                                                     }),
                                      listen_streams_.end());
            }
            listen_cv_.notify_all();
        });
}

StreamableHttpServerWrapper::StreamableHttpServerWrapper(
    McpHandler handler, std::string host, int port, std::string mcp_path, std::string auth_token,
    std::string cors_origin, std::unordered_map<std::string, std::string> response_headers)
    : handler_(std::move(handler)), running_calls_(std::make_shared<detail::RunningCalls>()),
      host_(std::move(host)), requested_port_(port), mcp_path_(std::move(mcp_path)),
      auth_token_(std::move(auth_token)), response_headers_(std::move(response_headers))
{
    if (!cors_origin.empty() &&
        response_headers_.find("Access-Control-Allow-Origin") == response_headers_.end())
        response_headers_["Access-Control-Allow-Origin"] = std::move(cors_origin);

    for (const auto& [name, value] : response_headers_)
    {
        std::string lower_name = name;
        std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (lower_name == "content-type")
            throw std::invalid_argument("response_headers must not override '" + name + "'");
    }
}

void StreamableHttpServerWrapper::set_custom_routes(std::vector<fastmcpp::CustomRoute> routes)
{
    for (auto& route : routes)
    {
        route.method = fastmcpp::util::http::normalize_custom_route_method(std::move(route.method));
        if (route.path.empty() || route.path.front() != '/')
            throw ValidationError("CustomRoute.path must start with '/' (got '" + route.path +
                                  "')");
        if (!route.handler)
            throw ValidationError("CustomRoute.handler is required");
    }
    custom_routes_ = std::move(routes);
}

StreamableHttpServerWrapper::~StreamableHttpServerWrapper()
{
    stop();
}

bool StreamableHttpServerWrapper::check_auth(const std::string& auth_header) const
{
    // If no auth token configured, allow all requests
    if (auth_token_.empty())
        return true;

    // Check for "Bearer <token>" format
    if (auth_header.find("Bearer ") != 0)
        return false;

    std::string provided_token = auth_header.substr(7); // Skip "Bearer "
    return provided_token == auth_token_;
}

void StreamableHttpServerWrapper::apply_additional_response_headers(httplib::Response& res) const
{
    for (const auto& [name, value] : response_headers_)
        res.set_header(name, value);
}

std::string StreamableHttpServerWrapper::generate_session_id()
{
    // Generate cryptographically secure random session ID (128 bits = 32 hex chars)
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dis;

    uint64_t high = dis(gen);
    uint64_t low = dis(gen);

    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << high << std::setw(16) << low;
    return oss.str();
}

bool StreamableHttpServerWrapper::start()
{
    return start_impl(nullptr);
}

bool StreamableHttpServerWrapper::start_on_sockets(const std::vector<HttpSocket>& sockets)
{
    return start_impl(&sockets);
}

bool StreamableHttpServerWrapper::start_impl(const std::vector<HttpSocket>* sockets)
{
    if (listeners_)
        return false;

    auto prepared = auth::prepare_http_auth(auth_, mcp_path_);
    auth_gate_ = prepared.gate;
    running_calls_->start();
    resumable_ = event_store_ ? std::make_shared<ResumableRegistry>() : nullptr;
    auto listeners = std::make_unique<detail::HttpListeners>();
    if (!listeners->start(
            sockets, host_, requested_port_,
            [this, &prepared](httplib::Server& server, const std::string& host)
            { configure(server, host, prepared); }, running_, bound_port_, bound_host_))
        return false;
    listeners_ = std::move(listeners);
    return true;
}

void StreamableHttpServerWrapper::configure(httplib::Server& server, const std::string& host,
                                            const auth::HttpAuth& prepared)
{
    const auto reject =
        install_host_origin_guard(server, HostOriginGuard(host_origin_guard_options_), host);

    // Security: Set payload and timeout limits to prevent DoS
    server.set_payload_max_length(max_request_body_size_);
    server.set_read_timeout(30, 0);
    server.set_write_timeout(30, 0);
    // Each open subscriptions/listen stream holds a worker for its lifetime.
    const size_t workers = worker_threads_;
    server.new_task_queue = [workers] { return new httplib::ThreadPool(workers); };

    if (auth_)
    {
        detail::register_auth_routes(server, prepared.routes, reject, [this](httplib::Response& res)
                                     { apply_additional_response_headers(res); });
    }

    for (const auto& route : custom_routes_)
        detail::register_custom_route(server, route, reject, [this](httplib::Response& res)
                                      { apply_additional_response_headers(res); });

    // Handle OPTIONS for CORS preflight
    server.Options(mcp_path_,
                   [this](const httplib::Request&, httplib::Response& res)
                   {
                       res.set_header("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
                       res.set_header("Access-Control-Allow-Headers",
                                      "Content-Type, Authorization, Mcp-Session-Id, "
                                      "MCP-Protocol-Version, Mcp-Method, Mcp-Name");
                       apply_additional_response_headers(res);
                       res.status = 204;
                   });

    // Set up MCP endpoint (POST)
    server.Post(
        mcp_path_,
        [this, reject](const httplib::Request& req, httplib::Response& res)
        {
            // Requests carrying a body reach here still guarded: the pre-routing
            // handler cannot reject them without leaving the body unread. See
            // host_origin_guard.hpp.
            if (reject(req, res))
                return;

            // Apply CORS / additional headers up-front so they are present on every
            // response, including early returns (401, 503, 400, 404) and any exception
            // propagated to the catch handlers below.
            apply_additional_response_headers(res);

            auto admitted = detail::authenticate_request(auth_gate_, req, res);
            if (!admitted)
                return;
            AccessTokenScope access_scope(*admitted);
            telemetry::NetworkTransportScope network_scope(telemetry::http_transport(req.version));

            // Expose response headers that cross-origin JS clients legitimately need to
            // read. Without this, browsers hide Mcp-Session-Id from response.headers.get()
            // even though it is sent on the wire, because browsers only expose a small
            // whitelist of "safe" response headers by default.
            res.set_header("Access-Control-Expose-Headers", "Mcp-Session-Id");

            if (routes_to_modern(req))
            {
                if (!auth_token_.empty())
                {
                    auto auth_it = req.headers.find("Authorization");
                    if (auth_it == req.headers.end() || !check_auth(auth_it->second))
                    {
                        res.status = 401;
                        res.set_content("{\"error\":\"Unauthorized\"}", "application/json");
                        return;
                    }
                }
                handle_modern_post(req, res);
                return;
            }

            try
            {
                // Security: Check authentication if configured
                if (!auth_token_.empty())
                {
                    auto auth_it = req.headers.find("Authorization");
                    if (auth_it == req.headers.end() || !check_auth(auth_it->second))
                    {
                        res.status = 401;
                        res.set_content("{\"error\":\"Unauthorized\"}", "application/json");
                        return;
                    }
                }

                // Parse JSON-RPC message
                auto message = fastmcpp::util::json::parse(req.body);
                if (auto invalid = mcp::invalid_request_response(message))
                {
                    res.set_content(invalid->dump(), "application/json");
                    res.status = 400;
                    return;
                }

                // Check for Mcp-Session-Id header
                std::string session_id;
                auto session_it = req.headers.find("Mcp-Session-Id");
                if (session_it != req.headers.end())
                    session_id = session_it->second;

                // Handle initialize request - creates new session
                bool is_initialize = message.is_object() && message.contains("method") &&
                                     message["method"].is_string() &&
                                     message["method"].get<std::string>() == "initialize";

                if (is_initialize)
                {
                    // Security: Check session limit before creating new session
                    {
                        std::lock_guard<std::mutex> lock(sessions_mutex_);
                        if (sessions_.size() >= MAX_SESSIONS)
                        {
                            res.status = 503; // Service Unavailable
                            res.set_content("{\"error\":\"Maximum sessions reached\"}",
                                            "application/json");
                            return;
                        }
                    }

                    // Generate new session ID
                    session_id = generate_session_id();

                    // Create ServerSession for this session
                    // Note: For streamable HTTP, responses go back in HTTP response,
                    // so the send callback is not used for normal responses.
                    // It could be used for server-initiated requests in the future.
                    auto session = std::make_shared<ServerSession>(session_id, nullptr);

                    {
                        std::lock_guard<std::mutex> lock(sessions_mutex_);
                        sessions_[session_id] = session;
                        session_owners_[session_id] = current_principal();
                    }
                }
                else if (session_id.empty())
                {
                    // Non-initialize request without session ID
                    res.status = 400;
                    res.set_content("{\"error\":\"Mcp-Session-Id header required\"}",
                                    "application/json");
                    return;
                }
                else
                {
                    // Verify session exists and belongs to this principal
                    std::lock_guard<std::mutex> lock(sessions_mutex_);
                    auto owner = session_owners_.find(session_id);
                    if (sessions_.find(session_id) == sessions_.end() ||
                        (owner != session_owners_.end() && owner->second != current_principal()))
                    {
                        res.status = 404;
                        res.set_content("{\"error\":\"Invalid or expired session\"}",
                                        "application/json");
                        return;
                    }
                }

                // Inject session_id into request meta for handler access
                if (!message.contains("params"))
                    message["params"] = Json::object();
                if (!message["params"].contains("_meta"))
                    message["params"]["_meta"] = Json::object();
                message["params"]["_meta"]["session_id"] = session_id;

                // Check if this is a response to a server-initiated request
                if (ServerSession::is_response(message))
                {
                    // Get the session and route the response
                    std::shared_ptr<ServerSession> session;
                    {
                        std::lock_guard<std::mutex> lock(sessions_mutex_);
                        auto it = sessions_.find(session_id);
                        if (it != sessions_.end())
                            session = it->second;
                    }

                    if (session)
                    {
                        bool handled = session->handle_response(message);
                        if (handled)
                        {
                            res.set_header("Mcp-Session-Id", session_id);
                            res.set_content("{\"status\":\"ok\"}", "application/json");
                            res.status = 200;
                            return;
                        }
                    }

                    // Response not handled (unknown request ID)
                    res.status = 400;
                    res.set_content("{\"error\":\"Unknown response ID\"}", "application/json");
                    return;
                }

                // Check if this is a notification (no "id" field means notification)
                // JSON-RPC 2.0 spec: server MUST NOT reply to notifications
                bool is_notification = !message.contains("id") || message["id"].is_null();

                if (is_notification)
                {
                    // For notifications, call handler but don't send response body
                    // This is required by JSON-RPC 2.0 spec and MCP protocol
                    try
                    {
                        if (!running_calls_->cancel(session_id, message))
                            handler_(message); // Process but ignore result
                    }
                    catch (...)
                    {
                        // Silently ignore errors for notifications
                    }
                    res.set_header("Mcp-Session-Id", session_id);
                    res.status = 202; // Accepted, no content
                    return;
                }

                // Normal request - process with handler. Post-initialize clients
                // name the negotiated version in MCP-Protocol-Version.
                std::optional<std::string> negotiated;
                if (req.has_header("MCP-Protocol-Version"))
                    negotiated = req.get_header_value("MCP-Protocol-Version");
                if (event_store_ && accept_types(req).second)
                {
                    res.set_header("Mcp-Session-Id", session_id);
                    serve_resumable_post(req, res, message, session_id, negotiated);
                    return;
                }
                auto collected = std::make_shared<CollectedNotifications>();
                detail::RunningCalls::Call active(*running_calls_, session_id, message);
                if (!get_session(session_id))
                {
                    res.status = 404;
                    return;
                }
                auto result =
                    active.run(collected->notifier(std::nullopt),
                               [&]
                               {
                                   return mcp::DualEraHandler(handler_, request_state_security_)
                                       .handle_handshake(message, negotiated);
                               });
                Json response =
                    result ? std::move(*result)
                           : mcp::make_error_response(message["id"], -32800, "Request cancelled");

                // Set session ID header in response
                res.set_header("Mcp-Session-Id", session_id);

                auto notifications = collected->take();
                if (!notifications.empty() && accept_types(req).second)
                {
                    write_reply(res, response, std::move(notifications), true);
                    res.status = 200;
                }
                else
                {
                    res.set_content(response.dump(), "application/json");
                    res.status = 200;
                }
            }
            catch (const fastmcpp::NotFoundError& e)
            {
                // Method/tool not found → -32601
                fastmcpp::Json error_response;
                error_response["jsonrpc"] = "2.0";
                try
                {
                    auto request = fastmcpp::util::json::parse(req.body);
                    if (request.contains("id"))
                        error_response["id"] = request["id"];
                }
                catch (...)
                {
                }
                error_response["error"] = {{"code", -32601}, {"message", std::string(e.what())}};

                res.set_content(error_response.dump(), "application/json");
                res.status = 200; // JSON-RPC errors are still 200 OK at HTTP level
            }
            catch (const fastmcpp::ValidationError& e)
            {
                // Invalid params → -32602
                fastmcpp::Json error_response;
                error_response["jsonrpc"] = "2.0";
                try
                {
                    auto request = fastmcpp::util::json::parse(req.body);
                    if (request.contains("id"))
                        error_response["id"] = request["id"];
                }
                catch (...)
                {
                }
                error_response["error"] = {{"code", -32602}, {"message", std::string(e.what())}};

                res.set_content(error_response.dump(), "application/json");
                res.status = 200;
            }
            catch (const std::exception& e)
            {
                // Internal error → -32603
                fastmcpp::Json error_response;
                error_response["jsonrpc"] = "2.0";
                try
                {
                    auto request = fastmcpp::util::json::parse(req.body);
                    if (request.contains("id"))
                        error_response["id"] = request["id"];
                }
                catch (...)
                {
                }
                error_response["error"] = {{"code", -32603}, {"message", std::string(e.what())}};

                res.set_content(error_response.dump(), "application/json");
                res.status = 500;
            }
        });

    // Handle GET request to return 405 Method Not Allowed
    server.Get(
        mcp_path_,
        [this, reject](const httplib::Request& req, httplib::Response& res)
        {
            if (reject(req, res))
                return;

            // CORS / additional headers must be applied on every response, including
            // this 405. Without this, browsers reject the response with a misleading
            // "No 'Access-Control-Allow-Origin' header is present" error.
            apply_additional_response_headers(res);

            auto admitted = detail::authenticate_request(auth_gate_, req, res);
            if (!admitted)
                return;
            AccessTokenScope access_scope(*admitted);

            if (routes_to_modern(req))
            {
                res.status = 405;
                res.set_header("Allow", "POST");
                return;
            }

            if (event_store_ && req.has_header("Last-Event-ID"))
            {
                serve_resumption(req, res);
                return;
            }

            res.status = 405;
            res.set_header("Allow", "POST, DELETE, OPTIONS");
            res.set_header("Content-Type", "application/json");

            fastmcpp::Json error_response = {
                {"error", "Method Not Allowed"},
                {"message", "The MCP endpoint only supports POST, DELETE, and OPTIONS requests."}};

            res.set_content(error_response.dump(), "application/json");
        });

    // Handle DELETE request for session termination (MCP Streamable HTTP spec).
    // Without this handler, httplib would fall back to its default 404 response,
    // which does not carry the configured CORS headers - causing browsers to report
    // a "No 'Access-Control-Allow-Origin' header is present" error.
    server.Delete(
        mcp_path_,
        [this, reject](const httplib::Request& req, httplib::Response& res)
        {
            if (reject(req, res))
                return;
            apply_additional_response_headers(res);

            auto admitted = detail::authenticate_request(auth_gate_, req, res);
            if (!admitted)
                return;
            AccessTokenScope access_scope(*admitted);

            if (routes_to_modern(req))
            {
                res.status = 405;
                res.set_header("Allow", "POST");
                return;
            }

            // Security: Check authentication if configured
            if (!auth_token_.empty())
            {
                auto auth_it = req.headers.find("Authorization");
                if (auth_it == req.headers.end() || !check_auth(auth_it->second))
                {
                    res.status = 401;
                    res.set_content("{\"error\":\"Unauthorized\"}", "application/json");
                    return;
                }
            }

            auto session_it = req.headers.find("Mcp-Session-Id");
            if (session_it == req.headers.end() || session_it->second.empty())
            {
                res.status = 400;
                res.set_content("{\"error\":\"Mcp-Session-Id header required\"}",
                                "application/json");
                return;
            }

            const std::string& session_id = session_it->second;
            bool did_remove = false;
            {
                std::lock_guard<std::mutex> lock(sessions_mutex_);
                auto owner = session_owners_.find(session_id);
                if (owner == session_owners_.end() || owner->second == current_principal())
                {
                    did_remove = sessions_.erase(session_id) > 0;
                    session_owners_.erase(session_id);
                }
            }

            if (did_remove)
                running_calls_->close_session(session_id);

            if (did_remove && resumable_)
            {
                std::lock_guard<std::mutex> lock(resumable_->mutex);
                resumable_->stores.erase(session_id);
                for (auto it = resumable_->live.begin(); it != resumable_->live.end();)
                    it = it->first.first == session_id ? resumable_->live.erase(it) : std::next(it);
            }

            if (did_remove)
            {
                res.status = 204; // No Content
            }
            else
            {
                res.status = 404;
                res.set_content("{\"error\":\"Invalid or expired session\"}", "application/json");
            }
        });
}

void StreamableHttpServerWrapper::serve_resumable_post(const httplib::Request& req,
                                                       httplib::Response& res, const Json& message,
                                                       const std::string& session_id,
                                                       const std::optional<std::string>& negotiated)
{
    auto active =
        std::make_shared<detail::RunningCalls::Call>(*running_calls_, session_id, message);
    if (!get_session(session_id))
    {
        res.status = 404;
        return;
    }
    const std::string version =
        negotiated.value_or(message.value("method", "") == "initialize" &&
                                    message.contains("params") && message["params"].is_object()
                                ? message["params"].value("protocolVersion", "2025-03-26")
                                : std::string("2025-03-26"));
    const bool resumable = supports_resumption(version);

    auto stream = std::make_shared<ResumableStream>();
    // Attached from the start: what the request sends before the response is
    // wired up still goes out on it.
    stream->attached = true;
    {
        std::lock_guard<std::mutex> lock(resumable_->mutex);
        resumable_->reap();
        auto& store = resumable_->stores[session_id];
        if (!store)
            store = std::make_shared<SessionScopedEventStore>(event_store_, session_id);
        stream->store = store;
    }
    stream->stream_id =
        message.contains("id")
            ? (message["id"].is_string() ? message["id"].get<std::string>() : message["id"].dump())
            : std::string();
    {
        std::lock_guard<std::mutex> lock(resumable_->mutex);
        resumable_->live[{session_id, stream->stream_id}] = stream;
    }

    // The priming event is stored before the request runs, so storage order is
    // wire order.
    std::vector<std::string> opening;
    if (resumable)
        opening.push_back(sse_frame(stream->store->store_event(stream->stream_id, std::nullopt),
                                    nullptr, retry_interval_ms_));

    auto notifier = std::make_shared<RequestNotifier>();
    notifier->send = [stream](const Json& notification) { stream->push(notification, false); };
    if (resumable)
        notifier->close_stream = [stream] { stream->detach(); };

    auto done = std::make_shared<std::atomic<bool>>(false);
    auto handler = handler_;
    auto security = request_state_security_;
    auto token = current_access_token_handle();
    auto transport = telemetry::current_network_transport();
    std::thread worker(
        [stream, notifier, done, handler, security, token, transport, message, negotiated, active]()
        {
            AccessTokenScope access_scope(token);
            std::optional<telemetry::NetworkTransportScope> network_scope;
            if (transport)
                network_scope.emplace(*transport);
            Json reply;
            {
                try
                {
                    auto result = active->run(notifier,
                                              [&]
                                              {
                                                  return mcp::DualEraHandler(handler, security)
                                                      .handle_handshake(message, negotiated);
                                              });
                    reply = result ? std::move(*result)
                                   : mcp::make_error_response(message["id"], -32800,
                                                              "Request cancelled");
                }
                catch (const fastmcpp::NotFoundError& e)
                {
                    reply = error_reply(message, -32601, e.what());
                }
                catch (const fastmcpp::ValidationError& e)
                {
                    reply = error_reply(message, -32602, e.what());
                }
                catch (const std::exception& e)
                {
                    reply = error_reply(message, -32603, e.what());
                }
            }
            stream->push(reply, true);
            done->store(true);
        });
    {
        std::lock_guard<std::mutex> lock(resumable_->mutex);
        resumable_->workers.push_back({std::move(worker), done});
    }
    attach_frames(stream, res, [&opening] { return std::move(opening); });
    (void)req;
}

void StreamableHttpServerWrapper::serve_resumption(const httplib::Request& req,
                                                   httplib::Response& res)
{
    if (!accept_types(req).second)
    {
        res.status = 406;
        res.set_content("{\"error\":\"Not Acceptable: Client must accept text/event-stream\"}",
                        "application/json");
        return;
    }
    const std::string session_id = req.get_header_value("Mcp-Session-Id");
    std::shared_ptr<EventStoreBase> store;
    {
        std::lock_guard<std::mutex> sessions_lock(sessions_mutex_);
        auto owner = session_owners_.find(session_id);
        if (session_id.empty() || sessions_.find(session_id) == sessions_.end() ||
            (owner != session_owners_.end() && owner->second != current_principal()))
        {
            res.status = session_id.empty() ? 400 : 404;
            res.set_content(session_id.empty() ? "{\"error\":\"Mcp-Session-Id header required\"}"
                                               : "{\"error\":\"Invalid or expired session\"}",
                            "application/json");
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lock(resumable_->mutex);
        auto& slot = resumable_->stores[session_id];
        if (!slot)
            slot = std::make_shared<SessionScopedEventStore>(event_store_, session_id);
        store = slot;
    }
    res.set_header("Mcp-Session-Id", session_id);
    const std::string last_event_id = req.get_header_value("Last-Event-ID");
    const std::string version = req.has_header("MCP-Protocol-Version")
                                    ? req.get_header_value("MCP-Protocol-Version")
                                    : std::string("2025-03-26");

    // Replay what the store has; when the stream is still live, follow it.
    std::vector<std::string> replayed;
    std::optional<std::string> stream_id;
    auto replay = [&]
    {
        replayed.clear();
        stream_id = store->replay_events_after(
            last_event_id, [&](const EventMessage& event)
            { replayed.push_back(sse_frame(event.event_id, &event.message)); });
    };
    std::shared_ptr<ResumableStream> live;
    replay();
    if (stream_id)
    {
        std::lock_guard<std::mutex> lock(resumable_->mutex);
        auto it = resumable_->live.find({session_id, *stream_id});
        if (it != resumable_->live.end())
            live = it->second;
    }
    if (!live)
    {
        res.status = 200;
        res.set_header("Cache-Control", "no-cache, no-transform");
        std::string body;
        for (const auto& frame : replayed)
            body += frame;
        res.set_content(body, "text/event-stream");
        return;
    }
    const bool resumable = supports_resumption(version);
    const auto retry = retry_interval_ms_;
    attach_frames(live, res,
                  [&]
                  {
                      // Under the stream's lock: nothing is stored between the
                      // replay and the live frames.
                      replay();
                      if (resumable)
                          replayed.push_back(
                              sse_frame(live->store->store_event(live->stream_id, std::nullopt),
                                        nullptr, retry));
                      return std::move(replayed);
                  });
}

void StreamableHttpServerWrapper::close_listen_streams(std::chrono::milliseconds wait)
{
    std::vector<std::shared_ptr<ServerStream>> live;
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        for (const auto& weak : listen_streams_)
            if (auto s = weak.lock())
                live.push_back(std::move(s));
    }
    for (const auto& stream : live)
        stream->close();
    std::unique_lock<std::mutex> lock(listen_mutex_);
    listen_cv_.wait_for(lock, wait, [this] { return listen_active_ == 0; });
}

void StreamableHttpServerWrapper::stop()
{
    running_calls_->stop();
    // Open listen streams end gracefully: each sends its closing result before
    // the server stops writing. One a client stopped reading is cut off.
    if (listeners_ && running_)
        close_listen_streams(std::chrono::seconds(2));

    running_ = false;

    // Keep sessions alive until all listeners have drained in-flight requests.
    // A handler flushing a final SSE event can still need its session.
    listeners_.reset();
    bound_host_.clear();

    if (resumable_)
    {
        std::list<ResumableRegistry::Worker> workers;
        {
            std::lock_guard<std::mutex> lock(resumable_->mutex);
            workers.swap(resumable_->workers);
            resumable_->live.clear();
            resumable_->stores.clear();
        }
        for (auto& worker : workers)
            if (worker.thread.joinable())
                worker.thread.join();
    }

    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        sessions_.clear();
        session_owners_.clear();
    }

    bound_port_.store(0); // Reset the bound port's value.
}

} // namespace fastmcpp::server
