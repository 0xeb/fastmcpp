#pragma once

#include "fastmcpp/server/redis_events.hpp"

namespace fastmcpp::server::event_detail
{
RedisEventLog::Command redis_command(const std::string& url);
}
