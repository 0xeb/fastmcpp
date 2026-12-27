#pragma once

#include <cstdint>

namespace fastmcpp::server
{
/// Native TCP socket handle (SOCKET on Windows, a descriptor on POSIX).
#ifdef _WIN32
using HttpSocket = std::uintptr_t;
#else
using HttpSocket = int;
#endif

namespace detail
{
class HttpListeners;
}
} // namespace fastmcpp::server
