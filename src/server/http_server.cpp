#include "fastmcpp/server/http_server.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/util/http_methods.hpp"
#include "fastmcpp/util/json.hpp"
#include "http_auth_detail.hpp"
#include "http_listeners.hpp"

#include <httplib.h>

namespace fastmcpp::server
{

void HttpServerWrapper::set_custom_routes(std::vector<fastmcpp::CustomRoute> routes)
{
    for (auto& route : routes)
    {
        route.method = fastmcpp::util::http::normalize_custom_route_method(std::move(route.method));
        if (route.path.empty() || route.path.front() != '/')
            throw ValidationError("CustomRoute.path must start with '/' (got '" + route.path +
                                  "')");
        if (!route.handler)
            throw ValidationError("CustomRoute.handler is required");
    }
    custom_routes_ = std::move(routes);
}

HttpServerWrapper::HttpServerWrapper(std::shared_ptr<Server> core, std::string host, int port,
                                     std::string auth_token, std::string cors_origin,
                                     std::unordered_map<std::string, std::string> response_headers)
    : core_(std::move(core)), host_(std::move(host)), requested_port_(port),
      auth_token_(std::move(auth_token)), response_headers_(std::move(response_headers))
{
    if (!cors_origin.empty() &&
        response_headers_.find("Access-Control-Allow-Origin") == response_headers_.end())
        response_headers_["Access-Control-Allow-Origin"] = std::move(cors_origin);
}

HttpServerWrapper::~HttpServerWrapper()
{
    stop();
}

bool HttpServerWrapper::check_auth(const std::string& auth_header) const
{
    // If no auth token configured, allow all requests
    if (auth_token_.empty())
        return true;

    // Check for "Bearer <token>" format
    if (auth_header.find("Bearer ") != 0)
        return false;

    std::string provided_token = auth_header.substr(7); // Skip "Bearer "
    return provided_token == auth_token_;
}

void HttpServerWrapper::apply_additional_response_headers(httplib::Response& res) const
{
    for (const auto& [name, value] : response_headers_)
        res.set_header(name, value);
}

bool HttpServerWrapper::start()
{
    return start_impl(nullptr);
}

bool HttpServerWrapper::start_on_sockets(const std::vector<HttpSocket>& sockets)
{
    return start_impl(&sockets);
}

bool HttpServerWrapper::start_impl(const std::vector<HttpSocket>* sockets)
{
    if (listeners_)
        return false;

    auto prepared = auth::prepare_http_auth(auth_, auth_path_);
    auth_gate_ = prepared.gate;
    auto listeners = std::make_unique<detail::HttpListeners>();
    if (!listeners->start(
            sockets, host_, requested_port_,
            [this, &prepared](httplib::Server& server, const std::string& host)
            { configure(server, host, prepared); }, running_, bound_port_, bound_host_))
        return false;
    listeners_ = std::move(listeners);
    return true;
}

void HttpServerWrapper::configure(httplib::Server& server, const std::string& host,
                                  const auth::HttpAuth& prepared)
{
    const auto reject =
        install_host_origin_guard(server, HostOriginGuard(host_origin_guard_options_), host);

    // Security: Set payload and timeout limits to prevent DoS
    server.set_payload_max_length(max_request_body_size_);
    server.set_read_timeout(30, 0);
    server.set_write_timeout(30, 0);

    if (auth_)
    {
        detail::register_auth_routes(server, prepared.routes, reject, [this](httplib::Response& res)
                                     { apply_additional_response_headers(res); });
    }

    // Handle OPTIONS for CORS preflight on all routes
    server.Options(R"(/(.*))",
                   [this](const httplib::Request&, httplib::Response& res)
                   {
                       res.set_header("Access-Control-Allow-Methods",
                                      "GET, POST, PUT, DELETE, PATCH, OPTIONS");
                       res.set_header("Access-Control-Allow-Headers",
                                      "Content-Type, Authorization, Mcp-Session-Id");
                       apply_additional_response_headers(res);
                       res.status = 204;
                   });

    auto authorize_or_401 = [this](const httplib::Request& req, httplib::Response& res) -> bool
    {
        if (auth_gate_)
        {
            auto admitted = detail::authenticate_request(auth_gate_, req, res);
            if (!admitted)
            {
                apply_additional_response_headers(res);
                return false;
            }
        }
        if (auth_token_.empty())
            return true;

        auto auth_it = req.headers.find("Authorization");
        if (auth_it != req.headers.end() && check_auth(auth_it->second))
            return true;

        apply_additional_response_headers(res);
        res.status = 401;
        res.set_content("{\"error\":\"Unauthorized\"}", "application/json");
        return false;
    };

    // Register user-supplied custom routes BEFORE the catch-all so they
    // shadow JSON-RPC dispatch on those paths (routes from mounted children
    // are included, see FastMCP::all_custom_routes()).
    for (const auto& route : custom_routes_)
    {
        if (!route.handler)
            continue;
        auto handler = [this, route, authorize_or_401, reject](const httplib::Request& req,
                                                               httplib::Response& res)
        {
            // Requests carrying a body reach here still guarded: the pre-routing
            // handler cannot reject them without leaving the body unread. See
            // host_origin_guard.hpp.
            if (reject(req, res))
                return;

            if (!authorize_or_401(req, res))
                return;

            apply_additional_response_headers(res);
            fastmcpp::CustomRouteRequest cr;
            cr.method = req.method;
            cr.path = req.path;
            cr.body = req.body;
            cr.target = req.target;
            cr.query_params = req.params;
            for (const auto& [k, v] : req.headers)
                cr.headers[k] = v;
            try
            {
                auto out = route.handler(cr);
                res.status = out.status;
                for (const auto& [k, v] : out.headers)
                    res.set_header(k, v);
                for (const auto& c : out.set_cookies)
                    res.set_header("Set-Cookie", c);
                res.set_content(out.body, out.content_type);
            }
            catch (const std::exception& e)
            {
                res.status = 500;
                res.set_content(std::string("{\"error\":\"") + e.what() + "\"}",
                                "application/json");
            }
        };

        if (route.method == "GET")
            server.Get(route.path, handler);
        else if (route.method == "POST")
            server.Post(route.path, handler);
        else if (route.method == "PUT")
            server.Put(route.path, handler);
        else if (route.method == "DELETE")
            server.Delete(route.path, handler);
        else if (route.method == "PATCH")
            server.Patch(route.path, handler);
    }

    // Generic POST: /<route>
    server.Post(
        R"(/(.*))",
        [this, authorize_or_401, reject](const httplib::Request& req, httplib::Response& res)
        {
            // Requests carrying a body reach here still guarded: the pre-routing
            // handler cannot reject them without leaving the body unread. See
            // host_origin_guard.hpp.
            if (reject(req, res))
                return;

            if (!authorize_or_401(req, res))
                return;

            apply_additional_response_headers(res);

            try
            {
                auto route = req.matches[1].str();
                auto payload = fastmcpp::util::json::parse(req.body);
                auto out = core_->handle(route, payload);
                res.set_content(out.dump(), "application/json");
                res.status = 200;
            }
            catch (const fastmcpp::NotFoundError& e)
            {
                res.status = 404;
                res.set_content(std::string("{\"error\":\"") + e.what() + "\"}",
                                "application/json");
            }
            catch (const std::exception& e)
            {
                res.status = 500;
                res.set_content(std::string("{\"error\":\"") + e.what() + "\"}",
                                "application/json");
            }
        });
}

void HttpServerWrapper::stop()
{
    // Always attempt a graceful shutdown; safe to call multiple times
    listeners_.reset();
    bound_host_.clear();
    running_ = false;

    bound_port_.store(0); // Reset the bound port's value.
}

} // namespace fastmcpp::server
