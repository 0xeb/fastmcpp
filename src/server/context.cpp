#include "fastmcpp/server/context.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/tasks.hpp"
#include "fastmcpp/prompts/manager.hpp"
#include "fastmcpp/resources/manager.hpp"
#include "fastmcpp/server/extension.hpp"

#include <sstream>

namespace fastmcpp::server
{

Context::Context(const resources::ResourceManager& rm, const prompts::PromptManager& pm)
    : resource_mgr_(&rm), prompt_mgr_(&pm), request_meta_(std::nullopt), request_id_(std::nullopt),
      session_id_(std::nullopt), transport_(std::nullopt)
{
}

Context::Context(const resources::ResourceManager& rm, const prompts::PromptManager& pm,
                 std::optional<fastmcpp::Json> request_meta, std::optional<std::string> request_id,
                 std::optional<std::string> session_id, std::optional<TransportType> transport,
                 SessionStatePtr session_state)
    : resource_mgr_(&rm), prompt_mgr_(&pm), request_meta_(std::move(request_meta)),
      request_id_(std::move(request_id)), session_id_(std::move(session_id)),
      transport_(std::move(transport)), session_state_(std::move(session_state))
{
}

std::vector<resources::Resource> Context::list_resources() const
{
    return resource_mgr_->list();
}

std::vector<prompts::Prompt> Context::list_prompts() const
{
    return prompt_mgr_->list();
}

std::string Context::get_prompt(const std::string& name, const Json& arguments) const
{
    if (!prompt_mgr_->has(name))
        throw NotFoundError("Prompt not found: " + name);

    const auto& prompt = prompt_mgr_->get(name);

    // Convert JSON arguments to string map for rendering
    std::unordered_map<std::string, std::string> vars;
    if (arguments.is_object())
    {
        for (auto it = arguments.begin(); it != arguments.end(); ++it)
        {
            // Convert JSON values to strings
            if (it.value().is_string())
                vars[it.key()] = it.value().get<std::string>();
            else
                vars[it.key()] = it.value().dump();
        }
    }

    return prompt.render(vars);
}

std::string Context::read_resource(const std::string& uri) const
{
    // Get the resource by URI (using it as the ID)
    const auto& resource = resource_mgr_->get(uri);

    // For now, return the resource metadata as JSON string
    // In a full implementation, this would read the actual resource content
    // based on the resource kind (File, Text, Json)
    std::ostringstream oss;
    oss << "Resource: " << resource.id.value << "\n";
    oss << "Kind: " << resources::to_string(resource.kind) << "\n";
    oss << "Metadata: " << resource.metadata.dump(2);

    return oss.str();
}

bool Context::is_background_task() const
{
    return !mcp::tasks::current_task_id().empty();
}

std::optional<std::string> Context::task_id() const
{
    auto id = mcp::tasks::current_task_id();
    if (id.empty())
        return std::nullopt;
    return id;
}

std::optional<std::string> Context::origin_request_id() const
{
    if (auto scope = current_request_scope(); scope && scope->request_id)
        return scope->request_id;
    return request_id_;
}

std::optional<Json> Context::client_extension_settings(const std::string& identifier) const
{
    if (auto scope = current_request_scope(); scope && scope->meta)
        return read_client_extension_settings(*scope->meta, identifier);
    if (request_meta_)
        return read_client_extension_settings(*request_meta_, identifier);
    return std::nullopt;
}

namespace
{
const FastMCP& serving_app(const char* action)
{
    auto scope = current_request_scope();
    if (!scope || !scope->server)
        throw std::runtime_error(std::string(action) +
                                 " needs a request served by a FastMCP handler");
    return *scope->server;
}
} // namespace

Json Context::lifespan_context() const
{
    auto scope = current_request_scope();
    if (!scope || !scope->server)
        return Json::object();
    return scope->server->lifespan_result();
}

void Context::enable_components(const providers::transforms::ComponentFilter& filter) const
{
    serving_app("enable_components").enable_components(filter);
}

void Context::disable_components(const providers::transforms::ComponentFilter& filter) const
{
    serving_app("disable_components").disable_components(filter);
}

void Context::reset_visibility() const
{
    serving_app("reset_visibility").reset_visibility();
}

void Context::close_sse_stream() const
{
    close_request_stream();
}

} // namespace fastmcpp::server
