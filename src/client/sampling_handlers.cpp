#include "fastmcpp/client/sampling_handlers.hpp"

#include "../internal/env.hpp"
#include "fastmcpp/exceptions.hpp"

#include <map>
#include <mutex>
#include <random>
#include <set>

#ifdef FASTMCPP_HAS_CURL
#include <curl/curl.h>
#endif

#include <chrono>
#include <cstdlib>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace fastmcpp::client::sampling::handlers
{
namespace
{

#ifdef FASTMCPP_HAS_CURL
struct CurlResponse
{
    long status_code = 0;
    std::string body;
};
#endif

static std::string trim_trailing_slash(std::string s)
{
    while (!s.empty() && s.back() == '/')
        s.pop_back();
    return s;
}

static std::string join_url(const std::string& base_url, const std::string& path)
{
    std::string base = trim_trailing_slash(base_url);
    if (path.empty())
        return base;
    if (!path.empty() && path.front() == '/')
        return base + path;
    return base + "/" + path;
}

static std::optional<std::string> get_env(const std::string& name)
{
    if (name.empty())
        return std::nullopt;
    auto v = fastmcpp::internal::getenv_string(name.c_str());
    if (v && !v->empty())
        return v;
    return std::nullopt;
}

#ifdef FASTMCPP_HAS_CURL
static size_t write_to_string(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    size_t total = size * nmemb;
    auto* out = static_cast<std::string*>(userdata);
    out->append(static_cast<const char*>(ptr), total);
    return total;
}

static void ensure_curl_initialized()
{
    static bool initialized = false;
    static std::mutex init_mutex;
    std::lock_guard<std::mutex> lock(init_mutex);
    if (!initialized)
    {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        initialized = true;
    }
}

static CurlResponse curl_post_json(const std::string& url, const std::vector<std::string>& headers,
                                   const std::string& body, int timeout_ms)
{
    ensure_curl_initialized();

    CURL* curl = curl_easy_init();
    if (!curl)
        throw std::runtime_error("curl_easy_init failed");

    struct curl_slist* hdrs = nullptr;
    for (const auto& h : headers)
        hdrs = curl_slist_append(hdrs, h.c_str());

    CurlResponse response;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 0);

    CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK)
    {
        std::string err = curl_easy_strerror(rc);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);
        throw std::runtime_error("curl_easy_perform failed: " + err);
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status_code);

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return response;
}
#endif

static std::vector<fastmcpp::Json> normalize_content_to_array(const fastmcpp::Json& content)
{
    if (content.is_array())
        return content.get<std::vector<fastmcpp::Json>>();
    if (content.is_object())
        return {content};
    return {};
}

static std::string join_text_blocks(const fastmcpp::Json& content)
{
    std::string out;
    for (const auto& block : normalize_content_to_array(content))
    {
        if (!block.is_object())
            continue;
        if (block.value("type", "") != "text")
            continue;
        if (!block.contains("text") || !block["text"].is_string())
            continue;
        if (!out.empty())
            out.append("\n");
        out.append(block["text"].get<std::string>());
    }
    return out;
}

static std::vector<fastmcpp::Json> extract_blocks_by_type(const fastmcpp::Json& content,
                                                          const std::string& type)
{
    std::vector<fastmcpp::Json> blocks;
    for (const auto& block : normalize_content_to_array(content))
    {
        if (!block.is_object())
            continue;
        if (block.value("type", "") != type)
            continue;
        blocks.push_back(block);
    }
    return blocks;
}

static std::string select_model_from_preferences(const fastmcpp::Json& params,
                                                 const std::string& default_model)
{
    if (params.contains("modelPreferences"))
    {
        const auto& mp = params["modelPreferences"];
        if (mp.is_string())
            return mp.get<std::string>();
        if (mp.is_object() && mp.contains("hints") && mp["hints"].is_array() &&
            !mp["hints"].empty() && mp["hints"][0].is_string())
            return mp["hints"][0].get<std::string>();
    }
    return default_model;
}

static fastmcpp::Json convert_mcp_tools_to_openai(const fastmcpp::Json& tools)
{
    fastmcpp::Json out = fastmcpp::Json::array();
    if (!tools.is_array())
        return out;

    for (const auto& t : tools)
    {
        if (!t.is_object())
            continue;
        std::string name = t.value("name", "");
        if (name.empty())
            continue;

        fastmcpp::Json parameters = t.contains("inputSchema") && t["inputSchema"].is_object()
                                        ? t["inputSchema"]
                                        : fastmcpp::Json::object();
        if (!parameters.contains("type"))
            parameters["type"] = "object";

        fastmcpp::Json fn = {{"name", name}, {"parameters", std::move(parameters)}};
        if (t.contains("description") && t["description"].is_string())
            fn["description"] = t["description"].get<std::string>();

        out.push_back(fastmcpp::Json{{"type", "function"}, {"function", std::move(fn)}});
    }
    return out;
}

static fastmcpp::Json convert_mcp_tool_choice_to_openai(const fastmcpp::Json& tool_choice)
{
    if (!tool_choice.is_object())
        return fastmcpp::Json();
    std::string mode = tool_choice.value("mode", "auto");
    if (mode == "auto" || mode == "required" || mode == "none")
        return mode;
    return fastmcpp::Json();
}

// Multimodal content in the sampling request body.
// Map an MCP image/audio content block to an OpenAI chat content part.
static std::string openai_audio_format(const std::string& mime)
{
    if (mime == "audio/wav" || mime == "audio/x-wav")
        return "wav";
    if (mime == "audio/mp3" || mime == "audio/mpeg")
        return "mp3";
    throw std::runtime_error("OpenAI sampling handler: unsupported audio MIME '" + mime + "'");
}

static bool openai_image_mime_ok(const std::string& mime)
{
    return mime == "image/jpeg" || mime == "image/png" || mime == "image/gif" ||
           mime == "image/webp";
}

// Anthropic Messages API accepts the same base image MIME set.
static bool anthropic_image_mime_ok(const std::string& mime)
{
    return mime == "image/jpeg" || mime == "image/png" || mime == "image/gif" ||
           mime == "image/webp";
}

// Returns true if `content` carries any image/audio block.
static bool content_has_media(const fastmcpp::Json& content)
{
    for (const auto& block : normalize_content_to_array(content))
    {
        if (!block.is_object())
            continue;
        const std::string t = block.value("type", "");
        if (t == "image" || t == "audio")
            return true;
    }
    return false;
}

// Build an OpenAI multimodal `content` parts array (text + image_url + input_audio).
static fastmcpp::Json build_openai_content_parts(const fastmcpp::Json& content)
{
    fastmcpp::Json parts = fastmcpp::Json::array();
    for (const auto& block : normalize_content_to_array(content))
    {
        if (!block.is_object())
            continue;
        const std::string t = block.value("type", "");
        if (t == "text")
        {
            parts.push_back(fastmcpp::Json{{"type", "text"}, {"text", block.value("text", "")}});
        }
        else if (t == "image")
        {
            const std::string mime = block.value("mimeType", "");
            if (!openai_image_mime_ok(mime))
                throw std::runtime_error("OpenAI sampling handler: unsupported image MIME '" +
                                         mime + "'");
            parts.push_back(fastmcpp::Json{
                {"type", "image_url"},
                {"image_url",
                 fastmcpp::Json{{"url", "data:" + mime + ";base64," + block.value("data", "")}}}});
        }
        else if (t == "audio")
        {
            const std::string mime = block.value("mimeType", "");
            parts.push_back(fastmcpp::Json{
                {"type", "input_audio"},
                {"input_audio", fastmcpp::Json{{"data", block.value("data", "")},
                                               {"format", openai_audio_format(mime)}}}});
        }
        // tool_use / tool_result are handled as separate messages, not inline parts.
    }
    return parts;
}

static fastmcpp::Json build_openai_messages(const fastmcpp::Json& params)
{
    fastmcpp::Json messages = fastmcpp::Json::array();

    if (params.contains("systemPrompt") && params["systemPrompt"].is_string())
        messages.push_back(fastmcpp::Json{{"role", "system"}, {"content", params["systemPrompt"]}});

    if (!params.contains("messages") || !params["messages"].is_array())
        return messages;

    for (const auto& msg : params["messages"])
    {
        if (!msg.is_object())
            continue;

        std::string role = msg.value("role", "");
        if (!msg.contains("content"))
            continue;
        const auto& content = msg["content"];

        // Tool results are represented as "tool" messages in OpenAI.
        for (const auto& tr : extract_blocks_by_type(content, "tool_result"))
        {
            std::string tool_use_id = tr.value("toolUseId", "");
            if (tr.contains("content") && !extract_blocks_by_type(tr["content"], "audio").empty())
                throw std::runtime_error("OpenAI does not support audio in tool results");
            std::string text = tr.contains("content") ? join_text_blocks(tr["content"]) : "";
            if (tool_use_id.empty())
                continue;
            messages.push_back(
                fastmcpp::Json{{"role", "tool"}, {"tool_call_id", tool_use_id}, {"content", text}});
        }

        // Raise on unhandled content types instead of silently dropping. The OpenAI compatible
        // handler supports text + tool_use + tool_result and image/audio request-body
        // conversion. Any other type is a hard error so callers don't get silent data loss.
        for (const auto& block : normalize_content_to_array(content))
        {
            if (!block.is_object())
                continue;
            const std::string t = block.value("type", "");
            if (t == "text" || t == "tool_use" || t == "tool_result" || t == "image" ||
                t == "audio" || t.empty())
                continue;
            throw std::runtime_error("OpenAI sampling handler: unhandled content type '" + t + "'");
        }

        // A user message carrying image/audio is emitted as a multimodal `content` parts
        // array (data-URL image_url + input_audio). OpenAI only accepts media in user messages.
        if (content_has_media(content))
        {
            if (role != "user")
                throw std::runtime_error(
                    "OpenAI sampling handler: image/audio content is only supported in user "
                    "messages (got role '" +
                    role + "')");
            messages.push_back(
                fastmcpp::Json{{"role", "user"}, {"content", build_openai_content_parts(content)}});
            continue;
        }

        std::string text = join_text_blocks(content);
        auto tool_uses = extract_blocks_by_type(content, "tool_use");

        if (role == "assistant" && !tool_uses.empty())
        {
            fastmcpp::Json tool_calls = fastmcpp::Json::array();
            for (const auto& tu : tool_uses)
            {
                std::string id = tu.value("id", "");
                std::string name = tu.value("name", "");
                fastmcpp::Json input =
                    tu.contains("input") ? tu["input"] : fastmcpp::Json::object();
                if (id.empty() || name.empty())
                    continue;

                tool_calls.push_back(fastmcpp::Json{
                    {"id", id},
                    {"type", "function"},
                    {"function", fastmcpp::Json{{"name", name}, {"arguments", input.dump()}}},
                });
            }

            fastmcpp::Json assistant =
                fastmcpp::Json{{"role", "assistant"}, {"tool_calls", tool_calls}};
            if (!text.empty())
                assistant["content"] = text;
            messages.push_back(std::move(assistant));
            continue;
        }

        if (!text.empty() && (role == "user" || role == "assistant"))
            messages.push_back(fastmcpp::Json{{"role", role}, {"content", text}});
    }

    return messages;
}

static fastmcpp::Json openai_response_to_mcp_result(const fastmcpp::Json& response,
                                                    const std::string& requested_model)
{
    if (!response.is_object() || !response.contains("choices") || !response["choices"].is_array() ||
        response["choices"].empty())
        throw std::runtime_error("OpenAI response missing choices");

    const auto& choice = response["choices"][0];
    if (!choice.is_object() || !choice.contains("message") || !choice["message"].is_object())
        throw std::runtime_error("OpenAI response missing message");

    const auto& msg = choice["message"];
    std::string content_text = msg.value("content", "");
    fastmcpp::Json tool_calls =
        msg.contains("tool_calls") ? msg["tool_calls"] : fastmcpp::Json::array();

    std::string finish = choice.value("finish_reason", "");

    std::string stop_reason = "endTurn";
    if (finish == "tool_calls")
        stop_reason = "toolUse";
    else if (finish == "length")
        stop_reason = "maxTokens";

    fastmcpp::Json content = fastmcpp::Json::array();
    if (!content_text.empty())
        content.push_back(fastmcpp::Json{{"type", "text"}, {"text", content_text}});

    if (tool_calls.is_array())
    {
        for (const auto& tc : tool_calls)
        {
            if (!tc.is_object())
                continue;
            std::string id = tc.value("id", "");
            if (!tc.contains("function") || !tc["function"].is_object())
                continue;
            std::string name = tc["function"].value("name", "");
            std::string args_str = tc["function"].value("arguments", "");
            if (id.empty() || name.empty())
                continue;

            fastmcpp::Json input = fastmcpp::Json::object();
            if (!args_str.empty())
            {
                try
                {
                    input = fastmcpp::Json::parse(args_str);
                }
                catch (...)
                {
                    input = fastmcpp::Json::object();
                }
            }

            content.push_back(
                fastmcpp::Json{{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", input}});
        }
    }

    if (!content.empty() && !tool_calls.empty())
        stop_reason = "toolUse";

    std::string model = response.value("model", requested_model);

    return fastmcpp::Json{
        {"role", "assistant"},
        {"model", model},
        {"stopReason", stop_reason},
        {"content", content},
    };
}

static fastmcpp::Json build_anthropic_messages(const fastmcpp::Json& params)
{
    fastmcpp::Json messages = fastmcpp::Json::array();
    if (!params.contains("messages") || !params["messages"].is_array())
        return messages;

    for (const auto& msg : params["messages"])
    {
        if (!msg.is_object())
            continue;
        std::string role = msg.value("role", "");
        if (role != "user" && role != "assistant")
            continue;

        if (!msg.contains("content"))
            continue;
        const auto& content = msg["content"];

        fastmcpp::Json blocks = fastmcpp::Json::array();
        for (const auto& block : normalize_content_to_array(content))
        {
            if (!block.is_object())
                continue;
            std::string type = block.value("type", "");
            if (type == "text")
            {
                blocks.push_back(block);
                continue;
            }
            if (type == "tool_use")
            {
                fastmcpp::Json out = block;
                blocks.push_back(std::move(out));
                continue;
            }
            // Raise on unhandled content types. Images convert to Anthropic's base64 source
            // block. Anthropic accepts images only in user messages, and does not accept audio at
            // all (the Messages API has no audio input).
            if (type == "image")
            {
                if (role != "user")
                    throw std::runtime_error(
                        "Anthropic sampling handler: image content is only supported in user "
                        "messages (got role '" +
                        role + "')");
                const std::string mime = block.value("mimeType", "");
                if (!anthropic_image_mime_ok(mime))
                    throw std::runtime_error(
                        "Anthropic sampling handler: unsupported image MIME '" + mime + "'");
                blocks.push_back(
                    fastmcpp::Json{{"type", "image"},
                                   {"source", fastmcpp::Json{{"type", "base64"},
                                                             {"media_type", mime},
                                                             {"data", block.value("data", "")}}}});
                continue;
            }
            if (type == "audio")
                throw std::runtime_error(
                    "Anthropic sampling handler: 'audio' content is not supported by the "
                    "Anthropic Messages API");
            if (type == "tool_result")
            {
                std::string tool_use_id = block.value("toolUseId", "");
                auto parts = fastmcpp::Json::array();
                if (block.contains("content"))
                    for (const auto& item : normalize_content_to_array(block["content"]))
                    {
                        const auto kind = item.value("type", "");
                        if (kind == "audio")
                            throw std::runtime_error(
                                "Anthropic does not support audio in tool results");
                        if (kind == "text")
                            parts.push_back({{"type", "text"}, {"text", item.value("text", "")}});
                        if (kind == "image")
                        {
                            auto mime = item.value("mimeType", "");
                            if (!anthropic_image_mime_ok(mime))
                                throw std::runtime_error("Unsupported Anthropic image MIME: " +
                                                         mime);
                            parts.push_back({{"type", "image"},
                                             {"source",
                                              {{"type", "base64"},
                                               {"media_type", mime},
                                               {"data", item.value("data", "")}}}});
                        }
                    }
                fastmcpp::Json text = "";
                if (parts.size() == 1 && parts[0]["type"] == "text")
                    text = parts[0]["text"];
                else if (!parts.empty())
                    text = std::move(parts);
                if (tool_use_id.empty())
                    continue;
                blocks.push_back(fastmcpp::Json{{"type", "tool_result"},
                                                {"tool_use_id", tool_use_id},
                                                {"content", text},
                                                {"is_error", block.value("isError", false)}});
                continue;
            }
        }

        messages.push_back(fastmcpp::Json{{"role", role}, {"content", blocks}});
    }

    return messages;
}

static fastmcpp::Json convert_mcp_tools_to_anthropic(const fastmcpp::Json& tools)
{
    fastmcpp::Json out = fastmcpp::Json::array();
    if (!tools.is_array())
        return out;
    for (const auto& t : tools)
    {
        if (!t.is_object())
            continue;
        std::string name = t.value("name", "");
        if (name.empty())
            continue;
        fastmcpp::Json input_schema = t.contains("inputSchema") && t["inputSchema"].is_object()
                                          ? t["inputSchema"]
                                          : fastmcpp::Json::object();
        if (!input_schema.contains("type"))
            input_schema["type"] = "object";

        fastmcpp::Json tool = {{"name", name}, {"input_schema", std::move(input_schema)}};
        if (t.contains("description") && t["description"].is_string())
            tool["description"] = t["description"].get<std::string>();
        out.push_back(std::move(tool));
    }
    return out;
}

static fastmcpp::Json convert_mcp_tool_choice_to_anthropic(const fastmcpp::Json& tool_choice)
{
    if (!tool_choice.is_object())
        return fastmcpp::Json();
    std::string mode = tool_choice.value("mode", "auto");
    if (mode == "auto")
        return fastmcpp::Json{{"type", "auto"}};
    if (mode == "required")
        return fastmcpp::Json{{"type", "any"}};
    if (mode == "none")
        return fastmcpp::Json{{"type", "none"}};
    return fastmcpp::Json();
}

static fastmcpp::Json anthropic_response_to_mcp_result(const fastmcpp::Json& response,
                                                       const std::string& requested_model)
{
    if (!response.is_object())
        throw std::runtime_error("Anthropic response not an object");
    if (!response.contains("content") || !response["content"].is_array() ||
        response["content"].empty())
        throw std::runtime_error("Anthropic response missing content");

    std::string stop = response.value("stop_reason", "");
    std::string stop_reason = "endTurn";
    if (stop == "tool_use")
        stop_reason = "toolUse";
    else if (stop == "stop_sequence")
        stop_reason = "stopSequence";
    else if (stop == "max_tokens")
        stop_reason = "maxTokens";

    fastmcpp::Json content = fastmcpp::Json::array();
    for (const auto& block : response["content"])
    {
        if (!block.is_object())
            continue;
        std::string type = block.value("type", "");
        if (type == "text")
        {
            content.push_back(fastmcpp::Json{{"type", "text"}, {"text", block.value("text", "")}});
        }
        else if (type == "tool_use")
        {
            fastmcpp::Json input =
                block.contains("input") ? block["input"] : fastmcpp::Json::object();
            content.push_back(fastmcpp::Json{{"type", "tool_use"},
                                             {"id", block.value("id", "")},
                                             {"name", block.value("name", "")},
                                             {"input", input}});
        }
    }

    std::string model = response.value("model", requested_model);
    return fastmcpp::Json{
        {"role", "assistant"}, {"model", model}, {"stopReason", stop_reason}, {"content", content}};
}

// ---------------------------------------------------------------------------
// Google GenAI (Gemini REST generateContent)
// ---------------------------------------------------------------------------

static const std::set<std::string> kSchemaKeywords = {"type",  "properties", "$ref",  "items",
                                                      "allOf", "oneOf",      "anyOf", "required"};
static const std::set<std::string> kMetadataKeys = {"title", "description", "deprecated",
                                                    "readOnly", "writeOnly"};
static const std::set<std::string> kLiteralKeys = {"default", "const", "examples", "example",
                                                   "enum"};
static const std::set<std::string> kSubschemaMapKeys = {
    "properties", "patternProperties", "$defs", "definitions", "dependentSchemas", "dependencies"};
static const std::set<std::string> kSubschemaListKeys = {"allOf", "anyOf", "oneOf", "prefixItems"};
static const std::set<std::string> kSubschemaValueKeys = {"items",
                                                          "additionalItems",
                                                          "additionalProperties",
                                                          "contains",
                                                          "contentSchema",
                                                          "propertyNames",
                                                          "unevaluatedItems",
                                                          "unevaluatedProperties",
                                                          "if",
                                                          "then",
                                                          "else",
                                                          "not"};

/// Remove schema `title` metadata (Gemini rejects it as MALFORMED_FUNCTION_CALL),
/// leaving literal values and extension payloads alone.
static void prune_titles(fastmcpp::Json& node, bool in_schema, int depth = 0)
{
    if (depth > 50)
        return;
    if (node.is_array())
    {
        for (auto& item : node)
            prune_titles(item, in_schema, depth + 1);
        return;
    }
    if (!node.is_object())
        return;
    if (in_schema && node.contains("title") && node["title"].is_string())
    {
        bool structural = false;
        bool only_metadata = true;
        for (auto it = node.begin(); it != node.end(); ++it)
        {
            structural = structural || kSchemaKeywords.count(it.key()) > 0;
            only_metadata = only_metadata && kMetadataKeys.count(it.key()) > 0;
        }
        if (structural || only_metadata)
            node.erase("title");
    }
    for (auto it = node.begin(); it != node.end(); ++it)
    {
        const std::string& key = it.key();
        auto& value = it.value();
        if (!in_schema)
            prune_titles(value, false, depth + 1);
        else if (kSubschemaMapKeys.count(key) && value.is_object())
            for (auto sub = value.begin(); sub != value.end(); ++sub)
                prune_titles(sub.value(), true, depth + 1);
        else if (kLiteralKeys.count(key))
            continue;
        else if (kSubschemaListKeys.count(key) && value.is_array())
            for (auto& item : value)
                prune_titles(item, true, depth + 1);
        else if (kSubschemaValueKeys.count(key))
            prune_titles(value, true, depth + 1);
        else
            prune_titles(value, false, depth + 1);
    }
}

static const std::set<std::string> kGeminiFunctionResponseImageMimes = {"image/jpeg", "image/png",
                                                                        "image/webp"};

static fastmcpp::Json google_part(const fastmcpp::Json& block,
                                  const std::map<std::string, std::string>& tool_names)
{
    const std::string type = block.value("type", "");
    if (type == "text")
        return fastmcpp::Json{{"text", block.value("text", "")}};
    if (type == "image" || type == "audio")
        return fastmcpp::Json{
            {"inlineData",
             {{"mimeType", block.value("mimeType", "")}, {"data", block.value("data", "")}}}};
    if (type == "tool_use")
        // Parts built from protocol data carry no model signature; Gemini 3+
        // accepts this documented bypass value instead.
        return fastmcpp::Json{
            {"functionCall",
             {{"name", block.value("name", "")},
              {"args", block.contains("input") ? block["input"] : fastmcpp::Json::object()}}},
            {"thoughtSignature", "c2tpcF90aG91Z2h0X3NpZ25hdHVyZV92YWxpZGF0b3I="}};
    if (type == "tool_result")
    {
        std::string text;
        fastmcpp::Json images = fastmcpp::Json::array();
        if (block.contains("content"))
            for (const auto& item : normalize_content_to_array(block["content"]))
            {
                const std::string item_type = item.value("type", "");
                if (item_type == "text")
                    text += item.value("text", "");
                else if (item_type == "image")
                {
                    const std::string mime = item.value("mimeType", "");
                    if (!kGeminiFunctionResponseImageMimes.count(mime))
                        throw std::invalid_argument(
                            "Unsupported image MIME type for Gemini function responses: '" + mime +
                            "'");
                    images.push_back(
                        {{"inlineData", {{"mimeType", mime}, {"data", item.value("data", "")}}}});
                }
                else
                    throw std::invalid_argument("Unsupported tool result content type: " +
                                                item_type);
            }
        const std::string id = block.value("toolUseId", "");
        auto name = tool_names.find(id);
        if (name == tool_names.end())
            throw std::invalid_argument("No matching ToolUseContent found for tool_use_id '" + id +
                                        "'");
        fastmcpp::Json response = {
            {"name", name->second},
            {"response", {{block.value("isError", false) ? "error" : "result", text}}}};
        if (!images.empty())
            response["parts"] = images;
        return fastmcpp::Json{{"functionResponse", response}};
    }
    throw std::invalid_argument("Unsupported content type: " + type);
}

static fastmcpp::Json build_google_contents(const fastmcpp::Json& params)
{
    fastmcpp::Json contents = fastmcpp::Json::array();
    if (!params.contains("messages") || !params["messages"].is_array())
        return contents;
    std::map<std::string, std::string> tool_names;
    for (const auto& msg : params["messages"])
        if (msg.is_object() && msg.contains("content"))
            for (const auto& block : normalize_content_to_array(msg["content"]))
                if (block.value("type", "") == "tool_use")
                {
                    const std::string id = block.value("id", "");
                    const std::string name = block.value("name", "");
                    auto existing = tool_names.find(id);
                    if (existing != tool_names.end() && existing->second != name)
                        throw std::invalid_argument("Conflicting function names for tool-use ID '" +
                                                    id + "'");
                    tool_names[id] = name;
                }
    for (const auto& msg : params["messages"])
    {
        if (!msg.is_object())
            continue;
        const std::string role = msg.value("role", "");
        if (role != "user" && role != "assistant")
            throw std::invalid_argument("Invalid message role: " + role);
        fastmcpp::Json parts = fastmcpp::Json::array();
        if (msg.contains("content"))
            for (const auto& block : normalize_content_to_array(msg["content"]))
                parts.push_back(google_part(block, tool_names));
        contents.push_back({{"role", role == "user" ? "user" : "model"}, {"parts", parts}});
    }
    return contents;
}

static std::string google_model(const fastmcpp::Json& params, const std::string& default_model)
{
    if (params.contains("modelPreferences") && params["modelPreferences"].is_object())
    {
        const auto& prefs = params["modelPreferences"];
        if (prefs.contains("hints") && prefs["hints"].is_array())
            for (const auto& hint : prefs["hints"])
            {
                std::string name;
                if (hint.is_object() && hint.contains("name") && hint["name"].is_string())
                    name = hint["name"].get<std::string>();
                else if (hint.is_string())
                    name = hint.get<std::string>();
                if (name.rfind("gemini", 0) == 0)
                    return name;
            }
    }
    return default_model;
}

static fastmcpp::Json build_google_request(const fastmcpp::Json& params,
                                           const GoogleGenaiOptions& options)
{
    fastmcpp::Json request = {{"contents", build_google_contents(params)}};
    if (params.contains("systemPrompt") && params["systemPrompt"].is_string())
        request["systemInstruction"] = {
            {"role", "user"},
            {"parts", fastmcpp::Json::array({{{"text", params["systemPrompt"]}}})}};
    fastmcpp::Json generation = fastmcpp::Json::object();
    if (params.contains("temperature") && params["temperature"].is_number())
        generation["temperature"] = params["temperature"];
    if (params.contains("maxTokens") && params["maxTokens"].is_number_integer())
        generation["maxOutputTokens"] = params["maxTokens"];
    if (params.contains("stopSequences") && params["stopSequences"].is_array())
        generation["stopSequences"] = params["stopSequences"];
    if (options.thinking_budget)
        generation["thinkingConfig"] = {{"thinkingBudget", *options.thinking_budget}};
    if (!generation.empty())
        request["generationConfig"] = generation;
    if (params.contains("tools") && params["tools"].is_array() && !params["tools"].empty())
    {
        fastmcpp::Json tools = fastmcpp::Json::array();
        for (const auto& tool : params["tools"])
        {
            fastmcpp::Json schema = tool.contains("inputSchema") && tool["inputSchema"].is_object()
                                        ? tool["inputSchema"]
                                        : fastmcpp::Json::object();
            prune_titles(schema, true);
            tools.push_back(
                {{"functionDeclarations",
                  fastmcpp::Json::array({{{"name", tool.value("name", "")},
                                          {"description", tool.contains("description") &&
                                                                  tool["description"].is_string()
                                                              ? tool["description"]
                                                              : fastmcpp::Json("")},
                                          {"parametersJsonSchema", schema}}})}});
        }
        request["tools"] = tools;
        std::string mode = "AUTO";
        if (params.contains("toolChoice") && params["toolChoice"].is_object())
        {
            const std::string choice = params["toolChoice"].value("mode", "");
            if (choice == "required")
                mode = "ANY";
            else if (choice == "none")
                mode = "NONE";
        }
        request["toolConfig"] = {{"functionCallingConfig", {{"mode", mode}}}};
    }
    return request;
}

static std::string google_stop_reason(const fastmcpp::Json& candidate)
{
    return candidate.value("finishReason", "") == "MAX_TOKENS" ? "maxTokens" : "endTurn";
}

static std::string random_hex8()
{
    static thread_local std::mt19937 rng{std::random_device{}()};
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 8; ++i)
        out.push_back(digits[rng() % 16]);
    return out;
}

static fastmcpp::Json google_result(const fastmcpp::Json& response, const std::string& model,
                                    bool with_tools)
{
    if (!response.is_object() || !response.contains("candidates") ||
        !response["candidates"].is_array() || response["candidates"].empty() ||
        !response["candidates"][0].is_object())
        throw std::runtime_error("No candidate in response from completion.");
    const auto& candidate = response["candidates"][0];
    fastmcpp::Json parts = fastmcpp::Json::array();
    if (candidate.contains("content") && candidate["content"].is_object() &&
        candidate["content"].contains("parts") && candidate["content"]["parts"].is_array())
        parts = candidate["content"]["parts"];
    const std::string finish = candidate.value("finishReason", "");

    if (!with_tools)
    {
        std::string text;
        bool any_text = false;
        bool all_thoughts = !parts.empty();
        for (const auto& part : parts)
        {
            const bool thought = part.value("thought", false);
            all_thoughts = all_thoughts && thought;
            if (!thought && part.contains("text") && part["text"].is_string())
            {
                text += part["text"].get<std::string>();
                any_text = true;
            }
        }
        if (!any_text || text.empty())
            throw std::runtime_error(
                all_thoughts
                    ? "Model returned only thinking/reasoning content with no response text."
                    : "No content in response (finish_reason=" + finish + ")");
        return fastmcpp::Json{{"role", "assistant"},
                              {"model", model},
                              {"stopReason", google_stop_reason(candidate)},
                              {"content", {{"type", "text"}, {"text", text}}}};
    }

    fastmcpp::Json content = fastmcpp::Json::array();
    bool has_calls = false;
    for (const auto& part : parts)
    {
        if (part.contains("text") && part["text"].is_string() &&
            !part["text"].get<std::string>().empty() && !part.value("thought", false))
            content.push_back({{"type", "text"}, {"text", part["text"]}});
        else if (part.contains("functionCall") && part["functionCall"].is_object())
        {
            has_calls = true;
            const auto& call = part["functionCall"];
            std::string name = call.value("name", "");
            if (name.empty())
                name = "unknown";
            content.push_back({{"type", "tool_use"},
                               {"id", name + "_" + random_hex8()},
                               {"name", name},
                               {"input", call.contains("args") && call["args"].is_object()
                                             ? call["args"]
                                             : fastmcpp::Json::object()}});
        }
    }
    if (content.empty())
        throw std::runtime_error("No content in response from completion (finish_reason=" +
                                 (finish.empty() ? std::string("unknown") : finish) + ")");
    return fastmcpp::Json{
        {"role", "assistant"},
        {"model", model},
        {"stopReason", has_calls ? std::string("toolUse") : google_stop_reason(candidate)},
        {"content", content}};
}

} // namespace

std::function<fastmcpp::Json(const fastmcpp::Json&)>
create_google_genai_sampling_callback(GoogleGenaiOptions options)
{
#ifndef FASTMCPP_HAS_CURL
    (void)options;
    return [](const fastmcpp::Json&) -> fastmcpp::Json
    {
        throw std::runtime_error(
            "fastmcpp built without libcurl; Google GenAI sampling handler unavailable");
    };
#else
    return [options = std::move(options)](const fastmcpp::Json& params) -> fastmcpp::Json
    {
        GoogleGenaiOptions opts = options;
        if (!opts.api_key)
            opts.api_key = get_env(opts.api_key_env);
        if (!opts.api_key)
            opts.api_key = get_env("GOOGLE_API_KEY");

        const std::string model = google_model(params, opts.default_model);
        const std::string url = join_url(opts.base_url, "/" + opts.api_version + "/models/" +
                                                            model + ":generateContent");
        const fastmcpp::Json request = build_google_request(params, opts);

        std::vector<std::string> headers;
        headers.push_back("Content-Type: application/json");
        if (opts.api_key && !opts.api_key->empty())
            headers.push_back("x-goog-api-key: " + *opts.api_key);

        CurlResponse r = curl_post_json(url, headers, request.dump(), opts.timeout_ms);
        if (r.status_code >= 400)
            throw std::runtime_error("Google GenAI request failed HTTP " +
                                     std::to_string(r.status_code) + ": " + r.body);
        const bool with_tools =
            params.contains("tools") && params["tools"].is_array() && !params["tools"].empty();
        return google_result(fastmcpp::Json::parse(r.body), model, with_tools);
    };
#endif
}

std::function<fastmcpp::Json(const fastmcpp::Json&)>
create_openai_compatible_sampling_callback(OpenAICompatibleOptions options)
{
#ifndef FASTMCPP_HAS_CURL
    (void)options;
    return [](const fastmcpp::Json&) -> fastmcpp::Json
    {
        throw std::runtime_error(
            "fastmcpp built without libcurl; OpenAI sampling handler unavailable");
    };
#else
    return [options = std::move(options)](const fastmcpp::Json& params) -> fastmcpp::Json
    {
        OpenAICompatibleOptions opts = options;
        if (!opts.api_key)
            opts.api_key = get_env(opts.api_key_env);

        const std::string model = select_model_from_preferences(params, opts.default_model);
        const std::string url = join_url(opts.base_url, opts.endpoint_path);

        fastmcpp::Json request = fastmcpp::Json::object();
        request["model"] = model;
        request["messages"] = build_openai_messages(params);

        if (params.contains("temperature") && params["temperature"].is_number())
            request["temperature"] = params["temperature"];
        if (params.contains("maxTokens") && params["maxTokens"].is_number_integer())
            request["max_completion_tokens"] = params["maxTokens"];
        if (params.contains("stopSequences") && params["stopSequences"].is_array())
            request["stop"] = params["stopSequences"];

        if (params.contains("tools") && params["tools"].is_array())
        {
            request["tools"] = convert_mcp_tools_to_openai(params["tools"]);
            if (params.contains("toolChoice"))
            {
                fastmcpp::Json tc = convert_mcp_tool_choice_to_openai(params["toolChoice"]);
                if (!tc.is_null())
                    request["tool_choice"] = tc;
            }
        }

        std::vector<std::string> headers;
        headers.push_back("Content-Type: application/json");
        if (opts.api_key && !opts.api_key->empty())
            headers.push_back("Authorization: Bearer " + *opts.api_key);
        if (opts.organization)
            headers.push_back("OpenAI-Organization: " + *opts.organization);
        if (opts.project)
            headers.push_back("OpenAI-Project: " + *opts.project);

        CurlResponse r = curl_post_json(url, headers, request.dump(), opts.timeout_ms);
        if (r.status_code >= 400)
            throw std::runtime_error("OpenAI request failed HTTP " + std::to_string(r.status_code) +
                                     ": " + r.body);

        fastmcpp::Json response = fastmcpp::Json::parse(r.body);
        return openai_response_to_mcp_result(response, model);
    };
#endif
}

std::function<fastmcpp::Json(const fastmcpp::Json&)>
create_anthropic_sampling_callback(AnthropicOptions options)
{
#ifndef FASTMCPP_HAS_CURL
    (void)options;
    return [](const fastmcpp::Json&) -> fastmcpp::Json
    {
        throw std::runtime_error(
            "fastmcpp built without libcurl; Anthropic sampling handler unavailable");
    };
#else
    return [options = std::move(options)](const fastmcpp::Json& params) -> fastmcpp::Json
    {
        AnthropicOptions opts = options;
        if (!opts.api_key)
            opts.api_key = get_env(opts.api_key_env);

        const std::string model = select_model_from_preferences(params, opts.default_model);
        const std::string url = join_url(opts.base_url, opts.endpoint_path);

        fastmcpp::Json request = fastmcpp::Json::object();
        request["model"] = model;
        request["max_tokens"] =
            params.contains("maxTokens") && params["maxTokens"].is_number_integer()
                ? params["maxTokens"]
                : fastmcpp::Json(512);
        request["messages"] = build_anthropic_messages(params);

        if (params.contains("systemPrompt") && params["systemPrompt"].is_string())
            request["system"] = params["systemPrompt"];
        if (params.contains("temperature") && params["temperature"].is_number())
            request["temperature"] = params["temperature"];
        if (params.contains("stopSequences") && params["stopSequences"].is_array())
            request["stop_sequences"] = params["stopSequences"];

        if (params.contains("tools") && params["tools"].is_array())
        {
            request["tools"] = convert_mcp_tools_to_anthropic(params["tools"]);
            if (params.contains("toolChoice"))
            {
                fastmcpp::Json tc = convert_mcp_tool_choice_to_anthropic(params["toolChoice"]);
                if (!tc.is_null() && !tc.empty())
                    request["tool_choice"] = tc;
            }
        }

        std::vector<std::string> headers;
        headers.push_back("Content-Type: application/json");
        headers.push_back("anthropic-version: " + opts.anthropic_version);
        if (opts.api_key && !opts.api_key->empty())
            headers.push_back("x-api-key: " + *opts.api_key);

        CurlResponse r = curl_post_json(url, headers, request.dump(), opts.timeout_ms);
        if (r.status_code >= 400)
            throw std::runtime_error("Anthropic request failed HTTP " +
                                     std::to_string(r.status_code) + ": " + r.body);

        fastmcpp::Json response = fastmcpp::Json::parse(r.body);
        return anthropic_response_to_mcp_result(response, model);
    };
#endif
}

namespace detail
{
fastmcpp::Json build_openai_messages_for_test(const fastmcpp::Json& params)
{
    return build_openai_messages(params);
}

fastmcpp::Json build_anthropic_messages_for_test(const fastmcpp::Json& params)
{
    return build_anthropic_messages(params);
}

fastmcpp::Json build_google_genai_request_for_test(const fastmcpp::Json& params,
                                                   const GoogleGenaiOptions& options)
{
    return build_google_request(params, options);
}

fastmcpp::Json google_genai_result_for_test(const fastmcpp::Json& response,
                                            const std::string& model, bool with_tools)
{
    return google_result(response, model, with_tools);
}
} // namespace detail

} // namespace fastmcpp::client::sampling::handlers
