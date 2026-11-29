#include "../internal/pyjson.hpp"
#include "../internal/pylax.hpp"
#include "../internal/pystr.hpp"
#include "builtin.hpp"
#include "fastmcpp/apps/app.hpp"
#include "fastmcpp/exceptions.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <variant>

namespace fastmcpp::apps
{

namespace pyjson = internal::pyjson;
using OJ = pyjson::OrderedJson;
using prefab::Component;
using namespace detail;
using namespace internal::pylax;

namespace
{

using Type = FormField::Type;

Constraints constraints_of(const FormField& f)
{
    Constraints c;
    c.min_length = f.min_length;
    c.max_length = f.max_length;
    c.gt = f.gt;
    c.ge = f.ge;
    c.lt = f.lt;
    c.le = f.le;
    c.multiple_of = f.multiple_of;
    c.pattern = f.pattern;
    return c;
}

Result validate_scalar(Type type, const Json& v)
{
    switch (type)
    {
    case Type::String:
    case Type::Secret:
        return validate_string(v);
    case Type::Integer:
        return validate_int(v);
    case Type::Number:
        return validate_float(v);
    case Type::Boolean:
        return validate_bool(v);
    case Type::Date:
        return validate_date(v);
    case Type::Time:
        return validate_time(v);
    case Type::DateTime:
        return validate_datetime(v);
    case Type::Dict:
        if (!v.is_object())
            return Issue{"dict_type", "Input should be a valid dictionary"};
        return to_oj(v);
    default:
        return Issue{"string_type", "Input should be a valid string"};
    }
}

// Validate one field's value; errors go to @p errors.
std::optional<OJ> validate_field(const FormField& f, const Json& v,
                                 std::vector<pyjson::LineError>& errors)
{
    auto fail = [&](const std::string& loc, const Issue& issue, const Json& input)
    {
        errors.push_back({loc, issue.type, issue.msg, to_oj(input)});
        return std::nullopt;
    };
    if (v.is_null() && f.nullable)
        return OJ(nullptr);
    if (f.type == Type::Literal)
    {
        Result r = validate_literal(f.choices, v);
        if (auto* issue = std::get_if<Issue>(&r))
            return fail(f.name, *issue, v);
        return std::get<OJ>(r);
    }
    if (f.type == Type::List)
    {
        if (!v.is_array())
            return fail(f.name, Issue{"list_type", "Input should be a valid list"}, v);
        OJ out = OJ::array();
        bool ok = true;
        for (std::size_t i = 0; i < v.size(); ++i)
        {
            Result r = validate_scalar(f.item_type, v[i]);
            if (auto* issue = std::get_if<Issue>(&r))
            {
                fail(f.name + "." + std::to_string(i), *issue, v[i]);
                ok = false;
            }
            else
            {
                out.push_back(std::get<OJ>(r));
            }
        }
        if (!ok)
            return std::nullopt;
        if (f.min_length && out.size() < *f.min_length)
            return fail(
                f.name,
                Issue{"too_short", "List should have at least " + plural(*f.min_length, "item") +
                                       " after validation, not " + std::to_string(out.size())},
                v);
        if (f.max_length && out.size() > *f.max_length)
            return fail(
                f.name,
                Issue{"too_long", "List should have at most " + plural(*f.max_length, "item") +
                                      " after validation, not " + std::to_string(out.size())},
                v);
        return out;
    }
    Result r = validate_scalar(f.type, v);
    if (auto* issue = std::get_if<Issue>(&r))
        return fail(f.name, *issue, v);
    OJ value = std::get<OJ>(r);
    std::optional<Issue> constraint;
    if (f.type == Type::Integer || f.type == Type::Number)
        constraint = check_numeric(f.type == Type::Integer, constraints_of(f), value);
    else if (f.type == Type::String || f.type == Type::Secret)
        constraint =
            check_string(f.type == Type::Secret, constraints_of(f), value.get<std::string>());
    if (constraint)
        return fail(f.name, *constraint, v);
    if (f.type == Type::Secret)
        return OJ(value.get<std::string>().empty() ? "" : "**********");
    return value;
}

// ---------------------------------------------------------------------------
// The form
// ---------------------------------------------------------------------------

std::string humanize(const std::string& name)
{
    std::string text = name;
    std::replace(text.begin(), text.end(), '_', ' ');
    return internal::pystr::title(text);
}

std::string py_str(const Json& value)
{
    return pyjson::str(to_oj(value));
}

std::optional<Component> field_component(const FormField& f, const Json& defaults)
{
    using namespace prefab;
    if (f.exclude)
        return std::nullopt;
    const bool required = !f.nullable && !f.default_value;
    const std::string label_text = or_default(f.title, humanize(f.name));
    const std::string placeholder = or_default(f.description, label_text);
    Json def = nullptr;
    if (defaults.is_object() && defaults.contains(f.name))
        def = defaults[f.name];
    else if (f.default_value)
        def = *f.default_value;
    const Json min_bound = f.ge ? *f.ge : f.gt ? *f.gt : Json();
    const Json max_bound = f.le ? *f.le : f.lt ? *f.lt : Json();

    auto labeled = [&](Component control)
    { return Column().gap(2).add(Label(label_text, !required)).add(std::move(control)); };
    auto lengths = [&](Component& c)
    {
        if (f.min_length)
            c.set("minLength", *f.min_length);
        if (f.max_length)
            c.set("maxLength", *f.max_length);
    };

    if (f.ui.is_object() && f.ui.value("type", Json()) == "textarea")
    {
        Component area = Textarea(f.name);
        area.placeholder(placeholder);
        if (def.is_string())
            area.value(def);
        if (f.ui.contains("rows") && !f.ui["rows"].is_null())
            area.set("rows", f.ui["rows"]);
        area.required(required);
        lengths(area);
        return labeled(std::move(area));
    }
    switch (f.type)
    {
    case Type::Literal:
    {
        Component select = Select(f.name);
        select.placeholder(placeholder).required(required);
        for (const auto& choice : f.choices)
        {
            const std::string text = py_str(choice);
            select.add(SelectOption(text, humanize(text), py_equal(def, choice)));
        }
        return labeled(std::move(select));
    }
    case Type::Boolean:
        return Checkbox(f.name, label_text).value(!def.is_null() && pyjson::truthy(to_oj(def)));
    case Type::Secret:
    {
        Component input = Input(f.name, "password");
        input.placeholder(placeholder).required(required);
        lengths(input);
        return labeled(std::move(input));
    }
    case Type::Date:
    case Type::Time:
    case Type::DateTime:
    {
        Component input = Input(f.name, f.type == Type::Date   ? "date"
                                        : f.type == Type::Time ? "time"
                                                               : "datetime-local");
        if (def.is_string())
            input.value(def);
        input.required(required);
        return labeled(std::move(input));
    }
    case Type::Integer:
    case Type::Number:
    {
        Component input = Input(f.name, "number");
        input.placeholder(placeholder);
        if (!def.is_null())
            input.value(py_str(def));
        input.required(required);
        if (!min_bound.is_null())
            input.set("min", min_bound.get<double>());
        if (!max_bound.is_null())
            input.set("max", max_bound.get<double>());
        if (f.multiple_of)
            input.set("step", f.multiple_of->get<double>());
        return labeled(std::move(input));
    }
    case Type::List:
    case Type::Dict:
        return std::nullopt;
    default:
        break;
    }
    const std::string lowered = internal::pystr::lower(f.name);
    auto has = [&](const char* part) { return lowered.find(part) != std::string::npos; };
    std::string input_type = "text";
    if (has("email"))
        input_type = "email";
    else if (has("password"))
        input_type = "password";
    else if (has("phone") || has("tel"))
        input_type = "tel";
    else if (has("url") || has("website"))
        input_type = "url";
    Component input = Input(f.name, input_type);
    input.placeholder(placeholder);
    if (def.is_string())
        input.value(def);
    input.required(required);
    lengths(input);
    if (f.pattern)
        input.set("pattern", *f.pattern);
    return labeled(std::move(input));
}

const char* kDefaultDescription =
    "Optional suggested response \xE2\x80\x94 a partial dict of form\nfield values keyed by field "
    "name. The form renders with\nthose values pre-filled so the user can confirm or edit\nrather "
    "than start from a blank form. Use this when you\nalready know (or can infer) what the answer "
    "should be.\nRequires prefab-ui>=0.19.1; silently ignored on older\nversions.";

} // namespace

// ---------------------------------------------------------------------------
// FormModel
// ---------------------------------------------------------------------------

nlohmann::ordered_json FormModel::validate(const Json& raw) const
{
    OJ data = OJ::object();
    if (raw.is_object())
        for (const auto& [key, value] : raw.items())
            data[key] = to_oj(value);
    for (const auto& f : fields)
        if (f.type == Type::Boolean && !f.nullable && !data.contains(f.name))
            data[f.name] = f.default_value ? to_oj(*f.default_value) : OJ(false);
    const Json input = Json::parse(data.dump());

    std::vector<pyjson::LineError> errors;
    OJ out = OJ::object();
    for (const auto& f : fields)
    {
        auto it = input.find(f.name);
        if (it == input.end())
        {
            if (f.default_value)
            {
                if (!f.exclude)
                    out[f.name] = to_oj(*f.default_value);
                continue;
            }
            errors.push_back({f.name, "missing", "Field required", data});
            continue;
        }
        auto value = validate_field(f, *it, errors);
        if (value && !f.exclude)
            out[f.name] = std::move(*value);
    }
    if (!errors.empty())
        throw ValidationError(pyjson::validation_error_str(name, errors));
    return out;
}

// ---------------------------------------------------------------------------
// FormInput
// ---------------------------------------------------------------------------

FormInput::FormInput(FormModel model) : FormInput(std::move(model), Options{}) {}

FormInput::FormInput(FormModel model, Options options)
    : FastMCPApp(options.name && !options.name->empty() ? *options.name : model.name),
      model_(std::move(model)), options_(std::move(options))
{
    const std::string model_name = model_.name;
    const std::string title = or_default(options_.title, model_name);
    const std::string tool_name =
        or_default(options_.tool_name, "collect_" + internal::pystr::lower(model_name));

    ToolOptions submit;
    submit.description = "Validate and process form submission.";
    submit.output_schema = Json{{"properties", {{"result", {{"type", "string"}}}}},
                                {"required", Json::array({"result"})},
                                {"type", "object"},
                                {"x-fastmcp-wrap-result", true}};
    tool(
        "submit_form", object_schema(Json{{"data", nullable_dict()}}),
        [this](const Json& raw)
        {
            const Json args =
                validate_call("submit_form", raw, {{"data", Param::Kind::OptDict, false}});
            const Json data =
                args.contains("data") && args["data"].is_object() ? args["data"] : Json::object();
            OJ validated;
            try
            {
                validated = model_.validate(data);
            }
            catch (const ValidationError& e)
            {
                throw std::runtime_error(e.what());
            }
            if (options_.on_submit)
                return Json(options_.on_submit(validated));
            return Json(pyjson::dumps(validated));
        },
        std::move(submit));

    UiOptions ui_options;
    ui_options.description = "Collect " + model_name +
                             " information from the user via a form. Call this tool when you need "
                             "the user to provide " +
                             model_name +
                             " data. The user will see a validated form. After calling this tool, "
                             "STOP and wait for the user to submit.";
    Json schema = object_schema(
        Json{{"prompt",
              {{"type", "string"}, {"description", "Tell the user what you need and why."}}},
             {"title", nullable_string("Optional heading for the form card.")},
             {"submit_text", nullable_string("Optional label for the submit button.")},
             {"default", nullable_dict(kDefaultDescription)}},
        {"prompt"});
    ui(
        tool_name, std::move(schema),
        [this, title, tool_name](const Json& raw)
        {
            using namespace prefab;
            const Json args = validate_call(tool_name, raw,
                                            {{"prompt", Param::Kind::Str, true},
                                             {"title", Param::Kind::OptStr, false},
                                             {"submit_text", Param::Kind::OptStr, false},
                                             {"default", Param::Kind::OptDict, false}});
            const std::string prompt = args["prompt"].get<std::string>();
            const std::string heading = or_default(opt_string(args, "title"), title);
            const std::string submit_text =
                or_default(opt_string(args, "submit_text"), options_.submit_text);
            Json defaults =
                args.contains("default") && args["default"].is_object() && !args["default"].empty()
                    ? args["default"]
                    : Json();

            PrefabApp app;
            app.view = Card()
                           .css("max-w-lg mx-auto")
                           .add(CardHeader().add(H3(heading)))
                           .add(CardContent().add(
                               Column().gap(4).add(Muted(prompt)).add(form(submit_text, defaults))))
                           .add(CardFooter().add(If(state("submitted")).add(Muted("Submitted."))));
            app.state = Json{{"submitted", false}};
            return app;
        },
        std::move(ui_options));
}

prefab::Component FormInput::form(const std::string& submit_text, const Json& defaults) const
{
    using namespace prefab;
    if (defaults.is_object())
    {
        std::set<std::string> unknown;
        for (const auto& [key, value] : defaults.items())
        {
            bool known = false;
            for (const auto& f : model_.fields)
                known = known || f.name == key;
            if (!known)
                unknown.insert(key);
        }
        if (!unknown.empty())
        {
            OJ names = OJ::array();
            for (const auto& n : unknown)
                names.push_back(n);
            throw std::invalid_argument("defaults contains unknown field(s) for " + model_.name +
                                        ": " + pyjson::repr(names));
        }
    }
    std::vector<Action> on_success;
    if (options_.send_message)
        on_success.push_back(SendMessage(result()));
    on_success.push_back(SetState("submitted", true));
    Component form = Form().on_submit(
        Actions(std::vector<Action>{CallTool("submit_form").on_success(Actions(on_success))}));
    for (const auto& f : model_.fields)
        if (auto c = field_component(f, defaults))
            form.add(std::move(*c));
    form.add(Button(submit_text));
    return form;
}

} // namespace fastmcpp::apps
