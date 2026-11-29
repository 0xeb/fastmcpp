#include "../internal/pyjson.hpp"
#include "builtin.hpp"
#include "fastmcpp/apps/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/dual_era.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/telemetry.hpp"
#include "fastmcpp/util/crypto.hpp"

#include <cmath>
#include <cstdio>
#include <ctime>
#include <stdexcept>

namespace fastmcpp::apps
{

namespace pyjson = internal::pyjson;
using OJ = pyjson::OrderedJson;
using prefab::Component;
using namespace detail;

namespace
{

OJ to_oj(const Json& value)
{
    return OJ::parse(value.dump());
}

std::size_t char_count(const std::string& text)
{
    std::size_t n = 0;
    for (const char c : text)
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++n;
    return n;
}

// The first @p n characters of UTF-8 @p text.
std::string char_prefix(const std::string& text, std::size_t n)
{
    std::size_t i = 0, count = 0;
    while (i < text.size())
    {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80)
        {
            if (count == n)
                break;
            ++count;
        }
        ++i;
    }
    return text.substr(0, i);
}

bool valid_utf8(const std::string& s)
{
    std::size_t i = 0;
    while (i < s.size())
    {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80)
        {
            ++i;
            continue;
        }
        int extra;
        char32_t cp;
        if (c >= 0xC2 && c <= 0xDF)
            extra = 1, cp = c & 0x1F;
        else if (c >= 0xE0 && c <= 0xEF)
            extra = 2, cp = c & 0x0F;
        else if (c >= 0xF0 && c <= 0xF4)
            extra = 3, cp = c & 0x07;
        else
            return false;
        for (int k = 1; k <= extra; ++k)
        {
            if (i + k >= s.size())
                return false;
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((extra == 2 && cp < 0x800) || (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += static_cast<std::size_t>(extra) + 1;
    }
    return true;
}

// base64.b64decode: characters outside the standard alphabet are discarded.
std::string b64decode(const std::string& text)
{
    std::string filtered;
    filtered.reserve(text.size());
    for (const char c : text)
        if (c != '-' && c != '_')
            filtered.push_back(c);
    return pyjson::urlsafe_b64decode(filtered);
}

std::int64_t data_size(const OJ& data)
{
    if (!data.is_string())
        throw std::runtime_error("object of type '" + pyjson::type_name(data) + "' has no len()");
    return b64_decoded_size(data.get<std::string>());
}

std::string utc_now_iso()
{
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char buf[40];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S+00:00", &tm);
    return buf;
}

std::string hex(const std::array<std::uint8_t, 32>& digest)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (const auto b : digest)
    {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0F]);
    }
    return out;
}

// The size of a stored file for people; the reference compares it to ints.
std::string display_size(const OJ& size)
{
    if (size.is_number_integer())
        return format_size(size.get<std::int64_t>());
    if (size.is_number_float() || size.is_boolean())
    {
        const double v = size.is_boolean() ? (size.get<bool>() ? 1.0 : 0.0) : size.get<double>();
        char buf[64];
        if (v < 1024)
            return pyjson::str(size) + " B";
        if (v < 1024.0 * 1024)
            std::snprintf(buf, sizeof(buf), "%.1f KB", v / 1024);
        else
            std::snprintf(buf, sizeof(buf), "%.1f MB", v / (1024.0 * 1024));
        return buf;
    }
    throw std::runtime_error("'<' not supported between instances of '" + pyjson::type_name(size) +
                             "' and 'int'");
}

// A CallToolResult with @p value as structured content and its compact JSON
// (keys in their order) as text.
Json tool_result(const OJ& value)
{
    Json content = Json::array();
    if (!(value.is_array() && value.empty()))
        content.push_back(Json{{"type", "text"}, {"text", value.dump()}});
    return Json{{"content", std::move(content)}, {"structuredContent", Json::parse(value.dump())}};
}

const Json kFileList =
    Json{{"items", {{"additionalProperties", true}, {"type", "object"}}}, {"type", "array"}};

Json wrapped(const Json& schema)
{
    return Json{{"properties", {{"result", schema}}},
                {"required", Json::array({"result"})},
                {"type", "object"},
                {"x-fastmcp-wrap-result", true}};
}

const Json& meta_of(const Json& args)
{
    static const Json empty = Json::object();
    if (args.is_object())
    {
        auto it = args.find("_meta");
        if (it != args.end() && it->is_object())
            return *it;
    }
    return empty;
}

} // namespace

std::int64_t b64_decoded_size(const std::string& data)
{
    const auto n = static_cast<std::int64_t>(char_count(data));
    if (n == 0)
        return 0;
    std::int64_t padding = 0;
    for (std::size_t i = data.size() >= 2 ? data.size() - 2 : 0; i < data.size(); ++i)
        if (data[i] == '=')
            ++padding;
    return n * 3 / 4 - padding;
}

std::string format_size(std::int64_t size)
{
    char buf[64];
    if (size < 1024)
        return std::to_string(size) + " B";
    if (size < 1024 * 1024)
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(size) / 1024);
    else
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(size) / (1024.0 * 1024));
    return buf;
}

FileUpload::FileUpload(std::string name) : FileUpload(std::move(name), Options{}) {}

FileUpload::FileUpload(std::string name, Options options)
    : FastMCPApp(std::move(name)), options_(std::move(options))
{
    if (options_.max_total_size && *options_.max_total_size < 0)
        throw std::invalid_argument("max_total_size must be nonnegative");
    if (options_.file_ttl_seconds &&
        (!std::isfinite(*options_.file_ttl_seconds) || *options_.file_ttl_seconds <= 0))
        throw std::invalid_argument("file_ttl_seconds must be positive and finite");
    register_tools();
}

std::string FileUpload::scope_key(const Json& meta) const
{
    const bool modern =
        meta.is_object() && meta.value(mcp::kEraMetaKey, std::string()) == std::string("modern");
    if (!modern)
    {
        auto it = meta.find("session_id");
        if (it != meta.end() && it->is_string())
            return it->get<std::string>();
        return "__default__";
    }
    if (auto principal = server::current_principal())
        return "user:" + hex(util::crypto::sha256(*principal));
    const auto transport = telemetry::current_network_transport();
    if (transport && transport->transport == "tcp")
        throw fastmcpp::Error(
            "File uploads are scoped to a client, and this unauthenticated request carries no "
            "client identity: MCP 2026-07-28 HTTP connections have no session. Add "
            "authentication to the server, or override FileUpload._get_scope_key.");
    return "process";
}

void FileUpload::prune_expired(std::chrono::steady_clock::time_point now)
{
    if (!options_.file_ttl_seconds)
        return;
    for (auto scope = store_.begin(); scope != store_.end();)
    {
        auto& entries = scope->second;
        entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry& e)
                                     { return e.expires_at && *e.expires_at <= now; }),
                      entries.end());
        scope = entries.empty() ? store_.erase(scope) : std::next(scope);
    }
}

nlohmann::ordered_json FileUpload::summary(const Entry& entry)
{
    OJ out = OJ::object();
    out["name"] = entry.name;
    out["type"] = entry.type;
    out["size"] = entry.size;
    out["size_display"] = display_size(entry.size);
    out["uploaded_at"] = entry.uploaded_at;
    return out;
}

nlohmann::ordered_json FileUpload::on_store(const Json& files, const Json& meta)
{
    const std::string scope = scope_key(meta);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    prune_expired(now);

    std::vector<Entry> updates;
    for (const auto& raw : files)
    {
        const OJ f = to_oj(raw);
        Entry entry;
        for (const char* key : {"name", "size", "type", "data"})
            if (!f.contains(key))
                throw std::runtime_error(std::string("'") + key + "'");
        entry.name = f["name"];
        entry.size = f["size"];
        entry.type = f["type"];
        entry.data = f["data"];
        entry.uploaded_at = utc_now_iso();
        if (options_.file_ttl_seconds)
            entry.expires_at =
                now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                          std::chrono::duration<double>(*options_.file_ttl_seconds));
        auto same = std::find_if(updates.begin(), updates.end(),
                                 [&](const Entry& e) { return e.name == entry.name; });
        if (same != updates.end())
            *same = std::move(entry);
        else
            updates.push_back(std::move(entry));
    }

    auto scope_it =
        std::find_if(store_.begin(), store_.end(), [&](const auto& s) { return s.first == scope; });
    if (options_.max_total_size)
    {
        std::int64_t total = 0;
        for (const auto& [key, entries] : store_)
            for (const auto& e : entries)
                total += std::max<std::int64_t>(0, data_size(e.data));
        for (const auto& u : updates)
        {
            total += std::max<std::int64_t>(0, data_size(u.data));
            if (scope_it != store_.end())
                for (const auto& e : scope_it->second)
                    if (e.name == u.name)
                        total -= std::max<std::int64_t>(0, data_size(e.data));
        }
        if (total > *options_.max_total_size)
            throw std::runtime_error("Files exceed total storage size (" + format_size(total) +
                                     " > " + format_size(*options_.max_total_size) + ")");
    }
    if (scope_it == store_.end())
    {
        store_.emplace_back(scope, Scope{});
        scope_it = std::prev(store_.end());
    }
    auto& entries = scope_it->second;
    for (auto& u : updates)
    {
        auto existing = std::find_if(entries.begin(), entries.end(),
                                     [&](const Entry& e) { return e.name == u.name; });
        if (existing != entries.end())
            *existing = std::move(u);
        else
            entries.push_back(std::move(u));
    }
    OJ out = OJ::array();
    for (const auto& e : entries)
        out.push_back(summary(e));
    return out;
}

nlohmann::ordered_json FileUpload::on_list(const Json& meta)
{
    const std::string scope = scope_key(meta);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    prune_expired(std::chrono::steady_clock::now());
    OJ out = OJ::array();
    for (const auto& [key, entries] : store_)
        if (key == scope)
            for (const auto& e : entries)
                out.push_back(summary(e));
    return out;
}

nlohmann::ordered_json FileUpload::on_read(const std::string& name, const Json& meta)
{
    const std::string scope = scope_key(meta);
    Entry entry;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        prune_expired(std::chrono::steady_clock::now());
        const Scope* entries = nullptr;
        for (const auto& [key, files] : store_)
            if (key == scope)
                entries = &files;
        const Entry* found = nullptr;
        if (entries)
            for (const auto& e : *entries)
                if (e.name == OJ(name))
                    found = &e;
        if (!found)
        {
            OJ available = OJ::array();
            if (entries)
                for (const auto& e : *entries)
                    available.push_back(e.name);
            throw std::runtime_error("File " + pyjson::repr(OJ(name)) +
                                     " not found. Available: " + pyjson::repr(available));
        }
        entry = *found;
    }
    OJ result = OJ::object();
    result["name"] = entry.name;
    result["size"] = entry.size;
    result["type"] = entry.type;
    result["uploaded_at"] = entry.uploaded_at;

    if (!entry.type.is_string())
        throw std::runtime_error("'" + pyjson::type_name(entry.type) +
                                 "' object has no attribute 'startswith'");
    const std::string type = entry.type.get<std::string>();
    bool is_text = type.rfind("text/", 0) == 0;
    if (entry.name.is_string())
    {
        const std::string n = entry.name.get<std::string>();
        for (const char* ext : {".csv", ".json", ".txt", ".md", ".py", ".yaml", ".yml", ".toml"})
        {
            const std::string e = ext;
            if (n.size() >= e.size() && n.compare(n.size() - e.size(), e.size(), e) == 0)
                is_text = true;
        }
    }
    const std::string data = entry.data.is_string() ? entry.data.get<std::string>() : "";
    if (is_text)
    {
        const std::string decoded = b64decode(data);
        if (valid_utf8(decoded))
        {
            result["content"] = decoded;
            return result;
        }
    }
    result["content_base64"] = char_prefix(data, 200) + "...";
    return result;
}

void FileUpload::register_tools()
{
    ToolOptions store;
    store.description =
        "Store uploaded files. Receives file objects with name, size, type, data (base64).";
    store.output_schema = wrapped(kFileList);
    tool(
        "store_files",
        object_schema(Json{{"files",
                            {{"items", {{"additionalProperties", true}, {"type", "object"}}},
                             {"type", "array"}}}},
                      {"files"}),
        [this](const Json& raw)
        {
            const Json args =
                validate_call("store_files", raw, {{"files", Param::Kind::DictList, true}});
            for (const auto& f : args["files"])
            {
                const OJ data = f.contains("data") ? to_oj(f["data"]) : OJ("");
                const std::int64_t actual = data_size(data);
                if (actual > options_.max_file_size)
                    throw std::runtime_error(
                        "File " + pyjson::repr(f.contains("name") ? to_oj(f["name"]) : OJ("?")) +
                        " exceeds max size (" + format_size(actual) + " > " +
                        format_size(options_.max_file_size) + ")");
            }
            return tool_result(on_store(args["files"], meta_of(raw)));
        },
        std::move(store));

    ToolOptions list;
    list.description = "List all uploaded files with metadata.";
    list.model = true;
    list.output_schema = wrapped(kFileList);
    tool(
        "list_files", object_schema(Json::object()),
        [this](const Json& raw)
        {
            validate_call("list_files", raw, {});
            return tool_result(on_list(meta_of(raw)));
        },
        std::move(list));

    ToolOptions read;
    read.description = "Read an uploaded file's contents by name.";
    read.model = true;
    read.output_schema = Json{{"additionalProperties", true}, {"type", "object"}};
    tool(
        "read_file", object_schema(Json{{"name", {{"type", "string"}}}}, {"name"}),
        [this](const Json& raw)
        {
            const Json args = validate_call("read_file", raw, {{"name", Param::Kind::Str, true}});
            return tool_result(on_read(args["name"].get<std::string>(), meta_of(raw)));
        },
        std::move(read));

    UiOptions ui_options;
    ui_options.description = "Upload and manage files. Drop files here to send them to the server.";
    ui(
        "file_manager", object_schema(Json::object()),
        [this](const Json& raw)
        {
            using namespace prefab;
            validate_call("file_manager", raw, {});
            const Rx stored = state("stored").length();
            const Rx pending = state("pending").length();

            Component pending_loop = ForEach("pending");
            pending_loop.add(Row().gap(2).align("center").add(
                Column().gap(0).add(Small(Rx("$item.name"))).add(Muted(Rx("$item.type")))));

            Component stored_loop = ForEach("stored");
            const Rx f = stored_loop.loop_item();
            stored_loop.add(Row()
                                .gap(2)
                                .align("center")
                                .css("justify-between")
                                .add(Column()
                                         .gap(0)
                                         .add(Small(f.attr("name")))
                                         .add(Muted(f.attr("uploaded_at"))))
                                .add(Row()
                                         .gap(2)
                                         .add(Badge(f.attr("type"), "secondary"))
                                         .add(Badge(f.attr("size_display"), "outline"))));

            Action upload =
                CallTool("store_files", Json{{"files", Rx("pending").str()}})
                    .on_success(Actions(std::vector<Action>{
                        SetState("stored", result().str()), SetState("pending", Json::array()),
                        ShowToast("Files uploaded!").variant("success")}))
                    .on_error(Actions(ShowToast(error()).variant("error")));

            Component drop = DropZone("pending");
            drop.icon("inbox")
                .label(options_.drop_label)
                .description("Any file type, up to " + format_size(options_.max_file_size))
                .set("multiple", true)
                .set("maxSize", options_.max_file_size);

            PrefabApp app;
            app.view =
                Card()
                    .css("max-w-2xl mx-auto")
                    .add(CardHeader().add(Row()
                                              .gap(2)
                                              .align("center")
                                              .add(H3(options_.title))
                                              .add(If(stored).add(Badge(stored, "secondary")))))
                    .add(CardContent().add(
                        Column()
                            .gap(4)
                            .add(Muted(options_.description))
                            .add(drop)
                            .add(If(pending).add(
                                Column()
                                    .gap(2)
                                    .add(pending_loop)
                                    .add(Button("Upload to Server").on_click(Actions(upload)))))
                            .add(If(stored)
                                     .add(Separator())
                                     .add(Text("Uploaded").css("font-medium text-sm"))
                                     .add(stored_loop))))
                    .add(CardFooter().add(Row()
                                              .align("center")
                                              .css("w-full")
                                              .add(If(stored).add(Muted(
                                                  stored.str() + " " +
                                                  stored.pluralize("file").str() + " on server")))
                                              .add(Else().add(Muted("No files uploaded yet")))));
            app.state = Json{{"pending", Json::array()},
                             {"stored", Json::parse(on_list(meta_of(raw)).dump())}};
            return app;
        },
        std::move(ui_options));
}

} // namespace fastmcpp::apps
