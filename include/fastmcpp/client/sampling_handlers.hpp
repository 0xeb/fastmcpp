#pragma once

#include "fastmcpp/types.hpp"

#include <functional>
#include <optional>
#include <string>

namespace fastmcpp::client::sampling::handlers
{

struct OpenAICompatibleOptions
{
    std::string base_url = "https://api.openai.com";
    std::string endpoint_path = "/v1/chat/completions";

    std::optional<std::string> api_key;
    std::string api_key_env = "OPENAI_API_KEY";

    std::string default_model = "gpt-4o-mini";
    std::optional<std::string> organization;
    std::optional<std::string> project;

    int timeout_ms = 60000;
};

/// Create a sampling/createMessage callback that calls an OpenAI-compatible
/// chat completions endpoint and returns MCP CreateMessageResult(+WithTools).
std::function<fastmcpp::Json(const fastmcpp::Json&)>
create_openai_compatible_sampling_callback(OpenAICompatibleOptions options);

struct AnthropicOptions
{
    std::string base_url = "https://api.anthropic.com";
    std::string endpoint_path = "/v1/messages";

    std::optional<std::string> api_key;
    std::string api_key_env = "ANTHROPIC_API_KEY";

    std::string default_model = "claude-sonnet-4-6";
    std::string anthropic_version = "2023-06-01";

    int timeout_ms = 60000;
};

/// Create a sampling/createMessage callback that calls the Anthropic Messages
/// API and returns MCP CreateMessageResult(+WithTools).
std::function<fastmcpp::Json(const fastmcpp::Json&)>
create_anthropic_sampling_callback(AnthropicOptions options);

struct GoogleGenaiOptions
{
    std::string base_url = "https://generativelanguage.googleapis.com";
    std::string api_version = "v1beta";

    std::optional<std::string> api_key;
    /// Read when api_key is unset; GOOGLE_API_KEY is tried second.
    std::string api_key_env = "GEMINI_API_KEY";

    std::string default_model = "gemini-2.0-flash";
    /// Thinking token budget (generationConfig.thinkingConfig).
    std::optional<int> thinking_budget;

    int timeout_ms = 60000;
};

/// Create a sampling/createMessage callback that calls the Gemini API
/// (`models/<model>:generateContent`) and returns MCP
/// CreateMessageResult(+WithTools). A model preference hint starting with
/// "gemini" picks the model.
std::function<fastmcpp::Json(const fastmcpp::Json&)>
create_google_genai_sampling_callback(GoogleGenaiOptions options);

namespace detail
{
/// Convert MCP sampling `params` into the provider `messages` array. Exposed for
/// unit testing the wire encoding (incl. image/audio) independently of the
/// HTTP transport. Throws on unsupported content (assistant-multimodal, bad MIME,
/// unknown block types) exactly as the live handlers do.
fastmcpp::Json build_openai_messages_for_test(const fastmcpp::Json& params);
fastmcpp::Json build_anthropic_messages_for_test(const fastmcpp::Json& params);
/// The generateContent request body (without the model) for @p params.
fastmcpp::Json build_google_genai_request_for_test(const fastmcpp::Json& params,
                                                   const GoogleGenaiOptions& options);
/// The MCP result for a generateContent @p response.
fastmcpp::Json google_genai_result_for_test(const fastmcpp::Json& response,
                                            const std::string& model, bool with_tools);
} // namespace detail

} // namespace fastmcpp::client::sampling::handlers
