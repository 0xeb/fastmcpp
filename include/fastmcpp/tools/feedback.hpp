#pragma once

#include "fastmcpp/tools/tool.hpp"

namespace fastmcpp::tools
{

struct FeedbackReport
{
    std::string task;
    std::string description;
    std::optional<std::string> tool_name;
    std::optional<std::string> suggestion;
};

/// Deliver feedback to the application's handler. Handler errors propagate to the caller.
inline Tool create_feedback_tool(std::function<void(const FeedbackReport&)> handler)
{
    if (!handler)
        throw std::invalid_argument("A feedback handler is required");
    Json schema = Json::parse(R"({
        "type":"object", "additionalProperties":false,
        "properties":{
            "task":{"type":"string","description":"What you were trying to accomplish."},
            "description":{"type":"string","description":"What you tried, what happened, and how it affected the task."},
            "tool_name":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null,"description":"The relevant tool, if one exists."},
            "suggestion":{"anyOf":[{"type":"string"},{"type":"null"}],"default":null,"description":"A change that would have helped, if known."}
        },
        "required":["task","description"]
    })");
    Tool tool("submit_feedback", std::move(schema), Json(),
              [handler = std::move(handler)](const Json& args) -> Json
              {
                  FeedbackReport report;
                  report.task = args.at("task").get<std::string>();
                  report.description = args.at("description").get<std::string>();
                  if (args.contains("tool_name") && !args["tool_name"].is_null())
                      report.tool_name = args["tool_name"].get<std::string>();
                  if (args.contains("suggestion") && !args["suggestion"].is_null())
                      report.suggestion = args["suggestion"].get<std::string>();
                  handler(report);
                  return "Feedback received.";
              });
    tool.set_description("Report a missing capability, unexpected behavior, or workaround to the "
                         "server maintainer. Submit once per task when you have specific feedback. "
                         "Omit credentials and personal details.");
    tool.set_annotations({{"readOnlyHint", false}, {"destructiveHint", false}});
    return tool;
}

} // namespace fastmcpp::tools
