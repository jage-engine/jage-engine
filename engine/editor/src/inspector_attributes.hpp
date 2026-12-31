// Inspector attributes (manual 14, "Inspector attributes"): the parsed layout of a schema type, conditions, buttons and windows.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
class Session;

// group, foldout, row: `name`; tab: `name` is the strip, `tab` the page
struct InspectorPlace {
    std::string kind, name, tab;
};
// One field row or one button, in the order the inspector shows them.
struct InspectorEntry {
    const schema::Field* field = nullptr;  // null for a button
    std::string method, label;             // a button's method and text
    std::vector<InspectorPlace> place;     // outermost first
    std::int32_t order = 0;
    std::string field_label, title;
    bool hide_label = false, read_only = false, table = false;
    std::vector<std::pair<std::string, std::string>> notes;       // info, warning or error with its text
    std::vector<std::pair<std::string, std::string>> conditions;  // show_if, hide_if, enable_if or disable_if with its condition
    std::vector<std::pair<std::string, std::uint32_t>> bit_foldouts;  // a foldout and the bit its header's check holds; the field has no row
    std::string picker;                                           // a StringId field's candidates: audio.bus, audio.snapshot
};
struct InspectorLayout {
    std::vector<InspectorEntry> entries;
    std::string window;  // the panel title of an [InspectorWindow] type
};
[[nodiscard]] bool has_inspector_attributes(const schema::Type& t);
[[nodiscard]] InspectorLayout inspector_layout(const schema::Type& t);
// The bit a foldout's header check holds and the field that holds it, from the type's bit_foldouts; false for a plain foldout.
[[nodiscard]] bool bit_foldout(const InspectorLayout& layout, std::string_view foldout, const schema::Field*& field, std::uint32_t& bit);

struct ConditionState {
    bool visible = true, enabled = true;
    bool pending = false;  // a method condition's answer is being computed: the last answer, else the field as without it
    std::string reason;    // a method condition without an answer: not loaded, threw or too slow; the field stays visible and editable
};
// One hash of a value for every method condition read on it in a build.
[[nodiscard]] std::uint64_t condition_value_hash(const core::json::Value& value);
// The field's conditions on the struct's value; a method condition answers from the cache and queues a copy of the value when absent.
[[nodiscard]] ConditionState evaluate_conditions(Session& s, const schema::Type& t, const InspectorEntry& e, const core::json::Value& value, std::uint64_t value_hash);
// Starts the worker on the queued method conditions; with `wait` the caller waits for it at most 250 ms.
void run_method_conditions(Session& s, bool wait);
// Takes the worker's answers on the frame thread and leaves a call that hangs to itself; true when the Inspector shows something new.
bool collect_method_conditions(Session& s);

// Calls a button's method on a copy of `value` and writes the value it leaves into `out`.
[[nodiscard]] bool invoke_inspector_method(const schema::Type& t, std::string_view method, const core::json::Value& value, core::json::Value& out, std::string& error);

// What a button of the widgets being built acts on: an entity's component, or an attribute window's value.
struct InspectorTarget {
    std::string entity, window;
    bool selection = false;  // an edit of the entity goes to the whole selection, as the Inspector's do
};
class InspectorTargetScope {
public:
    explicit InspectorTargetScope(InspectorTarget target);
    ~InspectorTargetScope();
    InspectorTargetScope(const InspectorTargetScope&) = delete;
    InspectorTargetScope& operator=(const InspectorTargetScope&) = delete;

private:
    InspectorTarget own_;
    const InspectorTarget* saved_;
};
[[nodiscard]] const InspectorTarget& inspector_target();

// The attribute window types the registry holds: panel id "window:<type>" and title.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> inspector_windows();
[[nodiscard]] core::json::Value inspector_window_value(Session& s, const schema::Type& t);

}  // namespace jage::editor
