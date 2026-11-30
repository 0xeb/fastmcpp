#pragma once
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/server/authorization.hpp"
#include "fastmcpp/server/request_notifications.hpp"
#include "fastmcpp/server/request_scope.hpp"
#include "fastmcpp/types.hpp"
#include "fastmcpp/util/json_schema.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <future>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fastmcpp::tools
{

class Tool
{
  public:
    using Fn = std::function<fastmcpp::Json(const fastmcpp::Json&)>;

    Tool() = default;

    // Original constructor (backward compatible)
    Tool(std::string name, fastmcpp::Json input_schema, fastmcpp::Json output_schema, Fn fn,
         std::vector<std::string> exclude_args = {},
         fastmcpp::TaskSupport task_support = fastmcpp::TaskSupport::Forbidden,
         std::optional<fastmcpp::AppConfig> app = std::nullopt,
         std::optional<std::string> version = std::nullopt)
        : name_(std::move(name)), input_schema_(std::move(input_schema)),
          output_schema_(std::move(output_schema)), fn_(std::move(fn)),
          exclude_args_(std::move(exclude_args)), task_support_(task_support), app_(std::move(app)),
          version_(std::move(version))
    {
    }

    // Extended constructor with title, description, icons
    Tool(std::string name, fastmcpp::Json input_schema, fastmcpp::Json output_schema, Fn fn,
         std::optional<std::string> title, std::optional<std::string> description,
         std::optional<std::vector<fastmcpp::Icon>> icons,
         std::vector<std::string> exclude_args = {},
         fastmcpp::TaskSupport task_support = fastmcpp::TaskSupport::Forbidden,
         std::optional<fastmcpp::AppConfig> app = std::nullopt,
         std::optional<std::string> version = std::nullopt)
        : name_(std::move(name)), title_(std::move(title)), description_(std::move(description)),
          input_schema_(std::move(input_schema)), output_schema_(std::move(output_schema)),
          icons_(std::move(icons)), fn_(std::move(fn)), exclude_args_(std::move(exclude_args)),
          task_support_(task_support), app_(std::move(app)), version_(std::move(version))
    {
    }

    const std::string& name() const
    {
        return name_;
    }
    const std::optional<std::string>& title() const
    {
        return title_;
    }
    const std::optional<std::string>& description() const
    {
        return description_;
    }
    const std::optional<std::vector<fastmcpp::Icon>>& icons() const
    {
        return icons_;
    }
    fastmcpp::Json input_schema() const
    {
        if (exclude_args_.empty())
            return input_schema_;
        return prune_schema(input_schema_);
    }
    const fastmcpp::Json& output_schema() const
    {
        return output_schema_;
    }
    // Run opt-in argument validation against the tool's inputSchema.
    // No-op when disabled (default), so the existing contract is preserved. When enabled,
    // mismatched/missing-required args raise ValidationError, which the MCP handler maps to
    // JSON-RPC -32602 (invalid params). Exposed so the task path can validate BEFORE
    // creating task state (avoids orphaned tasks).
    void validate_input_if_enabled(const fastmcpp::Json& input) const
    {
        if (validate_args_)
            util::schema::validate_arguments(input_schema_, input);
    }

    fastmcpp::Json invoke(const fastmcpp::Json& input, bool enforce_timeout = true) const
    {
        validate_input_if_enabled(input);

        if (!enforce_timeout || !timeout_.has_value() || timeout_->count() <= 0)
            return fn_(input);

        std::promise<fastmcpp::Json> promise;
        auto future = promise.get_future();
        auto timeout = *timeout_;

        std::thread worker(
            [promise = std::move(promise), input, fn = fn_,
             token = server::current_access_token_handle(),
             notifier = server::current_request_notifier(),
             request = server::current_request_scope()]() mutable
            {
                server::AccessTokenScope scope(token);
                server::RequestNotifierScope notifier_scope(notifier);
                server::RequestScopeGuard request_scope(request);
                try
                {
                    promise.set_value(fn(input));
                }
                catch (...)
                {
                    try
                    {
                        promise.set_exception(std::current_exception());
                    }
                    catch (...)
                    {
                    }
                }
            });

        if (future.wait_for(timeout) == std::future_status::timeout)
        {
            if (worker.joinable())
                worker.detach();
            throw fastmcpp::ToolTimeoutError("Tool '" + name_ + "' execution timed out after " +
                                             format_timeout_seconds(timeout) + "s");
        }

        if (worker.joinable())
            worker.join();
        return future.get();
    }

    fastmcpp::TaskSupport task_support() const
    {
        return task_support_;
    }
    const std::optional<fastmcpp::AppConfig>& app() const
    {
        return app_;
    }
    const std::optional<std::string>& version() const
    {
        return version_;
    }

    // Setters for optional fields (builder pattern)
    Tool& set_title(std::string title)
    {
        title_ = std::move(title);
        return *this;
    }
    Tool& set_description(std::string desc)
    {
        description_ = std::move(desc);
        return *this;
    }
    Tool& set_icons(std::vector<fastmcpp::Icon> icons)
    {
        icons_ = std::move(icons);
        return *this;
    }
    Tool& set_task_support(fastmcpp::TaskSupport support)
    {
        task_support_ = support;
        return *this;
    }
    Tool& set_app(fastmcpp::AppConfig app)
    {
        app_ = std::move(app);
        return *this;
    }
    Tool& set_version(std::string version)
    {
        version_ = std::move(version);
        return *this;
    }
    Tool& set_timeout(std::optional<std::chrono::milliseconds> timeout)
    {
        timeout_ = timeout;
        return *this;
    }
    const std::optional<std::chrono::milliseconds>& timeout() const
    {
        return timeout_;
    }
    bool is_hidden() const
    {
        return hidden_;
    }
    Tool& set_hidden(bool hidden)
    {
        hidden_ = hidden;
        return *this;
    }
    bool sequential() const
    {
        return sequential_;
    }
    Tool& set_sequential(bool seq)
    {
        sequential_ = seq;
        return *this;
    }
    // Opt-in argument validation against inputSchema (default off).
    bool validate_args() const
    {
        return validate_args_;
    }
    Tool& set_validate_args(bool v)
    {
        validate_args_ = v;
        return *this;
    }
    const std::optional<fastmcpp::Json>& annotations() const
    {
        return annotations_;
    }
    Tool& set_annotations(fastmcpp::Json annotations)
    {
        annotations_ = std::move(annotations);
        return *this;
    }

    /// Free-form metadata attached to this tool — surfaces in MCP `_meta`
    /// when a caller chooses to serialize it. Used by CatalogTransform to
    /// publish `meta.fastmcp.versions` under the dedup contract.
    const std::optional<fastmcpp::Json>& meta() const
    {
        return meta_;
    }
    Tool& set_meta(fastmcpp::Json meta)
    {
        meta_ = std::move(meta);
        return *this;
    }

    /// Tags, for tag-based authorization (restrict_tag) and `_meta.fastmcp.tags`.
    const std::vector<std::string>& tags() const
    {
        return tags_;
    }
    Tool& set_tags(std::vector<std::string> tags)
    {
        tags_ = std::move(tags);
        return *this;
    }

    /// Authorization checks; a caller they deny sees no such tool.
    const std::vector<fastmcpp::server::AuthCheck>& auth() const
    {
        return auth_;
    }
    Tool& set_auth(std::vector<fastmcpp::server::AuthCheck> auth)
    {
        auth_ = std::move(auth);
        return *this;
    }

  private:
    static std::string format_timeout_seconds(std::chrono::milliseconds timeout)
    {
        std::ostringstream oss;
        double seconds = std::chrono::duration<double>(timeout).count();
        oss << std::fixed << std::setprecision(3) << seconds;
        auto out = oss.str();
        auto trim_pos = out.find_last_not_of('0');
        if (trim_pos != std::string::npos && trim_pos + 1 < out.size())
            out.erase(trim_pos + 1);
        if (!out.empty() && out.back() == '.')
            out.pop_back();
        return out;
    }

    fastmcpp::Json prune_schema(const fastmcpp::Json& schema) const
    {
        // Work on a copy to avoid mutating shared $defs or properties
        fastmcpp::Json pruned = schema;
        if (!pruned.is_object())
            return pruned;

        // Remove excluded properties
        if (pruned.contains("properties") && pruned["properties"].is_object())
            for (const auto& key : exclude_args_)
                pruned["properties"].erase(key);

        // Remove from required list if present
        if (pruned.contains("required") && pruned["required"].is_array())
        {
            auto& req = pruned["required"];
            fastmcpp::Json new_req = fastmcpp::Json::array();
            for (const auto& item : req)
            {
                if (!item.is_string())
                    continue;
                std::string val = item.get<std::string>();
                bool excluded = std::find(exclude_args_.begin(), exclude_args_.end(), val) !=
                                exclude_args_.end();
                if (!excluded)
                    new_req.push_back(val);
            }
            pruned["required"] = new_req;
        }

        return pruned;
    }

    std::string name_;
    std::optional<std::string> title_;
    std::optional<std::string> description_;
    fastmcpp::Json input_schema_;
    fastmcpp::Json output_schema_;
    std::optional<std::vector<fastmcpp::Icon>> icons_;
    Fn fn_;
    std::vector<std::string> exclude_args_;
    fastmcpp::TaskSupport task_support_{fastmcpp::TaskSupport::Forbidden};
    std::optional<std::chrono::milliseconds> timeout_;
    bool hidden_{false};
    bool sequential_{false};
    bool validate_args_{false};
    std::optional<fastmcpp::Json> annotations_;
    std::optional<fastmcpp::AppConfig> app_;
    std::optional<std::string> version_;
    std::optional<fastmcpp::Json> meta_;
    std::vector<std::string> tags_;
    std::vector<fastmcpp::server::AuthCheck> auth_;
};

} // namespace fastmcpp::tools
