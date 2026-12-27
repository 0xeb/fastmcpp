#include "fastmcpp/server/stdio_server.hpp"

#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/dual_era.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/server/request_notifications.hpp"
#include "fastmcpp/server/subscriptions.hpp"
#include "fastmcpp/telemetry.hpp"
#include "fastmcpp/util/json.hpp"
#include "running_calls.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>

namespace fastmcpp::server
{

namespace
{
struct TaskNotificationInfo
{
    std::string task_id;
    std::string status{"completed"};
    int ttl_ms{60000};
    std::string created_at;
    std::string last_updated_at;
};

std::string to_iso8601_now()
{
    using clock = std::chrono::system_clock;
    auto now = clock::now();
    std::time_t t = clock::to_time_t(now);
#ifdef _WIN32
    std::tm tm;
    gmtime_s(&tm, &t);
#else
    std::tm tm;
    gmtime_r(&t, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

std::optional<TaskNotificationInfo> extract_task_notification_info(const fastmcpp::Json& response)
{
    if (!response.is_object() || !response.contains("result") || !response["result"].is_object())
        return std::nullopt;

    const auto& result = response["result"];
    if (!result.contains("_meta") || !result["_meta"].is_object())
        return std::nullopt;

    const auto& meta = result["_meta"];
    auto it = meta.find("modelcontextprotocol.io/task");
    if (it == meta.end() || !it->is_object())
        return std::nullopt;

    const auto& task = *it;
    if (!task.contains("taskId") || !task["taskId"].is_string())
        return std::nullopt;

    TaskNotificationInfo info;
    info.task_id = task["taskId"].get<std::string>();
    if (task.contains("status") && task["status"].is_string())
        info.status = task["status"].get<std::string>();
    if (task.contains("ttl") && task["ttl"].is_number_integer())
        info.ttl_ms = task["ttl"].get<int>();
    if (task.contains("createdAt") && task["createdAt"].is_string())
        info.created_at = task["createdAt"].get<std::string>();
    if (task.contains("lastUpdatedAt") && task["lastUpdatedAt"].is_string())
        info.last_updated_at = task["lastUpdatedAt"].get<std::string>();
    return info;
}
} // namespace

StdioServerWrapper::StdioServerWrapper(McpHandler handler)
    : handler_(std::move(handler)), running_calls_(std::make_shared<detail::RunningCalls>())
{
}

fastmcpp::Json StdioServerWrapper::dispatch(const fastmcpp::Json& request)
{
    telemetry::NetworkTransportScope network_scope(telemetry::NetworkTransport{"pipe", "", ""});
    if (auto invalid = mcp::invalid_request_response(request))
        return *invalid;
    const std::string method = request.value("method", std::string());
    const bool is_request = request.contains("id") && !request["id"].is_null();
    const fastmcpp::Json params =
        request.contains("params") ? request["params"] : fastmcpp::Json::object();

    // Frames that arrive before the first request do not decide the era.
    if (era_ == 0 && is_request)
        era_ = (method != "initialize" && mcp::has_modern_envelope(params)) ? 2 : 1;

    // Notifications a request sends go out on stdout ahead of its reply.
    auto notifier = std::make_shared<RequestNotifier>();
    if (auto outer = current_request_notifier())
        notifier->cancellation = outer->cancellation;
    notifier->send = [this](const fastmcpp::Json& n) { write_line(n.dump()); };
    if (era_ == 2)
        notifier->min_log_level = requested_log_level(params);
    RequestNotifierScope notifier_scope(notifier);

    mcp::DualEraHandler dual(handler_);
    if (era_ != 2)
    {
        auto reply = dual.handle_handshake(request, negotiated_);
        if (method == "initialize" && reply.is_object() && reply.contains("result") &&
            reply["result"].is_object() && reply["result"].contains("protocolVersion") &&
            reply["result"]["protocolVersion"].is_string())
            negotiated_ = reply["result"]["protocolVersion"].get<std::string>();
        return reply;
    }

    if (method == "initialize" && is_request)
    {
        fastmcpp::Json supported = fastmcpp::Json::array();
        for (const auto& v : protocol::kModernVersions)
            supported.push_back(std::string(v));
        fastmcpp::Json data = {{"supported", supported}};
        if (params.contains("protocolVersion") && params["protocolVersion"].is_string())
            data["requested"] = params["protocolVersion"];
        return mcp::make_error_response(
            request["id"], mcp::kUnsupportedProtocolVersion,
            "connection is serving the 2026-07-28 protocol; the initialize handshake is not "
            "accepted",
            data);
    }
    return dual.enable_listen_streams().handle_modern(request);
}

void StdioServerWrapper::write_line(const std::string& line)
{
    std::lock_guard<std::mutex> lock(write_mutex_);
    std::cout << line << std::endl;
    std::cout.flush();
}

// A listen response on stdio is the ack, the events and the closing result,
// written inline as JSON lines while the reader keeps serving requests.
void StdioServerWrapper::serve_listen_stream(std::shared_ptr<ServerStream> stream)
{
    reap_listen_writers();
    auto writer = std::make_shared<ListenWriter>();
    writer->stream = stream;
    std::lock_guard<std::mutex> lock(listen_mutex_);
    writer->thread = std::thread(
        [this, stream, done = &writer->done]()
        {
            if (auto opening = stream->opening_frame())
                write_line(opening->dump());
            for (;;)
            {
                fastmcpp::Json frame;
                auto next = stream->next(frame, std::chrono::milliseconds(250));
                if (next == ServerStream::Next::Event || next == ServerStream::Next::Final)
                    write_line(frame.dump());
                if (next == ServerStream::Next::Final || next == ServerStream::Next::Aborted)
                    break;
            }
            done->store(true);
        });
    listen_writers_.push_back(std::move(writer));
}

void StdioServerWrapper::reap_listen_writers()
{
    std::vector<std::shared_ptr<ListenWriter>> finished;
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        auto it = std::stable_partition(listen_writers_.begin(), listen_writers_.end(),
                                        [](const auto& w) { return !w->done.load(); });
        finished.assign(it, listen_writers_.end());
        listen_writers_.erase(it, listen_writers_.end());
    }
    for (auto& w : finished)
        if (w->thread.joinable())
            w->thread.join();
}

// A client abandons a stdio listen with notifications/cancelled; the stream
// ends abruptly (no closing result), as the reference dispatcher cancels it.
bool StdioServerWrapper::cancel_listen_stream(const fastmcpp::Json& notification)
{
    if (!notification.is_object() ||
        notification.value("method", fastmcpp::Json()) != "notifications/cancelled")
        return false;
    const fastmcpp::Json params = notification.value("params", fastmcpp::Json::object());
    if (!params.is_object() || !params.contains("requestId"))
        return false;
    std::shared_ptr<ServerStream> target;
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        for (const auto& w : listen_writers_)
            if (!w->done.load() && w->stream->subscription_id() == params["requestId"])
                target = w->stream;
    }
    if (!target)
        return false;
    target->abort();
    reap_listen_writers();
    return true;
}

void StdioServerWrapper::finish_listen_streams()
{
    std::vector<std::shared_ptr<ListenWriter>> writers;
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        writers.swap(listen_writers_);
    }
    for (auto& w : writers)
        w->stream->close();
    for (auto& w : writers)
        if (w->thread.joinable())
            w->thread.join();
}

StdioServerWrapper::~StdioServerWrapper()
{
    stop();
}

void StdioServerWrapper::run_loop()
{
    // Keep the reader available for cancellation while a tool runs. One
    // ordered worker preserves initialization and ordinary dispatch order.
    using Call = detail::RunningCalls::Call;
    struct Work
    {
        Json request;
        std::unique_ptr<Call> call;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Work> queue;
    bool finished = false;
    auto process = [this](Work work)
    {
        const auto& request = work.request;
        const bool notification = !request.contains("id") || request["id"].is_null();
        if (notification)
        {
            if (!cancel_listen_stream(request))
                try
                {
                    (void)dispatch(request);
                }
                catch (...)
                {
                    // Notifications have no error response.
                }
            return;
        }

        try
        {
            auto result = work.call->run(std::make_shared<RequestNotifier>(),
                                         [&] { return dispatch(request); });
            if (!result)
                return;
            auto response = std::move(*result);
            if (auto info = extract_task_notification_info(response))
            {
                fastmcpp::Json created_meta = {{"modelcontextprotocol.io/related-task",
                                                fastmcpp::Json{{"taskId", info->task_id}}}};

                fastmcpp::Json created_notification = {
                    {"jsonrpc", "2.0"},
                    {"method", "notifications/tasks/created"},
                    {"params", fastmcpp::Json::object()},
                    {"_meta", created_meta},
                };

                std::string created_at =
                    info->created_at.empty() ? to_iso8601_now() : info->created_at;
                std::string last_updated_at =
                    info->last_updated_at.empty() ? created_at : info->last_updated_at;
                fastmcpp::Json status_params = {
                    {"taskId", info->task_id}, {"status", info->status},
                    {"createdAt", created_at}, {"lastUpdatedAt", last_updated_at},
                    {"ttl", info->ttl_ms},     {"pollInterval", 1000},
                };

                fastmcpp::Json status_notification = {
                    {"jsonrpc", "2.0"},
                    {"method", "notifications/tasks/status"},
                    {"params", status_params},
                };

                write_line(created_notification.dump());
                write_line(status_notification.dump());
            }

            if (auto stream = claim_listen_stream(response))
            {
                serve_listen_stream(std::move(stream));
                return;
            }

            // Write JSON-RPC response to stdout (line-delimited)
            write_line(response.dump());
        }
        catch (const fastmcpp::NotFoundError& e)
        {
            write_line(mcp::make_error_response(request["id"], -32601, e.what()).dump());
        }
        catch (const fastmcpp::ValidationError& e)
        {
            write_line(mcp::make_error_response(request["id"], -32602, e.what()).dump());
        }
        catch (const std::exception& e)
        {
            write_line(mcp::make_error_response(request["id"], -32603, e.what()).dump());
        }
    };

    std::thread worker(
        [&, token = current_access_token_handle()]
        {
            AccessTokenScope access_scope(token);
            for (;;)
            {
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait(lock, [&] { return finished || !queue.empty(); });
                if (queue.empty())
                    return;
                auto work = std::move(queue.front());
                queue.pop_front();
                lock.unlock();
                process(std::move(work));
            }
        });

    std::string line;
    try
    {
        while (running_ && !stop_requested_ && std::getline(std::cin, line))
        {
            if (line.empty())
                continue;
            Json request;
            try
            {
                request = fastmcpp::util::json::parse(line);
            }
            catch (const std::exception&)
            {
                write_line(
                    mcp::make_error_response(nullptr, mcp::kParseError, "Parse error").dump());
                continue;
            }
            if (auto invalid = mcp::invalid_request_response(request))
            {
                write_line(invalid->dump());
                continue;
            }
            if ((!request.contains("id") || request["id"].is_null()) &&
                running_calls_->cancel({}, request))
                continue;

            // Bound read-ahead without blocking the reader behind the very
            // request a following cancellation is intended to release.
            std::unique_lock<std::mutex> lock(mutex);
            if (queue.size() >= 128)
            {
                lock.unlock();
                if (request.contains("id") && !request["id"].is_null())
                    write_line(mcp::make_error_response(request["id"], -32603,
                                                        "Server request queue is full")
                                   .dump());
                continue;
            }
            auto call = std::make_unique<Call>(*running_calls_, std::string{}, request);
            queue.push_back({std::move(request), std::move(call)});
            lock.unlock();
            changed.notify_one();
        }
    }
    catch (const std::exception&)
    {
        running_calls_->stop();
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        finished = true;
    }
    changed.notify_one();
    worker.join();

    // Open listen streams end gracefully when the input closes or on stop().
    finish_listen_streams();
    running_ = false;
}

bool StdioServerWrapper::run()
{
    if (running_)
        return false;

    if (thread_.joinable())
        thread_.join();
    running_calls_->start();
    running_ = true;
    stop_requested_ = false;
    run_loop();

    return true;
}

bool StdioServerWrapper::start_async()
{
    if (running_)
        return false;

    if (thread_.joinable())
        thread_.join();
    running_calls_->start();
    running_ = true;
    stop_requested_ = false;

    thread_ = std::thread([this]() { run_loop(); });

    return true;
}

void StdioServerWrapper::stop()
{
    stop_requested_ = true;
    running_calls_->stop();

    // If running in background thread, join it
    if (thread_.joinable())
        thread_.join();

    running_ = false;
}

} // namespace fastmcpp::server
