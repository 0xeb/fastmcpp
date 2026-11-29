#include "fastmcpp/apps/prefab.hpp"

#include "../internal/pyjson.hpp"
#include "fastmcpp/apps/config.hpp"

#include <cmath>
#include <regex>
#include <set>
#include <stdexcept>

namespace fastmcpp::apps::prefab
{

namespace
{

constexpr int kPrecPipe = 1;
constexpr int kPrecTernary = 2;
constexpr int kPrecOr = 3;
constexpr int kPrecAnd = 4;
constexpr int kPrecNot = 5;
constexpr int kPrecComp = 6;
constexpr int kPrecAdd = 7;
constexpr int kPrecMul = 8;
constexpr int kPrecUnary = 9;
constexpr int kPrecAtom = 10;

// Automatic-name counters (`input_1`, `_loop_1`, ...) of the current scope.
thread_local std::map<std::string, int> t_counters;

std::string generate_key(const std::string& prefix)
{
    return prefix + "_" + std::to_string(++t_counters[prefix]);
}

std::string number_text(const Json& value)
{
    if (value.is_number_float())
        return internal::pyjson::float_repr(value.get<double>());
    return value.dump();
}

// A template string's parts joined as an expression:
// "a {{ x }} b" -> "'a ' + x + ' b'".
std::string expand_template_string(const std::string& text)
{
    static const std::regex pattern(R"(\{\{\s*([\s\S]*?)\s*\}\})");
    std::vector<std::string> parts;
    std::size_t last = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), pattern);
         it != std::sregex_iterator(); ++it)
    {
        const auto& m = *it;
        const std::string before =
            text.substr(last, static_cast<std::size_t>(m.position(0)) - last);
        if (!before.empty())
            parts.push_back("'" + before + "'");
        parts.push_back(m.str(1));
        last = static_cast<std::size_t>(m.position(0) + m.length(0));
    }
    const std::string after = text.substr(last);
    if (!after.empty())
        parts.push_back("'" + after + "'");
    if (parts.empty())
        return "''";
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i)
        out += (i ? " + " : "") + parts[i];
    return out;
}

std::string format_scalar(const Json& value)
{
    if (value.is_boolean())
        return value.get<bool>() ? "true" : "false";
    if (value.is_number())
        return number_text(value);
    if (value.is_null())
        return "null";
    if (value.is_string())
    {
        const std::string text = value.get<std::string>();
        if (text.find("{{") != std::string::npos)
            return expand_template_string(text);
        return "'" + text + "'";
    }
    return value.dump();
}

std::string format_pipe_arg(const Operand& arg)
{
    if (arg.is_rx())
        return arg.rx().str();
    const Json& value = arg.literal();
    if (value.is_boolean())
        return value.get<bool>() ? "true" : "false";
    if (value.is_number())
        return number_text(value);
    std::string text = value.is_string() ? value.get<std::string>()
                       : value.is_null() ? std::string("None")
                                         : value.dump();
    if (text.find(' ') != std::string::npos)
        return "'" + text + "'";
    return text;
}

std::string resolve_operand(const Operand& value, int min_prec, bool strict = false)
{
    if (!value.is_rx())
        return format_scalar(value.literal());
    const Rx& rx = value.rx();
    const bool parens = strict ? rx.prec() <= min_prec : rx.prec() < min_prec;
    return parens ? "(" + rx.key() + ")" : rx.key();
}

int op_prec(const std::string& op)
{
    if (op == "+" || op == "-")
        return kPrecAdd;
    if (op == "*" || op == "/" || op == "%")
        return kPrecMul;
    if (op == "&&")
        return kPrecAnd;
    if (op == "||")
        return kPrecOr;
    return kPrecComp;
}

Rx binop(const std::string& op, const Operand& left, const Operand& right)
{
    const int prec = op_prec(op);
    const bool strict = op == "-" || op == "/" || op == "%" || op == "&&" || op == "||";
    return Rx::expression(
        resolve_operand(left, prec) + " " + op + " " + resolve_operand(right, prec, strict), prec);
}

std::string merge_classes(const std::vector<std::optional<std::string>>& classes)
{
    std::string out;
    for (const auto& c : classes)
        if (c && !c->empty())
            out += (out.empty() ? "" : " ") + *c;
    return out;
}

// Drop null members recursively, as the reference's exclude_none does for
// model fields; values the caller put inside plain JSON are kept.
Json resolve_tool(const std::string& tool, const ToolResolver* resolver)
{
    if (resolver && *resolver)
        return (*resolver)(tool);
    return tool;
}

} // namespace

// ---------------------------------------------------------------------------
// Rx
// ---------------------------------------------------------------------------

Operand::Operand(const Rx& rx) : rx_(std::make_shared<const Rx>(rx)) {}
Operand::Operand(std::string text) : literal_(std::move(text)) {}
Operand::Operand(const char* text) : literal_(text) {}
Operand::Operand(bool value) : literal_(value) {}
Operand::Operand(int value) : literal_(value) {}
Operand::Operand(long long value) : literal_(value) {}
Operand::Operand(double value) : literal_(value) {}
Operand::Operand(std::nullptr_t) : literal_(nullptr) {}

const Rx& Operand::rx() const
{
    return *rx_;
}

Rx::Rx(std::string key) : key_(std::move(key)), prec_(kPrecAtom) {}
Rx::Rx(std::string key, int prec) : key_(std::move(key)), prec_(prec) {}

Rx Rx::expression(std::string key, int prec)
{
    return Rx(std::move(key), prec);
}

Rx Rx::attr(const std::string& name) const
{
    return Rx(key_ + "." + name, kPrecAtom);
}

Rx Rx::operator[](const Operand& index) const
{
    std::string text;
    if (index.is_rx())
        text = index.rx().str();
    else if (index.literal().is_string())
        text = index.literal().get<std::string>();
    else
        text = number_text(index.literal());
    return Rx(key_ + "." + text, kPrecAtom);
}

Rx Rx::then(const Operand& if_true, const Operand& if_false) const
{
    const int branch = kPrecTernary + 1;
    return Rx(resolve_operand(Operand(*this), kPrecTernary) + " ? " +
                  resolve_operand(if_true, branch) + " : " + resolve_operand(if_false, branch),
              kPrecTernary);
}

Rx Rx::pipe(const std::string& name, std::optional<Operand> arg) const
{
    std::string text = key_ + " | " + name;
    if (arg && !(!arg->is_rx() && arg->literal().is_null()))
        text += ":" + format_pipe_arg(*arg);
    return Rx(std::move(text), kPrecPipe);
}

namespace
{
std::optional<Operand> opt_arg(const std::optional<std::string>& value)
{
    if (!value)
        return std::nullopt;
    return Operand(*value);
}
std::optional<Operand> opt_arg(const std::optional<int>& value)
{
    if (!value)
        return std::nullopt;
    return Operand(*value);
}
} // namespace

Rx Rx::currency(std::optional<std::string> code) const
{
    return pipe("currency", opt_arg(code));
}
Rx Rx::percent(std::optional<int> decimals) const
{
    return pipe("percent", opt_arg(decimals));
}
Rx Rx::number(std::optional<int> decimals) const
{
    return pipe("number", opt_arg(decimals));
}
Rx Rx::round(int decimals) const
{
    return pipe("round", Operand(decimals));
}
Rx Rx::compact(std::optional<int> decimals) const
{
    return pipe("compact", opt_arg(decimals));
}
Rx Rx::abs() const
{
    return pipe("abs");
}
Rx Rx::date(std::optional<std::string> format) const
{
    return pipe("date", opt_arg(format));
}
Rx Rx::time() const
{
    return pipe("time");
}
Rx Rx::datetime() const
{
    return pipe("datetime");
}
Rx Rx::upper() const
{
    return pipe("upper");
}
Rx Rx::lower() const
{
    return pipe("lower");
}
Rx Rx::truncate(int max_length) const
{
    return pipe("truncate", Operand(max_length));
}
Rx Rx::pluralize(std::optional<std::string> word) const
{
    return pipe("pluralize", opt_arg(word));
}
Rx Rx::length() const
{
    return pipe("length");
}
Rx Rx::join(std::optional<std::string> separator) const
{
    return pipe("join", opt_arg(separator));
}
Rx Rx::first() const
{
    return pipe("first");
}
Rx Rx::last() const
{
    return pipe("last");
}
Rx Rx::selectattr(const std::string& attr) const
{
    return pipe("selectattr", Operand(attr));
}
Rx Rx::rejectattr(const std::string& attr) const
{
    return pipe("rejectattr", Operand(attr));
}
Rx Rx::default_(const Operand& value) const
{
    return pipe("default", value);
}

#define FASTMCPP_PREFAB_BINOP(OP, TEXT)                                                            \
    Rx operator OP(const Rx& left, const Operand& right)                                           \
    {                                                                                              \
        return binop(TEXT, Operand(left), right);                                                  \
    }                                                                                              \
    Rx operator OP(const Rx& left, const Rx& right)                                                \
    {                                                                                              \
        return binop(TEXT, Operand(left), Operand(right));                                         \
    }
#define FASTMCPP_PREFAB_RBINOP(OP, TEXT)                                                           \
    Rx operator OP(const Operand& left, const Rx& right)                                           \
    {                                                                                              \
        return binop(TEXT, left, Operand(right));                                                  \
    }

FASTMCPP_PREFAB_BINOP(+, "+")
FASTMCPP_PREFAB_RBINOP(+, "+")
FASTMCPP_PREFAB_BINOP(-, "-")
FASTMCPP_PREFAB_RBINOP(-, "-")
FASTMCPP_PREFAB_BINOP(*, "*")
FASTMCPP_PREFAB_RBINOP(*, "*")
FASTMCPP_PREFAB_BINOP(/, "/")
FASTMCPP_PREFAB_RBINOP(/, "/")
FASTMCPP_PREFAB_BINOP(%, "%")
FASTMCPP_PREFAB_RBINOP(%, "%")
FASTMCPP_PREFAB_BINOP(==, "==")
FASTMCPP_PREFAB_BINOP(!=, "!=")
FASTMCPP_PREFAB_BINOP(>, ">")
FASTMCPP_PREFAB_BINOP(>=, ">=")
FASTMCPP_PREFAB_BINOP(<, "<")
FASTMCPP_PREFAB_BINOP(<=, "<=")
FASTMCPP_PREFAB_BINOP(&&, "&&")
FASTMCPP_PREFAB_RBINOP(&&, "&&")
FASTMCPP_PREFAB_BINOP(||, "||")
FASTMCPP_PREFAB_RBINOP(||, "||")

#undef FASTMCPP_PREFAB_BINOP
#undef FASTMCPP_PREFAB_RBINOP

Rx operator!(const Rx& operand)
{
    return Rx::expression("!" + resolve_operand(Operand(operand), kPrecAtom), kPrecNot);
}

Rx operator-(const Rx& operand)
{
    return Rx::expression("-" + resolve_operand(Operand(operand), kPrecUnary), kPrecUnary);
}

Rx operator+(const Rx& operand)
{
    return Rx::expression("+" + resolve_operand(Operand(operand), kPrecUnary), kPrecUnary);
}

void to_json(Json& j, const Rx& rx)
{
    j = rx.str();
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

Action::Action(std::string action, Json fields)
    : action_(std::move(action)), fields_(fields.is_object() ? std::move(fields) : Json::object())
{
}

Action& Action::on_success(Actions actions)
{
    on_success_ = std::make_shared<Actions>(std::move(actions));
    return *this;
}

Action& Action::on_error(Actions actions)
{
    on_error_ = std::make_shared<Actions>(std::move(actions));
    return *this;
}

Action& Action::set(const std::string& key, Json value)
{
    fields_[key] = std::move(value);
    return *this;
}

Action& Action::description(std::string text)
{
    return set("description", std::move(text));
}

Action& Action::variant(std::string variant)
{
    return set("variant", std::move(variant));
}

Action& Action::duration(int milliseconds)
{
    return set("duration", milliseconds);
}

Json Action::to_json(const ToolResolver* resolver) const
{
    Json out = Json::object();
    if (on_success_)
        out["onSuccess"] = on_success_->to_json(resolver);
    if (on_error_)
        out["onError"] = on_error_->to_json(resolver);
    out["action"] = action_;
    for (const auto& [key, value] : fields_.items())
        if (!value.is_null())
            out[key] = value;
    if (action_ == "toolCall" && out.contains("tool") && out["tool"].is_string())
    {
        out["tool"] = resolve_tool(out["tool"].get<std::string>(), resolver);
        if (!out.contains("arguments"))
            out["arguments"] = Json::object();
    }
    return out;
}

Actions::Actions(Action action) : actions_{std::move(action)}, list_(false) {}
Actions::Actions(std::vector<Action> actions) : actions_(std::move(actions)), list_(true) {}
Actions::Actions(std::initializer_list<Action> actions) : actions_(actions), list_(true) {}

Json Actions::to_json(const ToolResolver* resolver) const
{
    if (!list_ && actions_.size() == 1)
        return actions_.front().to_json(resolver);
    Json out = Json::array();
    for (const auto& action : actions_)
        out.push_back(action.to_json(resolver));
    return out;
}

Action CallTool(RxStr tool, Json arguments)
{
    Action action("toolCall", Json{{"tool", tool.text}});
    action.set("arguments", arguments.is_null() ? Json::object() : std::move(arguments));
    return action;
}

Action SetState(std::string key, Json value)
{
    Action action("setState", Json{{"key", std::move(key)}});
    action.set("value", std::move(value));
    return action;
}

Action ShowToast(RxStr message)
{
    return Action("showToast", Json{{"message", message.text}});
}

Action SendMessage(RxStr content)
{
    return Action("sendMessage", Json{{"content", content.text}});
}

Action OpenLink(std::string url)
{
    return Action("openLink", Json{{"url", std::move(url)}});
}

// ---------------------------------------------------------------------------
// Components
// ---------------------------------------------------------------------------

Component::Component(std::string type, bool container)
    : type_(std::move(type)), container_(container)
{
}

Component& Component::id(std::string id)
{
    return set("id", std::move(id));
}

Component& Component::aria_label(std::string label)
{
    return set("ariaLabel", std::move(label));
}

Component& Component::css(std::string css_class)
{
    css_ = std::move(css_class);
    return *this;
}

Component& Component::style(Json style)
{
    return set("style", std::move(style));
}

Component& Component::on_mount(Actions actions)
{
    return set_action("onMount", std::move(actions));
}

Component& Component::set(const std::string& key, Json value)
{
    fields_[key] = std::move(value);
    return *this;
}

Component& Component::set_action(const std::string& key, Actions actions)
{
    actions_.erase(key);
    actions_.emplace(key, std::move(actions));
    return *this;
}

Component& Component::add(Component child)
{
    children_.push_back(std::move(child));
    return *this;
}

Component& Component::children(std::vector<Component> children)
{
    children_ = std::move(children);
    return *this;
}

Component& Component::let(Json bindings)
{
    Json merged =
        fields_.contains("let") && fields_["let"].is_object() ? fields_["let"] : Json::object();
    for (const auto& [key, value] : bindings.items())
        merged[key] = value;
    return set("let", std::move(merged));
}

Component& Component::gap(int gap)
{
    gap_ = "gap-" + std::to_string(gap);
    return *this;
}

Component& Component::gap(std::optional<int> x, std::optional<int> y)
{
    gap_ = merge_classes(
        {x ? std::optional<std::string>("gap-x-" + std::to_string(*x)) : std::nullopt,
         y ? std::optional<std::string>("gap-y-" + std::to_string(*y)) : std::nullopt});
    return *this;
}

Component& Component::align(std::string align)
{
    if (layout_)
        align_ = std::move(align);
    else
        set("align", std::move(align));
    return *this;
}

Component& Component::justify(std::string justify)
{
    justify_ = std::move(justify);
    return *this;
}

Component& Component::columns(int columns)
{
    columns_ = columns;
    return *this;
}

void Component::set_typography(const char* css_class, bool on)
{
    for (auto& entry : typography_)
        if (std::string(entry.first) == css_class)
        {
            entry.second = on;
            return;
        }
    typography_.emplace_back(css_class, on);
}

Component& Component::bold(bool on)
{
    set_typography("font-bold", on);
    return *this;
}
Component& Component::italic(bool on)
{
    set_typography("italic", on);
    return *this;
}
Component& Component::underline(bool on)
{
    set_typography("underline", on);
    return *this;
}
Component& Component::strikethrough(bool on)
{
    set_typography("line-through", on);
    return *this;
}
Component& Component::uppercase(bool on)
{
    set_typography("uppercase", on);
    return *this;
}
Component& Component::lowercase(bool on)
{
    set_typography("lowercase", on);
    return *this;
}
Component& Component::code(bool on)
{
    if (type_ == "Span" || type_ == "Link")
        return set("code", on);
    set_typography("font-mono", on);
    return *this;
}
Component& Component::text_align(std::string align)
{
    text_align_ = std::move(align);
    return *this;
}

Component& Component::variant(std::string variant)
{
    return set("variant", std::move(variant));
}
Component& Component::size(std::string size)
{
    return set("size", std::move(size));
}
Component& Component::label(RxStr label)
{
    return set("label", label.text);
}
Component& Component::icon(std::string icon)
{
    return set("icon", std::move(icon));
}
Component& Component::name(std::string name)
{
    return set("name", std::move(name));
}
Component& Component::value(Json value)
{
    return set("value", std::move(value));
}
Component& Component::placeholder(std::string placeholder)
{
    return set("placeholder", std::move(placeholder));
}
Component& Component::description(std::string description)
{
    return set("description", std::move(description));
}
Component& Component::disabled(bool on)
{
    return set("disabled", on);
}
Component& Component::required(bool on)
{
    return set("required", on);
}
Component& Component::on_click(Actions actions)
{
    return set_action("onClick", std::move(actions));
}
Component& Component::on_change(Actions actions)
{
    return set_action("onChange", std::move(actions));
}
Component& Component::on_submit(Actions actions)
{
    return set_action("onSubmit", std::move(actions));
}

std::optional<std::string> Component::state_name() const
{
    auto it = fields_.find("name");
    if (it == fields_.end() || !it->is_string())
        return std::nullopt;
    return it->get<std::string>();
}

Rx Component::rx() const
{
    auto name = state_name();
    if (!name)
        throw std::logic_error(type_ + ".rx() requires a name");
    return Rx(*name);
}

Rx Component::loop_item() const
{
    if (!loop_name_)
        throw std::logic_error("loop_item() requires a ForEach");
    return Rx(*loop_name_);
}

Rx Component::loop_index() const
{
    if (!loop_name_)
        throw std::logic_error("loop_index() requires a ForEach");
    return Rx(*loop_name_ + "_idx");
}

std::optional<std::string> Component::css_class() const
{
    std::optional<std::string> derived;
    if (layout_)
    {
        std::optional<std::string> cols =
            columns_ ? std::optional<std::string>("grid-cols-" + std::to_string(*columns_))
                     : std::nullopt;
        derived = merge_classes(
            {gap_, cols, align_ ? std::optional<std::string>("items-" + *align_) : std::nullopt,
             justify_ ? std::optional<std::string>("justify-" + *justify_) : std::nullopt});
    }
    else if (text_)
    {
        std::vector<std::optional<std::string>> parts;
        static const char* order[] = {"font-bold", "italic",    "underline", "line-through",
                                      "uppercase", "lowercase", "font-mono"};
        for (const char* cls : order)
            for (const auto& entry : typography_)
                if (entry.second && std::string(entry.first) == cls)
                    parts.emplace_back(cls);
        if (text_align_)
            parts.emplace_back("text-" + *text_align_);
        derived = merge_classes(parts);
    }
    else if (spacing_)
    {
        derived = spacing_;
    }
    std::string merged = merge_classes({derived, css_});
    if (merged.empty())
        return std::nullopt;
    return merged;
}

Json Component::to_json(const ToolResolver* resolver) const
{
    if (type_ == "If" || type_ == "Elif" || type_ == "Else")
        throw std::invalid_argument(type_ +
                                    " is serialized by its parent; it cannot be the root view");
    Json out = Json::object();
    for (const auto& [key, value] : fields_.items())
        if (!value.is_null())
            out[key] = value;
    out["type"] = type_;
    if (auto cls = css_class())
        out["cssClass"] = *cls;
    for (const auto& [key, actions] : actions_)
        out[key] = actions.to_json(resolver);
    if (container_)
    {
        if (!children_.empty())
            out["children"] = serialize_children(children_, resolver);
    }
    else if (type_ == "Text" && !children_.empty())
    {
        Json kids = Json::array();
        for (const auto& child : children_)
            kids.push_back(child.to_json(resolver));
        out["children"] = std::move(kids);
        out.erase("content");
    }
    return out;
}

namespace
{
Json to_case(const Component& node, const ToolResolver* resolver)
{
    std::string when = node.to_condition();
    Json out = {{"when", when}};
    if (!node.child_nodes().empty())
        out["children"] = serialize_children(node.child_nodes(), resolver);
    return out;
}
} // namespace

Json serialize_children(const std::vector<Component>& children, const ToolResolver* resolver)
{
    Json result = Json::array();
    std::size_t i = 0;
    while (i < children.size())
    {
        const Component& child = children[i];
        if (child.type() == "If")
        {
            Json cases = Json::array({to_case(child, resolver)});
            std::optional<Json> else_children;
            ++i;
            while (i < children.size())
            {
                const std::string& t = children[i].type();
                if (t == "Elif")
                {
                    cases.push_back(to_case(children[i], resolver));
                    ++i;
                }
                else if (t == "Else")
                {
                    else_children = serialize_children(children[i].child_nodes(), resolver);
                    ++i;
                    break;
                }
                else
                {
                    break;
                }
            }
            Json node = {{"type", "Condition"}, {"cases", std::move(cases)}};
            if (else_children && !else_children->empty())
                node["else"] = std::move(*else_children);
            result.push_back(std::move(node));
        }
        else if (child.type() == "Elif" || child.type() == "Else")
        {
            throw std::invalid_argument(child.type() +
                                        " without preceding If \u2014 Elif and Else must "
                                        "immediately follow an If or Elif");
        }
        else
        {
            result.push_back(child.to_json(resolver));
            ++i;
        }
    }
    return result;
}

std::string Component::to_condition() const
{
    auto it = fields_.find("condition");
    std::string condition = it != fields_.end() && it->is_string() ? it->get<std::string>() : "";
    const auto first = condition.find_first_not_of(" \t\r\n\f\v");
    const auto last = condition.find_last_not_of(" \t\r\n\f\v");
    const std::string stripped =
        first == std::string::npos ? std::string() : condition.substr(first, last - first + 1);
    const bool wrapped = stripped.size() >= 2 && stripped.compare(0, 2, "{{") == 0 &&
                         stripped.compare(stripped.size() - 2, 2, "}}") == 0;
    return wrapped ? condition : "{{ " + condition + " }}";
}

namespace
{
Component container(const char* type)
{
    return Component(type, true);
}

Component text_component(const char* type, RxStr content)
{
    Component c(type);
    c.set("content", content.text);
    c.enable_typography();
    return c;
}

Component layout_container(const char* type)
{
    Component c(type, true);
    c.enable_layout();
    return c;
}

std::string auto_name(const std::string& name, const char* prefix)
{
    return name.empty() ? generate_key(prefix) : name;
}
} // namespace

void Component::enable_layout()
{
    layout_ = true;
}

void Component::enable_typography()
{
    text_ = true;
}

Component Div()
{
    return container("Div");
}
Component Column()
{
    return layout_container("Column");
}
Component Row()
{
    return layout_container("Row");
}
Component Grid(std::optional<int> columns)
{
    Component c = layout_container("Grid");
    if (columns)
        c.columns(*columns);
    return c;
}
Component Card()
{
    return container("Card");
}
Component CardHeader()
{
    return container("CardHeader");
}
Component CardContent()
{
    return container("CardContent");
}
Component CardFooter()
{
    return container("CardFooter");
}
Component CardTitle(RxStr content)
{
    return container("CardTitle").set("content", content.text);
}
Component CardDescription(RxStr content)
{
    return container("CardDescription").set("content", content.text);
}
Component Alert(std::string variant)
{
    return container("Alert").set("variant", std::move(variant));
}
Component AlertTitle(RxStr content)
{
    return Component("AlertTitle").set("content", content.text);
}
Component AlertDescription(RxStr content)
{
    return Component("AlertDescription").set("content", content.text);
}
Component Separator(std::string orientation, std::optional<int> spacing)
{
    Component c("Separator");
    if (spacing)
        c.set_spacing((orientation == "vertical" ? "mx-" : "my-") + std::to_string(*spacing));
    c.set("orientation", std::move(orientation));
    return c;
}
Component Table()
{
    return container("Table");
}

Component Text(RxStr content)
{
    return text_component("Text", std::move(content));
}
Component Span(RxStr content)
{
    Component c = text_component("Span", std::move(content));
    c.set("code", false);
    return c;
}
Component H1(RxStr content)
{
    return text_component("H1", std::move(content));
}
Component H2(RxStr content)
{
    return text_component("H2", std::move(content));
}
Component H3(RxStr content)
{
    return text_component("H3", std::move(content));
}
Component H4(RxStr content)
{
    return text_component("H4", std::move(content));
}
Component P(RxStr content)
{
    return text_component("P", std::move(content));
}
Component Lead(RxStr content)
{
    return text_component("Lead", std::move(content));
}
Component Large(RxStr content)
{
    return text_component("Large", std::move(content));
}
Component Small(RxStr content)
{
    return text_component("Small", std::move(content));
}
Component Muted(RxStr content)
{
    return text_component("Muted", std::move(content));
}
Component Code(RxStr content, std::optional<std::string> language)
{
    Component c("Code");
    c.set("content", content.text);
    if (language)
        c.set("language", *language);
    return c;
}
Component Markdown(RxStr content)
{
    return Component("Markdown").set("content", content.text);
}
Component Link(RxStr content, std::string href)
{
    Component c = text_component("Link", std::move(content));
    c.set("code", false).set("href", std::move(href)).set("target", "_blank");
    return c;
}
Component Image(std::string src, std::string alt)
{
    return Component("Image").set("src", std::move(src)).set("alt", std::move(alt));
}
Component Badge(RxStr label, std::string variant)
{
    return container("Badge").set("label", label.text).set("variant", std::move(variant));
}
Component Metric(RxStr label, Json value)
{
    return Component("Metric").set("label", label.text).set("value", std::move(value));
}

Component Button(RxStr label)
{
    return Component("Button")
        .set("label", label.text)
        .set("variant", "default")
        .set("size", "default")
        .set("disabled", false);
}
Component Label(RxStr text, bool optional)
{
    return container("Label").set("text", text.text).set("optional", optional);
}
Component Form(int gap)
{
    Component c = layout_container("Form");
    c.gap(gap);
    return c;
}
Component Input(std::string name, std::string input_type)
{
    return Component("Input")
        .set("name", auto_name(name, "input"))
        .set("inputType", std::move(input_type))
        .set("disabled", false)
        .set("readOnly", false)
        .set("required", false);
}
Component Textarea(std::string name)
{
    return Component("Textarea")
        .set("name", auto_name(name, "textarea"))
        .set("disabled", false)
        .set("required", false);
}
Component Checkbox(std::string name, std::optional<std::string> label)
{
    Component c("Checkbox");
    c.set("name", auto_name(name, "checkbox")).set("value", false);
    if (label)
        c.set("label", *label);
    return c.set("disabled", false).set("required", false);
}
Component Switch(std::string name, std::optional<std::string> label)
{
    Component c("Switch");
    c.set("name", auto_name(name, "switch")).set("value", false);
    if (label)
        c.set("label", *label);
    return c.set("size", "default").set("disabled", false).set("required", false);
}
Component Select(std::string name)
{
    return container("Select")
        .set("name", auto_name(name, "select"))
        .set("size", "default")
        .set("disabled", false)
        .set("required", false)
        .set("invalid", false);
}
Component SelectOption(std::string value, std::string label, bool selected)
{
    return Component("SelectOption")
        .set("value", std::move(value))
        .set("label", std::move(label))
        .set("selected", selected)
        .set("disabled", false);
}
Component DropZone(std::string name)
{
    return Component("DropZone")
        .set("name", auto_name(name, "dropzone"))
        .set("multiple", false)
        .set("disabled", false);
}

Component If(const Rx& condition)
{
    return If(condition.str());
}
Component If(std::string condition)
{
    return container("If").set("condition", std::move(condition));
}
Component Elif(const Rx& condition)
{
    return Elif(condition.str());
}
Component Elif(std::string condition)
{
    return container("Elif").set("condition", std::move(condition));
}
Component Else()
{
    return container("Else");
}
Component ForEach(std::string key)
{
    Component c = container("ForEach");
    c.set("key", std::move(key));
    const std::string item = generate_key("_loop");
    c.set_loop(item);
    c.set("let", Json{{item, "{{ $item }}"}, {item + "_idx", "{{ $index }}"}});
    return c;
}
Component ForEach(const Rx& key)
{
    return ForEach(key.key());
}

void Component::set_loop(std::string name)
{
    loop_name_ = std::move(name);
}

void Component::set_spacing(std::string css_class)
{
    spacing_ = std::move(css_class);
}

CounterScope::CounterScope() : saved_(std::move(t_counters))
{
    t_counters.clear();
}

CounterScope::~CounterScope()
{
    t_counters = std::move(saved_);
}

// ---------------------------------------------------------------------------
// App
// ---------------------------------------------------------------------------

namespace
{
Json sanitize_floats(const Json& value)
{
    if (value.is_number_float() && !std::isfinite(value.get<double>()))
        return nullptr;
    if (value.is_object())
    {
        Json out = Json::object();
        for (const auto& [key, item] : value.items())
            out[key] = sanitize_floats(item);
        return out;
    }
    if (value.is_array())
    {
        Json out = Json::array();
        for (const auto& item : value)
            out.push_back(sanitize_floats(item));
        return out;
    }
    return value;
}
} // namespace

Json PrefabApp::to_json(const ToolResolver& resolver) const
{
    const ToolResolver* r = resolver ? &resolver : nullptr;
    if (state && state->is_object())
        for (const auto& [key, value] : state->items())
            if (!key.empty() && key.front() == '$')
                throw std::invalid_argument("State key " + internal::pyjson::repr(key) +
                                            " uses reserved prefix '$'");

    Json out = {{"$prefab", {{"version", PREFAB_PROTOCOL_VERSION}}}};
    const std::string root_class =
        css_class && !css_class->empty() ? "pf-app-root " + *css_class : "pf-app-root";
    auto wrapper = [&](Json child)
    {
        Json div = {{"cssClass", root_class}, {"type", "Div"}};
        if (on_mount)
            div["onMount"] = on_mount->to_json(r);
        div["children"] = Json::array({std::move(child)});
        return div;
    };
    if (view_json)
    {
        out["view"] = wrapper(*view_json);
    }
    else if (view)
    {
        if (view->type() == "Div" && !view->has_css() && !view->has_style())
        {
            Component root = *view;
            root.css(root_class);
            if (on_mount)
                root.on_mount(*on_mount);
            out["view"] = root.to_json(r);
        }
        else
        {
            out["view"] = wrapper(view->to_json(r));
        }
    }
    if (defs.is_object() && !defs.empty())
        out["defs"] = defs;
    if (state)
    {
        Json serialized = Json::object();
        for (const auto& [key, value] : state->items())
            serialized[key] = sanitize_floats(value);
        out["state"] = std::move(serialized);
    }
    Json css_parts = Json::array();
    for (const auto& entry : css)
        if (entry.find_first_not_of(" \t\r\n\f\v") != std::string::npos)
            css_parts.push_back(entry);
    if (!css_parts.empty())
        out["css"] = std::move(css_parts);
    if (mode)
        out["mode"] = *mode;
    if (!stylesheets.empty())
        out["stylesheets"] = stylesheets;
    if (key_bindings.is_object() && !key_bindings.empty())
        out["keyBindings"] = key_bindings;
    return out;
}

Json prefab_result(const PrefabApp& app, const std::optional<std::string>& app_name)
{
    ToolResolver resolver;
    if (app_name && !app_name->empty())
    {
        const std::string name = *app_name;
        resolver = [name](const std::string& local)
        {
            if (parse_hashed_backend_name(local))
                return local;
            return hashed_backend_name(name, local);
        };
    }
    Json payload = app.to_json(resolver);
    annotate_payload_identities(payload);
    return Json{{"content", Json::array({Json{{"type", "text"}, {"text", PREFAB_TEXT_FALLBACK}}})},
                {"structuredContent", std::move(payload)}};
}

std::function<Json(const Json&)> prefab_tool(std::function<PrefabApp(const Json&)> fn)
{
    return [fn = std::move(fn)](const Json& args)
    {
        CounterScope scope;
        return prefab_result(fn(args));
    };
}

} // namespace fastmcpp::apps::prefab
