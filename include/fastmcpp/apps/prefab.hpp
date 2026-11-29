#pragma once
/// @file apps/prefab.hpp
/// @brief Build Prefab UIs: the component tree, actions and reactive
///        expressions an app tool returns, serialized to the Prefab wire
///        format (protocol 0.3) the renderer consumes.
///
/// ```cpp
/// using namespace fastmcpp::apps::prefab;
/// auto view = Column().gap(3).add(Text(state("count").str() + " items").bold())
///                     .add(Button("Save").on_click(CallTool("save", {{"x", state("count")}})));
/// PrefabApp app;
/// app.view = view;
/// app.state = Json{{"count", 2}};
/// ```

#include "fastmcpp/types.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::apps::prefab
{

// ---------------------------------------------------------------------------
// Reactive expressions
// ---------------------------------------------------------------------------

class Rx;

/// A value in an expression: another expression or a literal (string, bool,
/// number or null).
class Operand
{
  public:
    Operand(const Rx& rx);
    Operand(std::string text);
    Operand(const char* text);
    Operand(bool value);
    Operand(int value);
    Operand(long long value);
    Operand(double value);
    Operand(std::nullptr_t);

    bool is_rx() const
    {
        return rx_ != nullptr;
    }
    const Rx& rx() const;
    const Json& literal() const
    {
        return literal_;
    }

  private:
    std::shared_ptr<const Rx> rx_;
    Json literal_;
};

/// A reactive reference: serializes to a `{{ expression }}` template the
/// renderer evaluates against its state.
class Rx
{
  public:
    /// A reference to state path @p key.
    explicit Rx(std::string key);

    /// The expression, without braces.
    const std::string& key() const
    {
        return key_;
    }
    /// Operator precedence of the expression (1: pipe ... 10: atom).
    int prec() const
    {
        return prec_;
    }
    /// The template: "{{ <key> }}".
    std::string str() const
    {
        return "{{ " + key_ + " }}";
    }

    /// `<key>.<name>`.
    Rx attr(const std::string& name) const;
    /// `<key>.<index>`.
    Rx operator[](const Operand& index) const;

    /// `<cond> ? <if_true> : <if_false>`.
    Rx then(const Operand& if_true, const Operand& if_false) const;

    Rx currency(std::optional<std::string> code = std::nullopt) const;
    Rx percent(std::optional<int> decimals = std::nullopt) const;
    Rx number(std::optional<int> decimals = std::nullopt) const;
    Rx round(int decimals = 0) const;
    Rx compact(std::optional<int> decimals = std::nullopt) const;
    Rx abs() const;
    Rx date(std::optional<std::string> format = std::nullopt) const;
    Rx time() const;
    Rx datetime() const;
    Rx upper() const;
    Rx lower() const;
    Rx truncate(int max_length) const;
    Rx pluralize(std::optional<std::string> word = std::nullopt) const;
    Rx length() const;
    Rx join(std::optional<std::string> separator = std::nullopt) const;
    Rx first() const;
    Rx last() const;
    Rx selectattr(const std::string& attr) const;
    Rx rejectattr(const std::string& attr) const;
    Rx default_(const Operand& value) const;
    /// `<key> | <name>[:<arg>]`: any pipe, built-in or custom.
    Rx pipe(const std::string& name, std::optional<Operand> arg = std::nullopt) const;

    /// An expression from its parts; for operators.
    static Rx expression(std::string key, int prec);

  private:
    Rx(std::string key, int prec);
    std::string key_;
    int prec_;
};

Rx operator+(const Rx& left, const Operand& right);
Rx operator+(const Operand& left, const Rx& right);
Rx operator+(const Rx& left, const Rx& right);
Rx operator-(const Rx& left, const Operand& right);
Rx operator-(const Operand& left, const Rx& right);
Rx operator-(const Rx& left, const Rx& right);
Rx operator*(const Rx& left, const Operand& right);
Rx operator*(const Operand& left, const Rx& right);
Rx operator*(const Rx& left, const Rx& right);
Rx operator/(const Rx& left, const Operand& right);
Rx operator/(const Operand& left, const Rx& right);
Rx operator/(const Rx& left, const Rx& right);
Rx operator%(const Rx& left, const Operand& right);
Rx operator%(const Operand& left, const Rx& right);
Rx operator%(const Rx& left, const Rx& right);
Rx operator==(const Rx& left, const Operand& right);
Rx operator!=(const Rx& left, const Operand& right);
Rx operator>(const Rx& left, const Operand& right);
Rx operator>=(const Rx& left, const Operand& right);
Rx operator<(const Rx& left, const Operand& right);
Rx operator<=(const Rx& left, const Operand& right);
Rx operator==(const Rx& left, const Rx& right);
Rx operator!=(const Rx& left, const Rx& right);
Rx operator>(const Rx& left, const Rx& right);
Rx operator>=(const Rx& left, const Rx& right);
Rx operator<(const Rx& left, const Rx& right);
Rx operator<=(const Rx& left, const Rx& right);
/// `&&` and `||`, as the renderer's expression language spells them.
Rx operator&&(const Rx& left, const Operand& right);
Rx operator&&(const Operand& left, const Rx& right);
Rx operator&&(const Rx& left, const Rx& right);
Rx operator||(const Rx& left, const Operand& right);
Rx operator||(const Operand& left, const Rx& right);
Rx operator||(const Rx& left, const Rx& right);
Rx operator!(const Rx& operand);
Rx operator-(const Rx& operand);
Rx operator+(const Rx& operand);

/// Text that may embed reactive references: a string, or an expression
/// serialized as its `{{ }}` template.
struct RxStr
{
    std::string text;
    RxStr(std::string value) : text(std::move(value)) {}
    RxStr(const char* value) : text(value) {}
    RxStr(const Rx& rx) : text(rx.str()) {}
};

void to_json(Json& j, const Rx& rx);

/// A state reference.
inline Rx state(const std::string& name)
{
    return Rx(name);
}
/// The current loop item, its index, the triggering event, the error of a
/// failed action and the result of a successful one.
inline Rx item()
{
    return Rx("$item");
}
inline Rx index()
{
    return Rx("$index");
}
inline Rx event()
{
    return Rx("$event");
}
inline Rx error()
{
    return Rx("$error");
}
inline Rx result()
{
    return Rx("$result");
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

/// Turns a tool name a UI calls into the name it is sent under.
using ToolResolver = std::function<std::string(const std::string&)>;

class Actions;

/// Something the renderer does in response to an event.
class Action
{
  public:
    /// An action of kind @p action with @p fields.
    Action(std::string action, Json fields = Json::object());

    /// Actions to run when this one succeeds / fails.
    Action& on_success(Actions actions);
    Action& on_error(Actions actions);
    /// Set a field.
    Action& set(const std::string& key, Json value);

    // ShowToast
    Action& description(std::string text);
    Action& variant(std::string variant);
    Action& duration(int milliseconds);

    const std::string& kind() const
    {
        return action_;
    }
    Json to_json(const ToolResolver* resolver = nullptr) const;

  private:
    std::string action_;
    Json fields_;
    std::shared_ptr<Actions> on_success_;
    std::shared_ptr<Actions> on_error_;
};

/// One action, serialized as an object, or a list, serialized as an array.
class Actions
{
  public:
    Actions(Action action);
    Actions(std::vector<Action> actions);
    Actions(std::initializer_list<Action> actions);

    Json to_json(const ToolResolver* resolver = nullptr) const;

  private:
    std::vector<Action> actions_;
    bool list_;
};

/// Call server tool @p tool. A tool of the same app is named by its local
/// name; the server addresses it.
Action CallTool(RxStr tool, Json arguments = Json::object());
Action SetState(std::string key, Json value);
Action ShowToast(RxStr message);
Action SendMessage(RxStr content);
Action OpenLink(std::string url);

// ---------------------------------------------------------------------------
// Components
// ---------------------------------------------------------------------------

/// A node of the component tree.
class Component
{
  public:
    /// A component of type @p type; @p container ones hold children.
    explicit Component(std::string type, bool container = false);

    const std::string& type() const
    {
        return type_;
    }

    // Common fields
    Component& id(std::string id);
    Component& aria_label(std::string label);
    Component& css(std::string css_class);
    Component& style(Json style);
    Component& on_mount(Actions actions);
    /// Set a wire field directly.
    Component& set(const std::string& key, Json value);
    /// Set an action field (e.g. "onClick").
    Component& set_action(const std::string& key, Actions actions);

    // Containers
    Component& add(Component child);
    Component& children(std::vector<Component> children);
    Component& let(Json bindings);
    const std::vector<Component>& child_nodes() const
    {
        return children_;
    }

    // Layout (Column, Row, Grid, Form)
    Component& gap(int gap);
    Component& gap(std::optional<int> x, std::optional<int> y);
    Component& align(std::string align);
    Component& justify(std::string justify);
    Component& columns(int columns);

    // Typography (text components)
    Component& bold(bool on = true);
    Component& italic(bool on = true);
    Component& underline(bool on = true);
    Component& strikethrough(bool on = true);
    Component& uppercase(bool on = true);
    Component& lowercase(bool on = true);
    Component& code(bool on = true);
    Component& text_align(std::string align);

    // Frequent fields
    Component& variant(std::string variant);
    Component& size(std::string size);
    Component& label(RxStr label);
    Component& icon(std::string icon);
    Component& name(std::string name);
    Component& value(Json value);
    Component& placeholder(std::string placeholder);
    Component& description(std::string description);
    Component& disabled(bool on = true);
    Component& required(bool on = true);
    Component& on_click(Actions actions);
    Component& on_change(Actions actions);
    Component& on_submit(Actions actions);

    /// The name a stateful component (Input, Select, ...) binds under.
    std::optional<std::string> state_name() const;
    /// A reference to the state this component binds.
    Rx rx() const;

    /// The loop variable a ForEach binds its item / index to.
    Rx loop_item() const;
    Rx loop_index() const;

    Json to_json(const ToolResolver* resolver = nullptr) const;

    /// An If / Elif condition as its `{{ }}` template.
    std::string to_condition() const;
    bool has_css() const
    {
        return css_.has_value() && !css_->empty();
    }
    bool has_style() const
    {
        auto it = fields_.find("style");
        return it != fields_.end() && !it->is_null() && !(it->is_object() && it->empty());
    }

    // Used by the factories below.
    void enable_layout();
    void enable_typography();
    void set_loop(std::string name);
    void set_spacing(std::string css_class);

  private:
    std::string type_;
    bool container_;
    Json fields_ = Json::object();
    std::map<std::string, Actions> actions_;
    std::vector<Component> children_;
    std::optional<std::string> css_;
    // Classes derived from layout / typography settings, ahead of css_.
    bool layout_ = false;
    std::optional<std::string> gap_;
    std::optional<int> columns_;
    std::optional<std::string> align_;
    std::optional<std::string> justify_;
    bool text_ = false;
    std::vector<std::pair<const char*, bool>> typography_;
    std::optional<std::string> text_align_;
    std::optional<std::string> spacing_;
    std::optional<std::string> loop_name_;

    void set_typography(const char* css_class, bool on);
    std::optional<std::string> css_class() const;
};

/// Serialize sibling components, grouping If / Elif / Else runs into
/// Condition nodes.
Json serialize_children(const std::vector<Component>& children,
                        const ToolResolver* resolver = nullptr);

// Layout
Component Div();
Component Column();
Component Row();
Component Grid(std::optional<int> columns = std::nullopt);
Component Card();
Component CardHeader();
Component CardContent();
Component CardFooter();
Component CardTitle(RxStr content);
Component CardDescription(RxStr content);
Component Alert(std::string variant = "default");
Component AlertTitle(RxStr content);
Component AlertDescription(RxStr content);
Component Separator(std::string orientation = "horizontal",
                    std::optional<int> spacing = std::nullopt);
Component Table();

// Text
Component Text(RxStr content);
Component Span(RxStr content);
Component H1(RxStr content);
Component H2(RxStr content);
Component H3(RxStr content);
Component H4(RxStr content);
Component P(RxStr content);
Component Lead(RxStr content);
Component Large(RxStr content);
Component Small(RxStr content);
Component Muted(RxStr content);
Component Code(RxStr content, std::optional<std::string> language = std::nullopt);
Component Markdown(RxStr content);
Component Link(RxStr content, std::string href);
Component Image(std::string src, std::string alt = "");
Component Badge(RxStr label, std::string variant = "default");
Component Metric(RxStr label, Json value);

// Controls. An empty @p name takes the next automatic one ("input_1", ...).
Component Button(RxStr label);
Component Label(RxStr text, bool optional = false);
Component Form(int gap = 4);
Component Input(std::string name = "", std::string input_type = "text");
Component Textarea(std::string name = "");
Component Checkbox(std::string name = "", std::optional<std::string> label = std::nullopt);
Component Switch(std::string name = "", std::optional<std::string> label = std::nullopt);
Component Select(std::string name = "");
Component SelectOption(std::string value, std::string label, bool selected = false);
Component DropZone(std::string name = "");

// Control flow
Component If(const Rx& condition);
Component If(std::string condition);
Component Elif(const Rx& condition);
Component Elif(std::string condition);
Component Else();
/// Repeat the children once per item of @p key; loop_item() / loop_index()
/// name the current element.
Component ForEach(std::string key);
Component ForEach(const Rx& key);

/// Automatic names (`input_1`, `_loop_1`, ...) count per scope: an app tool
/// call starts from 1. A scope restores the enclosing counters on exit.
class CounterScope
{
  public:
    CounterScope();
    ~CounterScope();
    CounterScope(const CounterScope&) = delete;
    CounterScope& operator=(const CounterScope&) = delete;

  private:
    std::map<std::string, int> saved_;
};

// ---------------------------------------------------------------------------
// App
// ---------------------------------------------------------------------------

inline constexpr const char* PREFAB_TEXT_FALLBACK = "[Rendered Prefab UI]";

/// A Prefab UI: its view and initial state.
struct PrefabApp
{
    std::optional<Component> view;
    /// A view given as wire JSON instead.
    std::optional<Json> view_json;
    std::optional<Json> state;
    /// Classes merged onto the root wrapper.
    std::optional<std::string> css_class;
    std::optional<Actions> on_mount;
    std::vector<std::string> css;
    std::vector<std::string> stylesheets;
    std::optional<std::string> mode;
    Json defs;
    Json key_bindings;

    /// The wire envelope: {"$prefab": {"version": "0.3"}, "view": ..., ...}.
    Json to_json(const ToolResolver& resolver = {}) const;
};

/// The tools/call result for @p app returned by a tool of FastMCPApp
/// @p app_name (none for a plain tool): a text fallback plus the payload as
/// structured content, its tool references addressed by identity.
Json prefab_result(const PrefabApp& app, const std::optional<std::string>& app_name = {});

/// A tool body answering with the PrefabApp @p fn builds. Register the tool
/// with `app = apps::prefab_app_config()` so clients load the renderer.
std::function<Json(const Json&)> prefab_tool(std::function<PrefabApp(const Json&)> fn);

} // namespace fastmcpp::apps::prefab
