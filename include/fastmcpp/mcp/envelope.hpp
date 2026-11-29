#pragma once
/// @file envelope.hpp
/// @brief The 2026-07-28 per-request envelope and its validation ladder.
/// @details On the sessionless protocol there is no `initialize`: every request
///          carries its protocol version and client capabilities in
///          `params._meta`, and HTTP mirrors a few body fields as headers. This
///          module classifies one inbound request the way the MCP Python SDK
///          does, with the same error codes and messages, so a client gets the
///          same answer from either implementation.

#include "fastmcpp/types.hpp"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace fastmcpp::mcp
{

inline constexpr const char* kProtocolVersionMetaKey = "io.modelcontextprotocol/protocolVersion";
inline constexpr const char* kClientInfoMetaKey = "io.modelcontextprotocol/clientInfo";
inline constexpr const char* kClientCapabilitiesMetaKey =
    "io.modelcontextprotocol/clientCapabilities";
inline constexpr const char* kLogLevelMetaKey = "io.modelcontextprotocol/logLevel";
inline constexpr const char* kServerInfoMetaKey = "io.modelcontextprotocol/serverInfo";

inline constexpr const char* kProtocolVersionHeader = "mcp-protocol-version";
inline constexpr const char* kMethodHeader = "mcp-method";
inline constexpr const char* kNameHeader = "mcp-name";

inline constexpr int kParseError = -32700;
inline constexpr int kInvalidRequest = -32600;
inline constexpr int kMethodNotFound = -32601;
inline constexpr int kInvalidParams = -32602;
inline constexpr int kInternalError = -32603;
inline constexpr int kHeaderMismatch = -32020;
inline constexpr int kMissingRequiredClientCapability = -32021;
inline constexpr int kUnsupportedProtocolVersion = -32022;

/// A modern request whose envelope passed every rung.
struct Envelope
{
    std::string protocol_version;
    Json client_info;         ///< null when the (optional) key is absent
    Json client_capabilities; ///< presence is checked, shape is not
    std::optional<std::string> log_level;
};

/// The first rung that failed, as JSON-RPC error fields.
struct EnvelopeRejection
{
    int code;
    std::string message;
    Json data; ///< null when the rejection carries no data
};

/// HTTP headers keyed by lowercase name.
using HeaderMap = std::map<std::string, std::string>;

/// True when @p params carries the modern envelope's protocol-version key,
/// which is how a stdio connection recognises a sessionless client.
bool has_modern_envelope(const Json& params);

/// Run the validation ladder over one decoded request.
///
/// Pass @p headers for HTTP; omit it for transports without headers (stdio),
/// which skips the header rung.
std::variant<Envelope, EnvelopeRejection> classify_request(const Json& body,
                                                           const HeaderMap* headers = nullptr);

/// The -32022 rejection naming the versions this server serves.
EnvelopeRejection unsupported_protocol_version(const std::string& requested);

/// Inverse of the client's `=?base64?…?=` header wrapping. Returns nullopt for
/// a malformed sentinel so a corrupt header never matches a body value.
std::optional<std::string> decode_header_value(const std::string& value);

/// Wrap @p value in the `=?base64?…?=` sentinel when it would not survive an
/// HTTP field round trip.
std::string encode_header_value(const std::string& value);

/// HTTP status for a JSON-RPC error code on the modern transport; unmapped
/// codes (including -32603) get @p fallback.
int http_status_for_error(int code, int fallback = 200);

// ---------------------------------------------------------------------------
// Mcp-Param-* headers (SEP-2243)
// ---------------------------------------------------------------------------

/// Schema keyword naming the header a property is mirrored into.
inline constexpr const char* kXMcpHeaderKey = "x-mcp-header";
/// Prefix joined to an `x-mcp-header` token to form the header name.
inline constexpr const char* kMcpParamHeaderPrefix = "Mcp-Param-";

/// HTTP header fields in arrival order; a name may repeat.
using HeaderList = std::vector<std::pair<std::string, std::string>>;

/// The chain of `properties` keys from a schema's root to a property.
using PropertyPath = std::vector<std::string>;

/// Each property with an `x-mcp-header` annotation and its token, in the
/// order the schema walk meets them.
using XMcpHeaderMap = std::vector<std::pair<PropertyPath, std::string>>;

/// Why an `x-mcp-header` annotation in @p input_schema is invalid, or nullopt
/// when every annotation is valid (or there is none). An annotation must sit on
/// a property reached from the root through `properties` keys only, name an
/// RFC 9110 token, be on an integer, string or boolean property, and be unique
/// regardless of case.
std::optional<std::string> find_invalid_x_mcp_header(const Json& input_schema);

/// The annotated properties of @p input_schema. Call only on a schema
/// find_invalid_x_mcp_header() accepts.
XMcpHeaderMap x_mcp_header_map(const Json& input_schema);

/// The `Mcp-Param-*` headers a request mirrors from @p arguments: one per
/// mapped property whose value is a string, number or boolean (booleans as
/// `true`/`false`), passed through encode_header_value().
HeaderList mcp_param_headers(const XMcpHeaderMap& header_map, const Json& arguments);

/// Compare a request's `Mcp-Param-*` headers with its body @p arguments; the
/// first disagreement as a -32020 message, else nullopt. A schema
/// find_invalid_x_mcp_header() rejects validates nothing.
std::optional<std::string> validate_mcp_param_headers(const Json& input_schema,
                                                      const Json& arguments,
                                                      const HeaderList& headers);

} // namespace fastmcpp::mcp
