#include "fastmcpp/server/request_scope.hpp"

#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/telemetry.hpp"
#include "fastmcpp/util/crypto.hpp"

namespace fastmcpp::server
{

namespace
{
thread_local std::shared_ptr<const RequestScope> t_scope;

std::string hex(const std::array<std::uint8_t, 32>& digest)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (auto b : digest)
    {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0f]);
    }
    return out;
}
} // namespace

RequestScopeGuard::RequestScopeGuard(std::shared_ptr<const RequestScope> scope)
    : previous_(std::move(t_scope))
{
    t_scope = std::move(scope);
}

RequestScopeGuard::~RequestScopeGuard()
{
    t_scope = std::move(previous_);
}

std::shared_ptr<const RequestScope> current_request_scope()
{
    return t_scope;
}

std::optional<std::string> session_scope_key(const RequestScope& scope)
{
    if (!scope.modern)
    {
        if (scope.session_id && !scope.session_id->empty())
            return scope.session_id;
        // stdio carries no session id: the connection is the process's one client.
        if (scope.transport == std::optional<std::string>("stdio"))
            return std::string("process");
        return std::nullopt;
    }
    if (auto principal = current_principal())
        return "user:" + hex(util::crypto::sha256(*principal));
    const auto transport = telemetry::current_network_transport();
    if (transport && transport->transport == "tcp")
        return std::nullopt;
    return std::string("process");
}

} // namespace fastmcpp::server
