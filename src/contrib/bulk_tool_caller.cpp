#include "fastmcpp/contrib/bulk_tool_caller.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/mcp/handler.hpp"

#include <atomic>
#include <map>
#include <vector>

namespace fastmcpp::contrib
{

namespace
{

// The output schema: a wrapped list of CallToolResults plus the tool and arguments called.
const char* const kOutputSchema =
    R"json({"properties":{"result":{"items":{"description":"A class to represent the result of a bulk tool call.\nIt extends CallToolResult to include information about the requested tool call.","properties":{"meta":{"anyOf":[{"additionalProperties":true,"type":"object"},{"type":"null"}],"default":null},"content":{"items":{"anyOf":[{"description":"Text provided to or from an LLM.","properties":{"type":{"const":"text","default":"text","type":"string"},"text":{"type":"string"},"annotations":{"anyOf":[{"description":"Optional annotations the client can use to inform how objects are used or displayed.","properties":{"audience":{"anyOf":[{"items":{"enum":["user","assistant"],"type":"string"},"type":"array"},{"type":"null"}],"default":null},"priority":{"anyOf":[{"maximum":1.0,"minimum":0.0,"type":"number"},{"type":"null"}],"default":null},"last_modified":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null}},"type":"object"},{"type":"null"}],"default":null},"meta":{"anyOf":[{"additionalProperties":true,"type":"object"},{"type":"null"}],"default":null}},"required":["text"],"type":"object"},{"description":"An image provided to or from an LLM.","properties":{"type":{"const":"image","default":"image","type":"string"},"data":{"type":"string"},"mime_type":{"type":"string"},"annotations":{"anyOf":[{"description":"Optional annotations the client can use to inform how objects are used or displayed.","properties":{"audience":{"anyOf":[{"items":{"enum":["user","assistant"],"type":"string"},"type":"array"},{"type":"null"}],"default":null},"priority":{"anyOf":[{"maximum":1.0,"minimum":0.0,"type":"number"},{"type":"null"}],"default":null},"last_modified":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null}},"type":"object"},{"type":"null"}],"default":null},"meta":{"anyOf":[{"additional)json"
    R"json(Properties":true,"type":"object"},{"type":"null"}],"default":null}},"required":["data","mime_type"],"type":"object"},{"description":"Audio provided to or from an LLM.","properties":{"type":{"const":"audio","default":"audio","type":"string"},"data":{"type":"string"},"mime_type":{"type":"string"},"annotations":{"anyOf":[{"description":"Optional annotations the client can use to inform how objects are used or displayed.","properties":{"audience":{"anyOf":[{"items":{"enum":["user","assistant"],"type":"string"},"type":"array"},{"type":"null"}],"default":null},"priority":{"anyOf":[{"maximum":1.0,"minimum":0.0,"type":"number"},{"type":"null"}],"default":null},"last_modified":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null}},"type":"object"},{"type":"null"}],"default":null},"meta":{"anyOf":[{"additionalProperties":true,"type":"object"},{"type":"null"}],"default":null}},"required":["data","mime_type"],"type":"object"},{"description":"A resource that the server is capable of reading, included in a prompt or tool call result.\n\nNote: resource links returned by tools are not guaranteed to appear in the results of `resources/list` requests.","properties":{"name":{"type":"string"},"title":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null},"uri":{"type":"string"},"description":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null},"mime_type":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null},"size":{"anyOf":[{"type":"integer"},{"type":"null"}],"default":null},"icons":{"anyOf":[{"items":{"description":"An optionally-sized icon for display in a user interface (2025-11-25+).","properties":{"src":{"type":"string"},"mime_type":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null},"sizes":{"anyOf":[{"items":{"type":"string"},"type":"array"},{"t)json"
    R"json(ype":"null"}],"default":null},"theme":{"anyOf":[{"enum":["light","dark"],"type":"string"},{"type":"null"}],"default":null}},"required":["src"],"type":"object"},"type":"array"},{"type":"null"}],"default":null},"annotations":{"anyOf":[{"description":"Optional annotations the client can use to inform how objects are used or displayed.","properties":{"audience":{"anyOf":[{"items":{"enum":["user","assistant"],"type":"string"},"type":"array"},{"type":"null"}],"default":null},"priority":{"anyOf":[{"maximum":1.0,"minimum":0.0,"type":"number"},{"type":"null"}],"default":null},"last_modified":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null}},"type":"object"},{"type":"null"}],"default":null},"meta":{"anyOf":[{"additionalProperties":true,"type":"object"},{"type":"null"}],"default":null},"type":{"const":"resource_link","default":"resource_link","type":"string"}},"required":["name","uri"],"type":"object"},{"description":"The contents of a resource, embedded into a prompt or tool call result.\n\nIt is up to the client how best to render embedded resources for the benefit\nof the LLM and/or the user.","properties":{"type":{"const":"resource","default":"resource","type":"string"},"resource":{"anyOf":[{"description":"Text contents of a resource.","properties":{"uri":{"type":"string"},"mime_type":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null},"meta":{"anyOf":[{"additionalProperties":true,"type":"object"},{"type":"null"}],"default":null},"text":{"type":"string"}},"required":["uri","text"],"type":"object"},{"description":"Binary contents of a resource.","properties":{"uri":{"type":"string"},"mime_type":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null},"meta":{"anyOf":[{"additionalProperties":true,"type":"object"},{"type":"null"}],"default":null},"blob":{)json"
    R"json("type":"string"}},"required":["uri","blob"],"type":"object"}]},"annotations":{"anyOf":[{"description":"Optional annotations the client can use to inform how objects are used or displayed.","properties":{"audience":{"anyOf":[{"items":{"enum":["user","assistant"],"type":"string"},"type":"array"},{"type":"null"}],"default":null},"priority":{"anyOf":[{"maximum":1.0,"minimum":0.0,"type":"number"},{"type":"null"}],"default":null},"last_modified":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null}},"type":"object"},{"type":"null"}],"default":null},"meta":{"anyOf":[{"additionalProperties":true,"type":"object"},{"type":"null"}],"default":null}},"required":["resource"],"type":"object"}]},"type":"array"},"structured_content":{"default":null,"title":"Structured Content"},"is_error":{"default":false,"type":"boolean"},"result_type":{"anyOf":[{"enum":["complete","input_required"],"type":"string"},{"type":"string"}],"default":"complete"},"tool":{"description":"The name of the tool that was called.","type":"string"},"arguments":{"additionalProperties":true,"description":"The arguments used for the tool call.","type":"object"}},"required":["content","tool","arguments"],"type":"object"},"type":"array"}},"required":["result"],"type":"object","x-fastmcp-wrap-result":true})json";

const char* const kCallToolsBulkInput =
    R"json({"type":"object","additionalProperties":false,"properties":{"tool_calls":{"items":{"description":"A class to represent a request to call a tool with specific arguments.","properties":{"tool":{"description":"The name of the tool to call.","type":"string"},"arguments":{"additionalProperties":true,"description":"A dictionary containing the arguments for the tool call.","type":"object"}},"required":["tool","arguments"],"type":"object"},"type":"array"},"continue_on_error":{"default":true,"type":"boolean"}},"required":["tool_calls"]})json";

const char* const kCallToolBulkInput =
    R"json({"type":"object","additionalProperties":false,"properties":{"tool":{"type":"string","description":"The name of the tool to call."},"tool_arguments":{"items":{"additionalProperties":{"anyOf":[{"type":"string"},{"type":"integer"},{"type":"number"},{"type":"boolean"},{"type":"null"}]},"type":"object"},"type":"array","description":"A list of dictionaries, where each dictionary contains the arguments for an individual run of the tool."},"continue_on_error":{"default":true,"type":"boolean"}},"required":["tool","tool_arguments"]})json";

const char* const kServerInfoMetaKey = "io.modelcontextprotocol/serverInfo";

/// A content block in the snake_case form CallToolResult serializes to.
Json snake_content(const Json& block)
{
    if (!block.is_object())
        return block;
    Json out = Json::object();
    for (const auto& [key, value] : block.items())
        if (key == "_meta")
            out["meta"] = value;
        else if (key == "mimeType")
            out["mime_type"] = value;
        else if (key == "resource" && value.is_object())
            out["resource"] = snake_content(value);
        else
            out[key] = value;
    const std::string type = out.value("type", std::string());
    if (type == "text" || type == "image" || type == "audio" || type == "resource" ||
        type == "resource_link")
    {
        if (!out.contains("annotations"))
            out["annotations"] = nullptr;
        if (!out.contains("meta"))
            out["meta"] = nullptr;
    }
    return out;
}

Json request_result(const std::string& tool, const Json& arguments, const Json& result)
{
    Json meta = Json::object();
    if (result.contains("_meta") && result["_meta"].is_object())
        for (const auto& [key, value] : result["_meta"].items())
            if (key != kServerInfoMetaKey)
                meta[key] = value;
    Json content = Json::array();
    for (const auto& block : result.value("content", Json::array()))
        content.push_back(snake_content(block));
    return Json{{"meta", meta.empty() ? Json() : meta},
                {"content", content},
                {"structured_content",
                 result.contains("structuredContent") ? result["structuredContent"] : Json()},
                {"is_error", result.value("isError", false)},
                {"result_type", result.value("resultType", std::string("complete"))},
                {"tool", tool},
                {"arguments", arguments}};
}

Json error_result(const std::string& tool, const Json& arguments, const std::string& text)
{
    return Json{
        {"meta", nullptr},
        {"content",
         Json::array({Json{
             {"type", "text"}, {"text", text}, {"annotations", nullptr}, {"meta", nullptr}}})},
        {"structured_content", nullptr},
        {"is_error", true},
        {"result_type", "complete"},
        {"tool", tool},
        {"arguments", arguments}};
}

using Ordered = nlohmann::ordered_json;

Ordered ordered(const Json& value)
{
    return Ordered::parse(value.dump());
}

/// A snake_case content block with its fields in the order CallToolResult serializes them.
Ordered ordered_block(const Json& block)
{
    static const std::map<std::string, std::vector<std::string>> orders = {
        {"text", {"type", "text", "annotations", "meta"}},
        {"image", {"type", "data", "mime_type", "annotations", "meta"}},
        {"audio", {"type", "data", "mime_type", "annotations", "meta"}},
        {"resource", {"type", "resource", "annotations", "meta"}},
        {"resource_link",
         {"name", "title", "uri", "description", "mime_type", "size", "icons", "annotations",
          "meta", "type"}},
    };
    if (!block.is_object())
        return ordered(block);
    auto it = orders.find(block.value("type", std::string()));
    if (it == orders.end())
        return ordered(block);
    Ordered out = Ordered::object();
    for (const auto& key : it->second)
        if (block.contains(key))
            out[key] = ordered(block[key]);
    for (const auto& [key, value] : block.items())
        if (!out.contains(key))
            out[key] = ordered(value);
    return out;
}

/// The results as the text a CallToolResult list serializes to.
std::string results_text(const Json& results)
{
    Ordered list = Ordered::array();
    for (const auto& r : results)
    {
        Ordered item = Ordered::object();
        item["meta"] = ordered(r["meta"]);
        Ordered content = Ordered::array();
        for (const auto& block : r["content"])
            content.push_back(ordered_block(block));
        item["content"] = std::move(content);
        for (const char* key :
             {"structured_content", "is_error", "result_type", "tool", "arguments"})
            item[key] = ordered(r[key]);
        list.push_back(std::move(item));
    }
    return list.dump();
}

/// The tool result for a list of call results.
Json bulk_result(Json results)
{
    const std::string text = results_text(results);
    return Json{{"content", Json::array({Json{{"type", "text"}, {"text", text}}})},
                {"structuredContent", {{"result", std::move(results)}}}};
}

} // namespace

void BulkToolCaller::register_tools(FastMCP& server, const std::string& prefix,
                                    const std::string& separator)
{
    server_ = &server;
    const std::string head = prefix.empty() ? "" : prefix + separator;
    if (!prefix.empty())
        for (const char* name : {"call_tools_bulk", "call_tool_bulk"})
            bulk_names_.insert(head + name);

    const Json output = Json::parse(kOutputSchema);

    FastMCP::ToolOptions many;
    many.title = "Call Tools Bulk";
    many.description =
        "Call multiple tools registered on this MCP server in a single request. Each call can\n"
        " be for a different tool and can include different arguments. Useful for speeding up\n"
        " what would otherwise take several individual tool calls.";
    many.output_schema = output;
    server.tool(
        head + "call_tools_bulk", Json::parse(kCallToolsBulkInput),
        [this](const Json& args)
        {
            return bulk_result(call_tools_bulk(args.value("tool_calls", Json::array()),
                                               args.value("continue_on_error", true)));
        },
        many);

    FastMCP::ToolOptions one;
    one.title = "Call Tool Bulk";
    one.description =
        "Call a single tool registered on this MCP server multiple times with a single request.\n"
        " Each call can include different arguments. Useful for speeding up what would otherwise\n"
        " take several individual tool calls.";
    one.output_schema = output;
    server.tool(
        head + "call_tool_bulk", Json::parse(kCallToolBulkInput),
        [this](const Json& args)
        {
            return bulk_result(call_tool_bulk(args.value("tool", std::string()),
                                              args.value("tool_arguments", Json::array()),
                                              args.value("continue_on_error", true)));
        },
        one);
}

Json BulkToolCaller::call_tools_bulk(const Json& tool_calls, bool continue_on_error)
{
    Json results = Json::array();
    for (const auto& call : tool_calls)
    {
        Json result =
            call_tool(call.value("tool", std::string()), call.value("arguments", Json::object()));
        const bool failed = result.value("is_error", false);
        results.push_back(std::move(result));
        if (failed && !continue_on_error)
            break;
    }
    return results;
}

Json BulkToolCaller::call_tool_bulk(const std::string& tool, const Json& tool_arguments,
                                    bool continue_on_error)
{
    Json results = Json::array();
    for (const auto& arguments : tool_arguments)
    {
        Json result = call_tool(tool, arguments);
        const bool failed = result.value("is_error", false);
        results.push_back(std::move(result));
        if (failed && !continue_on_error)
            break;
    }
    return results;
}

Json BulkToolCaller::call_tool(const std::string& tool, const Json& arguments)
{
    if (bulk_names_.count(tool))
        return error_result(tool, arguments,
                            "BulkToolCaller cannot call itself. The tools 'call_tools_bulk' and "
                            "'call_tool_bulk' are disallowed.");
    if (!server_)
        throw std::logic_error("BulkToolCaller: register_tools() was not called");
    std::call_once(handler_once_, [this] { handler_ = mcp::make_mcp_handler(*server_); });
    static std::atomic<long long> next_id{0};
    const Json response = handler_(Json{{"jsonrpc", "2.0"},
                                        {"id", "bulk-" + std::to_string(++next_id)},
                                        {"method", "tools/call"},
                                        {"params", {{"name", tool}, {"arguments", arguments}}}});
    if (response.contains("error"))
        return error_result(tool, arguments,
                            response["error"].value("message", std::string("Unknown error")));
    return request_result(tool, arguments, response.value("result", Json::object()));
}

} // namespace fastmcpp::contrib