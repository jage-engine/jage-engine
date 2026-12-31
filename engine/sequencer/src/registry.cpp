#include "jage/sequencer/registry.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>

#include "jage/core/diagnostics.hpp"
#include "jage/sequencer/evaluator.hpp"

namespace jage::sequencer {

constinit core::Registry<TrackType> track_types{"sequence tracks", "sequencer",
    [](const TrackType& type) noexcept { return type.name; }};
constinit core::Registry<ActionDecl> action_declarations{"sequence actions", "sequencer",
    [](const ActionDecl& decl) noexcept { return decl.name; }};

namespace {

void present(const TrackFrame& frame) {
    if (frame.context.state)
        frame.context.state(frame, frame.keys ? tween::sample(*frame.keys, frame.move.to_ns) : tween::Value{});
}

JAGE_SEQUENCE_TRACK("camera", "Shots, lens and camera blends.", present);
JAGE_SEQUENCE_TRACK("transform", "Translation, rotation, scale or path.", present);
JAGE_SEQUENCE_TRACK("property", "A reflected component field.", present);
JAGE_SEQUENCE_TRACK("animation", "Pose clips and root motion.", present);
JAGE_SEQUENCE_TRACK("activation", "Visibility, enabled state or spawn.", present);
JAGE_SEQUENCE_TRACK("audio", "Sound, music, mixer snapshot or bus volume.", present);
JAGE_SEQUENCE_TRACK("ui", "A visual property of a document element.", present);
JAGE_SEQUENCE_TRACK("subtitle", "Timed localisation terms.", present);
JAGE_SEQUENCE_TRACK("action", "Signals and project actions.", present);
JAGE_SEQUENCE_TRACK("sequence", "A nested sequence with named bindings.", present);
JAGE_SEQUENCE_TRACK("wait", "Hold until a condition or timeout.", present);

using schema::Kind;
namespace json = core::json;

const Parameter signal_parameters[] = {
    {"name", Kind::StringId, nullptr, "Signal name."},
    {"payload", Kind::StringId, "", "Text delivered with the signal."}
};

void signal(const ActionCall& call, void*) {
    if (call.context.signal)
        call.context.signal(call.context.user, call.args.find("name")->as_string(), call.args.find("payload")->as_string());
}
JAGE_SEQUENCE_ACTION("signal", signal_parameters, Shape::Instant, Tier::Presentation, false, false, signal);

template<class T>
bool integer(const json::Value& v) {
    if (v.type() != json::Type::Int) return false;
    if constexpr (std::is_signed_v<T>) {
        return !v.is_unsigned_int() && v.as_int() >= std::numeric_limits<T>::min() && v.as_int() <= std::numeric_limits<T>::max();
    } else {
        return (v.is_unsigned_int() || v.as_int() >= 0) && v.as_uint() <= std::numeric_limits<T>::max();
    }
}

bool accepts(const Parameter& p, const json::Value& v) {
    const bool text = v.type() == json::Type::String;
    switch (p.kind) {
        case Kind::I8: return integer<std::int8_t>(v);
        case Kind::I16: return integer<std::int16_t>(v);
        case Kind::I32: return integer<std::int32_t>(v);
        case Kind::I64: return integer<std::int64_t>(v);
        case Kind::U8: return integer<std::uint8_t>(v);
        case Kind::U16: return integer<std::uint16_t>(v);
        case Kind::U32: return integer<std::uint32_t>(v);
        case Kind::U64: return integer<std::uint64_t>(v);
        case Kind::F32: return v.is_number() && std::abs(v.as_double()) <= static_cast<double>(std::numeric_limits<float>::max());
        case Kind::F64: return v.is_number() && std::isfinite(v.as_double());
        case Kind::Bool: return v.type() == json::Type::Bool;
        case Kind::StringId: return text;
        case Kind::Enum: return text && std::find(p.choices.begin(), p.choices.end(), v.as_string()) != p.choices.end();
        case Kind::EntityRef: return text && !v.as_string().empty();
        case Kind::AssetRef: return text && v.as_string().size() == 16 &&
            v.as_string().find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
        default: return false;
    }
}

bool refuse(std::string message) {
    core::emit(core::Severity::Error, "sequencer", message);
    return false;
}

using Table = std::map<std::string, std::shared_ptr<Action>, std::less<>>;

bool insert(Table& table, std::string_view source, const ActionDecl& decl, Source origin, Dispatch dispatch, void* user) {
    const std::string name(decl.name);
    const auto existing = table.find(name);
    if (existing != table.end())
        return refuse("action " + name + " from " + std::string(source) + " already declared by " + existing->second->source);
    if (name.empty() || !dispatch || (decl.preview && origin != Source::Native) ||
        decl.shape > Shape::Span || decl.tier > Tier::Simulation) return refuse("invalid action declaration: " + name);
    std::set<std::string> names;
    for (const auto& p : decl.parameters) {
        if (p.name.empty() || !names.insert(p.name).second ||
            (p.kind > Kind::F64 && p.kind != Kind::StringId && p.kind != Kind::Enum && p.kind != Kind::AssetRef && p.kind != Kind::EntityRef) ||
            (p.kind == Kind::Enum && p.choices.empty()) || (!p.fallback.is_null() && !accepts(p, p.fallback)))
            return refuse("invalid parameter " + p.name + " on action " + name);
    }
    table.emplace(name, std::make_shared<Action>(Action{name, std::string(source),
        {decl.parameters.begin(), decl.parameters.end()}, decl.shape, decl.tier, origin, decl.on_skip, decl.preview, dispatch, user}));
    return true;
}

Table& registry() {
    static Table table = [] {
        Table initial;
        for (const auto& decl : action_declarations.all()) insert(initial, "C++", decl, Source::Native, decl.dispatch, nullptr);
        return initial;
    }();
    return table;
}
}  // namespace

bool add_action_source(std::string_view name, std::span<const ActionDecl> declarations,
                       Dispatch dispatch, void* user, Source origin) {
    if (name.empty() || name == "C++" || declarations.empty() || (origin != Source::Runtime && origin != Source::Managed))
        return refuse("invalid action source: " + std::string(name));
    auto& table = registry();
    for (const auto& pair : table)
        if (pair.second->source == name) return refuse("action source already registered: " + std::string(name));
    auto updated = table;
    for (const auto& decl : declarations)
        if (!insert(updated, name, decl, origin, dispatch, user)) return false;
    table.swap(updated);
    return true;
}

bool remove_action_source(std::string_view name) {
    if (name == "C++") return false;
    const std::string source(name);
    return std::erase_if(registry(), [&](const auto& pair) {
        if (pair.second->source != source) return false;
        pair.second->dispatch = nullptr;
        pair.second->user = nullptr;
        return true;
    }) != 0;
}

ActionRef find_action(std::string_view name) {
    const auto& table = registry();
    const auto it = table.find(name);
    return it == table.end() ? nullptr : it->second;
}

std::vector<ActionRef> actions() {
    std::vector<ActionRef> result;
    for (const auto& pair : registry()) result.push_back(pair.second);
    return result;
}

bool bind_arguments(const Action& action, const json::Value& input, json::Value& output, std::string& error) {
    if (input.type() != json::Type::Object) { error = action.name + " expects an argument object"; return false; }
    json::Value bound(json::Object{});
    std::size_t supplied = 0;
    for (const auto& p : action.parameters) {
        const auto* arg = input.find(p.name);
        if (arg) ++supplied;
        else arg = &p.fallback;
        if (!accepts(p, *arg) || (action.name == "signal" && p.name == "name" && arg->as_string().empty())) {
            error = action.name + ": invalid or missing " + p.name;
            return false;
        }
        bound.set(p.name, *arg);
    }
    if (supplied != input.as_object().size()) { error = action.name + ": unknown or repeated argument"; return false; }
    output = std::move(bound);
    return true;
}

}  // namespace jage::sequencer
