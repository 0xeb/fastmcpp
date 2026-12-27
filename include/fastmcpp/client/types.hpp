#pragma once
/// @file client/types.hpp
/// @brief MCP protocol result types for client operations
/// @details These types model MCP protocol results and are used
///          as return values from Client methods like list_tools(), call_tool(), etc.

#include "fastmcpp/types.hpp"
#include "fastmcpp/util/json_schema_type.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace fastmcpp::client
{

// ============================================================================
// Content Types (for tool results and messages)
// ============================================================================

/// Text content block
struct TextContent
{
    std::string type{"text"};
    std::string text;
};

/// Image content block
struct ImageContent
{
    std::string type{"image"};
    std::string data;     ///< Base64-encoded image bytes
    std::string mimeType; ///< e.g., "image/png"
};

/// Audio content block
struct AudioContent
{
    std::string type{"audio"};
    std::string data;     ///< Base64-encoded audio bytes
    std::string mimeType; ///< e.g., "audio/wav", "audio/mpeg"
};

/// Embedded resource content
struct EmbeddedResourceContent
{
    std::string type{"resource"};
    std::string uri;
    std::string text;                ///< For text resources
    std::optional<std::string> blob; ///< For binary resources (base64)
    std::optional<std::string> mimeType;
};

/// Preserve optional resource metadata alongside the URI and name.
struct ResourceLinkContent
{
    fastmcpp::Json link;
};

/// Content block variant (matches mcp.types.ContentBlock)
using ContentBlock = std::variant<TextContent, ImageContent, AudioContent, EmbeddedResourceContent,
                                  ResourceLinkContent>;

// ============================================================================
// Tool Types
// ============================================================================

/// Tool information as returned by tools/list
struct ToolInfo
{
    std::string name;
    std::optional<std::string> version; ///< Component version metadata
    std::optional<std::string> title;   ///< Human-readable title
    std::optional<std::string> description;
    fastmcpp::Json inputSchema;                       ///< JSON Schema for tool input
    std::optional<fastmcpp::Json> outputSchema;       ///< JSON Schema for structured output
    std::optional<fastmcpp::Json> execution;          ///< Execution config (SEP-1686)
    std::optional<std::vector<fastmcpp::Icon>> icons; ///< Icons for UI display
    std::optional<fastmcpp::Json> annotations;        ///< Behaviour hints (ToolAnnotations)
    std::optional<fastmcpp::AppConfig> app;           ///< MCP Apps metadata (_meta.ui)
    std::optional<fastmcpp::Json> _meta;              ///< Protocol metadata
};

/// Result of tools/list request
struct ListToolsResult
{
    std::vector<ToolInfo> tools;
    std::optional<std::string> nextCursor; ///< Pagination cursor
    std::optional<fastmcpp::Json> _meta;   ///< Protocol metadata
};

/// Result of tools/call request
struct CallToolResult
{
    std::vector<ContentBlock> content;
    bool isError{false};
    std::optional<fastmcpp::Json> structuredContent; ///< Structured output if available
    std::optional<fastmcpp::Json> meta;              ///< Request metadata
    std::optional<fastmcpp::Json> data;              ///< Parsed structured data (if available)
    std::optional<fastmcpp::util::schema_type::SchemaValue> typedData; ///< Schema-mapped value

    /// Helper to get text from the first TextContent block
    std::string text() const
    {
        for (const auto& block : content)
            if (auto* tc = std::get_if<TextContent>(&block))
                return tc->text;
        return "";
    }
};

/// Helper to parse structured data into a concrete type using nlohmann::json conversion
template <typename T>
T get_data_as(const CallToolResult& result)
{
    if (!result.data)
        throw fastmcpp::ValidationError("No structured data available");
    // Unwrap {"result": ...} if present to align with wrapped schemas
    if (result.data->is_object() && result.data->size() == 1 && result.data->contains("result"))
        return (*result.data)["result"].template get<T>();
    return result.data->get<T>();
}

/// Convert typedData (schema-mapped) to a concrete type via Json conversion
template <typename T>
T get_typed_data_as(const CallToolResult& result)
{
    if (!result.typedData)
        throw fastmcpp::ValidationError("No typed data available");
    return fastmcpp::util::schema_type::get_as<T>(*result.typedData);
}

// ============================================================================
// Resource Types
// ============================================================================

/// Resource information as returned by resources/list
struct ResourceInfo
{
    std::string uri;
    std::string name;
    std::optional<std::string> version; ///< Component version metadata
    std::optional<std::string> title;   ///< Human-readable title
    std::optional<std::string> description;
    std::optional<std::string> mimeType;
    std::optional<fastmcpp::Json> annotations;
    std::optional<std::vector<fastmcpp::Icon>> icons; ///< Icons for UI display
    std::optional<fastmcpp::AppConfig> app;           ///< MCP Apps metadata (_meta.ui)
    std::optional<fastmcpp::Json> _meta;              ///< Protocol metadata
};

/// Resource template information
struct ResourceTemplate
{
    std::string uriTemplate;
    std::string name;
    std::optional<std::string> title; ///< Human-readable title
    std::optional<std::string> description;
    std::optional<std::string> mimeType;
    std::optional<fastmcpp::Json> parameters; ///< JSON Schema for template parameters
    std::optional<fastmcpp::Json> annotations;
    std::optional<std::vector<fastmcpp::Icon>> icons; ///< Icons for UI display
    std::optional<fastmcpp::AppConfig> app;           ///< MCP Apps metadata (_meta.ui)
    std::optional<fastmcpp::Json> _meta;              ///< Protocol metadata
    std::optional<std::string> version;
};

/// Text resource content
struct TextResourceContent
{
    std::string uri;
    std::optional<std::string> mimeType;
    std::string text;
    std::optional<fastmcpp::Json> _meta;
};

/// Binary resource content
struct BlobResourceContent
{
    std::string uri;
    std::optional<std::string> mimeType;
    std::string blob; ///< Base64-encoded binary data
    std::optional<fastmcpp::Json> _meta;
};

/// Resource content variant
using ResourceContent = std::variant<TextResourceContent, BlobResourceContent>;

/// Result of resources/list request
struct ListResourcesResult
{
    std::vector<ResourceInfo> resources;
    std::optional<std::string> nextCursor;
    std::optional<fastmcpp::Json> _meta;
};

/// Result of resources/templates/list request
struct ListResourceTemplatesResult
{
    std::vector<ResourceTemplate> resourceTemplates;
    std::optional<std::string> nextCursor;
    std::optional<fastmcpp::Json> _meta;
};

/// Result of resources/read request
struct ReadResourceResult
{
    std::vector<ResourceContent> contents;
    std::optional<fastmcpp::Json> _meta;
};

// ============================================================================
// Prompt Types
// ============================================================================

/// Prompt argument definition
struct PromptArgument
{
    std::string name;
    std::optional<std::string> description;
    bool required{false};
};

/// Prompt information as returned by prompts/list
struct PromptInfo
{
    std::string name;
    std::optional<std::string> version; ///< Component version metadata
    std::optional<std::string> title;   ///< Human-readable title
    std::optional<std::string> description;
    std::optional<std::vector<PromptArgument>> arguments;
    std::optional<std::vector<fastmcpp::Icon>> icons; ///< Icons for UI display
    std::optional<fastmcpp::Json> _meta;              ///< Protocol metadata
};

/// Prompt message role
enum class Role
{
    User,
    Assistant
};

/// Prompt message
struct PromptMessage
{
    Role role;
    std::vector<ContentBlock> content;
};

/// Result of prompts/list request
struct ListPromptsResult
{
    std::vector<PromptInfo> prompts;
    std::optional<std::string> nextCursor;
    std::optional<fastmcpp::Json> _meta;
};

/// Result of prompts/get request
struct GetPromptResult
{
    std::optional<std::string> description;
    std::vector<PromptMessage> messages;
    std::optional<fastmcpp::Json> _meta;
};

// ============================================================================
// Completion Types
// ============================================================================

/// Completion result values
struct Completion
{
    std::vector<std::string> values;
    std::optional<int> total;
    bool hasMore{false};
};

/// Result of completion/complete request
struct CompleteResult
{
    Completion completion;
    std::optional<fastmcpp::Json> _meta;
};

// ============================================================================
// Session Types
// ============================================================================

/// Server capabilities
struct ServerCapabilities
{
    std::optional<fastmcpp::Json> experimental;
    std::optional<fastmcpp::Json> logging;
    std::optional<fastmcpp::Json> prompts;
    std::optional<fastmcpp::Json> resources;
    std::optional<fastmcpp::Json> sampling;
    std::optional<fastmcpp::Json> tasks;
    std::optional<fastmcpp::Json> tools;
    std::optional<fastmcpp::Json> extensions;
    /// Present when the server answers `completion/complete`.
    std::optional<fastmcpp::Json> completions;
};

/// Server information
struct ServerInfo
{
    std::string name;
    std::string version;
    std::optional<std::string> description;
};

/// Result of initialize request
struct InitializeResult
{
    std::string protocolVersion;
    ServerCapabilities capabilities;
    ServerInfo serverInfo;
    std::optional<std::string> instructions;
    std::optional<fastmcpp::Json> _meta;
};

// ============================================================================
// JSON Serialization Helpers
// ============================================================================

namespace detail
{
/// Component version from a list entry: `_meta.fastmcp.version` (fastmcp, and
/// fastmcpp >= 4), else a top-level `version` (fastmcpp < 4). Integers are
/// accepted because historic servers sent them.
inline std::optional<std::string> component_version(const fastmcpp::Json& j)
{
    auto as_string = [](const fastmcpp::Json& v) -> std::optional<std::string>
    {
        if (v.is_string())
            return v.get<std::string>();
        if (v.is_number_integer())
            return std::to_string(v.get<long long>());
        return std::nullopt;
    };
    if (j.contains("_meta") && j["_meta"].is_object() && j["_meta"].contains("fastmcp") &&
        j["_meta"]["fastmcp"].is_object() && j["_meta"]["fastmcp"].contains("version"))
        if (auto v = as_string(j["_meta"]["fastmcp"]["version"]))
            return v;
    if (j.contains("version"))
        return as_string(j["version"]);
    return std::nullopt;
}
} // namespace detail

inline void to_json(fastmcpp::Json& j, const TextContent& c)
{
    j = fastmcpp::Json{{"type", c.type}, {"text", c.text}};
}

inline void from_json(const fastmcpp::Json& j, TextContent& c)
{
    c.type = j.value("type", "text");
    c.text = j.at("text").get<std::string>();
}

inline void to_json(fastmcpp::Json& j, const ImageContent& c)
{
    j = fastmcpp::Json{{"type", c.type}, {"data", c.data}, {"mimeType", c.mimeType}};
}

inline void from_json(const fastmcpp::Json& j, ImageContent& c)
{
    c.type = j.value("type", "image");
    c.data = j.at("data").get<std::string>();
    c.mimeType = j.at("mimeType").get<std::string>();
}

inline void to_json(fastmcpp::Json& j, const AudioContent& c)
{
    j = fastmcpp::Json{{"type", c.type}, {"data", c.data}, {"mimeType", c.mimeType}};
}

inline void from_json(const fastmcpp::Json& j, AudioContent& c)
{
    c.type = j.value("type", "audio");
    c.data = j.at("data").get<std::string>();
    c.mimeType = j.at("mimeType").get<std::string>();
}

inline void to_json(fastmcpp::Json& j, const ToolInfo& t)
{
    j = fastmcpp::Json{{"name", t.name}, {"inputSchema", t.inputSchema}};
    if (t.annotations)
        j["annotations"] = *t.annotations;
    if (t.title)
        j["title"] = *t.title;
    if (t.description)
        j["description"] = *t.description;
    if (t.outputSchema)
        j["outputSchema"] = *t.outputSchema;
    if (t.execution)
        j["execution"] = *t.execution;
    if (t.icons)
        j["icons"] = *t.icons;
    fastmcpp::Json meta = t._meta && t._meta->is_object() ? *t._meta : fastmcpp::Json::object();
    if (t.app)
        meta["ui"] = *t.app;
    if (!meta.empty())
        j["_meta"] = std::move(meta);
}

inline void from_json(const fastmcpp::Json& j, ToolInfo& t)
{
    t.name = j.at("name").get<std::string>();
    t.version = detail::component_version(j);
    if (j.contains("title"))
        t.title = j["title"].get<std::string>();
    if (j.contains("description"))
        t.description = j["description"].get<std::string>();
    t.inputSchema = j.value("inputSchema", fastmcpp::Json::object());
    if (j.contains("annotations") && j["annotations"].is_object())
        t.annotations = j["annotations"];
    if (j.contains("outputSchema"))
        t.outputSchema = j["outputSchema"];
    if (j.contains("execution"))
        t.execution = j["execution"];
    if (j.contains("icons"))
        t.icons = j["icons"].get<std::vector<fastmcpp::Icon>>();
    if (j.contains("_meta"))
    {
        t._meta = j["_meta"];
        if (j["_meta"].is_object() && j["_meta"].contains("ui") && j["_meta"]["ui"].is_object())
            t.app = j["_meta"]["ui"].get<fastmcpp::AppConfig>();
    }
}

inline void to_json(fastmcpp::Json& j, const ResourceInfo& r)
{
    j = fastmcpp::Json{{"uri", r.uri}, {"name", r.name}};
    if (r.title)
        j["title"] = *r.title;
    if (r.description)
        j["description"] = *r.description;
    if (r.mimeType)
        j["mimeType"] = *r.mimeType;
    if (r.annotations)
        j["annotations"] = *r.annotations;
    if (r.icons)
        j["icons"] = *r.icons;
    fastmcpp::Json meta = r._meta && r._meta->is_object() ? *r._meta : fastmcpp::Json::object();
    if (r.app)
        meta["ui"] = *r.app;
    if (r.version)
    {
        if (!meta.contains("fastmcp") || !meta["fastmcp"].is_object())
            meta["fastmcp"] = fastmcpp::Json::object();
        meta["fastmcp"]["version"] = *r.version;
    }
    if (!meta.empty())
        j["_meta"] = std::move(meta);
}

inline void from_json(const fastmcpp::Json& j, ResourceInfo& r)
{
    r.uri = j.at("uri").get<std::string>();
    r.name = j.at("name").get<std::string>();
    r.version = detail::component_version(j);
    if (j.contains("title"))
        r.title = j["title"].get<std::string>();
    if (j.contains("description"))
        r.description = j["description"].get<std::string>();
    if (j.contains("mimeType"))
        r.mimeType = j["mimeType"].get<std::string>();
    if (j.contains("annotations"))
        r.annotations = j["annotations"];
    if (j.contains("icons"))
        r.icons = j["icons"].get<std::vector<fastmcpp::Icon>>();
    if (j.contains("_meta"))
    {
        r._meta = j["_meta"];
        if (j["_meta"].is_object() && j["_meta"].contains("ui") && j["_meta"]["ui"].is_object())
            r.app = j["_meta"]["ui"].get<fastmcpp::AppConfig>();
    }
}

inline void to_json(fastmcpp::Json& j, const ResourceTemplate& t)
{
    j = fastmcpp::Json{{"uriTemplate", t.uriTemplate}, {"name", t.name}};
    if (t.title)
        j["title"] = *t.title;
    if (t.description)
        j["description"] = *t.description;
    if (t.mimeType)
        j["mimeType"] = *t.mimeType;
    if (t.parameters)
        j["parameters"] = *t.parameters;
    if (t.annotations)
        j["annotations"] = *t.annotations;
    if (t.icons)
        j["icons"] = *t.icons;
    fastmcpp::Json meta = t._meta && t._meta->is_object() ? *t._meta : fastmcpp::Json::object();
    if (t.version)
        meta["fastmcp"]["version"] = *t.version;
    if (t.app)
        meta["ui"] = *t.app;
    if (!meta.empty())
        j["_meta"] = std::move(meta);
}

inline void from_json(const fastmcpp::Json& j, ResourceTemplate& t)
{
    t.version = detail::component_version(j);
    t.uriTemplate = j.at("uriTemplate").get<std::string>();
    t.name = j.at("name").get<std::string>();
    if (j.contains("title"))
        t.title = j["title"].get<std::string>();
    if (j.contains("description"))
        t.description = j["description"].get<std::string>();
    if (j.contains("mimeType"))
        t.mimeType = j["mimeType"].get<std::string>();
    if (j.contains("parameters"))
        t.parameters = j["parameters"];
    if (j.contains("annotations"))
        t.annotations = j["annotations"];
    if (j.contains("icons"))
        t.icons = j["icons"].get<std::vector<fastmcpp::Icon>>();
    if (j.contains("_meta"))
    {
        t._meta = j["_meta"];
        if (j["_meta"].is_object() && j["_meta"].contains("ui") && j["_meta"]["ui"].is_object())
            t.app = j["_meta"]["ui"].get<fastmcpp::AppConfig>();
    }
}

inline void to_json(fastmcpp::Json& j, const PromptInfo& p)
{
    j = fastmcpp::Json{{"name", p.name}};
    if (p.title)
        j["title"] = *p.title;
    if (p.description)
        j["description"] = *p.description;
    if (p.arguments)
    {
        j["arguments"] = fastmcpp::Json::array();
        for (const auto& arg : *p.arguments)
        {
            fastmcpp::Json argJson{{"name", arg.name}, {"required", arg.required}};
            if (arg.description)
                argJson["description"] = *arg.description;
            j["arguments"].push_back(argJson);
        }
    }
    if (p.icons)
        j["icons"] = *p.icons;
    if (p._meta)
        j["_meta"] = *p._meta;
}

inline void from_json(const fastmcpp::Json& j, PromptInfo& p)
{
    p.name = j.at("name").get<std::string>();
    p.version = detail::component_version(j);
    if (j.contains("title"))
        p.title = j["title"].get<std::string>();
    if (j.contains("description"))
        p.description = j["description"].get<std::string>();
    if (j.contains("arguments"))
    {
        p.arguments = std::vector<PromptArgument>{};
        for (const auto& argJson : j["arguments"])
        {
            PromptArgument arg;
            arg.name = argJson.at("name").get<std::string>();
            if (argJson.contains("description"))
                arg.description = argJson["description"].get<std::string>();
            arg.required = argJson.value("required", false);
            p.arguments->push_back(arg);
        }
    }
    if (j.contains("icons"))
        p.icons = j["icons"].get<std::vector<fastmcpp::Icon>>();
    if (j.contains("_meta"))
        p._meta = j["_meta"];
}

inline void from_json(const fastmcpp::Json& j, TextResourceContent& c)
{
    c.uri = j.at("uri").get<std::string>();
    if (j.contains("mimeType"))
        c.mimeType = j["mimeType"].get<std::string>();
    c.text = j.at("text").get<std::string>();
    if (j.contains("_meta"))
        c._meta = j["_meta"];
}

inline void from_json(const fastmcpp::Json& j, BlobResourceContent& c)
{
    c.uri = j.at("uri").get<std::string>();
    if (j.contains("mimeType"))
        c.mimeType = j["mimeType"].get<std::string>();
    c.blob = j.at("blob").get<std::string>();
    if (j.contains("_meta"))
        c._meta = j["_meta"];
}

/// Parse a content block from JSON
inline ContentBlock parse_content_block(const fastmcpp::Json& j)
{
    std::string type = j.value("type", "text");
    if (type == "text")
        return j.get<TextContent>();
    else if (type == "image")
        return j.get<ImageContent>();
    else if (type == "audio")
        return j.get<AudioContent>();
    else if (type == "resource_link")
        return ResourceLinkContent{j};
    else if (type == "resource")
    {
        EmbeddedResourceContent c;
        c.uri = j.at("uri").get<std::string>();
        if (j.contains("text"))
            c.text = j["text"].get<std::string>();
        if (j.contains("blob"))
            c.blob = j["blob"].get<std::string>();
        if (j.contains("mimeType"))
            c.mimeType = j["mimeType"].get<std::string>();
        return c;
    }
    // Default to text
    TextContent tc;
    tc.text = j.dump();
    return tc;
}

/// Parse resource content from JSON
inline ResourceContent parse_resource_content(const fastmcpp::Json& j)
{
    if (j.contains("blob"))
        return j.get<BlobResourceContent>();
    return j.get<TextResourceContent>();
}

// ============================================================================
// Task Types (SEP-1686 subset for client)
// ============================================================================

/// Task status information as returned by tasks/get or tasks/cancel
struct TaskStatus
{
    std::string taskId;
    std::string status;
    std::string createdAt;
    std::string lastUpdatedAt;
    std::optional<int> ttl;
    std::optional<int> pollInterval;
    std::optional<std::string> statusMessage;
};

inline void from_json(const fastmcpp::Json& j, TaskStatus& s)
{
    s.taskId = j.at("taskId").get<std::string>();
    s.status = j.at("status").get<std::string>();
    if (j.contains("createdAt"))
        s.createdAt = j["createdAt"].get<std::string>();
    if (j.contains("lastUpdatedAt"))
        s.lastUpdatedAt = j["lastUpdatedAt"].get<std::string>();
    if (j.contains("ttl") && j["ttl"].is_number_integer())
        s.ttl = j["ttl"].get<int>();
    else if (j.contains("ttlMs") && j["ttlMs"].is_number_integer())
        s.ttl = j["ttlMs"].get<int>();
    if (j.contains("pollInterval") && j["pollInterval"].is_number_integer())
        s.pollInterval = j["pollInterval"].get<int>();
    else if (j.contains("pollIntervalMs") && j["pollIntervalMs"].is_number_integer())
        s.pollInterval = j["pollIntervalMs"].get<int>();
    if (j.contains("statusMessage") && j["statusMessage"].is_string())
        s.statusMessage = j["statusMessage"].get<std::string>();
}

} // namespace fastmcpp::client
