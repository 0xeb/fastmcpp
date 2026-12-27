#include "fastmcpp/server/tasks_extension.hpp"

#include "auth_detail.hpp"
#include "fastmcpp/app.hpp"
#include "fastmcpp/client/auth.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/envelope.hpp"
#include "fastmcpp/mcp/handler.hpp"
#include "fastmcpp/mcp/input_required.hpp"
#include "fastmcpp/mcp/tasks.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/server/middleware_pipeline.hpp"
#include "fastmcpp/server/request_scope.hpp"
#include "fastmcpp/skills/skill.hpp"
#include "fastmcpp/util/crypto.hpp"
#include "redis_connection.hpp"

#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace fastmcpp::server
{

namespace
{

constexpr std::chrono::minutes kRetentionBuffer{15};

/// `datetime.now(UTC).isoformat()`: microseconds and an explicit offset.
std::string now_iso()
{
    using clock = std::chrono::system_clock;
    const auto now = clock::now();
    const std::time_t t = clock::to_time_t(now);
    const auto micros =
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count() %
        1000000;
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%06lld+00:00", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<long long>(micros));
    return buf;
}

std::string hex_token(std::size_t bytes)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (std::uint8_t b : util::crypto::random_bytes(bytes))
    {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0F]);
    }
    return out;
}

Json text_error_result(const std::string& message)
{
    return Json{{"content", Json::array({Json{{"type", "text"}, {"text", message}}})},
                {"isError", true}};
}

McpError invalid_params()
{
    return McpError(mcp::kInvalidParams, "Invalid request parameters", "");
}

McpError task_not_found(const std::string& task_id)
{
    return McpError(mcp::kInvalidParams, "Task " + task_id + " not found");
}

std::optional<std::string> task_scope()
{
    const auto* token = current_access_token();
    if (!token)
        return std::nullopt;
    const auto& claims = token->claims;
    const std::string sub = claims.contains("sub") && auth::detail::truthy(claims["sub"])
                                ? auth::detail::py_str(claims["sub"])
                                : token->subject.value_or("");
    if (sub.empty())
        return Json::array(
                   {token->client_id, "token", client::auth::detail::sha256_hex(token->token)})
            .dump();
    const Json issuer = claims.contains("iss") && !claims["iss"].is_null()
                            ? Json(auth::detail::py_str(claims["iss"]))
                            : Json(nullptr);
    // A structured key also keeps delimiter characters in client ids unambiguous.
    return Json::array({token->client_id, issuer, sub}).dump();
}

struct MountStep
{
    const FastMCP* child;
    std::string name;
    std::string prefix;
};

// Identify the actual selected registration, even when two mounts expose
// the same name. This lookup never reruns a provider or a tool body.
bool mount_path(const FastMCP& app, const std::string& exposed, const tools::Tool* target,
                std::vector<MountStep>& path)
{
    if (!app.transforms().empty())
        return false;
    if (app.tools().has(exposed))
        for (const auto& entry : app.tools().versions(exposed))
            if (&entry.second == target)
                return true;
    for (auto it = app.mounted().rbegin(); it != app.mounted().rend(); ++it)
    {
        const auto prefix = it->prefix.empty() ? "" : it->prefix + "_";
        if (exposed.compare(0, prefix.size(), prefix) != 0)
            continue;
        auto local = exposed.substr(prefix.size());
        if (it->tool_names)
            for (const auto& [original, renamed] : *it->tool_names)
                if (renamed == local)
                {
                    local = original;
                    break;
                }
        path.push_back({it->app, local, it->prefix});
        if (mount_path(*it->app, local, target, path))
            return true;
        path.pop_back();
    }
    return false;
}

} // namespace

struct TasksExtension::Impl
{
    enum class State
    {
        Working,
        InputRequired,
        Completed,
        Failed,
    };

    struct Outstanding
    {
        Json request;
        std::string tool_key;
    };

    struct Task
    {
        std::string id;
        std::optional<std::string> principal;
        std::string tool_name;
        Json arguments;
        std::function<Json(const Json&)> run_tool;
        std::string created_at;
        State state{State::Working};
        bool cancelled{false};
        bool running{false};
        bool unpublished{false};
        int leg{1};
        std::string status_message;
        Json result;
        Json error;
        std::map<std::string, Outstanding> outstanding; ///< by surfaced key
        Json collected = Json::object();                ///< answers by tool key
        std::optional<std::string> request_state;
        std::chrono::steady_clock::time_point touched{std::chrono::steady_clock::now()};
    };

    explicit Impl(TasksExtensionOptions opts) : options(std::move(opts))
    {
        if (!options.redis_url.empty())
        {
            if (options.redis_command)
                throw std::invalid_argument("Specify only one Redis task backend");
            options.redis_command = event_detail::redis_command(options.redis_url);
        }
    }

    TasksExtensionOptions options;
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Task>> tasks;

    std::condition_variable queue_cv;
    std::deque<std::pair<std::string, int>> queue; ///< (task id, leg)
    std::vector<std::thread> workers;
    bool stopping{false};

    long long ttl_ms() const
    {
        return options.execution_ttl.count();
    }

    // Docket-style auth/anon prefixes with a private suffix. Only the wire
    // snapshot is shared, never credentials or executable continuations.
    // Check the previous status and replace the snapshot in one operation.
    // A cancelled task cannot be resurrected by a late worker or vice versa.
    Json exchange_snapshot(const std::optional<std::string>& principal, const std::string& id,
                           const char* operation, const Json& next = nullptr) const
    {
        static constexpr auto script = R"lua(-- fastmcpp task snapshot v1
local key = KEYS[1]
local status = redis.call('HGET', key, 'status')
if ARGV[1] == 'create' then
    if status then return false end
elseif not status then
    return false
end
if ARGV[1] ~= 'get' and status ~= 'completed' and status ~= 'failed' and status ~= 'cancelled' then
    redis.call('HSET', key, 'status', ARGV[3], 'snapshot', ARGV[4])
end
redis.call('PEXPIRE', key, ARGV[2])
return redis.call('HGET', key, 'snapshot')
)lua";
        const std::string scope =
            principal ? "auth:" + skills::percent_encode(*principal, false) : "anon";
        const auto key = skills::percent_encode(options.redis_name, false) +
                         ":fastmcp:task:" + scope + ":" + skills::percent_encode(id, false) +
                         ":fastmcpp:v1";
        const auto ttl = std::to_string((options.execution_ttl + kRetentionBuffer).count());
        try
        {
            auto reply =
                options.redis_command({"EVAL", script, "1", key, operation, ttl,
                                       next.is_null() ? "" : next.at("status").get<std::string>(),
                                       next.is_null() ? "" : next.dump()},
                                      std::chrono::milliseconds(0));
            if (!reply.is_null())
            {
                auto stored = Json::parse(reply.get<std::string>());
                if (stored.at("taskId") == id && stored.at("status").is_string())
                    return stored;
                throw std::runtime_error("Invalid task snapshot");
            }
        }
        catch (...)
        {
            throw McpError(mcp::kInternalError, "Redis task storage unavailable");
        }
        throw task_not_found(id);
    }

    void publish(Task& task)
    {
        if (!options.redis_command)
            return;
        task.unpublished = true;
        auto stored = exchange_snapshot(task.principal, task.id, "publish", snapshot(task));
        task.unpublished = false;
        task.cancelled = stored.at("status") == "cancelled";
    }

    // Do not let backend failures terminate a worker. Retry when queried on
    // the originating instance or at graceful shutdown.
    void publish_background(Task& task)
    {
        try
        {
            publish(task);
        }
        catch (const std::exception&)
        {
            task.unpublished = true;
        }
    }

    void shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            queue.clear();
        }
        queue_cv.notify_all();
        for (auto& worker : workers)
            if (worker.joinable())
                worker.join();
        workers.clear();
        if (options.redis_command)
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto& [id, task] : tasks)
            {
                if (!task->cancelled &&
                    (task->state == State::Working || task->state == State::InputRequired))
                {
                    task->state = State::Failed;
                    task->status_message = "Task worker shut down before completion";
                    task->error = {{"code", mcp::kInternalError},
                                   {"message", task->status_message}};
                    task->unpublished = true;
                }
                if (task->unpublished)
                    publish_background(*task);
            }
        }
    }

    /// Caller holds `mutex`.
    void ensure_workers()
    {
        if (!workers.empty() || stopping)
            return;
        const int count = options.concurrency > 0 ? options.concurrency : 1;
        for (int i = 0; i < count; ++i)
            workers.emplace_back([this] { worker_loop(); });
    }

    /// Caller holds `mutex`.
    void purge_expired()
    {
        const auto now = std::chrono::steady_clock::now();
        const auto keep = options.execution_ttl + kRetentionBuffer;
        for (auto it = tasks.begin(); it != tasks.end();)
            if (!it->second->running && now - it->second->touched > keep)
                it = tasks.erase(it);
            else
                ++it;
    }

    /// Caller holds `mutex`.
    std::shared_ptr<Task> find(const std::string& task_id)
    {
        purge_expired();
        auto it = tasks.find(task_id);
        if (it == tasks.end() || it->second->principal != task_scope())
            throw task_not_found(task_id);
        it->second->touched = std::chrono::steady_clock::now();
        return it->second;
    }

    /// Caller holds `mutex`.
    void enqueue(const std::string& task_id, int leg)
    {
        ensure_workers();
        queue.emplace_back(task_id, leg);
        queue_cv.notify_one();
    }

    static void report_status(void* ctx, const std::string& task_id, const std::string& message)
    {
        auto* self = static_cast<Impl*>(ctx);
        std::lock_guard<std::mutex> lock(self->mutex);
        auto it = self->tasks.find(task_id);
        if (it != self->tasks.end() && !it->second->cancelled)
        {
            it->second->status_message = message;
            self->publish_background(*it->second);
        }
    }

    void worker_loop()
    {
        while (true)
        {
            std::shared_ptr<Task> task;
            Json arguments;
            int leg = 0;
            {
                std::unique_lock<std::mutex> lock(mutex);
                queue_cv.wait(lock, [this] { return stopping || !queue.empty(); });
                if (stopping)
                    return;
                auto [task_id, queued_leg] = queue.front();
                queue.pop_front();
                auto it = tasks.find(task_id);
                if (it == tasks.end())
                    continue;
                task = it->second;
                if (task->cancelled || task->leg != queued_leg || task->state != State::Working)
                    continue;
                if (options.redis_command)
                {
                    try
                    {
                        if (exchange_snapshot(task->principal, task_id, "get").at("status") !=
                            "working")
                        {
                            tasks.erase(it);
                            continue;
                        }
                    }
                    catch (const McpError&)
                    {
                        task->state = State::Failed;
                        task->status_message = "Unable to verify task before execution";
                        task->error = {{"code", mcp::kInternalError},
                                       {"message", task->status_message}};
                        publish_background(*task);
                        continue;
                    }
                }
                leg = queued_leg;
                task->running = true;
                arguments = task->arguments;
                // A re-entered leg reads the answers and the carried state the
                // way a foreground retry does.
                if (leg > 1)
                {
                    if (!arguments.contains("_meta") || !arguments["_meta"].is_object())
                        arguments["_meta"] = Json::object();
                    arguments["_meta"][mcp::kInputResponsesMetaKey] = task->collected;
                    if (task->request_state)
                        arguments["_meta"][mcp::kRequestStateMetaKey] = *task->request_state;
                }
            }
            run_leg(task, leg, arguments);
        }
    }

    void run_leg(const std::shared_ptr<Task>& task, int leg, const Json& arguments)
    {
        Json result;
        std::optional<Json> error;
        mcp::tasks::detail::set_current_task(this, &Impl::report_status, task->id);
        try
        {
            result = task->run_tool(arguments);
        }
        catch (const mcp::InputRequired& ir)
        {
            result = ir.result();
            if (!result.is_object())
                result = Json::object();
            result["resultType"] = "input_required";
        }
        catch (const McpError& e)
        {
            // A protocol fault fails the task; tool errors complete it with isError.
            error = Json{{"code", e.code()}, {"message", e.what()}};
            if (!e.data().is_null())
                (*error)["data"] = e.data();
        }
        catch (const Error& e)
        {
            result = text_error_result(e.what());
        }
        catch (const std::exception& e)
        {
            result = text_error_result("Error calling tool '" + task->tool_name + "': " + e.what());
        }
        catch (...)
        {
            result = text_error_result("Error calling tool '" + task->tool_name + "'");
        }
        mcp::tasks::detail::clear_current_task();

        std::lock_guard<std::mutex> lock(mutex);
        task->running = false;
        task->touched = std::chrono::steady_clock::now();
        if (task->cancelled || task->leg != leg)
            return;
        finish_leg(task, std::move(result), error);
        publish_background(*task);
        // Redis is authoritative once the final snapshot is durable. Release
        // the callback, request scope and bearer token with the local task.
        if (options.redis_command && !task->unpublished &&
            (task->cancelled || task->state != State::InputRequired))
            tasks.erase(task->id);
    }

    void finish_leg(const std::shared_ptr<Task>& task, Json result,
                    const std::optional<Json>& error)
    {
        if (error)
        {
            task->state = State::Failed;
            task->error = *error;
            task->status_message = (*error)["message"].get<std::string>();
            return;
        }
        if (!mcp::is_input_required(result))
        {
            task->state = State::Completed;
            task->result = std::move(result);
            return;
        }

        const bool has_requests = result.contains("inputRequests") &&
                                  result["inputRequests"].is_object() &&
                                  !result["inputRequests"].empty();
        if (!has_requests)
        {
            // State-only rounds have no in-task continuation; fail loudly rather
            // than strand the task with nothing for the client to answer.
            task->state = State::Completed;
            task->result = text_error_result(
                "A background task returned a state-only InputRequiredResult (request_state "
                "with no input_requests). Checkpoint-style rounds that carry state without "
                "asking the client anything are not yet supported for tasks; include at least "
                "one input request, or run the tool synchronously.");
            return;
        }

        task->outstanding.clear();
        for (const auto& [tool_key, request] : result["inputRequests"].items())
            task->outstanding[task->id + ":" + hex_token(8)] = Outstanding{request, tool_key};
        task->collected = Json::object();
        if (result.contains("requestState") && result["requestState"].is_string())
            task->request_state = result["requestState"].get<std::string>();
        else
            task->request_state.reset();
        task->state = State::InputRequired;
    }

    Json task_fields(const Task& task, const char* status) const
    {
        return Json{{"taskId", task.id},
                    {"status", status},
                    {"createdAt", task.created_at},
                    {"lastUpdatedAt", now_iso()},
                    {"ttlMs", ttl_ms()},
                    {"pollIntervalMs", options.poll_interval.count()}};
    }

    Json create(const ToolCallRequest& request)
    {
        auto task = std::make_shared<Task>();
        task->id = util::crypto::base64url_encode(util::crypto::random_bytes(32));
        task->principal = task_scope();
        task->tool_name = request.name;
        task->arguments = request.arguments;
        auto context = std::make_shared<RequestScope>();
        if (const auto current = current_request_scope())
            *context = *current;
        context->task_id = task->id;
        task->run_tool = [token = current_access_token_handle(), context,
                          run = request.run_tool](const Json& arguments)
        {
            AccessTokenScope scope(token);
            RequestScopeGuard guard(context);
            return run(arguments);
        };
        task->created_at = now_iso();

        std::lock_guard<std::mutex> lock(mutex);
        if (stopping)
            throw McpError(mcp::kInternalError,
                           "Background tasks require a running tasks extension.");
        purge_expired();
        if (options.redis_command)
            exchange_snapshot(task->principal, task->id, "create", snapshot(*task));
        tasks[task->id] = task;
        enqueue(task->id, task->leg);

        Json result = task_fields(*task, "working");
        result["lastUpdatedAt"] = task->created_at;
        result["resultType"] = "task";
        return result;
    }

    Json get(const std::string& task_id)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (options.redis_command)
        {
            auto it = tasks.find(task_id);
            const auto principal = task_scope();
            if (it != tasks.end() && it->second->principal == principal)
            {
                if (it->second->unpublished)
                    publish(*it->second);
                it->second->touched = std::chrono::steady_clock::now();
            }
            return exchange_snapshot(principal, task_id, "get");
        }
        return snapshot(*find(task_id));
    }

    Json snapshot(const Task& task) const
    {
        Json out;
        if (task.cancelled)
            out = task_fields(task, "cancelled");
        else if (task.state == State::InputRequired)
        {
            out = task_fields(task, "input_required");
            Json requests = Json::object();
            for (const auto& [surfaced, pending] : task.outstanding)
                requests[surfaced] = pending.request;
            out["inputRequests"] = std::move(requests);
        }
        else if (task.state == State::Completed)
        {
            out = task_fields(task, "completed");
            out["result"] = task.result;
        }
        else if (task.state == State::Failed)
        {
            out = task_fields(task, "failed");
            out["statusMessage"] = task.status_message;
            out["error"] = task.error;
        }
        else
        {
            out = task_fields(task, "working");
            if (!task.status_message.empty())
                out["statusMessage"] = task.status_message;
        }
        out["resultType"] = "complete";
        return out;
    }

    Json update(const std::string& task_id, const Json& responses)
    {
        const Json ack = Json{{"resultType", "complete"}};
        std::lock_guard<std::mutex> lock(mutex);
        if (options.redis_command)
        {
            auto stored = exchange_snapshot(task_scope(), task_id, "get");
            if (stored.at("status") != "input_required")
                return ack;
            if (tasks.find(task_id) == tasks.end())
                throw McpError(mcp::kInternalError,
                               "Task input must be submitted to the originating server");
        }
        auto task = find(task_id);
        if (task->cancelled || task->state != State::InputRequired)
            return ack;

        std::vector<std::string> answered;
        for (const auto& [surfaced, answer] : responses.items())
        {
            auto it = task->outstanding.find(surfaced);
            if (it == task->outstanding.end())
                continue;
            if (!answer.is_object())
                throw invalid_params();
            answered.push_back(surfaced);
        }
        if (answered.empty())
            return ack;

        // Preserve the existing callback, including mutable captures. Only
        // stage state that changes during input submission.
        Task staged;
        staged.id = task->id;
        staged.created_at = task->created_at;
        staged.principal = task->principal;
        staged.state = task->state;
        staged.outstanding = task->outstanding;
        staged.collected = task->collected;
        // Answers accumulate: a client may answer one key at a time.
        for (const auto& surfaced : answered)
        {
            staged.collected[staged.outstanding[surfaced].tool_key] = responses[surfaced];
            staged.outstanding.erase(surfaced);
        }
        if (staged.outstanding.empty())
            staged.state = State::Working;
        publish(staged);
        task->outstanding = std::move(staged.outstanding);
        task->collected = std::move(staged.collected);
        task->cancelled = staged.cancelled;
        if (!task->cancelled && staged.state == State::Working)
        {
            task->leg += 1;
            task->state = State::Working;
            task->status_message.clear();
            enqueue(task->id, task->leg);
        }
        return ack;
    }

    Json cancel(const std::string& task_id)
    {
        const Json ack = Json{{"resultType", "complete"}};
        std::lock_guard<std::mutex> lock(mutex);
        if (options.redis_command)
        {
            const auto principal = task_scope();
            auto stored = exchange_snapshot(principal, task_id, "get");
            if (stored.at("status") == "working" || stored.at("status") == "input_required")
            {
                stored["status"] = "cancelled";
                stored["lastUpdatedAt"] = now_iso();
                stored.erase("statusMessage");
                stored.erase("inputRequests");
                stored = exchange_snapshot(principal, task_id, "publish", stored);
            }
            auto it = tasks.find(task_id);
            if (stored.at("status") == "cancelled" && it != tasks.end() &&
                it->second->principal == principal)
                it->second->cancelled = true;
            return ack;
        }
        auto task = find(task_id);
        // Terminal statuses are final.
        if (task->cancelled || task->state == State::Completed || task->state == State::Failed)
            return ack;
        task->cancelled = true;
        task->outstanding.clear();
        return ack;
    }
};

TasksExtension::TasksExtension(TasksExtensionOptions options)
    : impl_(std::make_shared<Impl>(options))
{
}

TasksExtension::~TasksExtension()
{
    impl_->shutdown();
}

Json TasksExtension::missing_capability_error_data()
{
    return Json{{"requiredCapabilities", {{"extensions", {{kTasksExtensionId, Json::object()}}}}}};
}

std::vector<MethodBinding> TasksExtension::methods()
{
    // SEP-2663 methods exist only on the 2026-07-28 era.
    std::set<std::string> versions;
    for (const auto& v : protocol::kModernVersions)
        versions.insert(std::string(v));

    std::weak_ptr<Impl> weak = impl_;
    auto checked = [weak](const ExtensionRequest& request, bool needs_responses)
    {
        const Json& params = request.params;
        if (!params.contains("taskId") || !params["taskId"].is_string())
            throw invalid_params();
        if (needs_responses &&
            (!params.contains("inputResponses") || !params["inputResponses"].is_object()))
            throw invalid_params();
        const std::string task_id = params["taskId"].get<std::string>();

        if (!request.client_settings(kTasksExtensionId))
            throw McpError(mcp::kMissingRequiredClientCapability,
                           std::string("This request targets the tasks extension (") +
                               kTasksExtensionId +
                               "); the client did not declare it for this request.",
                           missing_capability_error_data());
        // SEP-2243 routing check, extended to the tasks namespace (taskId).
        if (request.has_mcp_name_header &&
            (!request.mcp_name_header || *request.mcp_name_header != task_id))
            throw McpError(mcp::kHeaderMismatch,
                           std::string(mcp::kNameHeader) +
                               " header does not match the request body's 'taskId' parameter");

        auto impl = weak.lock();
        if (!impl)
            throw task_not_found(task_id);
        return std::make_pair(impl, task_id);
    };

    return {
        MethodBinding(
            "tasks/get",
            [checked](const ExtensionRequest& request)
            {
                auto [impl, task_id] = checked(request, false);
                return impl->get(task_id);
            },
            versions),
        MethodBinding(
            "tasks/update",
            [checked](const ExtensionRequest& request)
            {
                auto [impl, task_id] = checked(request, true);
                return impl->update(task_id, request.params["inputResponses"]);
            },
            versions),
        MethodBinding(
            "tasks/cancel",
            [checked](const ExtensionRequest& request)
            {
                auto [impl, task_id] = checked(request, false);
                return impl->cancel(task_id);
            },
            versions),
    };
}

Json TasksExtension::intercept_tool_call(const ToolCallRequest& request,
                                         const ToolCallContinuation& call_next)
{
    const tools::Tool* selected = nullptr;
    for (const auto& [name, tool] : server().list_all_tools())
        if (name == request.name)
        {
            selected = tool;
            break;
        }
    if (!selected || selected->task_support() == TaskSupport::Forbidden || !request.run_tool)
        return call_next();

    // Extension negotiation exists only on the sessionless era; an opt-in on a
    // handshake-era request is treated as absent.
    const bool opted_in = request.modern && request.client_settings(kTasksExtensionId);

    if (selected->task_support() == TaskSupport::Required)
    {
        if (!opted_in)
            throw McpError(mcp::kMissingRequiredClientCapability,
                           "Tool '" + request.name + "' requires the tasks extension (" +
                               kTasksExtensionId +
                               "); the client did not declare it for this request.",
                           missing_capability_error_data());
    }
    else if (!opted_in)
        return call_next();

    const auto tool = *selected;
    std::vector<MountStep> path;
    if (!mount_path(server(), request.name, selected, path))
    {
        // Provider and transformed callables own their dispatch wrappers.
        tool.validate_input_if_enabled(request.arguments);
        return impl_->create(request);
    }

    ToolCallRequest submission = request;
    submission.run_tool = [tool, path](const Json& args)
    {
        Json result = tool.invoke(args);
        for (auto it = path.rbegin(); it != path.rend(); ++it)
            if (!it->prefix.empty())
                FastMCP::namespace_resource_links(result, it->prefix);
        const auto& schema = tool.output_schema();
        return mcp::tool_call_result(result, !schema.is_null(),
                                     mcp::output_schema_wraps_result(schema));
    };
    // Each child can reject, rewrite arguments, or return a cached result
    // before a task exists. Only the accepted body runs on the worker.
    std::function<Json(std::size_t, const Json&)> submit;
    submit = [&](std::size_t index, const Json& args) -> Json
    {
        if (index == path.size())
        {
            tool.validate_input_if_enabled(args);
            submission.arguments = args;
            return impl_->create(submission);
        }
        const auto& step = path[index];
        auto scope = std::make_shared<RequestScope>();
        if (auto current = current_request_scope())
            *scope = *current;
        scope->server = step.child;
        if (scope->tool_pin)
            scope->tool_pin->first = step.name;
        RequestScopeGuard guard(scope);
        if (!step.child->has_middleware())
            return submit(index + 1, args);
        MiddlewareContext ctx;
        ctx.server = step.child;
        ctx.method = "tools/call";
        ctx.tool_name = step.name;
        ctx.request_id = scope->request_id.value_or("mount");
        ctx.timestamp = std::chrono::steady_clock::now();
        ctx.message =
            Json{{"jsonrpc", "2.0"},
                 {"id", *ctx.request_id},
                 {"method", ctx.method},
                 {"params", {{"name", step.name}, {"arguments", args}, {"_meta", request.meta}}}};
        auto response = step.child->middleware_pipeline()->execute(
            ctx,
            [&](const MiddlewareContext& next)
            {
                const auto& params = next.message.at("params");
                if (params.value("name", "") != step.name)
                    throw invalid_params();
                return Json{
                    {"jsonrpc", "2.0"},
                    {"id", *ctx.request_id},
                    {"result", submit(index + 1, params.value("arguments", Json::object()))}};
            });
        if (response.contains("error"))
        {
            const auto& error = response.at("error");
            throw McpError(error.value("code", -32603), error.value("message", "error"),
                           error.value("data", Json()));
        }
        return response.contains("result") ? response.at("result") : response;
    };
    return submit(0, request.arguments);
}

} // namespace fastmcpp::server
