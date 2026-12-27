#pragma once
/// @file request_notifications.hpp
/// @brief Notifications sent while a request is being served (log messages,
///        progress), delivered on that request's own response stream.

#include "fastmcpp/types.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace fastmcpp::server
{

/// Where this thread's request sends its notifications, and which
/// `notifications/message` levels it accepts.
struct RequestNotifier
{
    std::function<void(const Json& notification)> send;
    /// Lowest log level delivered: nullopt delivers every level (the handshake
    /// era, where logging/setLevel governs); "none" delivers no log message
    /// (a 2026-07-28 request that did not opt in with
    /// `_meta["io.modelcontextprotocol/logLevel"]`).
    std::optional<std::string> min_log_level;
    /// Ends the request's response stream early (resumable streams only).
    std::function<void()> close_stream;
    /// Shared with a tool's timeout worker, if any.
    std::shared_ptr<const std::atomic_bool> cancellation;
};

/// Installs @p notifier for the request this thread is serving, restoring the
/// previous one when destroyed.
class RequestNotifierScope
{
  public:
    explicit RequestNotifierScope(std::shared_ptr<const RequestNotifier> notifier);
    ~RequestNotifierScope();
    RequestNotifierScope(const RequestNotifierScope&) = delete;
    RequestNotifierScope& operator=(const RequestNotifierScope&) = delete;

  private:
    std::shared_ptr<const RequestNotifier> previous_;
};

/// The notifier of the request this thread is serving, to re-install on a
/// worker thread.
std::shared_ptr<const RequestNotifier> current_request_notifier();

/// True when the caller abandoned this in-flight tools/call or its transport
/// is shutting down. Long-running synchronous tools should poll at safe points
/// and return promptly. Cancellation never forcibly terminates a C++ thread.
bool cancel_requested() noexcept;

/// The lowest log level a request's `_meta` opts in to on the 2026-07-28
/// era: its `io.modelcontextprotocol/logLevel`, or "none".
std::string requested_log_level(const Json& params);

/// Whether a `notifications/message` at @p level (debug … emergency) may go
/// to @p notifier's client.
bool log_level_allowed(const RequestNotifier& notifier, const std::string& level);

/// Close the current request's response stream so the client resumes it.
/// False when the request's stream cannot be resumed.
bool close_request_stream();

/// Send @p notification on the current request's stream. False when no
/// request on this thread can carry notifications.
bool send_request_notification(const Json& notification);

} // namespace fastmcpp::server
