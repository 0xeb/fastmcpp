#pragma once

#include "fastmcpp/providers/provider.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::providers
{

class OpenAPIProvider : public Provider
{
  public:
    struct Options
    {
        bool validate_output = true;
        std::map<std::string, std::string> mcp_names; // operationId -> component name
        bool allow_path_slashes = false;
        std::map<std::string, std::string> cookies;
    };

    explicit OpenAPIProvider(Json openapi_spec, std::optional<std::string> base_url = std::nullopt);
    OpenAPIProvider(Json openapi_spec, std::optional<std::string> base_url, Options options);

    static OpenAPIProvider from_file(const std::string& file_path,
                                     std::optional<std::string> base_url = std::nullopt);
    static OpenAPIProvider from_file(const std::string& file_path,
                                     std::optional<std::string> base_url, Options options);

    std::vector<tools::Tool> list_tools() const override;
    std::optional<tools::Tool> get_tool(const std::string& name) const override;

  private:
    // Per-parameter OpenAPI serialization overrides.
    // Absent style => "form"; absent explode => true (the OpenAPI query defaults).
    struct ParameterMeta
    {
        std::string style;           // "form" | "spaceDelimited" | "pipeDelimited"
        std::optional<bool> explode; // nullopt => default (true)
    };

    struct RouteDefinition
    {
        std::string tool_name;
        std::string method;
        std::string path;
        Json input_schema;
        Json output_schema;
        std::vector<std::string> path_params;
        std::vector<std::string> query_params;
        std::vector<std::string> cookie_params;
        std::vector<std::string> header_params;
        std::map<std::string, ParameterMeta> cookie_param_meta;
        std::map<std::string, std::string> body_arg_names;
        bool extra_body_properties = false;
        bool required_object_body = false;
        Json body_schema;
        std::map<std::string, ParameterMeta> query_param_meta; // query name -> style/explode
        std::map<std::string, bool> path_param_explode;        // path name -> explode
        std::map<std::string, std::string> path_param_style;   // path name -> label|matrix
        // "location:name" -> tool argument name, for parameters renamed to
        // `name__location` because they collide with the body or each other.
        std::map<std::string, std::string> param_arg_names;
        // multipart/form-data per-property `encoding` objects
        Json multipart_encoding = Json::object();
        bool has_json_body{false};
        bool has_multipart_body{false};
        std::string request_content_type{"application/json"};
        std::optional<std::string> description;
    };

    static std::string slugify(const std::string& text);
    static std::string normalize_method(const std::string& method);

    struct CookieJar;
    static Json invoke_route(const RouteDefinition& route, const Json& arguments,
                             const std::string& base_url, const Options& options, CookieJar& jar);
    std::vector<RouteDefinition> parse_routes() const;

    Json openapi_spec_;
    std::string base_url_;
    std::optional<std::string> spec_version_;
    Options options_;
    std::vector<RouteDefinition> routes_;
    std::vector<tools::Tool> tools_;
};

} // namespace fastmcpp::providers
