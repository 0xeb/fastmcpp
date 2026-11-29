#pragma once
/// @file apps/app.hpp
/// @brief FastMCPApp: a provider bundling app tools (callable by the app's UI)
///        with the UI tools that render it, plus the built-in apps.

#include "fastmcpp/apps/config.hpp"
#include "fastmcpp/apps/prefab.hpp"
#include "fastmcpp/providers/provider.hpp"
#include "fastmcpp/server/authorization.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::apps
{

/// A provider for one app. Its tools carry the app's identity, so the app's
/// UI reaches them however the server lists them (renamed, namespaced or
/// mounted): a UI names a tool by its local name and the server addresses it.
class FastMCPApp : public providers::Provider
{
  public:
    explicit FastMCPApp(std::string name);

    const std::string& name() const
    {
        return name_;
    }

    struct ToolOptions
    {
        std::optional<std::string> description;
        /// Also list the tool to the model; by default only the app's UI sees it.
        bool model = false;
        /// The output schema; empty for none.
        Json output_schema = Json::object();
        std::optional<std::chrono::milliseconds> timeout;
        std::vector<server::AuthCheck> auth;
    };

    /// Register a tool the app's UI calls.
    /// @throws ValidationError for a name reserved for generated addresses or
    ///         one already registered.
    FastMCPApp& tool(std::string name, Json input_schema, tools::Tool::Fn fn);
    FastMCPApp& tool(std::string name, Json input_schema, tools::Tool::Fn fn, ToolOptions options);

    struct UiOptions
    {
        std::optional<std::string> description;
        std::optional<std::string> title;
        std::vector<std::string> tags;
        std::optional<std::vector<Icon>> icons;
        std::optional<Json> annotations;
        std::optional<std::chrono::milliseconds> timeout;
        std::vector<server::AuthCheck> auth;
    };

    using UiFn = std::function<prefab::PrefabApp(const Json& args)>;

    /// Register a UI tool: the model calls it and the host renders the Prefab
    /// UI it returns.
    FastMCPApp& ui(std::string name, Json input_schema, UiFn fn, UiOptions options = {});

    /// Register a prepared tool as an app tool. Visibility defaults to the app.
    tools::Tool& add_tool(tools::Tool tool);

    std::vector<tools::Tool> list_tools() const override;
    std::optional<tools::Tool> get_tool(const std::string& name) const override;

  private:
    tools::Tool& store(tools::Tool tool);

    std::string name_;
    std::vector<tools::Tool> tools_;
};

// ---------------------------------------------------------------------------
// Built-in apps
// ---------------------------------------------------------------------------

/// Ask the user to approve or reject an action (`request_approval`).
class Approval : public FastMCPApp
{
  public:
    struct Options
    {
        std::string title = "Approval Required";
        std::string approve_text = "Approve";
        std::string reject_text = "Reject";
        std::string approve_variant = "default";
        std::string reject_variant = "outline";
    };

    explicit Approval(std::string name = "Approval");
    Approval(std::string name, Options options);

  private:
    Options options_;
};

/// Ask the user to pick one of several options (`choose`).
class Choice : public FastMCPApp
{
  public:
    struct Options
    {
        std::string title = "Choose an Option";
        std::string variant = "outline";
    };

    explicit Choice(std::string name = "Choice");
    Choice(std::string name, Options options);

  private:
    Options options_;
};

/// A field of a FormInput model, with pydantic's validation rules.
struct FormField
{
    enum class Type
    {
        String,
        Integer,
        Number,
        Boolean,
        Secret,
        Date,
        Time,
        DateTime,
        Literal,
        List,
        Dict,
    };

    std::string name;
    Type type = Type::String;
    /// `T | None`: null is accepted.
    bool nullable = false;
    /// The default; a field without one is required.
    std::optional<Json> default_value;
    std::optional<std::string> title;
    std::optional<std::string> description;
    std::optional<std::size_t> min_length;
    std::optional<std::size_t> max_length;
    /// Numeric bounds, as given (an integer bound reads as one in messages).
    std::optional<Json> gt, ge, lt, le, multiple_of;
    std::optional<std::string> pattern;
    /// Literal: the accepted values (strings, numbers or booleans).
    std::vector<Json> choices;
    /// List: the item type (String, Integer, Number or Boolean).
    Type item_type = Type::String;
    /// UI hints, e.g. {"type": "textarea", "rows": 4}.
    Json ui = Json::object();
    /// Left out of the form and of the submitted data.
    bool exclude = false;
};

/// The model a FormInput collects.
struct FormModel
{
    std::string name;
    std::vector<FormField> fields;

    /// Validate @p data as the model would, booleans the form leaves out
    /// taking their defaults (false without one). Returns the fields in model
    /// order, as JSON.
    /// @throws ValidationError with the validation error text.
    nlohmann::ordered_json validate(const Json& data) const;
};

/// Collect a FormModel from the user through a validated form
/// (`collect_<model>`), submitted through the app tool `submit_form`.
class FormInput : public FastMCPApp
{
  public:
    struct Options
    {
        /// App name; the model name by default.
        std::optional<std::string> name;
        /// Card heading; the model name by default.
        std::optional<std::string> title;
        std::string submit_text = "Submit";
        /// The UI tool's name; `collect_<model, lowercased>` by default.
        std::optional<std::string> tool_name;
        /// What `submit_form` returns for valid data; the data as JSON by default.
        std::function<std::string(const nlohmann::ordered_json&)> on_submit;
        /// Send the submission result to the conversation as a message.
        bool send_message = false;
    };

    explicit FormInput(FormModel model);
    FormInput(FormModel model, Options options);

    const FormModel& model() const
    {
        return model_;
    }

  private:
    prefab::Component form(const std::string& submit_text, const Json& defaults) const;

    FormModel model_;
    Options options_;
};

/// Let the user upload files the model can then list and read
/// (`file_manager`, `store_files`, `list_files`, `read_file`).
class FileUpload : public FastMCPApp
{
  public:
    struct Options
    {
        std::int64_t max_file_size = 10 * 1024 * 1024;
        /// Cap on the decoded size of all stored files, across scopes.
        std::optional<std::int64_t> max_total_size;
        /// Stored files expire this long after upload.
        std::optional<double> file_ttl_seconds;
        std::string title = "File Upload";
        std::string description = "Drop files to upload them to the server. The model can then "
                                  "read and analyze them without using the context window.";
        std::string drop_label = "Drop files here";
    };

    /// @throws std::invalid_argument for a negative max_total_size or a TTL
    ///         that is not positive and finite.
    explicit FileUpload(std::string name = "Files");
    FileUpload(std::string name, Options options);

  protected:
    /// The scope files are stored under for a call with request `_meta`
    /// @p meta: the session on a handshake-era connection; on a 2026-07-28
    /// one, the authenticated user, or the process on stdio and in-memory
    /// transports.
    /// @throws fastmcpp::Error for an unauthenticated 2026-07-28 HTTP request,
    ///         which carries no client identity.
    virtual std::string scope_key(const Json& meta) const;

    /// Store @p files (objects with name, size, type and base64 data) and
    /// return the summaries of every file in the caller's scope.
    /// @throws std::runtime_error when the files exceed max_total_size.
    virtual nlohmann::ordered_json on_store(const Json& files, const Json& meta);
    /// Summaries (name, type, size, size_display, uploaded_at) of the
    /// caller's files.
    virtual nlohmann::ordered_json on_list(const Json& meta);
    /// File @p name with its text content, or content_base64 (the first
    /// 200 characters) for binary files.
    /// @throws std::runtime_error when there is no such file.
    virtual nlohmann::ordered_json on_read(const std::string& name, const Json& meta);

  private:
    struct Entry
    {
        nlohmann::ordered_json name;
        nlohmann::ordered_json size;
        nlohmann::ordered_json type;
        nlohmann::ordered_json data;
        std::string uploaded_at;
        std::optional<std::chrono::steady_clock::time_point> expires_at;
    };
    using Scope = std::vector<Entry>;

    void prune_expired(std::chrono::steady_clock::time_point now);
    static nlohmann::ordered_json summary(const Entry& entry);
    void register_tools();

    Options options_;
    std::recursive_mutex mutex_;
    std::vector<std::pair<std::string, Scope>> store_;
};

/// The decoded size of base64 text @p data (without decoding it).
std::int64_t b64_decoded_size(const std::string& data);
/// A size for people: "512 B", "1.5 KB", "10.0 MB".
std::string format_size(std::int64_t size);

} // namespace fastmcpp::apps