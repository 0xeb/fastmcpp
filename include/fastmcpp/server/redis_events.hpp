#pragma once

#include "fastmcpp/server/events.hpp"

namespace fastmcpp::server
{

/// A Redis stream for each emitted event type. Use the same name and Redis
/// database on each replica to share event cursors, source positions and leases.
/// Redis persistence and retention settings determine how long data survives.
///
/// @code
/// EventsExtension::Options opts;
/// opts.log = std::make_shared<RedisEventLog>("redis://localhost:6379/0");
/// app.add_extension(std::make_shared<EventsExtension>(opts));
/// @endcode
class RedisEventLog final : public EventLog, public SourceLog
{
  public:
    /// An application-owned Redis client may supply this command executor.
    /// Arguments are binary-safe strings. Return a RESP2 reply as JSON (null,
    /// integer, string, nested arrays), or maps for RESP3. Throw on errors.
    /// The second argument is the requested block time in addition to normal
    /// network timeouts. Concurrent reads must not block writers.
    using Command = std::function<Json(const std::vector<std::string>&, std::chrono::milliseconds)>;

    /// Accepts redis:// or rediss:// URLs with optional user, password and
    /// database. Requires a libcurl build (FASTMCPP_ENABLE_REDIS or another
    /// libcurl feature). No network access occurs until the first operation.
    explicit RedisEventLog(const std::string& url, std::string name = "fastmcp-events",
                           std::size_t max_events = 10000);
    /// Works with an existing client even in builds without libcurl.
    explicit RedisEventLog(Command execute, std::string name = "fastmcp-events",
                           std::size_t max_events = 10000);

    std::string head(const std::string& name) override;
    void append(const std::string& name, const Event& event) override;
    LogRead read(const std::string& name, const std::string& cursor, std::size_t count) override;
    bool wait(const std::string& name, const std::optional<std::string>& cursor,
              std::chrono::milliseconds timeout) override;
    std::optional<std::string> source_position(const std::string& name) override;
    void save_source_position(const std::string& name, const std::string& position) override;
    bool hold_source(const std::string& name, const std::string& holder,
                     std::chrono::milliseconds lease) override;

    std::size_t max_events() const
    {
        return max_events_;
    }

  private:
    Json stream_info(const std::string& key) const;

    Command execute_;
    std::string prefix_;
    std::size_t max_events_;
};

} // namespace fastmcpp::server
