#include "fastmcpp/apps/app.hpp"

#include "../internal/pyjson.hpp"
#include "builtin.hpp"
#include "fastmcpp/exceptions.hpp"

#include <algorithm>

namespace fastmcpp::apps
{

namespace pyjson = internal::pyjson;
using prefab::Component;
using namespace detail;

namespace
{

void validate_app_tool_name(const std::string& name)
{
    if (parse_hashed_backend_name(name))
        throw ValidationError("Tool name " + pyjson::repr(name) +
                              " is reserved for generated tool addresses (__<12 lowercase "
                              "hex>_<name>). Choose a different tool name.");
}

Json app_meta(const std::string& app, const std::string& tool, Json ui)
{
    return Json{{"ui", std::move(ui)},
                {"fastmcp", {{"app", app}, {TOOL_HASH_META_KEY, hash_tool(app, tool)}}}};
}

} // namespace

// ---------------------------------------------------------------------------
// FastMCPApp
// ---------------------------------------------------------------------------

FastMCPApp::FastMCPApp(std::string name) : name_(std::move(name)) {}

tools::Tool& FastMCPApp::store(tools::Tool tool)
{
    for (const auto& existing : tools_)
        if (existing.name() == tool.name() && existing.version() == tool.version())
            throw ValidationError("Component already exists: tool:" + tool.name() + "@" +
                                  tool.version().value_or(""));
    tools_.push_back(std::move(tool));
    return tools_.back();
}

FastMCPApp& FastMCPApp::tool(std::string name, Json input_schema, tools::Tool::Fn fn)
{
    return tool(std::move(name), std::move(input_schema), std::move(fn), ToolOptions{});
}

FastMCPApp& FastMCPApp::tool(std::string name, Json input_schema, tools::Tool::Fn fn,
                             ToolOptions options)
{
    validate_app_tool_name(name);
    Json visibility = options.model ? Json::array({"app", "model"}) : Json::array({"app"});
    Json output = options.output_schema.is_object() && options.output_schema.empty()
                      ? Json()
                      : std::move(options.output_schema);
    tools::Tool t(name, std::move(input_schema), std::move(output), std::move(fn), std::nullopt,
                  std::move(options.description), std::nullopt);
    t.set_meta(app_meta(name_, name, Json{{"visibility", visibility}}));
    t.set_timeout(options.timeout);
    t.set_auth(std::move(options.auth));
    store(std::move(t));
    return *this;
}

FastMCPApp& FastMCPApp::ui(std::string name, Json input_schema, UiFn fn, UiOptions options)
{
    validate_app_tool_name(name);
    const std::string app = name_;
    tools::Tool::Fn body = [fn = std::move(fn), app](const Json& args)
    {
        prefab::CounterScope scope;
        return prefab::prefab_result(fn(args), app);
    };
    tools::Tool t(name, std::move(input_schema), Json(), std::move(body), std::move(options.title),
                  std::move(options.description), std::move(options.icons));
    t.set_meta(app_meta(
        name_, name,
        Json{{"resourceUri", PREFAB_RENDERER_URI}, {"visibility", Json::array({"model"})}}));
    if (options.annotations)
        t.set_annotations(std::move(*options.annotations));
    t.set_tags(std::move(options.tags));
    t.set_timeout(options.timeout);
    t.set_auth(std::move(options.auth));
    store(std::move(t));
    return *this;
}

tools::Tool& FastMCPApp::add_tool(tools::Tool tool)
{
    validate_app_tool_name(tool.name());
    Json meta = tool.meta() && tool.meta()->is_object() ? *tool.meta() : Json::object();
    if (!meta.contains("fastmcp") || !meta["fastmcp"].is_object())
        meta["fastmcp"] = Json::object();
    meta["fastmcp"]["app"] = name_;
    meta["fastmcp"][TOOL_HASH_META_KEY] = hash_tool(name_, tool.name());
    bool has_visibility = tool.app() && tool.app()->visibility.has_value();
    if (!meta.contains("ui") || !meta["ui"].is_object())
        meta["ui"] = Json::object();
    has_visibility = has_visibility || meta["ui"].contains("visibility");
    if (!has_visibility)
    {
        if (tool.app())
        {
            AppConfig app = *tool.app();
            app.visibility = std::vector<std::string>{"app"};
            tool.set_app(app);
        }
        else
        {
            meta["ui"]["visibility"] = Json::array({"app"});
        }
    }
    if (meta["ui"].empty())
        meta.erase("ui");
    tool.set_meta(std::move(meta));
    return store(std::move(tool));
}

std::vector<tools::Tool> FastMCPApp::list_tools() const
{
    return tools_;
}

std::optional<tools::Tool> FastMCPApp::get_tool(const std::string& name) const
{
    std::optional<tools::Tool> found;
    for (const auto& tool : tools_)
        if (tool.name() == name && (!found || tool.version() > found->version()))
            found = tool;
    return found;
}

namespace
{

const char* kSelectedSep = "\" \xE2\x80\x94 I selected: ";

} // namespace

// ---------------------------------------------------------------------------
// Approval
// ---------------------------------------------------------------------------

Approval::Approval(std::string name) : Approval(std::move(name), Options{}) {}

Approval::Approval(std::string name, Options options)
    : FastMCPApp(std::move(name)), options_(std::move(options))
{
    Json schema = object_schema(
        Json{{"summary",
              {{"type", "string"},
               {"description", "Brief description of the action requiring approval\n(shown "
                               "prominently to the user)."}}},
             {"details",
              nullable_string("Optional longer explanation, context, or\nconsequences of the "
                              "action.")},
             {"title", nullable_string("Heading for the approval card (default: \"Approval "
                                       "Required\").")},
             {"approve_text", nullable_string("Label for the approve button (default: "
                                              "\"Approve\").")},
             {"reject_text", nullable_string("Label for the reject button (default: \"Reject\").")},
             {"approve_variant",
              nullable_string("Button style \xE2\x80\x94 \"default\", \"destructive\",\n"
                              "\"success\", or \"info\".")},
             {"reject_variant", nullable_string("Button style for the reject button\n(same "
                                                "options plus \"outline\").")}},
        {"summary"});

    UiOptions ui_options;
    ui_options.description =
        "Request human approval before proceeding with an action.\n\nCall this tool proactively "
        "whenever you are about to take a\nsignificant or irreversible action and want the user "
        "to\nconfirm first. Do NOT wait for the user to ask you to seek\napproval \xE2\x80\x94 "
        "use your judgment about when confirmation is\nappropriate.\n\nThe user will see an "
        "approval card with the summary, optional\ndetails, and Approve/Reject buttons. When they "
        "click a button,\ntheir decision appears as a message in the conversation (as if\nthe "
        "user typed it), like:\n\n    \"Deploy v3.2 to production\" \xE2\x80\x94 I selected: "
        "Approve\n\nor:\n\n    \"Deploy v3.2 to production\" \xE2\x80\x94 I selected: "
        "Reject\n\nIMPORTANT: After calling this tool, you MUST stop and wait\nfor the user's "
        "response. Do not continue, do not take any\nother actions, do not generate further "
        "output until you see\nthe \"I selected:\" message. If approved, continue with the\n"
        "action. If rejected, acknowledge and ask how to proceed.";

    ui(
        "request_approval", std::move(schema),
        [this](const Json& raw)
        {
            using namespace prefab;
            const Json args = validate_call("request_approval", raw,
                                            {{"summary", Param::Kind::Str, true},
                                             {"details", Param::Kind::OptStr, false},
                                             {"title", Param::Kind::OptStr, false},
                                             {"approve_text", Param::Kind::OptStr, false},
                                             {"reject_text", Param::Kind::OptStr, false},
                                             {"approve_variant", Param::Kind::OptStr, false},
                                             {"reject_variant", Param::Kind::OptStr, false}});
            const std::string summary = args["summary"].get<std::string>();
            const auto details = opt_string(args, "details");
            const std::string title = or_default(opt_string(args, "title"), options_.title);
            const std::string approve =
                or_default(opt_string(args, "approve_text"), options_.approve_text);
            const std::string reject =
                or_default(opt_string(args, "reject_text"), options_.reject_text);
            const std::string approve_variant =
                or_default(opt_string(args, "approve_variant"), options_.approve_variant);
            const std::string reject_variant =
                or_default(opt_string(args, "reject_variant"), options_.reject_variant);

            Component body = Column().gap(3);
            body.add(Text(summary).css("font-medium"));
            if (details && !details->empty())
                body.add(Muted(*details));

            auto choice = [&](const std::string& label, const std::string& variant)
            {
                return Button(label).variant(variant).on_click(Actions{
                    SendMessage("\"" + summary + kSelectedSep + label), SetState("decided", true)});
            };

            Component view =
                Card()
                    .css("max-w-lg mx-auto")
                    .add(CardHeader().add(H3(title)))
                    .add(CardContent().add(body))
                    .add(CardFooter()
                             .add(If(state("decided")).add(Muted("Response sent.")))
                             .add(If(!state("decided"))
                                      .add(Row()
                                               .gap(2)
                                               .css("w-full justify-end")
                                               .add(choice(reject, reject_variant))
                                               .add(choice(approve, approve_variant)))));
            PrefabApp app;
            app.view = view;
            app.state = Json{{"decided", false}};
            return app;
        },
        std::move(ui_options));
}

// ---------------------------------------------------------------------------
// Choice
// ---------------------------------------------------------------------------

Choice::Choice(std::string name) : Choice(std::move(name), Options{}) {}

Choice::Choice(std::string name, Options options)
    : FastMCPApp(std::move(name)), options_(std::move(options))
{
    Json schema =
        object_schema(Json{{"prompt",
                            {{"type", "string"},
                             {"description", "The question or decision to present to the user."}}},
                           {"options",
                            {{"items", {{"type", "string"}}},
                             {"type", "array"},
                             {"description", "List of options the user can choose from."}}},
                           {"title", nullable_string("Optional heading for the card.")}},
                      {"prompt", "options"});

    UiOptions ui_options;
    ui_options.description =
        "Present the user with a set of options to choose from.\n\nCall this tool when you need "
        "the user to make a decision\nbetween discrete alternatives. Use it proactively "
        "\xE2\x80\x94 don't\nask the user to type their choice in chat when you can\npresent "
        "clean, clickable options instead.\n\nThe user will see a card with one button per "
        "option. When\nthey click one, their choice appears as a message in the\nconversation "
        "(as if the user typed it), like:\n\n    \"Which deployment strategy?\" \xE2\x80\x94 I "
        "selected: Blue-green\n\nIMPORTANT: After calling this tool, you MUST stop and wait\nfor "
        "the user's response. Do not continue or take any other\nactions until you see the \"I "
        "selected:\" message.";

    ui(
        "choose", std::move(schema),
        [this](const Json& raw)
        {
            using namespace prefab;
            const Json args = validate_call("choose", raw,
                                            {{"prompt", Param::Kind::Str, true},
                                             {"options", Param::Kind::StrList, true},
                                             {"title", Param::Kind::OptStr, false}});
            const std::string prompt = args["prompt"].get<std::string>();
            const std::string title = or_default(opt_string(args, "title"), options_.title);

            Component buttons = Column().gap(2).css("w-full");
            for (const auto& option : args["options"])
            {
                const std::string label = option.get<std::string>();
                buttons.add(Button(label)
                                .variant(options_.variant)
                                .css("w-full justify-start")
                                .on_click(Actions{SendMessage("\"" + prompt + kSelectedSep + label),
                                                  SetState("decided", true)}));
            }
            Component view = Card()
                                 .css("max-w-lg mx-auto")
                                 .add(CardHeader().add(H3(title)))
                                 .add(CardContent().add(Text(prompt).css("font-medium")))
                                 .add(CardFooter()
                                          .add(If(state("decided")).add(Muted("Response sent.")))
                                          .add(If(!state("decided")).add(buttons)));
            PrefabApp app;
            app.view = view;
            app.state = Json{{"decided", false}};
            return app;
        },
        std::move(ui_options));
}

} // namespace fastmcpp::apps
