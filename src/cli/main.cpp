#include "../internal/pyjson.hpp"
#include "fastmcpp/app.hpp"
#include "fastmcpp/client/client.hpp"
#include "fastmcpp/client/events.hpp"
#include "fastmcpp/client/transports.hpp"
#include "fastmcpp/mcp/handler.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/server/cimd.hpp"
#include "fastmcpp/server/server.hpp"
#include "fastmcpp/version.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
#include <windows.h>
#include <shellapi.h>
#include "../internal/process.hpp"
// clang-format on
#else
#include <unistd.h>
#endif

namespace
{

struct Connection
{
    enum class Kind
    {
        Http,
        StreamableHttp,
        Stdio,
    };

    Kind kind = Kind::Http;
    std::string url_or_command;
    std::string mcp_path = "/mcp";
    std::vector<std::string> stdio_args;
    bool stdio_keep_alive = true;
    std::vector<std::pair<std::string, std::string>> headers;
};

static void print_connection_options()
{
    std::cout << "Connection options:\n";
    std::cout
        << "  --http <base_url>              HTTP/SSE base URL (e.g. http://127.0.0.1:8000)\n";
    std::cout
        << "  --streamable-http <base_url>   Streamable HTTP base URL (default MCP path: /mcp)\n";
    std::cout << "    --mcp-path <path>            Override MCP path for streamable HTTP\n";
    std::cout << "  --stdio <command>              Spawn an MCP stdio server\n";
    std::cout << "    --stdio-arg <arg>            Repeatable args for --stdio\n";
    std::cout << "    --stdio-one-shot             Spawn a fresh process per request (disables "
                 "keep-alive)\n";
    std::cout << "  --header <KEY=VALUE>           Repeatable header for HTTP/streamable-http\n";
}

static int usage(int exit_code = 1)
{
    std::cout << "fastmcpp " << fastmcpp::VERSION_MAJOR << "." << fastmcpp::VERSION_MINOR << "."
              << fastmcpp::VERSION_PATCH << "\n";
    std::cout << "Usage:\n";
    std::cout << "  fastmcpp --help | --version | version\n";
    std::cout << "  fastmcpp python <FastMCP CLI arguments>  (uses FASTMCPP_PYTHON or python)\n";
    std::cout << "  fastmcpp client sum <a> <b>\n";
    std::cout << "  fastmcpp discover [connection options] [--pretty]\n";
    std::cout << "  fastmcpp list <tools|resources|resource-templates|prompts> [connection "
                 "options] [--pretty]\n";
    std::cout << "  fastmcpp call <tool> [--version <pin>] [--args <json>] [connection options] "
                 "[--pretty]\n";
    std::cout << "  fastmcpp generate-cli <server_spec> [output] [--force] [--timeout <seconds>] "
                 "[--auth <mode>] [--header <KEY=VALUE>] [--no-skill]\n";
    std::cout << "  fastmcpp install "
                 "<stdio|mcp-json|goose|cursor|claude-desktop|claude-code|gemini-cli|codex-cli> "
                 "[server_spec]\n";
    std::cout << "  fastmcpp tasks --help\n";
    std::cout << "  fastmcpp events <list|watch> --help\n";
    std::cout << "  fastmcpp auth cimd <create|validate> --help\n";
    std::cout << "\n";
    print_connection_options();
    return exit_code;
}

static int tasks_usage(int exit_code = 1)
{
    std::cout << "fastmcpp tasks\n";
    std::cout << "Usage:\n";
    std::cout << "  fastmcpp tasks --help\n";
    std::cout << "  fastmcpp tasks demo\n";
    std::cout << "  fastmcpp tasks list    [connection options] [--cursor <c>] [--limit <n>] "
                 "[--pretty]\n";
    std::cout << "  fastmcpp tasks get     <taskId> [connection options] [--pretty]\n";
    std::cout << "  fastmcpp tasks cancel  <taskId> [connection options] [--pretty]\n";
    std::cout << "  fastmcpp tasks result  <taskId> [connection options] [--wait] [--timeout-ms "
                 "<n>] [--pretty]\n";
    std::cout << "\n";
    print_connection_options();
    std::cout << "\n";
    std::cout << "Notes:\n";
    std::cout << "  - Python fastmcp's `tasks` CLI is for Docket (distributed workers/Redis).\n";
    std::cout << "  - fastmcpp provides MCP Tasks protocol client ops (SEP-1686 subset): "
                 "list/get/cancel/result.\n";
    std::cout << "  - Use `fastmcpp tasks demo` for an in-process example (no network required).\n";
    return exit_code;
}

static int install_usage(int exit_code = 1)
{
    std::cout << "fastmcpp install\n";
    std::cout << "Usage:\n";
    std::cout << "  fastmcpp install <target> <server_spec> [--name <server_name>] [--command "
                 "<cmd>] [--arg <arg>] [--with <pkg>] [--with-editable <path>] [--python <ver>] "
                 "[--with-requirements <file>] [--project <dir>] [--env KEY=VALUE] [--env-file "
                 "<path>] [--workspace <dir>] [--copy]\n";
    std::cout << "Targets:\n";
    std::cout << "  stdio            Print stdio launch command\n";
    std::cout << "  mcp-json         Print MCP JSON entry (\"name\": {command,args,env})\n";
    std::cout << "  goose            Print goose install command\n";
    std::cout << "  cursor           Print Cursor deeplink URL\n";
    std::cout << "  claude-desktop   Print config snippet for Claude Desktop\n";
    std::cout << "  claude-code      Print claude-code install command\n";
    std::cout << "  codex-cli        Print Codex CLI install command\n";
    std::cout << "  gemini-cli       Print gemini-cli install command\n";
    return exit_code;
}

static std::vector<std::string> collect_args(int argc, char** argv, int start)
{
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = start; i < argc; ++i)
        args.emplace_back(argv[i]);
    return args;
}

static bool is_flag(const std::string& s)
{
    return !s.empty() && s[0] == '-';
}

static std::optional<std::string> consume_flag_value(std::vector<std::string>& args,
                                                     const std::string& flag)
{
    for (size_t i = 0; i + 1 < args.size(); ++i)
    {
        if (args[i] == flag)
        {
            std::string value = args[i + 1];
            args.erase(args.begin() + static_cast<long long>(i),
                       args.begin() + static_cast<long long>(i) + 2);
            return value;
        }
    }
    return std::nullopt;
}

static bool consume_flag(std::vector<std::string>& args, const std::string& flag)
{
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (args[i] == flag)
        {
            args.erase(args.begin() + static_cast<long long>(i));
            return true;
        }
    }
    return false;
}

static std::vector<std::string> consume_all_flag_values(std::vector<std::string>& args,
                                                        const std::string& flag)
{
    std::vector<std::string> values;
    while (true)
    {
        auto value = consume_flag_value(args, flag);
        if (!value)
            break;
        values.push_back(*value);
    }
    return values;
}

static int parse_int(const std::string& s, int default_value)
{
    try
    {
        size_t pos = 0;
        int v = std::stoi(s, &pos, 10);
        if (pos != s.size())
            return default_value;
        return v;
    }
    catch (...)
    {
        return default_value;
    }
}

static std::optional<Connection> parse_connection(std::vector<std::string>& args)
{
    Connection conn;
    bool saw_any = false;

    if (auto http = consume_flag_value(args, "--http"))
    {
        conn.kind = Connection::Kind::Http;
        conn.url_or_command = *http;
        saw_any = true;
    }
    if (auto streamable = consume_flag_value(args, "--streamable-http"))
    {
        conn.kind = Connection::Kind::StreamableHttp;
        conn.url_or_command = *streamable;
        saw_any = true;
    }
    if (auto mcp_path = consume_flag_value(args, "--mcp-path"))
        conn.mcp_path = *mcp_path;
    if (auto stdio = consume_flag_value(args, "--stdio"))
    {
        conn.kind = Connection::Kind::Stdio;
        conn.url_or_command = *stdio;
        saw_any = true;
    }
    if (consume_flag(args, "--stdio-one-shot"))
        conn.stdio_keep_alive = false;

    while (true)
    {
        auto arg = consume_flag_value(args, "--stdio-arg");
        if (!arg)
            break;
        conn.stdio_args.push_back(*arg);
    }

    while (true)
    {
        auto hdr = consume_flag_value(args, "--header");
        if (!hdr)
            break;
        auto pos = hdr->find('=');
        if (pos == std::string::npos || pos == 0)
            continue;
        conn.headers.emplace_back(hdr->substr(0, pos), hdr->substr(pos + 1));
    }

    if (!saw_any)
        return std::nullopt;
    return conn;
}

static std::vector<std::string> connection_to_cli_args(const Connection& conn)
{
    std::vector<std::string> out;
    switch (conn.kind)
    {
    case Connection::Kind::Http:
        out = {"--http", conn.url_or_command};
        break;
    case Connection::Kind::StreamableHttp:
        out = {"--streamable-http", conn.url_or_command};
        if (conn.mcp_path != "/mcp")
        {
            out.push_back("--mcp-path");
            out.push_back(conn.mcp_path);
        }
        break;
    case Connection::Kind::Stdio:
        out = {"--stdio", conn.url_or_command};
        for (const auto& arg : conn.stdio_args)
        {
            out.push_back("--stdio-arg");
            out.push_back(arg);
        }
        if (!conn.stdio_keep_alive)
            out.push_back("--stdio-one-shot");
        break;
    }
    for (const auto& [key, value] : conn.headers)
    {
        out.push_back("--header");
        out.push_back(key + "=" + value);
    }
    return out;
}

static fastmcpp::client::Client make_client_from_connection(const Connection& conn)
{
    std::unordered_map<std::string, std::string> headers;
    for (const auto& [key, value] : conn.headers)
        headers[key] = value;

    using namespace fastmcpp::client;
    switch (conn.kind)
    {
    case Connection::Kind::Http:
        return Client(std::make_unique<HttpTransport>(conn.url_or_command,
                                                      std::chrono::seconds(300), headers));
    case Connection::Kind::StreamableHttp:
        return Client(
            std::make_unique<StreamableHttpTransport>(conn.url_or_command, conn.mcp_path, headers));
    case Connection::Kind::Stdio:
        return Client(std::make_unique<StdioTransport>(conn.url_or_command, conn.stdio_args,
                                                       std::nullopt, conn.stdio_keep_alive));
    }
    throw std::runtime_error("Unsupported transport kind");
}

static fastmcpp::Json default_initialize_params()
{
    return fastmcpp::Json{
        {"protocolVersion", fastmcpp::protocol::kDefaultVersion},
        {"capabilities", fastmcpp::Json::object()},
        {"clientInfo",
         fastmcpp::Json{{"name", "fastmcpp-cli"},
                        {"version", std::to_string(fastmcpp::VERSION_MAJOR) + "." +
                                        std::to_string(fastmcpp::VERSION_MINOR) + "." +
                                        std::to_string(fastmcpp::VERSION_PATCH)}}},
    };
}

static fastmcpp::Json initialize_client(fastmcpp::client::Client& client)
{
    return client.call("initialize", default_initialize_params());
}

static std::string reject_unknown_flags(const std::vector<std::string>& rest)
{
    for (const auto& a : rest)
        if (is_flag(a))
            return a;
    return std::string();
}

static void dump_json(const fastmcpp::Json& j, bool pretty)
{
    std::cout << (pretty ? j.dump(2) : j.dump()) << "\n";
}

static int run_tasks_demo()
{
    using namespace fastmcpp;

    FastMCP app("fastmcpp-cli-tasks-demo", "1.0.0");
    Json input_schema = {{"type", "object"},
                         {"properties", Json::object({{"ms", Json{{"type", "number"}}}})}};

    tools::Tool sleep_tool{"sleep_ms", input_schema, Json{{"type", "number"}}, [](const Json& in)
                           {
                               int ms = 50;
                               if (in.contains("ms") && in["ms"].is_number())
                                   ms = static_cast<int>(in["ms"].get<double>());
                               if (ms < 0)
                                   ms = 0;
                               std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                               return Json(ms);
                           }};
    sleep_tool.set_task_support(TaskSupport::Optional);
    app.tools().register_tool(sleep_tool);

    auto handler = mcp::make_mcp_handler(app);
    fastmcpp::client::Client c(
        std::make_unique<fastmcpp::client::InProcessMcpTransport>(std::move(handler)));

    fastmcpp::Json payload = {{"name", "sleep_ms"}, {"arguments", Json{{"ms", 50}}}};
    payload["_meta"] = Json{{"modelcontextprotocol.io/task", Json{{"ttl", 60000}}}};
    fastmcpp::Json call_res = c.call("tools/call", payload);
    std::cout << call_res.dump(2) << "\n";

    if (call_res.contains("_meta") && call_res["_meta"].contains("modelcontextprotocol.io/task"))
    {
        const auto& t = call_res["_meta"]["modelcontextprotocol.io/task"];
        if (t.contains("taskId"))
        {
            std::string task_id = t["taskId"].get<std::string>();
            fastmcpp::Json status = c.call("tasks/get", Json{{"taskId", task_id}});
            std::cout << status.dump(2) << "\n";

            auto start = std::chrono::steady_clock::now();
            while (true)
            {
                status = c.call("tasks/get", Json{{"taskId", task_id}});
                std::string s = status.value("status", "");
                if (s == "completed" || s == "failed" || s == "cancelled")
                    break;
                if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }

            fastmcpp::Json result = c.call("tasks/result", Json{{"taskId", task_id}});
            std::cout << result.dump(2) << "\n";
        }
    }

    return 0;
}

static int run_tasks_command(int argc, char** argv)
{
    if (argc < 3)
        return tasks_usage(1);

    std::vector<std::string> args = collect_args(argc, argv, 2);

    if (consume_flag(args, "--help") || consume_flag(args, "-h"))
        return tasks_usage(0);

    if (args.empty())
        return tasks_usage(1);

    std::string sub = args.front();
    args.erase(args.begin());

    if (sub == "demo")
        return run_tasks_demo();

    bool pretty = consume_flag(args, "--pretty");
    bool wait = consume_flag(args, "--wait");
    int timeout_ms = 60000;
    if (auto t = consume_flag_value(args, "--timeout-ms"))
        timeout_ms = parse_int(*t, timeout_ms);

    std::vector<std::string> remaining = args;
    auto conn = parse_connection(remaining);
    if (!conn)
    {
        std::cerr << "Missing connection options. See: fastmcpp tasks --help\n";
        return 2;
    }

    try
    {
        if (sub == "list")
        {
            std::optional<std::string> cursor;
            if (auto c = consume_flag_value(remaining, "--cursor"))
                cursor = *c;
            int limit = 50;
            if (auto l = consume_flag_value(remaining, "--limit"))
                limit = parse_int(*l, limit);

            if (auto bad = reject_unknown_flags(remaining); !bad.empty())
            {
                std::cerr << "Unknown option: " << bad << "\n";
                return 2;
            }

            auto client = make_client_from_connection(*conn);
            fastmcpp::Json res = client.list_tasks_raw(cursor, limit);
            dump_json(res, pretty);
            return 0;
        }

        if (sub == "get" || sub == "cancel" || sub == "result")
        {
            std::string task_id;
            if (!remaining.empty() && !is_flag(remaining.front()))
            {
                task_id = remaining.front();
                remaining.erase(remaining.begin());
            }

            if (task_id.empty())
            {
                std::cerr << "Missing taskId\n";
                return 2;
            }

            if (auto bad = reject_unknown_flags(remaining); !bad.empty())
            {
                std::cerr << "Unknown option: " << bad << "\n";
                return 2;
            }

            if (sub == "get")
            {
                auto client = make_client_from_connection(*conn);
                fastmcpp::Json res = client.call("tasks/get", fastmcpp::Json{{"taskId", task_id}});
                dump_json(res, pretty);
                return 0;
            }

            if (sub == "cancel")
            {
                auto client = make_client_from_connection(*conn);
                fastmcpp::Json res =
                    client.call("tasks/cancel", fastmcpp::Json{{"taskId", task_id}});
                dump_json(res, pretty);
                return 0;
            }

            auto client = make_client_from_connection(*conn);
            if (wait)
            {
                auto start = std::chrono::steady_clock::now();
                while (true)
                {
                    fastmcpp::Json status =
                        client.call("tasks/get", fastmcpp::Json{{"taskId", task_id}});
                    std::string s = status.value("status", "");
                    if (s == "completed")
                        break;
                    if (s == "failed" || s == "cancelled")
                    {
                        dump_json(status, pretty);
                        return 3;
                    }
                    if (timeout_ms > 0 && std::chrono::steady_clock::now() - start >=
                                              std::chrono::milliseconds(timeout_ms))
                    {
                        dump_json(status, pretty);
                        return 4;
                    }
                    int poll_ms = status.value("pollInterval", 1000);
                    if (poll_ms <= 0)
                        poll_ms = 1000;
                    std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
                }
            }

            fastmcpp::Json res = client.call("tasks/result", fastmcpp::Json{{"taskId", task_id}});
            dump_json(res, pretty);
            return 0;
        }

        std::cerr << "Unknown tasks subcommand: " << sub << "\n";
        return 2;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}

static int events_usage(int exit_code = 1)
{
    std::cout << "fastmcpp events (the MCP Events extension, SEP-3415; experimental)\n";
    std::cout << "Usage:\n";
    std::cout << "  fastmcpp events list  [connection options] [--json]\n";
    std::cout << "  fastmcpp events watch <event> [key=value ...] [connection options]\n";
    std::cout << "                        [--input-json <json>] [--cursor <c>] [--max-age <s>]\n";
    std::cout << "                        [--delivery poll|push] [--count <n>]\n";
    std::cout << "                        [--min-poll-interval <s>] [--json]\n";
    std::cout << "\n";
    std::cout << "watch prints each event as it arrives, then the cursor to resume from.\n";
    std::cout << "Arguments are key=value pairs, coerced with the event type's input schema.\n";
    std::cout << "\n";
    print_connection_options();
    return exit_code;
}

// Terminal-safe text from the server: control characters are escaped.
static std::string safe_text(const std::string& value)
{
    std::string out;
    for (unsigned char c : value)
    {
        if (c == '\n' || c == '\t' || (c >= 0x20 && c != 0x7F))
            out.push_back(static_cast<char>(c));
        else
        {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            out += buf;
        }
    }
    return out;
}

static std::string schema_type_string(const fastmcpp::Json& schema)
{
    if (schema.contains("anyOf") && schema["anyOf"].is_array())
    {
        std::string out;
        for (const auto& branch : schema["anyOf"])
            out += (out.empty() ? "" : " | ") + schema_type_string(branch);
        return out;
    }
    static const std::unordered_map<std::string, std::string> names = {
        {"string", "str"}, {"integer", "int"}, {"number", "float"}, {"boolean", "bool"},
        {"array", "list"}, {"object", "dict"}, {"null", "None"}};
    auto name = [&](const std::string& t)
    {
        auto it = names.find(t);
        return it == names.end() ? t : it->second;
    };
    if (schema.contains("type") && schema["type"].is_array())
    {
        std::string out;
        for (const auto& t : schema["type"])
            if (t.is_string())
                out += (out.empty() ? "" : " | ") + name(t.get<std::string>());
        return out;
    }
    if (schema.contains("type") && schema["type"].is_string())
        return name(schema["type"].get<std::string>());
    return "any";
}

// A key=value CLI value, coerced by the property's schema type.
static fastmcpp::Json coerce_cli_value(const std::string& raw, const fastmcpp::Json& schema)
{
    std::string type = "string";
    bool nullable = false;
    const fastmcpp::Json* s = &schema;
    if (schema.contains("anyOf") && schema["anyOf"].is_array())
    {
        std::vector<const fastmcpp::Json*> others;
        for (const auto& b : schema["anyOf"])
            if (b.value("type", std::string()) == "null")
                nullable = true;
            else
                others.push_back(&b);
        if (others.size() != 1)
            return raw;
        s = others.front();
    }
    if (s->contains("type") && (*s)["type"].is_string())
        type = (*s)["type"].get<std::string>();
    if (raw == "null" && nullable && type != "string")
        return nullptr;
    if (type == "integer")
    {
        try
        {
            size_t pos = 0;
            long long v = std::stoll(raw, &pos);
            if (pos == raw.size())
                return v;
        }
        catch (...)
        {
        }
        throw std::invalid_argument("Expected integer, got '" + raw + "'");
    }
    if (type == "number")
    {
        try
        {
            size_t pos = 0;
            double v = std::stod(raw, &pos);
            if (pos == raw.size())
                return v;
        }
        catch (...)
        {
        }
        throw std::invalid_argument("Expected number, got '" + raw + "'");
    }
    if (type == "boolean")
    {
        std::string lower;
        for (char c : raw)
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (lower == "true" || lower == "1" || lower == "yes")
            return true;
        if (lower == "false" || lower == "0" || lower == "no")
            return false;
        throw std::invalid_argument("Expected boolean, got '" + raw + "'");
    }
    if (type == "array" || type == "object")
    {
        try
        {
            auto parsed = fastmcpp::Json::parse(raw);
            if ((type == "array" && parsed.is_array()) || (type == "object" && parsed.is_object()))
                return parsed;
        }
        catch (...)
        {
        }
        throw std::invalid_argument(
            "Expected " + std::string(type == "array" ? "a JSON array" : "a JSON object") +
            ", got '" + raw + "'");
    }
    return raw;
}

static fastmcpp::Json event_type_json(const fastmcpp::client::events::EventType& t)
{
    fastmcpp::Json j = {{"name", t.name}};
    if (t.description)
        j["description"] = *t.description;
    j["delivery"] = t.delivery;
    if (t.input_schema)
        j["inputSchema"] = *t.input_schema;
    if (t.payload_schema)
        j["payloadSchema"] = *t.payload_schema;
    if (t.meta)
        j["_meta"] = *t.meta;
    return j;
}

static int run_events_command(int argc, char** argv)
{
    namespace ev = fastmcpp::client::events;
    std::vector<std::string> args = collect_args(argc, argv, 2);
    if (args.empty())
        return events_usage(1);
    const std::string sub = args.front();
    args.erase(args.begin());
    if (sub == "--help" || sub == "-h")
        return events_usage(0);
    if (consume_flag(args, "--help") || consume_flag(args, "-h"))
        return events_usage(0);
    if (sub != "list" && sub != "watch")
    {
        std::cerr << "Unknown events subcommand: " << sub << "\n";
        return 2;
    }

    const bool json_output = consume_flag(args, "--json");
    std::optional<std::string> input_json = consume_flag_value(args, "--input-json");
    std::optional<std::string> cursor = consume_flag_value(args, "--cursor");
    std::optional<std::string> max_age = consume_flag_value(args, "--max-age");
    std::optional<std::string> delivery = consume_flag_value(args, "--delivery");
    std::optional<std::string> count_flag = consume_flag_value(args, "--count");
    std::optional<std::string> min_poll = consume_flag_value(args, "--min-poll-interval");
    auto conn = parse_connection(args);
    if (!conn)
    {
        std::cerr << "Missing connection options. See: fastmcpp events --help\n";
        return 2;
    }
    if (auto bad = reject_unknown_flags(args); !bad.empty())
    {
        std::cerr << "Unknown option: " << bad << "\n";
        return 2;
    }
    if (sub == "watch" && args.empty())
    {
        std::cerr << "Missing event name.\n\nUsage: fastmcpp events watch <event> [key=value "
                     "...]\n\nUse `fastmcpp events list` to see event types.\n";
        return 1;
    }
    if (delivery && *delivery != "poll" && *delivery != "push")
    {
        std::cerr << "--delivery must be poll or push\n";
        return 2;
    }

    try
    {
        auto client = make_client_from_connection(*conn);
        ev::enable(client);
        client.connect();
        const auto& exts = client.server_info()->capabilities.extensions;
        if (!exts || !exts->is_object() || !exts->contains(ev::kExtensionId))
            throw std::runtime_error("The server does not advertise the Events extension");
        const auto types = ev::list_events(client);

        if (sub == "list")
        {
            if (json_output)
            {
                fastmcpp::Json listing = fastmcpp::Json::array();
                for (const auto& t : types)
                    listing.push_back(event_type_json(t));
                std::cout << fastmcpp::Json{{"events", listing}}.dump(2) << "\n";
                return 0;
            }
            std::cout << "Events (" << types.size() << ")\n";
            for (const auto& t : types)
            {
                std::string modes;
                for (const auto& d : t.delivery)
                    modes += (modes.empty() ? "" : ", ") + d;
                std::cout << "  " << safe_text(t.name) << " (" << modes << ")\n";
                if (t.description)
                    std::cout << "    " << safe_text(*t.description) << "\n";
                if (t.input_schema && t.input_schema->contains("properties") &&
                    (*t.input_schema)["properties"].is_object())
                    for (const auto& [name, schema] : (*t.input_schema)["properties"].items())
                        std::cout << "    " << safe_text(name) << ": "
                                  << safe_text(schema_type_string(schema)) << "\n";
            }
            return 0;
        }

        const std::string name = args.front();
        args.erase(args.begin());
        const ev::EventType* type = nullptr;
        for (const auto& t : types)
            if (t.name == name)
                type = &t;
        if (type == nullptr)
        {
            std::vector<std::string> names;
            for (const auto& t : types)
                names.push_back(safe_text(t.name));
            std::sort(names.begin(), names.end());
            std::string available;
            for (const auto& n : names)
                available += (available.empty() ? "" : ", ") + n;
            std::cerr << "Error: Unknown event " << safe_text(name)
                      << ". Available: " << (available.empty() ? "none" : available) << "\n";
            return 1;
        }

        // A single JSON object argument is the whole argument dict.
        if (args.size() == 1 && !args[0].empty() && args[0][0] == '{' && !input_json)
        {
            input_json = args[0];
            args.clear();
        }
        fastmcpp::Json arguments = fastmcpp::Json::object();
        if (input_json)
        {
            auto parsed = fastmcpp::Json::parse(*input_json);
            if (!parsed.is_object())
                throw std::invalid_argument("--input-json must be a JSON object");
            arguments = parsed;
        }
        const fastmcpp::Json properties =
            type->input_schema && type->input_schema->contains("properties")
                ? (*type->input_schema)["properties"]
                : fastmcpp::Json::object();
        for (const auto& arg : args)
        {
            const auto eq = arg.find('=');
            if (eq == std::string::npos)
                throw std::invalid_argument("Invalid argument " + arg + " - expected key=value");
            const std::string key = arg.substr(0, eq);
            arguments[key] = coerce_cli_value(arg.substr(eq + 1), properties.contains(key)
                                                                      ? properties[key]
                                                                      : fastmcpp::Json::object());
        }

        ev::SubscribeOptions options;
        options.cursor = cursor;
        if (max_age)
            options.max_age_ms = static_cast<long long>(std::stod(*max_age) * 1000);
        if (min_poll)
            options.min_poll_interval =
                std::chrono::milliseconds(static_cast<long long>(std::stod(*min_poll) * 1000));
        if (delivery)
            options.delivery = *delivery == "push" ? ev::Delivery::Push : ev::Delivery::Poll;
        const std::optional<int> count =
            count_flag ? std::optional<int>(std::stoi(*count_flag)) : std::nullopt;

        ev::EventSubscription subscription(
            client, name, arguments.empty() ? fastmcpp::Json() : arguments, options);
        std::cerr << "watching " << safe_text(name) << "; Ctrl-C to stop\n";
        int seen = 0;
        std::string failure;
        try
        {
            while (!count || seen < *count)
            {
                auto event = subscription.next(std::chrono::seconds(1));
                if (!event)
                {
                    if (subscription.ended())
                        break;
                    continue;
                }
                ++seen;
                const auto position = subscription.cursor();
                if (json_output)
                {
                    fastmcpp::Json record = {{"eventId", event->event_id},
                                             {"name", event->name},
                                             {"timestamp", event->timestamp},
                                             {"data", event->data}};
                    if (event->meta)
                        record["_meta"] = *event->meta;
                    record["cursor"] = position ? fastmcpp::Json(*position) : fastmcpp::Json();
                    std::cout << record.dump() << std::endl;
                }
                else
                {
                    std::cout << safe_text(event->timestamp) << " " << safe_text(event->name) << " "
                              << safe_text(event->event_id) << "\n"
                              << safe_text(event->data.dump(2)) << "\n";
                    if (position)
                        std::cout << "cursor " << safe_text(*position) << "\n";
                    std::cout.flush();
                }
            }
        }
        catch (const std::exception& e)
        {
            failure = e.what();
        }
        if (subscription.truncated())
            std::cerr << "The server skipped events (truncated)\n";
        if (auto position = subscription.cursor())
            std::cerr << seen << " event(s); resume with --cursor " << safe_text(*position) << "\n";
        if (!failure.empty())
        {
            std::cerr << "Error: " << safe_text(failure) << "\n";
            return 1;
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error: " << safe_text(e.what()) << "\n";
        return 1;
    }
}

static int run_discover_command(int argc, char** argv)
{
    std::vector<std::string> args = collect_args(argc, argv, 2);
    if (consume_flag(args, "--help") || consume_flag(args, "-h"))
    {
        std::cout << "Usage: fastmcpp discover [connection options] [--pretty]\n";
        return 0;
    }

    bool pretty = consume_flag(args, "--pretty");

    auto conn = parse_connection(args);
    if (!conn)
    {
        std::cerr << "Missing connection options. See: fastmcpp --help\n";
        return 2;
    }
    if (auto bad = reject_unknown_flags(args); !bad.empty())
    {
        std::cerr << "Unknown option: " << bad << "\n";
        return 2;
    }

    try
    {
        auto client = make_client_from_connection(*conn);
        fastmcpp::Json out = fastmcpp::Json::object();
        out["initialize"] = initialize_client(client);

        auto collect_method = [&client, &out](const std::string& key, const std::string& method)
        {
            try
            {
                out[key] = client.call(method, fastmcpp::Json::object());
            }
            catch (const std::exception& e)
            {
                out[key] = fastmcpp::Json{{"error", e.what()}};
            }
        };

        collect_method("tools", "tools/list");
        collect_method("resources", "resources/list");
        collect_method("resourceTemplates", "resources/templates/list");
        collect_method("prompts", "prompts/list");

        dump_json(out, pretty);
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}

static int run_list_command(int argc, char** argv)
{
    std::vector<std::string> args = collect_args(argc, argv, 2);
    if (consume_flag(args, "--help") || consume_flag(args, "-h") || args.empty())
    {
        std::cout << "Usage: fastmcpp list <tools|resources|resource-templates|prompts> "
                     "[connection options] [--pretty]\n";
        return args.empty() ? 1 : 0;
    }

    std::string item = args.front();
    args.erase(args.begin());

    bool pretty = consume_flag(args, "--pretty");
    auto conn = parse_connection(args);
    if (!conn)
    {
        std::cerr << "Missing connection options. See: fastmcpp --help\n";
        return 2;
    }
    if (auto bad = reject_unknown_flags(args); !bad.empty())
    {
        std::cerr << "Unknown option: " << bad << "\n";
        return 2;
    }

    std::string method;
    if (item == "tools")
        method = "tools/list";
    else if (item == "resources")
        method = "resources/list";
    else if (item == "resource-templates" || item == "templates")
        method = "resources/templates/list";
    else if (item == "prompts")
        method = "prompts/list";
    else
    {
        std::cerr << "Unknown list target: " << item << "\n";
        return 2;
    }

    try
    {
        auto client = make_client_from_connection(*conn);
        initialize_client(client);
        auto result = client.call(method, fastmcpp::Json::object());
        dump_json(result, pretty);
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}

static int run_call_command(int argc, char** argv)
{
    std::vector<std::string> args = collect_args(argc, argv, 2);
    if (consume_flag(args, "--help") || consume_flag(args, "-h"))
    {
        std::cout << "Usage: fastmcpp call <tool> [--version <pin>] [--args <json>] [connection "
                     "options] [--pretty]\n";
        return 0;
    }
    if (args.empty())
    {
        std::cerr << "Missing tool name\n";
        return 2;
    }

    std::string tool_name = args.front();
    args.erase(args.begin());

    bool pretty = consume_flag(args, "--pretty");
    auto version = consume_flag_value(args, "--version");
    std::string args_json = "{}";
    if (auto raw = consume_flag_value(args, "--args"))
        args_json = *raw;
    else if (auto raw_alt = consume_flag_value(args, "--arguments"))
        args_json = *raw_alt;

    auto conn = parse_connection(args);
    if (!conn)
    {
        std::cerr << "Missing connection options. See: fastmcpp --help\n";
        return 2;
    }
    if (auto bad = reject_unknown_flags(args); !bad.empty())
    {
        std::cerr << "Unknown option: " << bad << "\n";
        return 2;
    }

    fastmcpp::Json parsed_args;
    try
    {
        parsed_args = fastmcpp::Json::parse(args_json);
        if (!parsed_args.is_object())
            throw std::runtime_error("arguments must be a JSON object");
    }
    catch (const std::exception& e)
    {
        std::cerr << "Invalid --args JSON: " << e.what() << "\n";
        return 2;
    }

    try
    {
        auto client = make_client_from_connection(*conn);
        initialize_client(client);
        fastmcpp::Json payload = {{"name", tool_name}, {"arguments", parsed_args}};
        if (version)
            payload["_meta"]["fastmcp"]["version"] = *version;
        fastmcpp::Json result = client.call("tools/call", payload);
        dump_json(result, pretty);
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}

static std::string ps_quote(const std::string& s)
{
    std::string out = "'";
    for (char c : s)
        if (c == '\'')
            out += "''";
        else
            out.push_back(c);
    out.push_back('\'');
    return out;
}

static std::string join_ps_array(const std::vector<std::string>& values)
{
    std::ostringstream oss;
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (i > 0)
            oss << ", ";
        oss << ps_quote(values[i]);
    }
    return oss.str();
}

static std::string sanitize_ps_function_name(const std::string& name)
{
    std::string out;
    out.reserve(name.size());
    for (char c : name)
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
            out.push_back(c);
        else
            out.push_back('_');
    if (out.empty())
        out = "tool";
    if (out.front() >= '0' && out.front() <= '9')
        out = "tool_" + out;
    return out;
}

static std::string url_encode(const std::string& value)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value)
    {
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                                c == '~';
        if (unreserved)
        {
            out.push_back(static_cast<char>(c));
            continue;
        }
        out.push_back('%');
        out.push_back(kHex[(c >> 4) & 0x0F]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

static std::string base64_urlsafe_encode(const std::string& input)
{
    static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    for (size_t i = 0; i < input.size(); i += 3)
    {
        uint32_t n = static_cast<unsigned char>(input[i]) << 16;
        if (i + 1 < input.size())
            n |= static_cast<unsigned char>(input[i + 1]) << 8;
        if (i + 2 < input.size())
            n |= static_cast<unsigned char>(input[i + 2]);

        out.push_back(kB64[(n >> 18) & 0x3F]);
        out.push_back(kB64[(n >> 12) & 0x3F]);
        out.push_back(i + 1 < input.size() ? kB64[(n >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < input.size() ? kB64[n & 0x3F] : '=');
    }

    for (char& c : out)
        if (c == '+')
            c = '-';
        else if (c == '/')
            c = '_';

    return out;
}

static std::string shell_quote(const std::string& value)
{
    if (value.empty())
        return "\"\"";

    bool needs_quotes = false;
    for (char c : value)
    {
        if (c == ' ' || c == '\t' || c == '"' || c == '\\')
        {
            needs_quotes = true;
            break;
        }
    }

    if (!needs_quotes)
        return value;

    std::string out = "\"";
    for (char c : value)
        if (c == '"')
            out += "\\\"";
        else
            out.push_back(c);
    out.push_back('"');
    return out;
}

static bool starts_with(const std::string& value, const std::string& prefix)
{
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

static std::string py_quote(const std::string& s)
{
    std::string out = "'";
    for (char c : s)
        if (c == '\\')
            out += "\\\\";
        else if (c == '\'')
            out += "\\'";
        else
            out.push_back(c);
    out.push_back('\'');
    return out;
}

static std::string py_list_literal(const std::vector<std::string>& values)
{
    std::ostringstream out;
    out << "[";
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (i > 0)
            out << ", ";
        out << py_quote(values[i]);
    }
    out << "]";
    return out.str();
}

static std::optional<std::pair<std::string, std::string>>
parse_header_assignment(const std::string& assignment)
{
    auto pos = assignment.find('=');
    if (pos == std::string::npos || pos == 0)
        return std::nullopt;
    return std::make_pair(assignment.substr(0, pos), assignment.substr(pos + 1));
}

static std::string derive_server_name(const std::string& server_spec)
{
    if (starts_with(server_spec, "http://") || starts_with(server_spec, "https://"))
    {
        static const std::regex host_re(R"(^(https?)://([^/:]+).*$)");
        std::smatch m;
        if (std::regex_match(server_spec, m, host_re) && m.size() >= 3)
            return m[2].str();
        return "server";
    }

    if (server_spec.size() >= 3)
    {
        auto pos = server_spec.find(':');
        if (pos != std::string::npos && pos > 0 && server_spec.find('/') == std::string::npos &&
            server_spec.find('\\') == std::string::npos)
        {
            auto suffix = server_spec.substr(pos + 1);
            if (!suffix.empty())
                return suffix;
            return server_spec.substr(0, pos);
        }
    }

    std::filesystem::path p(server_spec);
    if (!p.extension().empty())
        return p.stem().string();
    return server_spec;
}

static std::string slugify(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    bool prev_dash = false;
    for (unsigned char c : in)
    {
        if (std::isalnum(c))
        {
            out.push_back(static_cast<char>(std::tolower(c)));
            prev_dash = false;
        }
        else if (!prev_dash)
        {
            out.push_back('-');
            prev_dash = true;
        }
    }
    while (!out.empty() && out.front() == '-')
        out.erase(out.begin());
    while (!out.empty() && out.back() == '-')
        out.pop_back();
    if (out.empty())
        out = "server";
    return out;
}

static fastmcpp::Json make_example_value_from_schema(const fastmcpp::Json& schema,
                                                     const std::string& fallback_key)
{
    const std::string type = schema.value("type", "");
    if (type == "boolean")
        return false;
    if (type == "integer")
        return 0;
    if (type == "number")
        return 0.0;
    if (type == "array")
        return fastmcpp::Json::array();
    if (type == "object")
        return fastmcpp::Json::object();
    if (!fallback_key.empty())
        return "<" + fallback_key + ">";
    return "<value>";
}

static std::string build_tool_args_example(const fastmcpp::Json& tool)
{
    fastmcpp::Json args = fastmcpp::Json::object();
    if (!(tool.contains("inputSchema") && tool["inputSchema"].is_object() &&
          tool["inputSchema"].contains("properties") &&
          tool["inputSchema"]["properties"].is_object()))
        return "{}";

    std::unordered_set<std::string> required;
    if (tool["inputSchema"].contains("required") && tool["inputSchema"]["required"].is_array())
    {
        for (const auto& entry : tool["inputSchema"]["required"])
            if (entry.is_string())
                required.insert(entry.get<std::string>());
    }

    for (const auto& [prop_name, prop_schema] : tool["inputSchema"]["properties"].items())
    {
        if (!required.empty() && required.find(prop_name) == required.end())
            continue;
        if (prop_schema.is_object())
            args[prop_name] = make_example_value_from_schema(prop_schema, prop_name);
        else
            args[prop_name] = "<" + prop_name + ">";
    }

    if (args.empty())
        return "{}";
    return args.dump();
}

static std::optional<Connection> connection_from_server_spec(const std::string& server_spec)
{
    if (starts_with(server_spec, "http://") || starts_with(server_spec, "https://"))
    {
        static const std::regex re(R"(^(https?://[^/]+)(/.*)?$)");
        std::smatch m;
        Connection c;
        c.kind = Connection::Kind::StreamableHttp;
        if (std::regex_match(server_spec, m, re))
        {
            c.url_or_command = m[1].str();
            c.mcp_path =
                (m.size() >= 3 && m[2].matched && !m[2].str().empty()) ? m[2].str() : "/mcp";
        }
        else
        {
            c.url_or_command = server_spec;
            c.mcp_path = "/mcp";
        }
        return c;
    }

    Connection c;
    c.kind = Connection::Kind::Stdio;
    c.url_or_command = server_spec;
    c.stdio_keep_alive = true;
    return c;
}

static int run_generate_cli_command(int argc, char** argv)
{
    std::vector<std::string> args = collect_args(argc, argv, 2);
    if (consume_flag(args, "--help") || consume_flag(args, "-h"))
    {
        std::cout << "Usage: fastmcpp generate-cli <server_spec> [output] [--force] [--timeout "
                     "<seconds>] [--auth <mode>] [--header <KEY=VALUE>] [--no-skill]\n";
        return 0;
    }

    bool no_skill = consume_flag(args, "--no-skill");
    bool force = consume_flag(args, "--force");
    int timeout_seconds = 30;
    if (auto timeout = consume_flag_value(args, "--timeout"))
    {
        timeout_seconds = parse_int(*timeout, -1);
        if (timeout_seconds <= 0)
        {
            std::cerr << "Invalid --timeout value: " << *timeout << "\n";
            return 2;
        }
    }
    std::string auth_mode = "none";
    if (auto auth = consume_flag_value(args, "--auth"))
        auth_mode = *auth;
    if (auth_mode == "bearer-env")
        auth_mode = "bearer";
    if (auth_mode != "none" && auth_mode != "bearer")
    {
        std::cerr << "Unsupported --auth mode: " << auth_mode << " (expected: none|bearer)\n";
        return 2;
    }

    auto output_path = consume_flag_value(args, "--output");
    if (!output_path)
        output_path = consume_flag_value(args, "-o");
    std::vector<std::pair<std::string, std::string>> extra_headers;
    for (const auto& assignment : consume_all_flag_values(args, "--header"))
    {
        auto parsed = parse_header_assignment(assignment);
        if (!parsed)
        {
            std::cerr << "Invalid --header value (expected KEY=VALUE): " << assignment << "\n";
            return 2;
        }
        extra_headers.push_back(*parsed);
    }

    auto conn = parse_connection(args);
    if (auto bad = reject_unknown_flags(args); !bad.empty())
    {
        std::cerr << "Unknown option: " << bad << "\n";
        return 2;
    }
    std::string server_spec;

    if (conn)
    {
        for (const auto& [key, value] : extra_headers)
            conn->headers.emplace_back(key, value);

        if (args.size() > 1)
        {
            std::cerr << "Unexpected argument: " << args[1] << "\n";
            return 2;
        }
        if (args.size() == 1)
        {
            // Backward-compat: explicit connection flags may use the remaining positional as
            // output.
            if (output_path)
            {
                std::cerr << "Output provided both positionally and via --output\n";
                return 2;
            }
            output_path = args.front();
        }
        server_spec = conn->url_or_command.empty() ? "connection" : conn->url_or_command;
    }
    else
    {
        if (args.empty())
        {
            std::cerr
                << "Missing server_spec. Usage: fastmcpp generate-cli <server_spec> [output]\n";
            return 2;
        }
        server_spec = args.front();
        args.erase(args.begin());
        if (!args.empty())
        {
            if (output_path)
            {
                std::cerr << "Output provided both positionally and via --output\n";
                return 2;
            }
            output_path = args.front();
            args.erase(args.begin());
        }
        if (!args.empty())
        {
            std::cerr << "Unexpected argument: " << args.front() << "\n";
            return 2;
        }
        conn = connection_from_server_spec(server_spec);
        for (const auto& [key, value] : extra_headers)
            conn->headers.emplace_back(key, value);
    }

    if (!output_path)
        output_path = "cli.py";

    std::filesystem::path out_file(*output_path);
    const std::filesystem::path skill_file = out_file.parent_path() / "SKILL.md";
    if (std::filesystem::exists(out_file) && !force)
    {
        std::cerr << "Output file already exists. Use --force to overwrite: " << out_file.string()
                  << "\n";
        return 2;
    }
    if (!no_skill && std::filesystem::exists(skill_file) && !force)
    {
        std::cerr << "Skill file already exists. Use --force to overwrite: " << skill_file.string()
                  << "\n";
        return 2;
    }

    std::vector<fastmcpp::Json> discovered_tools;
    std::optional<std::string> discover_error;

    if (conn)
    {
        try
        {
            auto client = make_client_from_connection(*conn);
            initialize_client(client);
            auto tools_result = client.call("tools/list", fastmcpp::Json::object());
            if (tools_result.contains("tools") && tools_result["tools"].is_array())
            {
                for (const auto& tool : tools_result["tools"])
                    if (tool.is_object() && tool.contains("name") && tool["name"].is_string())
                        discovered_tools.push_back(tool);
            }
        }
        catch (const std::exception& e)
        {
            discover_error = e.what();
        }
    }

    const std::vector<std::string> generated_connection = connection_to_cli_args(*conn);
    const std::string server_name = derive_server_name(server_spec);

    std::ostringstream script;
    script << "#!/usr/bin/env python3\n";
    script << "# CLI for " << server_name << " MCP server.\n";
    script << "# Generated by: fastmcpp generate-cli " << server_spec << "\n\n";
    script << "import argparse\n";
    script << "import json\n";
    script << "import os\n";
    script << "import subprocess\n";
    script << "import sys\n\n";
    script << "CONNECTION = " << py_list_literal(generated_connection) << "\n\n";
    script << "DEFAULT_TIMEOUT = " << timeout_seconds << "\n";
    script << "AUTH_MODE = " << py_quote(auth_mode) << "\n";
    script << "AUTH_ENV = 'FASTMCPP_AUTH_TOKEN'\n\n";
    script << "_SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))\n";
    script << "_EXE_NAME = 'fastmcpp.exe' if sys.platform == 'win32' else 'fastmcpp'\n";
    script << "_LOCAL_EXE = os.path.join(_SCRIPT_DIR, _EXE_NAME)\n";
    script << "FASTMCPP = _LOCAL_EXE if os.path.isfile(_LOCAL_EXE) else _EXE_NAME\n\n";
    script << "def _connection_args():\n";
    script << "    args = list(CONNECTION)\n";
    script << "    if AUTH_MODE == 'bearer':\n";
    script << "        token = os.environ.get(AUTH_ENV, '').strip()\n";
    script << "        if not token:\n";
    script << "            print(f'Missing {AUTH_ENV} for --auth bearer', file=sys.stderr)\n";
    script << "            raise SystemExit(2)\n";
    script << "        args += ['--header', 'Authorization=Bearer ' + token]\n";
    script << "    return args\n\n";
    script << "def _run(sub_args):\n";
    script << "    cmd = [FASTMCPP] + sub_args + _connection_args()\n";
    script << "    try:\n";
    script << "        proc = subprocess.run(cmd, capture_output=True, text=True, "
              "timeout=DEFAULT_TIMEOUT)\n";
    script << "    except subprocess.TimeoutExpired:\n";
    script << "        print(f'Command timed out after {DEFAULT_TIMEOUT}s', file=sys.stderr)\n";
    script << "        raise SystemExit(124)\n";
    script << "    if proc.stdout:\n";
    script << "        print(proc.stdout, end='')\n";
    script << "    if proc.stderr:\n";
    script << "        print(proc.stderr, end='', file=sys.stderr)\n";
    script << "    if proc.returncode != 0:\n";
    script << "        raise SystemExit(proc.returncode)\n\n";
    script << "def main():\n";
    script << "    parser = argparse.ArgumentParser(prog='" << out_file.filename().string()
           << "', description='Generated CLI for " << server_name << "')\n";
    script << "    sub = parser.add_subparsers(dest='command', required=True)\n";
    script << "    sub.add_parser('discover')\n";
    script << "    sub.add_parser('list-tools')\n";
    script << "    sub.add_parser('list-resources')\n";
    script << "    sub.add_parser('list-resource-templates')\n";
    script << "    sub.add_parser('list-prompts')\n";
    script << "    call = sub.add_parser('call-tool')\n";
    script << "    call.add_argument('tool')\n";
    script << "    call.add_argument('--args', default='{}')\n";
    script << "    args = parser.parse_args()\n\n";
    script << "    if args.command == 'discover':\n";
    script << "        _run(['discover'])\n";
    script << "    elif args.command == 'list-tools':\n";
    script << "        _run(['list', 'tools'])\n";
    script << "    elif args.command == 'list-resources':\n";
    script << "        _run(['list', 'resources'])\n";
    script << "    elif args.command == 'list-resource-templates':\n";
    script << "        _run(['list', 'resource-templates'])\n";
    script << "    elif args.command == 'list-prompts':\n";
    script << "        _run(['list', 'prompts'])\n";
    script << "    elif args.command == 'call-tool':\n";
    script << "        _run(['call', args.tool, '--args', args.args])\n\n";
    script << "if __name__ == '__main__':\n";
    script << "    main()\n";

    std::ofstream out(out_file, std::ios::binary | std::ios::trunc);
    if (!out)
    {
        std::cerr << "Failed to open output file: " << out_file.string() << "\n";
        return 1;
    }
    out << script.str();

    if (!no_skill)
    {
        std::ofstream skill_out(skill_file, std::ios::binary | std::ios::trunc);
        if (!skill_out)
        {
            std::cerr << "Failed to open skill file: " << skill_file.string() << "\n";
            return 1;
        }

        std::ostringstream skill;
        skill << "---\n";
        skill << "name: \"" << slugify(server_name) << "-cli\"\n";
        skill << "description: \"CLI for the " << server_name
              << " MCP server. Call tools and list components.\"\n";
        skill << "---\n\n";
        skill << "# " << server_name << " CLI\n\n";

        if (!discovered_tools.empty())
        {
            skill << "## Tool Commands\n\n";
            for (const auto& tool : discovered_tools)
            {
                const std::string tool_name = tool.value("name", "");
                skill << "### " << tool_name << "\n\n";
                if (tool.contains("description") && tool["description"].is_string())
                    skill << tool["description"].get<std::string>() << "\n\n";
                skill << "```bash\n";
                skill << "uv run --with fastmcp python " << out_file.filename().string()
                      << " call-tool " << tool_name << " --args "
                      << shell_quote(build_tool_args_example(tool));
                skill << "\n```\n\n";
            }
        }

        skill << "## Utility Commands\n\n";
        skill << "```bash\n";
        skill << "uv run --with fastmcp python " << out_file.filename().string() << " discover\n";
        skill << "uv run --with fastmcp python " << out_file.filename().string() << " list-tools\n";
        skill << "uv run --with fastmcp python " << out_file.filename().string()
              << " list-resources\n";
        skill << "uv run --with fastmcp python " << out_file.filename().string()
              << " list-prompts\n";
        skill << "```\n\n";

        skill_out << skill.str();
    }

    std::cout << "Generated CLI script: " << out_file.string() << "\n";
    if (!no_skill)
        std::cout << "Generated SKILL.md: " << skill_file.string() << "\n";
    if (discover_error)
        std::cerr << "Warning: tool discovery failed: " << *discover_error << "\n";
    return 0;
}

static std::optional<fastmcpp::Json> parse_install_env(const std::vector<std::string>& env_pairs,
                                                       std::string& error)
{
    fastmcpp::Json env = fastmcpp::Json::object();
    for (const auto& pair : env_pairs)
    {
        auto eq = pair.find('=');
        if (eq == std::string::npos || eq == 0)
        {
            error = "Invalid --env value (expected KEY=VALUE): " + pair;
            return std::nullopt;
        }
        env[pair.substr(0, eq)] = pair.substr(eq + 1);
    }
    return env;
}

static bool load_env_file_into(const std::filesystem::path& env_file, fastmcpp::Json& env,
                               std::string& error)
{
    std::ifstream in(env_file, std::ios::binary);
    if (!in)
    {
        error = "Failed to open --env-file: " + env_file.string();
        return false;
    }

    std::string line;
    int line_no = 0;
    while (std::getline(in, line))
    {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos)
            continue;
        if (line[first] == '#')
            continue;

        auto eq = line.find('=', first);
        if (eq == std::string::npos || eq == first)
        {
            error = "Invalid env file entry at line " + std::to_string(line_no) + ": " + line;
            return false;
        }

        std::string key = line.substr(first, eq - first);
        std::string value = line.substr(eq + 1);
        env[key] = value;
    }

    return true;
}

static fastmcpp::Json build_stdio_install_config(const std::string& name,
                                                 const std::string& command,
                                                 const std::vector<std::string>& command_args,
                                                 const fastmcpp::Json& env)
{
    fastmcpp::Json server = {
        {"command", command},
        {"args", command_args},
    };
    if (!env.empty())
        server["env"] = env;
    return fastmcpp::Json{{"mcpServers", fastmcpp::Json{{name, server}}}};
}

static std::string build_add_command(const std::string& cli, const std::string& name,
                                     const std::string& command,
                                     const std::vector<std::string>& command_args)
{
    std::ostringstream oss;
    oss << cli << " mcp add " << shell_quote(name) << " -- " << shell_quote(command);
    for (const auto& arg : command_args)
        oss << " " << shell_quote(arg);
    return oss.str();
}

static std::string build_stdio_command_line(const std::string& command,
                                            const std::vector<std::string>& command_args)
{
    std::ostringstream oss;
    oss << shell_quote(command);
    for (const auto& arg : command_args)
        oss << " " << shell_quote(arg);
    return oss.str();
}

static bool try_copy_to_clipboard(const std::string& text)
{
#if defined(_WIN32)
    FILE* pipe = _popen("clip", "w");
    if (!pipe)
        return false;
    const size_t written = fwrite(text.data(), 1, text.size(), pipe);
    const int rc = _pclose(pipe);
    return written == text.size() && rc == 0;
#elif defined(__APPLE__)
    FILE* pipe = popen("pbcopy", "w");
    if (!pipe)
        return false;
    const size_t written = fwrite(text.data(), 1, text.size(), pipe);
    const int rc = pclose(pipe);
    return written == text.size() && rc == 0;
#else
    FILE* pipe = popen("wl-copy", "w");
    if (!pipe)
        pipe = popen("xclip -selection clipboard", "w");
    if (!pipe)
        return false;
    const size_t written = fwrite(text.data(), 1, text.size(), pipe);
    const int rc = pclose(pipe);
    return written == text.size() && rc == 0;
#endif
}

static int emit_install_output(const std::string& output, bool copy_mode)
{
    std::cout << output << "\n";
    if (copy_mode && !try_copy_to_clipboard(output))
        std::cerr << "Warning: --copy requested but clipboard utility is unavailable\n";
    return 0;
}

struct InstallLaunchSpec
{
    std::string command;
    std::vector<std::string> args;
};

static InstallLaunchSpec build_launch_from_server_spec(
    const std::string& server_spec, const std::vector<std::string>& with_packages,
    const std::vector<std::string>& with_editable, const std::optional<std::string>& python_version,
    const std::optional<std::string>& requirements_file,
    const std::optional<std::string>& project_dir)
{
    InstallLaunchSpec spec;
    spec.command = "uv";
    spec.args.push_back("run");
    spec.args.push_back("--with");
    spec.args.push_back("fastmcp");

    for (const auto& pkg : with_packages)
    {
        spec.args.push_back("--with");
        spec.args.push_back(pkg);
    }

    for (const auto& path : with_editable)
    {
        spec.args.push_back("--with-editable");
        spec.args.push_back(path);
    }

    if (python_version)
    {
        spec.args.push_back("--python");
        spec.args.push_back(*python_version);
    }
    if (requirements_file)
    {
        spec.args.push_back("--with-requirements");
        spec.args.push_back(*requirements_file);
    }
    if (project_dir)
    {
        spec.args.push_back("--project");
        spec.args.push_back(*project_dir);
    }

    spec.args.push_back("fastmcp");
    spec.args.push_back("run");
    spec.args.push_back(server_spec);
    return spec;
}

static int auth_usage(int exit_code = 1)
{
    std::cout << "Usage: fastmcpp auth COMMAND\n\n";
    std::cout << "Authentication-related utilities and configuration.\n\n";
    std::cout << "Commands:\n";
    std::cout << "  cimd  CIMD (Client ID Metadata Document) utilities for OAuth authentication.\n";
    return exit_code;
}

static int cimd_usage(int exit_code = 1)
{
    std::cout << "Usage: fastmcpp auth cimd COMMAND\n\n";
    std::cout << "CIMD (Client ID Metadata Document) utilities for OAuth authentication.\n\n";
    std::cout << "Commands:\n";
    std::cout << "  create    Generate a CIMD document for hosting.\n";
    std::cout << "  validate  Validate a hosted CIMD document.\n";
    return exit_code;
}

static int cimd_create_usage(int exit_code = 1)
{
    std::cout << "Usage: fastmcpp auth cimd create --name STR --redirect-uri STR... [OPTIONS]\n\n";
    std::cout << "Generate a CIMD document for hosting.\n\n";
    std::cout << "Create a Client ID Metadata Document that you can host at an HTTPS URL. The URL "
                 "where you host this document becomes your client_id.\n\n";
    std::cout << "Parameters:\n";
    std::cout << "  --name STR                Human-readable name of the client application "
                 "[required]\n";
    std::cout << "  --redirect-uri, -r STR    Allowed redirect URIs (repeatable) [required]\n";
    std::cout << "  --client-id STR           The URL where this document will be hosted (sets "
                 "client_id directly)\n";
    std::cout << "  --client-uri STR          URL of the client's home page\n";
    std::cout << "  --logo-uri STR            URL of the client's logo image\n";
    std::cout << "  --scope STR               Space-separated list of scopes the client may "
                 "request\n";
    std::cout << "  --output, -o STR          Output file path (default: stdout)\n";
    std::cout << "  --pretty[=true|false]     Pretty-print JSON output [default: true]\n";
    return exit_code;
}

static int cimd_validate_usage(int exit_code = 1)
{
    std::cout << "Usage: fastmcpp auth cimd validate [OPTIONS] URL\n\n";
    std::cout << "Validate a hosted CIMD document.\n\n";
    std::cout << "Fetches the document from the given URL and validates:\n";
    std::cout << "  - URL is valid CIMD URL (HTTPS, non-root path)\n";
    std::cout << "  - Document is valid JSON\n";
    std::cout << "  - Document conforms to CIMD schema\n";
    std::cout << "  - client_id in document matches the URL\n\n";
    std::cout << "Parameters:\n";
    std::cout << "  URL, --url URL            URL of the CIMD document to validate [required]\n";
    std::cout << "  --timeout, -t FLOAT       HTTP request timeout in seconds [default: 10.0]\n";
    return exit_code;
}

static const char* const kCimdPlaceholderNote =
    "\nImportant: client_id is a placeholder. Update it to the URL where you will host this "
    "document, or re-run with --client-id.\n";

static int run_cimd_create(std::vector<std::string> args)
{
    if (consume_flag(args, "--help") || consume_flag(args, "-h"))
        return cimd_create_usage(0);

    std::optional<std::string> name, client_id, client_uri, logo_uri, scope, output;
    std::vector<std::string> redirect_uris;
    bool pretty = true;
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        const std::string& a = args[i];
        const auto value = [&](const std::string& flag) -> std::string
        {
            if (i + 1 >= args.size())
                throw std::invalid_argument("parameter " + flag + " requires an argument.");
            return args[++i];
        };
        if (a == "--name")
            name = value(a);
        else if (a == "--redirect-uri" || a == "-r")
            redirect_uris.push_back(value("--redirect-uri"));
        else if (a == "--client-id")
            client_id = value(a);
        else if (a == "--client-uri")
            client_uri = value(a);
        else if (a == "--logo-uri")
            logo_uri = value(a);
        else if (a == "--scope")
            scope = value(a);
        else if (a == "--output" || a == "-o")
            output = value("--output");
        else if (a == "--pretty" || a == "--pretty=true" || a == "--pretty=True")
            pretty = true;
        else if (a == "--pretty=false" || a == "--pretty=False")
            pretty = false;
        else
            throw std::invalid_argument("Unused Tokens: ['" + a + "'].");
    }
    if (!name)
        throw std::invalid_argument("parameter --name requires an argument.");
    if (redirect_uris.empty())
        throw std::invalid_argument("parameter --redirect-uri requires an argument.");

    nlohmann::ordered_json doc = {
        {"client_id", client_id && !client_id->empty()
                          ? *client_id
                          : "https://YOUR-DOMAIN.com/path/to/client.json"},
        {"client_name", *name},
        {"redirect_uris", redirect_uris},
        {"token_endpoint_auth_method", "none"},
        {"grant_types", {"authorization_code"}},
        {"response_types", {"code"}}};
    if (client_uri && !client_uri->empty())
        doc["client_uri"] = *client_uri;
    if (logo_uri && !logo_uri->empty())
        doc["logo_uri"] = *logo_uri;
    if (scope && !scope->empty())
        doc["scope"] = *scope;

    const std::string json =
        pretty ? fastmcpp::internal::pyjson::dumps(doc, 2) : fastmcpp::internal::pyjson::dumps(doc);
    const bool placeholder = !client_id || client_id->empty();
    if (output)
    {
        std::string raw_path = *output;
        if (!raw_path.empty() && raw_path[0] == '~' &&
            (raw_path.size() == 1 || raw_path[1] == '/' || raw_path[1] == '\\'))
        {
#ifdef _WIN32
            const char* home = std::getenv("USERPROFILE");
#else
            const char* home = std::getenv("HOME");
#endif
            if (home)
                raw_path = std::string(home) + raw_path.substr(1);
        }
        std::filesystem::path path(raw_path);
        path = std::filesystem::absolute(path);
        if (path.has_parent_path())
            std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path);
        if (!out)
            throw std::runtime_error("cannot write " + path.string());
        out << json << "\n";
        std::cout << "\xE2\x9C\x93 CIMD document written to " << *output << "\n";
        if (placeholder)
            std::cout << kCimdPlaceholderNote;
    }
    else
    {
        std::cout << json << "\n";
        if (placeholder)
            std::cerr << kCimdPlaceholderNote;
    }
    return 0;
}

static int run_cimd_validate(std::vector<std::string> args)
{
    if (consume_flag(args, "--help") || consume_flag(args, "-h"))
        return cimd_validate_usage(0);
    double timeout = 10.0;
    std::optional<std::string> url;
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        const std::string& a = args[i];
        if (a == "--timeout" || a == "-t")
        {
            if (i + 1 >= args.size())
                throw std::invalid_argument("parameter --timeout requires an argument.");
            const std::string v = args[++i];
            std::size_t used = 0;
            try
            {
                timeout = std::stod(v, &used);
            }
            catch (const std::exception&)
            {
                used = 0;
            }
            if (used != v.size() || v.empty())
                throw std::invalid_argument("Invalid value for --timeout: could not convert \"" +
                                            v + "\" to float.");
        }
        else if (a == "--url")
        {
            if (i + 1 >= args.size())
                throw std::invalid_argument("parameter --url requires an argument.");
            url = args[++i];
        }
        else if (!url && (a.empty() || a[0] != '-'))
            url = a;
        else
            throw std::invalid_argument("Unused Tokens: ['" + a + "'].");
    }
    if (!url)
        throw std::invalid_argument("parameter URL requires an argument.");

    fastmcpp::server::auth::CIMDFetcher fetcher(timeout);
    if (!fetcher.is_cimd_client_id(*url))
    {
        std::cout << "\xE2\x9C\x97 Invalid CIMD URL: " << *url << "\n\n";
        std::cout << "CIMD URLs must:\n";
        std::cout << "  \xE2\x80\xA2 Use HTTPS (not HTTP)\n";
        std::cout << "  \xE2\x80\xA2 Have a non-root path (e.g., /client.json, not just /)\n";
        return 1;
    }
    std::cout << "\xE2\x86\x92 Fetching " << *url << "...\n" << std::flush;
    fastmcpp::server::auth::CIMDDocument doc;
    try
    {
        doc = fetcher.fetch(*url);
    }
    catch (const fastmcpp::server::auth::CIMDFetchError& e)
    {
        std::cout << "\xE2\x9C\x97 Failed to fetch document: " << e.what() << "\n";
        return 1;
    }
    catch (const fastmcpp::server::auth::CIMDValidationError& e)
    {
        std::cout << "\xE2\x9C\x97 Validation error: " << e.what() << "\n";
        return 1;
    }
    std::cout << "\xE2\x9C\x93 Valid CIMD document\n\n";
    std::cout << "Document details:\n";
    std::cout << "  client_id: " << doc.client_id << "\n";
    std::cout << "  client_name: "
              << (doc.client_name && !doc.client_name->empty() ? *doc.client_name : "(not set)")
              << "\n";
    std::cout << "  token_endpoint_auth_method: " << doc.token_endpoint_auth_method << "\n";
    if (!doc.redirect_uris.empty())
    {
        std::cout << "  redirect_uris:\n";
        for (const auto& uri : doc.redirect_uris)
            std::cout << "    \xE2\x80\xA2 " << uri << "\n";
    }
    else
        std::cout << "  redirect_uris: (none)\n";
    if (doc.scope && !doc.scope->empty())
        std::cout << "  scope: " << *doc.scope << "\n";
    if (doc.client_uri && !doc.client_uri->empty())
        std::cout << "  client_uri: " << *doc.client_uri << "\n";
    return 0;
}

static int run_auth_command(int argc, char** argv)
{
    std::vector<std::string> args(argv + 2, argv + argc);
    if (args.empty() || args[0] == "--help" || args[0] == "-h")
        return auth_usage(args.empty() ? 1 : 0);
    if (args[0] != "cimd")
    {
        std::cerr << "Unknown auth command: " << args[0] << "\n";
        return 2;
    }
    args.erase(args.begin());
    if (args.empty() || args[0] == "--help" || args[0] == "-h")
        return cimd_usage(args.empty() ? 1 : 0);
    const std::string sub = args[0];
    args.erase(args.begin());
    try
    {
        if (sub == "create")
            return run_cimd_create(std::move(args));
        if (sub == "validate")
            return run_cimd_validate(std::move(args));
    }
    catch (const std::invalid_argument& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 2;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
    std::cerr << "Unknown cimd command: " << sub << "\n";
    return 2;
}

static int run_install_command(int argc, char** argv)
{
    std::vector<std::string> args = collect_args(argc, argv, 2);
    if (consume_flag(args, "--help") || consume_flag(args, "-h") || args.empty())
        return install_usage(args.empty() ? 1 : 0);

    std::string target = args.front();
    args.erase(args.begin());
    if (target == "json")
        target = "mcp-json";
    else if (target == "claude")
        target = "claude-code";
    else if (target == "gemini")
        target = "gemini-cli";

    std::optional<std::string> server_spec;
    if (!args.empty() && !is_flag(args.front()))
    {
        server_spec = args.front();
        args.erase(args.begin());
    }

    std::string server_name = "fastmcpp";
    if (auto v = consume_flag_value(args, "--name"))
        server_name = *v;

    std::string command = "fastmcpp_example_stdio_mcp_server";
    if (auto v = consume_flag_value(args, "--command"))
        command = *v;

    std::vector<std::string> command_args;
    command_args = consume_all_flag_values(args, "--arg");

    std::vector<std::string> with_packages = consume_all_flag_values(args, "--with");
    std::vector<std::string> with_editable = consume_all_flag_values(args, "--with-editable");
    std::optional<std::string> python_version = consume_flag_value(args, "--python");
    std::optional<std::string> with_requirements = consume_flag_value(args, "--with-requirements");
    std::optional<std::string> project_dir = consume_flag_value(args, "--project");
    bool copy_mode = consume_flag(args, "--copy");

    std::vector<std::string> env_pairs;
    env_pairs = consume_all_flag_values(args, "--env");

    std::optional<std::string> env_file;
    if (auto v = consume_flag_value(args, "--env-file"))
        env_file = *v;

    std::optional<std::string> workspace;
    if (auto v = consume_flag_value(args, "--workspace"))
        workspace = *v;

    if (auto bad = reject_unknown_flags(args); !bad.empty())
    {
        std::cerr << "Unknown option: " << bad << "\n";
        return 2;
    }
    if (!args.empty())
    {
        std::cerr << "Unexpected argument: " << args.front() << "\n";
        return 2;
    }

    std::string env_error;
    auto env = parse_install_env(env_pairs, env_error);
    if (!env)
    {
        std::cerr << env_error << "\n";
        return 2;
    }

    if (env_file)
    {
        if (!load_env_file_into(std::filesystem::path(*env_file), *env, env_error))
        {
            std::cerr << env_error << "\n";
            return 2;
        }
    }

    if (command == "fastmcpp_example_stdio_mcp_server" && server_spec)
    {
        const std::vector<std::string> passthrough_args = command_args;
        auto launch = build_launch_from_server_spec(*server_spec, with_packages, with_editable,
                                                    python_version, with_requirements, project_dir);
        command = launch.command;
        command_args = launch.args;
        command_args.insert(command_args.end(), passthrough_args.begin(), passthrough_args.end());
    }

    fastmcpp::Json config = build_stdio_install_config(server_name, command, command_args, *env);
    fastmcpp::Json server_config = config["mcpServers"][server_name];

    if (target == "stdio")
        return emit_install_output(build_stdio_command_line(command, command_args), copy_mode);

    if (target == "mcp-json")
    {
        fastmcpp::Json entry = fastmcpp::Json{{server_name, server_config}};
        return emit_install_output(entry.dump(2), copy_mode);
    }

    if (target == "goose")
    {
        return emit_install_output(build_add_command("goose", server_name, command, command_args),
                                   copy_mode);
    }

    if (target == "claude-code")
    {
        return emit_install_output(build_add_command("claude", server_name, command, command_args),
                                   copy_mode);
    }

    if (target == "codex-cli" || target == "codex")
    {
        std::replace(server_name.begin(), server_name.end(), ' ', '-');
        std::ostringstream cmd;
        cmd << "codex mcp add " << shell_quote(server_name);
        for (const auto& [key, value] : env->items())
            cmd << " --env " << shell_quote(key + "=" + value.get<std::string>());
        cmd << " -- " << build_stdio_command_line(command, command_args);
        return emit_install_output(cmd.str(), copy_mode);
    }

    if (target == "gemini-cli")
    {
        return emit_install_output(build_add_command("gemini", server_name, command, command_args),
                                   copy_mode);
    }

    if (target == "claude-desktop")
    {
        return emit_install_output("# Add this server to your Claude Desktop MCP configuration:\n" +
                                       config.dump(2),
                                   copy_mode);
    }

    if (target == "cursor")
    {
        if (workspace)
        {
            std::filesystem::path ws(*workspace);
            std::filesystem::path cursor_dir = ws / ".cursor";
            std::filesystem::path cursor_file = cursor_dir / "mcp.json";

            std::error_code ec;
            std::filesystem::create_directories(cursor_dir, ec);
            if (ec)
            {
                std::cerr << "Failed to create workspace cursor directory: " << cursor_dir.string()
                          << "\n";
                return 1;
            }

            fastmcpp::Json workspace_config = fastmcpp::Json::object();
            if (std::filesystem::exists(cursor_file))
            {
                std::ifstream in(cursor_file, std::ios::binary);
                if (in)
                {
                    try
                    {
                        in >> workspace_config;
                    }
                    catch (...)
                    {
                        workspace_config = fastmcpp::Json::object();
                    }
                }
            }
            if (!workspace_config.contains("mcpServers") ||
                !workspace_config["mcpServers"].is_object())
                workspace_config["mcpServers"] = fastmcpp::Json::object();
            auto& existing = workspace_config["mcpServers"][server_name];
            if (existing.is_object() && existing.contains("env") && existing["env"].is_object())
            {
                auto merged = existing["env"];
                if (server_config.contains("env"))
                    merged.update(server_config["env"]);
                server_config["env"] = std::move(merged);
            }
            existing = server_config;

            std::ofstream out(cursor_file, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                std::cerr << "Failed to write cursor workspace config: " << cursor_file.string()
                          << "\n";
                return 1;
            }
            out << workspace_config.dump(2);
            std::cout << "Updated cursor workspace config: " << cursor_file.string() << "\n";
            if (copy_mode && !try_copy_to_clipboard(cursor_file.string()))
                std::cerr << "Warning: --copy requested but clipboard utility is unavailable\n";
            return 0;
        }

        const std::string encoded_name = url_encode(server_name);
        const std::string encoded_config = base64_urlsafe_encode(server_config.dump());
        return emit_install_output("cursor://anysphere.cursor-deeplink/mcp/install?name=" +
                                       encoded_name + "&config=" + encoded_config,
                                   copy_mode);
    }

    std::cerr << "Unknown install target: " << target << "\n";
    return 2;
}

} // namespace

// Explicitly opt in to Python-only functionality. Keep stdio available to MCP
// servers and pass the original arguments directly, without a shell.
static int run_python_cli(int argc, char** argv)
{
    const auto* configured = std::getenv("FASTMCPP_PYTHON");
    std::string python = configured && *configured ? configured : "python";
    std::vector<std::string> arguments{"-I", "-m", "fastmcp.cli"};
    arguments.insert(arguments.end(), argv + 2, argv + argc);
#ifdef _WIN32
    const auto status = fastmcpp::process::run_attached(python, arguments);
    if (status != -1)
        return status;
#else
    std::vector<char*> command{python.data()};
    for (auto& arg : arguments)
        command.push_back(arg.data());
    command.push_back(nullptr);
    execvp(python.c_str(), command.data());
#endif
    std::cerr
        << "Cannot start Python. Set FASTMCPP_PYTHON to an interpreter with FastMCP installed.\n";
    return 127;
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    // argv arrives in the ANSI code page; rebuild it as UTF-8 from the wide command line.
    std::vector<std::string> utf8_args;
    std::vector<char*> utf8_argv;
    {
        int wargc = 0;
        if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc))
        {
            for (int i = 0; i < wargc; ++i)
            {
                const int n =
                    WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
                std::string s(n > 0 ? static_cast<std::size_t>(n - 1) : 0, '\0');
                if (n > 1)
                    WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
                utf8_args.push_back(std::move(s));
            }
            LocalFree(wargv);
            for (auto& s : utf8_args)
                utf8_argv.push_back(s.data());
            utf8_argv.push_back(nullptr);
            argc = wargc;
            argv = utf8_argv.data();
        }
    }
    SetConsoleOutputCP(CP_UTF8);
#endif
    if (argc < 2)
        return usage();

    std::string cmd = argv[1];
    if (cmd == "--help" || cmd == "-h")
        return usage(0);

    if (cmd == "--version" || cmd == "version")
    {
        std::cout << "fastmcpp " << fastmcpp::VERSION_STRING << "\n";
        return 0;
    }
    if (cmd == "python")
        return run_python_cli(argc, argv);
    if (cmd == "client")
    {
        if (argc >= 5 && std::string(argv[2]) == "sum")
        {
            int a = std::atoi(argv[3]);
            int b = std::atoi(argv[4]);
            auto srv = std::make_shared<fastmcpp::server::Server>();
            srv->route("sum", [](const fastmcpp::Json& j)
                       { return j.at("a").get<int>() + j.at("b").get<int>(); });
            fastmcpp::client::Client c{std::make_unique<fastmcpp::client::LoopbackTransport>(srv)};
            auto res = c.call("sum", fastmcpp::Json{{"a", a}, {"b", b}});
            std::cout << res.dump() << "\n";
            return 0;
        }
        return usage();
    }

    if (cmd == "discover")
        return run_discover_command(argc, argv);
    if (cmd == "list")
        return run_list_command(argc, argv);
    if (cmd == "call")
        return run_call_command(argc, argv);
    if (cmd == "generate-cli")
        return run_generate_cli_command(argc, argv);
    if (cmd == "install")
        return run_install_command(argc, argv);
    if (cmd == "tasks")
        return run_tasks_command(argc, argv);
    if (cmd == "events")
        return run_events_command(argc, argv);
    if (cmd == "auth")
        return run_auth_command(argc, argv);

    return usage();
}
