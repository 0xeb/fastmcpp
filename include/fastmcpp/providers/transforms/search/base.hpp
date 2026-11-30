#pragma once

#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/providers/transforms/catalog.hpp"
#include "fastmcpp/server/authorization.hpp"
#include "fastmcpp/types.hpp"

#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace fastmcpp::providers::transforms::search
{

/// Extract searchable text from a tool (name + description + parameter info).
inline std::string extract_searchable_text(const tools::Tool& tool)
{
    std::string text = tool.name();
    if (tool.description() && !tool.description()->empty())
    {
        text += ' ';
        text += *tool.description();
    }
    auto schema = tool.input_schema();
    if (schema.is_object() && schema.contains("properties") && schema["properties"].is_object())
    {
        for (auto& [param_name, param_info] : schema["properties"].items())
        {
            text += ' ';
            text += param_name;
            if (param_info.is_object() && param_info.contains("description") &&
                param_info["description"].is_string())
            {
                auto desc = param_info["description"].get<std::string>();
                if (!desc.empty())
                {
                    text += ' ';
                    text += desc;
                }
            }
        }
    }
    return text;
}

/// A tool as `tools/list` sends it (name, title, description, schemas, annotations,
/// `_meta`), for search results.
Json tool_listing_entry(const tools::Tool& tool);

/// Serialize tools to a JSON array, in the same format as `tools/list`.
Json serialize_tools_for_output_json(const std::vector<tools::Tool>& tools);

/// Serialize tools to compact markdown: one section per tool with its
/// description, one line per parameter (type, enum values, default,
/// required) and the fields of object-valued parameters.
std::string serialize_tools_for_output_markdown(const std::vector<tools::Tool>& tools);

/// The CallToolResult a search tool returns for @p serialized (a serializer's
/// output): a list as one compact JSON text block (none when empty), a string
/// as text, either one under `structuredContent.result`.
Json search_tool_result(const Json& serialized);

/// Callback type for custom search result serialization. The result is the
/// search tool's output: a string, or a JSON array of tool entries.
using SearchResultSerializer = std::function<Json(const std::vector<tools::Tool>&)>;

/// Base class for search transforms.
///
/// Replaces the tool listing with the pinned (`always_visible`) tools plus a
/// search tool and a `call_tool` proxy. The search tool searches the tools the
/// caller may see (hidden by this transform, not by authorization); `call_tool`
/// runs one of those by name. Hidden tools stay callable directly.
class BaseSearchTransform : public CatalogTransform
{
  public:
    struct Options
    {
        int max_results = 5;
        std::vector<std::string> always_visible;
        std::string search_tool_name = "search_tools";
        std::string call_tool_name = "call_tool";
        SearchResultSerializer search_result_serializer;
    };

    BaseSearchTransform() : BaseSearchTransform(Options{}) {}

    explicit BaseSearchTransform(Options opts)
        : max_results_(opts.max_results),
          always_visible_(opts.always_visible.begin(), opts.always_visible.end()),
          search_tool_name_(std::move(opts.search_tool_name)),
          call_tool_name_(std::move(opts.call_tool_name)),
          search_result_serializer_(std::move(opts.search_result_serializer))
    {
        if (!search_result_serializer_)
            search_result_serializer_ = serialize_tools_for_output_json;
    }

    std::vector<tools::Tool> transform_tools(const ListToolsNext& call_next) const override
    {
        auto tools = call_next();
        std::vector<tools::Tool> result;
        for (auto& t : tools)
            if (always_visible_.count(t.name()))
                result.push_back(std::move(t));
        result.push_back(make_search_tool(call_next));
        result.push_back(make_call_tool(call_next));
        return result;
    }

    void on_attach(ListToolsNext tools_below) override
    {
        tools_below_ = std::move(tools_below);
    }

    std::optional<tools::Tool> get_tool(const std::string& name,
                                        const GetToolNext& call_next) const override
    {
        if (name == search_tool_name_)
            return make_search_tool(catalog_next(call_next));
        if (name == call_tool_name_)
            return make_call_tool(catalog_next(call_next));
        return call_next(name);
    }

    /// Search @p tools for @p query. Subclasses implement this.
    virtual std::vector<tools::Tool> do_search(const std::vector<tools::Tool>& tools,
                                               const std::string& query) const = 0;

    /// The tools search covers: the catalog the caller may see, without the pinned ones.
    std::vector<tools::Tool> visible_tools(const ListToolsNext& call_next) const
    {
        std::vector<tools::Tool> out;
        for (auto& tool : get_tool_catalog(call_next))
            if (!always_visible_.count(tool.name()) && caller_may_use(tool))
                out.push_back(std::move(tool));
        return out;
    }

    /// Run a search over @p call_next's catalog and serialize the result.
    Json run_search(const ListToolsNext& call_next, const std::string& query) const
    {
        return search_result_serializer_(do_search(visible_tools(call_next), query));
    }

  protected:
    /// The search tool's argument name, description and docstring.
    struct SearchToolSpec
    {
        std::string argument;
        std::string argument_description;
        std::string description;
    };
    virtual SearchToolSpec search_tool_spec() const = 0;

    tools::Tool make_search_tool(ListToolsNext call_next) const
    {
        const SearchToolSpec spec = search_tool_spec();
        Json input_schema = {
            {"type", "object"},
            {"additionalProperties", false},
            {"properties", Json{{spec.argument, Json{{"description", spec.argument_description},
                                                     {"type", "string"}}}}},
            {"required", Json::array({spec.argument})}};
        Json output_schema = {
            {"properties",
             {{"result",
               {{"anyOf",
                 Json::array({Json{{"type", "string"}},
                              Json{{"items", {{"additionalProperties", true}, {"type", "object"}}},
                                   {"type", "array"}}})}}}}},
            {"required", Json::array({"result"})},
            {"type", "object"},
            {"x-fastmcp-wrap-result", true}};
        const std::string argument = spec.argument;
        tools::Tool::Fn fn = [this, call_next, argument](const Json& args) -> Json
        {
            if (!args.is_object() || !args.contains(argument) || !args[argument].is_string())
                throw ValidationError("1 validation error for call[" + search_tool_name_ + "]\n" +
                                      argument + "\n  Field required");
            return search_tool_result(run_search(call_next, args[argument].get<std::string>()));
        };
        tools::Tool tool(search_tool_name_, std::move(input_schema), std::move(output_schema),
                         std::move(fn));
        tool.set_description(spec.description);
        return tool;
    }

    tools::Tool make_call_tool(ListToolsNext call_next) const
    {
        Json input_schema = {
            {"type", "object"},
            {"additionalProperties", false},
            {"properties",
             Json{{"name",
                   Json{{"description", "The name of the tool to call"}, {"type", "string"}}},
                  {"arguments", Json{{"anyOf", Json::array({Json{{"additionalProperties", true},
                                                                 {"type", "object"}},
                                                            Json{{"type", "null"}}})},
                                     {"default", nullptr},
                                     {"description", "Arguments to pass to the tool"}}}}},
            {"required", Json::array({"name"})}};

        tools::Tool::Fn fn = [this, call_next](const Json& args) -> Json
        {
            if (!args.is_object() || !args.contains("name") || !args["name"].is_string())
                throw ValidationError("1 validation error for call[" + call_tool_name_ +
                                      "]\nname\n  Field required");
            const std::string name = args["name"].get<std::string>();
            Json arguments = args.contains("arguments") && args["arguments"].is_object()
                                 ? args["arguments"]
                                 : Json::object();
            if (name == call_tool_name_ || name == search_tool_name_)
                throw std::runtime_error(
                    "'" + name +
                    "' is a synthetic search tool and cannot be called via the "
                    "call_tool proxy");
            // The name comes from the model: reach only what it may discover.
            for (const auto& tool : get_tool_catalog(call_next))
                if (tool.name() == name && caller_may_use(tool))
                    return forward_call(tool, arguments);
            throw std::runtime_error("Unknown tool: '" + name + "'");
        };
        tools::Tool tool(call_tool_name_, std::move(input_schema), Json::object(), std::move(fn));
        tool.set_description("Call a tool by name with the given arguments.\n\nUse this to "
                             "execute tools discovered via " +
                             search_tool_name_ + ".");
        return tool;
    }

    int max_results() const
    {
        return max_results_;
    }
    const std::unordered_set<std::string>& always_visible() const
    {
        return always_visible_;
    }
    const SearchResultSerializer& serializer() const
    {
        return search_result_serializer_;
    }
    const std::string& search_tool_name() const
    {
        return search_tool_name_;
    }
    const std::string& call_tool_name() const
    {
        return call_tool_name_;
    }

  private:
    static bool caller_may_use(const tools::Tool& tool)
    {
        if (tool.auth().empty())
            return true;
        const auto& tags = tool.tags();
        return server::component_auth_allows(
            tool.auth(), server::AuthComponent{"tool", tool.name(),
                                               std::set<std::string>(tags.begin(), tags.end())});
    }

    /// The tool's result as the tool itself would return it, as a CallToolResult.
    static Json forward_call(const tools::Tool& tool, const Json& arguments)
    {
        Json result = tool.invoke(arguments);
        if (result.is_object() && result.contains("content"))
            return result;
        const Json out_schema = tool.output_schema();
        const bool has_schema = out_schema.is_object() && !out_schema.empty();
        const bool object_schema = has_schema &&
                                   out_schema.value("type", std::string()) == "object" &&
                                   !out_schema.value("x-fastmcp-wrap-result", false);
        Json content = Json::array();
        if (result.is_array())
            content = result;
        else if (result.is_string())
            content.push_back(Json{{"type", "text"}, {"text", result.get<std::string>()}});
        else
            content.push_back(Json{{"type", "text"}, {"text", result.dump()}});
        Json payload = {{"content", content}, {"isError", false}};
        if (has_schema && !object_schema)
        {
            payload["structuredContent"] = Json{{"result", result}};
            payload["_meta"] = Json{{"fastmcp", {{"wrap_result", true}}}};
        }
        else if (result.is_object())
            payload["structuredContent"] = result;
        return payload;
    }

    /// The listing a get_tool() lookup searches: the tools below this
    /// transform in the provider it was added to (none when used standalone).
    ListToolsNext catalog_next(const GetToolNext& call_next) const
    {
        (void)call_next;
        if (tools_below_)
            return tools_below_;
        return [] { return std::vector<tools::Tool>{}; };
    }

    int max_results_;
    std::unordered_set<std::string> always_visible_;
    std::string search_tool_name_;
    std::string call_tool_name_;
    SearchResultSerializer search_result_serializer_;
    ListToolsNext tools_below_;
};

} // namespace fastmcpp::providers::transforms::search
