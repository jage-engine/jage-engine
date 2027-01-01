#include "movement_run.hpp"
#include "jage/animation/posture.hpp"
#include "jage/animation/reaction.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

using jage::animation::ActiveModifier, jage::animation::BalancePart, jage::animation::BodyPart, jage::animation::MoveBalance, jage::animation::LayerMode, jage::animation::LayerPart, jage::animation::LayerParts, jage::animation::ModifierLayer, jage::animation::MoveAbility;
using jage::animation::MoveModifiers, jage::animation::MovePace, jage::animation::PacePart, jage::animation::SignalAt, jage::animation::SignalPart;
using jage::animation::StrengthKey, jage::animation::StrengthValue, jage::animation::TakesAsk, jage::animation::TakesPart, jage::animation::TakeSwap;

JAGE_ENUM(MoveAbility, {"Sprint", 0}, {"Jump", 1}, {"Climb", 2}, {"Crouch", 3}, {"Dodge", 4});
JAGE_ENUM(BodyPart, {"Hips", 0}, {"Spine", 1}, {"Head", 2}, {"LeftArm", 3}, {"RightArm", 4}, {"LeftFingers", 5}, {"RightFingers", 6}, {"LeftLeg", 7}, {"RightLeg", 8});
JAGE_ENUM(LayerMode, {"Replace", 0}, {"Add", 1});
JAGE_ENUM(SignalAt, {"Start", 0}, {"End", 1}, {"LeftFootDown", 2}, {"RightFootDown", 3}, {"FootDown", 4});

JAGE_STRUCT_IMPL(StrengthKey, 1) {
    JAGE_FIELD(at).range(0, 1).doc("the strength");
    JAGE_FIELD(value).doc("the value there");
}
JAGE_STRUCT_IMPL(StrengthValue, 1) {
    JAGE_FIELD(low).doc("the value at strength 0");
    JAGE_FIELD(high).doc("the value at strength 1");
    JAGE_FIELD(keys).doc("any: the value runs along these instead");
}
JAGE_STRUCT_IMPL(MovePace, 1) {
    JAGE_FIELD(walk).predicted().read_only().doc("factor on the speed of a walk");
    JAGE_FIELD(run).predicted().read_only().doc("factor on the speed of a run");
    JAGE_FIELD(sprint).predicted().read_only().doc("factor on the speed of a sprint");
    JAGE_FIELD(crouch).predicted().read_only().doc("factor on the speed of a crouched walk");
    JAGE_FIELD(acceleration).predicted().read_only().doc("factor on how fast it gains and loses speed");
    JAGE_FIELD(turning).predicted().read_only().doc("factor on how fast it turns");
    JAGE_FIELD(lowest_speed).predicted().read_only().doc("m/s no factor goes below");
    JAGE_FIELD(not_possible).predicted().read_only().doc("what it cannot do now: 1 sprint, 2 jump, 4 climb, 8 crouch, 16 dodge");
    JAGE_FIELD(control).predicted().read_only().doc("0 to 1: how much of the player's stick counts");
    JAGE_FIELD(push).predicted().read_only().doc("m/s a reaction moves it with, in the plane of the world");
    JAGE_FIELD(way).predicted().read_only().doc("metres that reaction still has to go");
}
JAGE_STRUCT_IMPL(MoveBalance, 1) {
    JAGE_FIELD(footing).predicted().read_only().doc("of the push it can catch with a step");
    JAGE_FIELD(hips).predicted().read_only().doc("of the strength of the muscles there against hits");
    JAGE_FIELD(spine).predicted().read_only();
    JAGE_FIELD(head).predicted().read_only();
    JAGE_FIELD(left_arm).predicted().read_only();
    JAGE_FIELD(right_arm).predicted().read_only();
    JAGE_FIELD(left_leg).predicted().read_only();
    JAGE_FIELD(right_leg).predicted().read_only();
}
JAGE_STRUCT_IMPL(BalancePart, 1) {
    JAGE_FIELD(sway).doc("degrees the body sways about its feet");
    JAGE_FIELD(sway_seconds).range(0.2, 60).doc("seconds of one sway");
    JAGE_FIELD(footing).doc("of the push a figure can catch with a step: 0.5 loses its footing at half of it");
    JAGE_FIELD(body).doc("the parts of the body whose muscles it changes; none: every one");
    JAGE_FIELD(muscles).doc("the strength of those muscles against hits, of their own");
}
JAGE_STRUCT_IMPL(PacePart, 1) {
    JAGE_FIELD(walk).doc("factor on the speed of a walk");
    JAGE_FIELD(run).doc("factor on the speed of a run");
    JAGE_FIELD(sprint).doc("factor on the speed of a sprint");
    JAGE_FIELD(crouch).doc("factor on the speed of a crouched walk");
    JAGE_FIELD(acceleration).doc("factor on how fast it gains and loses speed");
    JAGE_FIELD(turning).doc("factor on how fast it turns");
    JAGE_FIELD(not_possible).doc("what the figure cannot do meanwhile: sprint, jump, climb, crouch, dodge");
}
JAGE_STRUCT_IMPL(LayerPart, 1) {
    JAGE_FIELD(clip).doc("the clip that lies on the figure's movement");
    JAGE_FIELD(graph).doc("a small graph in place of the clip; its parameters take the figure's values by name, and strength, step_phase and speed");
    JAGE_FIELD(mask).doc("the bones it works on, none: all");
    JAGE_FIELD(mode).doc("replace: it shows instead of what lies below; add: it is added to it");
    JAGE_FIELD(weight).doc("how much of it shows");
    JAGE_FIELD(speed).doc("factor on its playback speed");
    JAGE_FIELD(in_step).doc("its feet come down with the figure's");
    JAGE_FIELD(body).doc("the parts of the body it works on, none: the whole body; with a mask only the bones both allow");
}
JAGE_STRUCT_IMPL(TakeSwap, 1) {
    JAGE_FIELD(clip).doc("a clip of the figure's graph");
    JAGE_FIELD(with).doc("the clip that plays in its place");
}
JAGE_STRUCT_IMPL(TakesPart, 1) {
    JAGE_FIELD(tags).doc("motion matching chooses takes with one of these tags while any fits");
    JAGE_FIELD(replace).doc("clips of the figure's graph and what plays in their place");
}
JAGE_STRUCT_IMPL(SignalPart, 1) {
    JAGE_FIELD(event).doc("the name of the event");
    JAGE_FIELD(at).doc("start, end, left_foot_down, right_foot_down or foot_down");
    JAGE_FIELD(value).doc("the number the event carries");
}
JAGE_STRUCT_IMPL(TakesAsk, 1) {
    JAGE_FIELD(tag).predicted().read_only();
    JAGE_FIELD(serial).predicted().read_only();
}
JAGE_STRUCT_IMPL(ActiveModifier, 1) {
    JAGE_FIELD(modifier).predicted().doc("the .movemod.json document");
    JAGE_FIELD(serial).predicted().read_only().doc("the order they were put on in");
    JAGE_FIELD(strength).predicted().range(0, 1).doc("the strength asked for");
    JAGE_FIELD(now).predicted().read_only().doc("the strength at work: it goes to the one asked for within the time to come in");
    JAGE_FIELD(before).predicted().read_only();
    JAGE_FIELD(from).predicted().read_only().doc("how far it has come in: from here");
    JAGE_FIELD(to).predicted().read_only().doc("to there");
    JAGE_FIELD(since).predicted().read_only().doc("from this tick of the figure's clock on");
    JAGE_FIELD(span).predicted().read_only().doc("within these seconds");
    JAGE_FIELD(begun).predicted().read_only().doc("the tick the hold counts from");
    JAGE_FIELD(steps).predicted().read_only().doc("feet put down since it had come in");
    JAGE_FIELD(direction).predicted().doc("degrees in the world, for parts that go somewhere: 0 is +z, 90 is +x");
    JAGE_FIELD(on).predicted().read_only().doc("the moving body the direction turns with");
    JAGE_FIELD(turned).predicted().read_only().doc("degrees of yaw of that body in the last tick, which come on top of the direction");
    JAGE_FIELD(fell).predicted().read_only().doc("the figure lies in a fall of this modifier");
    JAGE_FIELD(seed).predicted().doc("what chance is drawn from");
    JAGE_FIELD(recorded).predicted().read_only().doc("how far a take of its own stands in for the parts that rest then");
    JAGE_FIELD(recorded_before).predicted().read_only();
    JAGE_FIELD(works).predicted().read_only().doc("a bit for each part that worked after the last tick");
    JAGE_FIELD(worked).predicted().read_only().doc("the strength they were asked for then");
    JAGE_FIELD(leaving).predicted().read_only().doc("it goes out");
    JAGE_FIELD(follows).predicted().read_only().doc("a component field holds its strength");
}
JAGE_STRUCT_IMPL(ModifierLayer, 1) {
    JAGE_FIELD(serial).predicted().read_only();
    JAGE_FIELD(part).predicted().read_only();
    JAGE_FIELD(layer).predicted().read_only();
    JAGE_FIELD(state).predicted().read_only();
}
JAGE_STRUCT_IMPL(LayerParts, 1) {
    JAGE_FIELD(layer).predicted().read_only();
    JAGE_FIELD(state).predicted().read_only().doc("the state the layer is in or goes to");
    JAGE_FIELD(works).predicted().read_only().doc("a bit for each of its parts that worked after the last tick");
    JAGE_FIELD(weight).predicted().read_only().doc("the layer's weight while one worked");
}
JAGE_COMPONENT_IMPL(MoveModifiers, 1) {
    JAGE_FIELD(active).predicted().doc("what lies on the figure, in the order it was put on");
    JAGE_FIELD(layers).predicted().read_only().doc("the clocks of its layers");
    JAGE_FIELD(follows).predicted().doc("modifiers whose strength a component field holds (strength_from of the document): they come and go with it");
    JAGE_FIELD(takes).predicted().read_only().doc("the tags the matcher is asked for in its next tick");
    JAGE_FIELD(states).predicted().read_only().doc("what the parts of its graph's states did in the last tick");
    JAGE_FIELD(states_of).predicted().read_only().doc("the graph those states are of");
    JAGE_FIELD(lowest_speed).predicted().range(0, 10).doc("m/s that all modifiers together leave the figure");
    JAGE_FIELD(clock).predicted().read_only().doc("ticks since the first one was put on; 0 while there is none");
    JAGE_FIELD(serials).predicted().read_only();
    JAGE_FIELD(tick_seconds).predicted().read_only();
    JAGE_FIELD(still).predicted().read_only().doc("1 while the figure stands");
    JAGE_FIELD(still_before).predicted().read_only();
    JAGE_FIELD(phase).predicted().read_only().doc("its place in a pair of steps: 0 the left foot comes down, 0.5 the right one");
    JAGE_FIELD(feet).predicted().read_only().doc("on the ground: 1 left, 2 right");
    JAGE_FIELD(pace).predicted().read_only().doc("what the modifiers leave of its movement");
    JAGE_FIELD(balance).predicted().read_only().doc("what they leave of its hold against hits");
    JAGE_FIELD(step_rate).predicted().read_only().doc("how fast its steps go in the next tick, of their own pace: faster over a leg that is spared, slower over the others");
    JAGE_FIELD(beside).predicted().read_only().doc("seconds its steps went further than their own pace, since it first limped");
    JAGE_FIELD(beside_before).predicted().read_only();
    JAGE_FIELD(lead).predicted().read_only().doc("seconds its steps are before their own pace within a cycle");
}

namespace jage::animation {
using core::json::Array;
using core::json::Object;
using core::json::Value;

namespace {

constexpr float kStillSpeed = 0.1f;     // m/s a figure stands below
constexpr float kStillSeconds = 0.2f;   // from walking to standing and back, for `while`
constexpr float kTakeSeconds = 0.15f;   // a recorded take steps in for the parts that rest then
constexpr float kBand = 0.1f;           // of strength: a part grows into its values within it

float clamp01(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }
float smooth(float s) noexcept { return s * s * (3 - 2 * s); }
float mix(float a, float b, float s) noexcept { return a + (b - a) * s; }
float toward(float v, float to, float step) noexcept { return v < to ? std::min(to, v + step) : std::max(to, v - step); }

std::string snake(std::string_view name) {
    std::string out;
    for (const char c : name) {
        if (c >= 'A' && c <= 'Z') {
            if (!out.empty()) out += '_';
            out += static_cast<char>(c - 'A' + 'a');
        } else out += c;
    }
    return out;
}
std::string asset_text(std::uint64_t id, std::uint64_t) { return detail::asset_text(id); }
bool asset_from(std::string_view text, std::uint64_t, std::uint64_t& id) {
    id = 0;
    if (text.empty()) return true;
    const auto [end, fault] = std::from_chars(text.data(), text.data() + text.size(), id, 16);
    return fault == std::errc{} && end == text.data() + text.size() && text.size() <= 16;
}
const schema::RefCodec& codec() {
    static const schema::RefCodec c{schema::default_ref_codec().entity_to_text, schema::default_ref_codec().entity_from_text, &asset_text, &asset_from};
    return c;
}

// The short forms of a document: a value over the strength as a number, [at 0, at 1] or [[strength, value], ...], names of enums in small letters.
Value from_short(const schema::Field& f, schema::Kind kind, const Value& v);
Value struct_from_short(const schema::Type& t, const Value& v) {
    if (t.name == schema::StructTraits<StrengthValue>::name) {
        if (v.is_number()) return Value(Object{{"low", v}, {"high", v}});
        if (v.type() != core::json::Type::Array) return v;
        const Array& list = v.as_array();
        if (list.size() == 2 && list[0].is_number() && list[1].is_number()) return Value(Object{{"low", list[0]}, {"high", list[1]}});
        Array keys;
        for (const Value& key : list) {
            if (key.type() != core::json::Type::Array || key.as_array().size() != 2) return v;
            keys.emplace_back(Object{{"at", key.as_array()[0]}, {"value", key.as_array()[1]}});
        }
        return Value(Object{{"keys", Value(std::move(keys))}});
    }
    if (v.type() != core::json::Type::Object) return v;
    Value out(Object{});
    for (const auto& [name, value] : v.as_object()) {
        const auto f = std::ranges::find(t.fields, std::string_view(name), &schema::Field::name);
        out.set(name, f != t.fields.end() ? from_short(*f, f->kind, value) : value);
    }
    return out;
}
Value from_short(const schema::Field& f, schema::Kind kind, const Value& v) {
    if (kind == schema::Kind::Buffer && v.type() == core::json::Type::Array) {
        Array list;
        for (const Value& element : v.as_array()) list.push_back(from_short(f, f.element, element));
        return Value(std::move(list));
    }
    const schema::Type* t = kind == schema::Kind::Struct || kind == schema::Kind::Enum ? schema::find_type(f.type) : nullptr;
    if (t == nullptr) return v;
    if (kind == schema::Kind::Struct) return struct_from_short(*t, v);
    if (v.type() == core::json::Type::String)
        for (const schema::EnumEntry& e : t->enum_entries) if (snake(e.name) == v.as_string()) return Value(std::string(e.name));
    return v;
}
Value to_short(const schema::Field& f, schema::Kind kind, const Value& v);
Value struct_to_short(const schema::Type& t, const Value& v) {
    if (t.name == schema::StructTraits<StrengthValue>::name) {
        if (const Value* keys = v.find("keys"); keys != nullptr && !keys->as_array().empty()) {
            Array list;
            for (const Value& key : keys->as_array()) list.emplace_back(Array{*key.find("at"), *key.find("value")});
            return Value(std::move(list));
        }
        const Value &low = *v.find("low"), &high = *v.find("high");
        return low.as_double() == high.as_double() ? low : Value(Array{low, high});
    }
    Value out(Object{});
    for (const auto& [name, value] : v.as_object()) {
        const auto f = std::ranges::find(t.fields, std::string_view(name), &schema::Field::name);
        out.set(name, f != t.fields.end() ? to_short(*f, f->kind, value) : value);
    }
    return out;
}
Value to_short(const schema::Field& f, schema::Kind kind, const Value& v) {
    if (kind == schema::Kind::Buffer && v.type() == core::json::Type::Array) {
        Array list;
        for (const Value& element : v.as_array()) list.push_back(to_short(f, f.element, element));
        return Value(std::move(list));
    }
    const schema::Type* t = kind == schema::Kind::Struct || kind == schema::Kind::Enum ? schema::find_type(f.type) : nullptr;
    if (t == nullptr) return v;
    if (kind == schema::Kind::Struct) return struct_to_short(*t, v);
    return v.type() == core::json::Type::String ? Value(snake(v.as_string())) : v;
}

std::shared_ptr<void> make_fields(const schema::Type& t) {
    const std::size_t align = std::max<std::size_t>(t.align, __STDCPP_DEFAULT_NEW_ALIGNMENT__);  // an aligned new may refuse less than a pointer's
    void* p = ::operator new(t.size, std::align_val_t(align));
    t.copy(p, t.defaults);
    return {p, [destroy = t.destroy, align](void* q) {
                destroy(q);
                ::operator delete(q, std::align_val_t(align));
            }};
}
bool number_of(const Value& v, std::string_view key, float& out, float low, float high) {
    const Value* n = v.find(key);
    if (n == nullptr) return true;
    if (!n->is_number() || !(n->as_double() >= static_cast<double>(low)) || n->as_double() > static_cast<double>(high)) return false;
    out = static_cast<float>(n->as_double());
    return true;
}
constexpr float kFar = 2e19f;  // above every whole number of 64 bits
bool within_reach(const Value& v) {
    if (v.is_number()) return std::abs(v.as_double()) <= static_cast<double>(kFar);
    if (v.type() == core::json::Type::Array) return std::ranges::all_of(v.as_array(), within_reach);
    return v.type() != core::json::Type::Object || std::ranges::all_of(v.as_object(), [](const auto& field) { return within_reach(field.second); });
}
bool text_of(const Value& v, std::string_view key, std::string& out) {
    const Value* t = v.find(key);
    if (t == nullptr) return true;
    if (t->type() != core::json::Type::String) return false;
    out = t->as_string();
    return true;
}
constexpr std::string_view kWhile[] = {"always", "standing", "moving"};
constexpr std::string_view kAgain[] = {"refresh", "stronger", "add", "ignore"};
template <class E, std::size_t N> bool choice_of(const Value& v, std::string_view key, const std::string_view (&names)[N], E& out) {
    std::string text;
    if (!text_of(v, key, text)) return false;
    if (text.empty()) return true;
    const auto it = std::ranges::find(names, text);
    if (it == std::end(names)) return false;
    out = static_cast<E>(it - std::begin(names));
    return true;
}

void pace_tick(const PartTick& at, MoveEffect& out) {
    const auto& p = *static_cast<const PacePart*>(at.fields);
    const auto scale = [&](float& factor, const StrengthValue& v) { factor *= std::max(0.0f, mix(1, v.at(at.strength), at.weight)); };
    scale(out.pace.walk, p.walk);
    scale(out.pace.run, p.run);
    scale(out.pace.sprint, p.sprint);
    scale(out.pace.crouch, p.crouch);
    scale(out.pace.acceleration, p.acceleration);
    scale(out.pace.turning, p.turning);
    if (at.weight >= 0.5f) for (const MoveAbility a : p.not_possible) if (a <= MoveAbility::Dodge) out.pace.not_possible |= 1u << static_cast<std::uint32_t>(a);
}
void balance_tick(const PartTick& at, MoveEffect& out) {
    const auto& p = *static_cast<const BalancePart*>(at.fields);
    out.balance.footing *= std::max(0.0f, mix(1, p.footing.at(at.strength), at.weight));
    const float muscles = std::max(0.0f, mix(1, p.muscles.at(at.strength), at.weight));
    for (std::size_t i = 0; i < kBodyParts; ++i)
        if (const auto part = static_cast<BodyPart>(i); part != BodyPart::LeftFingers && part != BodyPart::RightFingers && (p.body.empty() || std::ranges::find(p.body, part) != p.body.end())) out.balance.scale(part, muscles);
}
void takes_tick(const PartTick& at, MoveEffect& out) {
    if (at.weight < 0.5f) return;
    for (const schema::StringId tag : static_cast<const TakesPart*>(at.fields)->tags) out.takes.push_back({tag, at.serial});
}
void signal_tick(const PartTick& at, MoveEffect& out) {
    const auto& p = *static_cast<const SignalPart*>(at.fields);
    const std::uint8_t feet = p.at == SignalAt::LeftFootDown ? 1 : p.at == SignalAt::RightFootDown ? 2 : p.at == SignalAt::FootDown ? 3 : 0;
    if ((at.landed & feet) != 0 && at.weight > 0 && p.event.hash != 0) out.events.push_back({p.event, p.value.at(at.strength), at.weight});
}
void signal_turn(const PartTurn& at, std::vector<PartEvent>& out) {
    const auto& p = *static_cast<const SignalPart*>(at.fields);
    if (p.at == (at.begins ? SignalAt::Start : SignalAt::End) && p.event.hash != 0) out.push_back({p.event, p.value.at(at.strength), at.weight});
}
JAGE_MOVE_PART({.name = "layer", .title = "Layer", .fields = "LayerPart", .doc = "A clip or a small graph on the bones of a mask, instead of what lies below or added to it", .place = PosePlace::Layers});
JAGE_MOVE_PART({.name = "takes", .title = "Takes", .fields = "TakesPart", .doc = "Recorded takes of its own: tags for motion matching, clips in the place of others in a graph", .tick = &takes_tick});
JAGE_MOVE_PART({.name = "pace", .title = "Pace", .fields = "PacePart", .doc = "Changes how fast the figure moves, not its pose: factors on speed, acceleration and turning, and what is not possible meanwhile", .tick = &pace_tick});
std::string own_arm(const void* fields) {
    const auto& p = *static_cast<const PosturePart*>(fields);
    const bool left = p.to == BodyPlace::LeftShoulder || p.to == BodyPlace::LeftUpperArm, right = p.to == BodyPlace::RightShoulder || p.to == BodyPlace::RightUpperArm;
    if ((left && (p.hand == BodySide::Left || p.hand == BodySide::Both)) || (right && (p.hand == BodySide::Right || p.hand == BodySide::Both)))
        return std::string("the ") + (left ? "left" : "right") + " hand cannot hold its own " + (p.to == BodyPlace::LeftShoulder || p.to == BodyPlace::RightShoulder ? "shoulder" : "upper arm") + ", it stays where the animation has it";
    return {};
}
JAGE_MOVE_PART({.name = "posture", .title = "Posture", .fields = "PosturePart", .doc = "A bent trunk, a lowered head, lower hips, an arm that hangs, a hand held to a place of the body", .place = PosePlace::Posture, .idle = &own_arm});
JAGE_MOVE_PART({.name = "balance", .title = "Balance", .fields = "BalancePart", .doc = "The body sways, its muscles hold less against hits, it loses its footing sooner", .tick = &balance_tick, .place = PosePlace::Posture});
JAGE_MOVE_PART({.name = "signal", .title = "Signal", .fields = "SignalPart", .doc = "An event at the start, at the end or when a foot comes down", .tick = &signal_tick, .turn = &signal_turn});

}  // namespace

core::Registry<MovePartKind>& move_part_kinds() {
    static constinit core::Registry<MovePartKind> r("move parts", "animation", [](const MovePartKind& k) noexcept { return k.name; });
    return r;
}
const MovePartKind* find_move_part(std::string_view name) { return move_part_kinds().find(name); }

float StrengthValue::at(float strength) const noexcept {
    if (keys.empty()) return mix(low, high, clamp01(strength));
    if (strength <= keys[0].at) return keys[0].value;
    for (std::size_t i = 1; i < keys.size(); ++i)
        if (strength <= keys[i].at) return keys[i].at > keys[i - 1].at ? mix(keys[i - 1].value, keys[i].value, (strength - keys[i - 1].at) / (keys[i].at - keys[i - 1].at)) : keys[i].value;
    return keys[keys.size() - 1].value;
}
float MovePace::speed(float own, float factor) const noexcept { return std::min(own, std::max(own * factor, std::min(own, lowest_speed))); }

bool fits_state(const MovePart& p, std::string& fault) {
    if (p.kind == nullptr) return true;
    if (!p.kind->on_state) fault = std::string(p.kind->name) + " works in a movement modifier, not on a state";
    else if (p.kind->fields == schema::StructTraits<TakesPart>::name && !static_cast<const TakesPart*>(p.fields.get())->replace.empty())
        fault = "takes: replace works in a movement modifier, not on a state; put it into a .movemod.json, or give the state's motion the other clip";
    else return true;
    return false;
}

bool part_from_json(const Value& v, MovePart& out, std::string& fault, std::vector<std::string>* hints) {
    out = MovePart{};
    std::string kind;
    if (v.type() != core::json::Type::Object || !text_of(v, "kind", kind) || kind.empty()) { fault = "a part names its kind"; return false; }
    out.kind = find_move_part(kind);
    if (out.kind == nullptr) { fault = "no part is called \"" + kind + "\""; return false; }
    const schema::Type* t = schema::find_type(out.kind->fields);
    if (t == nullptr) { fault = kind + ": its fields have no type"; return false; }
    if (!number_of(v, "from", out.from, 0, 1)) { fault = kind + ": from is a strength, 0 to 1"; return false; }
    if (!choice_of(v, "while", kWhile, out.when)) { fault = kind + ": while is always, standing or moving"; return false; }
    if (const Value* rests = v.find("only_without_takes"); rests != nullptr) {
        if (rests->type() != core::json::Type::Bool) { fault = kind + ": only_without_takes is true or false"; return false; }
        out.only_without_takes = rests->as_bool();
    }
    if (const Value* on = v.find("enabled"); on != nullptr) {
        if (on->type() != core::json::Type::Bool) { fault = kind + ": enabled is true or false"; return false; }
        out.enabled = on->as_bool();
    }
    Value fields(Object{});
    for (const auto& [name, value] : v.as_object())
        if (name != "kind" && name != "from" && name != "while" && name != "only_without_takes" && name != "enabled") fields.set(name, value);
    if (!within_reach(fields)) { fault = kind + ": a number is too large"; return false; }
    const std::shared_ptr<void> made = make_fields(*t);
    std::vector<schema::Issue> issues;
    const bool read = schema::from_json(*t, struct_from_short(*t, fields), made.get(), issues, codec());
    for (const schema::Issue& i : issues) {
        const std::string text = kind + ": " + i.field + (i.field.empty() ? "" : ": ") + i.message;
        if (!read && i.error) { fault = text; return false; }
        if (hints != nullptr) hints->push_back(text);
    }
    if (!read) { fault = kind + ": its fields could not be read"; return false; }
    if (hints != nullptr && out.kind->idle != nullptr)
        if (const std::string text = out.kind->idle(made.get()); !text.empty()) hints->push_back(kind + ": " + text);
    out.fields = made;
    return true;
}

Value part_to_json(const MovePart& p) {
    const schema::Type* t = p.kind != nullptr ? schema::find_type(p.kind->fields) : nullptr;
    if (t == nullptr || p.fields == nullptr) return p.unread;
    Value part(Object{{"kind", Value(std::string(p.kind->name))}});
    const Value own = schema::to_json(*t, p.fields.get(), codec()), plain = schema::to_json(*t, t->defaults, codec()), brief = struct_to_short(*t, own);
    for (const auto& [name, value] : brief.as_object()) {
        const Value *mine = own.find(name), *usual = plain.find(name);
        if (mine == nullptr || usual == nullptr || core::json::write(*mine) != core::json::write(*usual)) part.set(name, value);
    }
    if (p.from > 0) part.set("from", Value(static_cast<double>(p.from)));
    if (p.when != PartWhile::Always) part.set("while", Value(std::string(kWhile[static_cast<std::size_t>(p.when)])));
    if (p.only_without_takes) part.set("only_without_takes", Value(true));
    if (!p.enabled) part.set("enabled", Value(false));
    return part;
}
Value part_fields_json(const MovePart& p) {
    const schema::Type* t = p.kind != nullptr ? schema::find_type(p.kind->fields) : nullptr;
    return t != nullptr && p.fields != nullptr ? schema::to_json(*t, p.fields.get(), codec()) : Value(Object{});
}
std::vector<MovePart> parts_from_json(const Value& list, std::vector<std::string>& issues, bool of_state) {
    std::vector<MovePart> out;
    if (list.type() != core::json::Type::Array) { issues.emplace_back("parts is a list"); return out; }
    const Array& all = list.as_array();
    for (std::size_t i = 0; i < all.size(); ++i) {
        const std::string place = "part " + std::to_string(i + 1) + ": ";
        if (out.size() == kMostParts) { issues.push_back(place + "at most " + std::to_string(kMostParts) + " parts work"); break; }
        MovePart part;
        std::string fault;
        std::vector<std::string> hints;
        const bool read = part_from_json(all[i], part, fault, &hints) && (!of_state || fits_state(part, fault));
        for (const std::string& h : hints) issues.push_back(place + h);
        if (!read) {
            issues.push_back(place + fault);
            part = MovePart{};
            part.unread = all[i];
        }
        out.push_back(std::move(part));
    }
    return out;
}
Value parts_to_json(std::span<const MovePart> parts) {
    Array list;
    for (const MovePart& p : parts) list.push_back(part_to_json(p));
    return Value(std::move(list));
}

bool modifier_from_json(const Value& v, MoveModifier& out, std::vector<std::string>& issues) {
    out = MoveModifier{};
    std::string text;
    if (v.type() != core::json::Type::Object || !text_of(v, "format", text) || text != "jage-move-modifier") { issues.emplace_back("this is no movement modifier"); return false; }
    if (core::newer_format(v, "jage-move-modifier", text)) { issues.push_back(text); return false; }
    const auto wrong = [&](const char* what) { issues.emplace_back(what); return false; };
    if (!text_of(v, "name", out.name) || !text_of(v, "group", out.group)) return wrong("name and group are texts");
    float rank = 0;
    if (!number_of(v, "rank", rank, -1000, 1000)) return wrong("rank: -1000 to 1000");
    out.rank = core::saturate_cast<std::int32_t>(std::round(rank));
    if (!number_of(v, "in", out.in, 0, 60) || !number_of(v, "out", out.out, 0, 60)) return wrong("in and out: 0 to 60 seconds");
    if (const Value* hold = v.find("hold"); hold != nullptr) {
        float steps = 0;
        if (hold->is_number()) {
            if (!number_of(v, "hold", out.hold_seconds, 0, 86400)) return wrong("hold: 0 to 86400 seconds");
            out.hold = ModifierHold::Time;
        } else if (hold->type() == core::json::Type::Object) {
            if (!number_of(*hold, "steps", steps, 1, 100000) || steps < 1) return wrong("hold: steps is 1 to 100000");
            out.hold = ModifierHold::Steps;
            out.hold_steps = core::saturate_cast<std::uint32_t>(std::round(steps));
        } else if (hold->type() == core::json::Type::String && hold->as_string() == "parts") {
            out.hold = ModifierHold::Parts;
        } else if (hold->type() != core::json::Type::String || hold->as_string() != "until_removed") return wrong("hold is seconds, {\"steps\": n}, \"parts\" or \"until_removed\"");
    }
    if (!choice_of(v, "again", kAgain, out.again)) return wrong("again is refresh, stronger, add or ignore");
    if (const Value* source = v.find("strength_from"); source != nullptr) {
        StrengthSource& s = out.strength_from;
        if (source->type() != core::json::Type::Object || !text_of(*source, "component", s.component) || !text_of(*source, "field", s.field) || s.component.empty() || s.field.empty())
            return wrong("strength_from names a component and its field");
        if (!number_of(*source, "from", s.from, -kFar, kFar) || !number_of(*source, "to", s.to, -kFar, kFar) || s.from == s.to) return wrong("strength_from: from and to are two different values of the field");
    }
    if (const Value* parts = v.find("parts"); parts != nullptr) out.parts = parts_from_json(*parts, issues);
    if (out.hold == ModifierHold::Parts && std::ranges::none_of(out.parts, [](const MovePart& p) { return p.kind != nullptr && p.kind->seconds != nullptr; }))
        issues.emplace_back("hold is \"parts\", but no part has a length of its own (flinch, stagger, fall): it ends as soon as it has come in");
    return true;
}
Value modifier_to_json(const MoveModifier& m) {
    Value v(Object{{"format", Value("jage-move-modifier")}, {"version", Value(core::format_version("jage-move-modifier"))}, {"name", Value(m.name)}});
    if (!m.group.empty()) v.set("group", Value(m.group));
    if (m.rank != 0) v.set("rank", Value(static_cast<std::int64_t>(m.rank)));
    v.set("in", Value(static_cast<double>(m.in)));
    if (m.hold == ModifierHold::Time) v.set("hold", Value(static_cast<double>(m.hold_seconds)));
    else if (m.hold == ModifierHold::Steps) v.set("hold", Value(Object{{"steps", Value(static_cast<std::int64_t>(m.hold_steps))}}));
    else v.set("hold", Value(m.hold == ModifierHold::Parts ? "parts" : "until_removed"));
    v.set("out", Value(static_cast<double>(m.out)));
    v.set("again", Value(std::string(kAgain[static_cast<std::size_t>(m.again)])));
    if (!m.strength_from.empty())
        v.set("strength_from", Value(Object{{"component", Value(m.strength_from.component)}, {"field", Value(m.strength_from.field)}, {"from", Value(static_cast<double>(m.strength_from.from))}, {"to", Value(static_cast<double>(m.strength_from.to))}}));
    v.set("parts", parts_to_json(m.parts));
    return v;
}

namespace detail {

std::string short_name(std::string_view name) { return snake(name); }
std::string asset_text(std::uint64_t id) {
    if (id == 0) return {};
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(id));
    return text;
}

float presence(const ActiveModifier& a, std::uint32_t clock, float alpha, float tick_seconds) noexcept {
    const float seconds = (static_cast<float>(clock - a.since) - (1 - alpha)) * tick_seconds;
    if (clock <= a.since || seconds <= 0) return a.from;
    return a.span <= 0 || seconds >= a.span ? a.to : mix(a.from, a.to, smooth(seconds / a.span));
}

namespace {
void fade(MoveModifiers& m, ActiveModifier& a, float to, float seconds) {
    a.from = presence(a, m.clock, 1, m.tick_seconds);
    a.to = to;
    a.since = m.clock;
    a.span = seconds;
}
void leave(MoveModifiers& m, ActiveModifier& a, const MoveModifier& doc) {
    if (a.leaving) return;
    a.leaving = true;
    if (a.to > 0) fade(m, a, 0, doc.out);
}
void hold_anew(MoveModifiers& m, ActiveModifier& a) { a.begun = m.clock; a.steps = 0; }
}  // namespace

ActiveModifier* find_active(MoveModifiers& m, std::uint64_t id) noexcept {
    for (ActiveModifier& a : m.active) if (a.modifier.id == id) return &a;
    return nullptr;
}
const ActiveModifier* find_active(const MoveModifiers& m, std::uint64_t id) noexcept {
    for (const ActiveModifier& a : m.active) if (a.modifier.id == id) return &a;
    return nullptr;
}

bool put_on(MoveModifiers& m, std::uint64_t id, const MoveModifier& doc, const PutOptions& o, bool follows) {
    if (!std::isfinite(o.strength) || !std::isfinite(o.direction)) return false;
    const float strength = clamp01(o.strength);
    ActiveModifier* a = find_active(m, id);
    if (a == nullptr) {
        if (m.active.size() >= kMostModifiers) return false;
        ActiveModifier made;
        made.modifier.id = id;
        made.serial = ++m.serials;
        made.strength = made.now = made.before = strength;
        made.since = made.begun = m.clock;
        made.span = doc.in;
        made.direction = o.direction;
        made.seed = o.seed;
        made.follows = follows;
        m.active.push_back(made);
        return true;
    }
    if (!a->leaving) {
        if (doc.again == ModifierAgain::Ignore || (doc.again == ModifierAgain::Stronger && strength <= a->strength)) return true;
        a->strength = doc.again == ModifierAgain::Add ? std::min(1.0f, a->strength + strength) : strength;
    } else {
        a->strength = strength;
        a->leaving = false;
        fade(m, *a, 1, doc.in);
    }
    a->direction = o.direction;
    a->on = {}, a->turned = 0;
    a->seed = o.seed;
    a->follows = follows;
    hold_anew(m, *a);
    return true;
}
bool take_off(MoveModifiers& m, std::uint64_t id, const MoveModifier& doc) {
    ActiveModifier* a = find_active(m, id);
    if (a == nullptr || a->leaving) return false;
    leave(m, *a, doc);
    return true;
}

namespace {
// A part's own strength at the one its modifier is asked for, and how much of the part shows then.
float own_strength(const MovePart& p, float asked) noexcept { return p.from < 1 ? clamp01((asked - p.from) / (1 - p.from)) : asked >= 1 ? 1.0f : 0.0f; }
float share_at(const MovePart& p, float asked) noexcept { return smooth(p.from < 1 ? clamp01((asked - p.from) / std::min(kBand, 1 - p.from)) : own_strength(p, asked)); }
}  // namespace

bool ends_itself(const MoveModifier& doc) noexcept { return doc.hold == ModifierHold::Parts; }

namespace {
// Whether every part with an end of its own has had its time; a figure that lies is not over its fall.
bool parts_over(const MoveModifier& doc, const ActiveModifier& a, float seconds, bool lies) {
    for (const MovePart& p : doc.parts) {
        if (p.kind == nullptr || p.kind->seconds == nullptr || !p.enabled || share_at(p, a.strength) <= 0) continue;
        if (seconds < p.kind->seconds(p.fields.get(), own_strength(p, a.strength)) || (lies && p.kind == find_move_part("fall"))) return false;
    }
    return true;
}
}  // namespace

void working_parts(const MoveModifiers& m, const ModifierDocs& docs, std::span<const StatePart> states, float alpha, std::vector<WorkingPart>& out) {
    out.clear();
    const float still = mix(m.still_before, m.still, alpha);
    const auto add = [&](const MovePart& p, WorkingPart w, float strength, float goal, float weight, float recorded, float layer) {
        if (p.kind == nullptr || !p.enabled) return;
        const float moves = p.when == PartWhile::Always ? 1.0f : smooth(p.when == PartWhile::Standing ? still : 1 - still), alone = p.only_without_takes ? 1 - smooth(recorded) : 1.0f;
        if (w.rests == PartRests::Works) w.rests = share_at(p, goal) <= 0 ? PartRests::BelowFrom : moves < 0.5f ? PartRests::While : alone < 0.5f ? PartRests::BesideTake : PartRests::Works;
        layer *= moves * alone;
        w.part = &p;
        w.strength = own_strength(p, strength);
        w.weight = share_at(p, strength) * layer * weight;
        w.on = w.on && share_at(p, goal) * layer > 0;
        out.push_back(w);
    };
    for (const StatePart& s : states)
        add(*s.part, {.index = s.key, .rank = std::numeric_limits<std::int32_t>::min(), .on = s.stays}, 1, 1, mix(s.weight_before, s.weight, alpha), 0, s.layer);
    for (const ActiveModifier& a : m.active) {
        const MoveModifier* doc = docs.find(a.modifier.id);
        if (doc == nullptr) continue;
        WorkingPart w{.serial = a.serial, .rank = doc->rank, .age = m.clock - std::min(m.clock, a.begun), .on = a.to > 0, .direction = direction_of(a), .seed = a.seed, .of = a.modifier.id, .fell = a.fell};
        w.rests = a.leaving ? PartRests::GoesOut : a.to > 0 ? PartRests::Works : PartRests::WaitsInGroup;
        const float strength = mix(a.before, a.now, alpha), weight = presence(a, m.clock, alpha, m.tick_seconds), recorded = mix(a.recorded_before, a.recorded, alpha);
        for (std::size_t i = 0; i < doc->parts.size(); ++i) {
            w.index = static_cast<std::uint32_t>(i);
            add(doc->parts[i], w, strength, a.strength, weight, recorded, 1);
        }
    }
    std::ranges::stable_sort(out, [](const WorkingPart& a, const WorkingPart& b) { return a.rank != b.rank ? a.rank < b.rank : a.serial < b.serial; });
}

namespace {
// The feet that came down since the last tick: by the place in a pair of steps where the takes mark the falls, else by the contacts.
std::uint8_t feet_down(const MoveModifiers& m, const FigureTick& in) {
    if (in.phase < 0) return static_cast<std::uint8_t>(in.feet & ~m.feet);
    if (m.phase < 0) return 0;  // the first step of a walk is not its beginning
    if (m.phase - in.phase > 0.5f) return 1;
    return m.phase < 0.5f && in.phase >= 0.5f && in.phase - m.phase < 0.5f ? 2 : 0;
}
}  // namespace

std::span<const MovePart> parts_of_state(const Graph& g, std::size_t layer, std::int32_t state) noexcept {
    if (layer >= g.layers.size() || state < 0) return {};
    const std::int32_t driver = g.layers[layer].synced_layer;
    const Layer& driving = driver >= 0 && static_cast<std::size_t>(driver) < g.layers.size() ? g.layers[static_cast<std::size_t>(driver)] : g.layers[layer];
    return static_cast<std::size_t>(state) < driving.states.size() ? std::span<const MovePart>(driving.states[static_cast<std::size_t>(state)].parts) : std::span<const MovePart>{};
}

namespace {
constexpr bool has(std::uint32_t bits, std::size_t i) noexcept { return i < kMostParts && (bits >> i & 1u) != 0; }
// Whether a part is still what it was after its file was read anew, turned on or off.
bool same_part(const MovePart& was, const MovePart& is) {
    if (was.kind != is.kind || was.from != is.from || was.when != is.when || was.only_without_takes != is.only_without_takes) return false;
    return was.fields == is.fields || core::json::write(part_fields_json(was)) == core::json::write(part_fields_json(is));
}
int state_place(const GraphPlaces& places, std::size_t layer, std::int32_t state) {
    return layer < places.states.size() && state >= 0 && static_cast<std::size_t>(state) < places.states[layer].size() ? places.states[layer][static_cast<std::size_t>(state)] : -1;
}
// Tells what began and ended since the last tick, by the figure's own record of it, and writes the record of this one.
void turn_parts(MoveModifiers& m, const ModifierDocs& docs, const FigureTick& in, std::span<const WorkingPart> parts, std::vector<PartEvent>& out) {
    thread_local std::vector<PartEvent> begun;
    thread_local std::vector<LayerNow> layers;
    begun.clear();
    layers.assign(in.layers.begin(), in.layers.end());
    const auto layer_at = [&](std::uint32_t layer) { return std::ranges::find_if(layers, [&](const LayerNow& n) { return n.parts.layer == layer; }); };
    std::array<std::uint32_t, kMostModifiers> works{};
    if (in.works) for (const WorkingPart& w : parts) {
        if (!w.on) continue;
        if (w.serial == 0) {
            const auto at = layer_at(layer_of_key(w.index));
            if (at != layers.end()) at->parts.works |= 1u << place_of_key(w.index);
        } else for (std::size_t i = 0; i < std::min(m.active.size(), works.size()); ++i)
            if (m.active[i].serial == w.serial && w.index < kMostParts) works[i] |= 1u << w.index;
    }
    const auto tell = [&](std::span<const MovePart> of, std::uint32_t bits, bool begins, float asked, float layer, const ActiveModifier* a) {
        for (std::size_t i = 0; i < of.size(); ++i) {
            if (!has(bits, i) || of[i].kind == nullptr || of[i].kind->turn == nullptr) continue;
            std::vector<PartEvent>& to = begins ? begun : out;
            const std::size_t from = to.size();
            of[i].kind->turn({.fields = of[i].fields.get(), .begins = begins, .strength = own_strength(of[i], asked), .weight = share_at(of[i], asked) * layer, .serial = a != nullptr ? a->serial : 0, .direction = a != nullptr ? direction_of(*a) : 0, .seed = a != nullptr ? a->seed : 0}, to);
            for (std::size_t k = from; k < to.size(); ++k) to[k].kind = begins ? AnimationEventKind::Start : AnimationEventKind::End;
        }
    };
    const auto before = [&](const LayerParts& was) { return in.before != nullptr ? parts_of_state(*in.before, was.layer, was.state) : std::span<const MovePart>{}; };
    if (in.works) {
        // the first states of a figure, and those it finds in another graph, are there without a start
        const bool known = in.graph != 0 && m.states_of.id == in.graph;
        for (const LayerParts& was : m.states) {
            const auto is = layer_at(was.layer);
            const bool stays = known && is != layers.end() && !is->entered && is->parts.state == was.state;
            tell(before(was), stays ? was.works & ~is->parts.works : was.works, false, 1, was.weight, nullptr);
        }
        for (LayerNow& now : layers) {
            LayerParts& is = now.parts;
            const auto was = std::ranges::find(m.states, is.layer, &LayerParts::layer);
            const bool stays = known && was != m.states.end() && !now.entered && is.state == was->state;
            if (known && was != m.states.end()) tell(before(is), stays ? is.works & ~was->works : is.works, true, 1, is.weight, nullptr);
            if (is.works == 0) is.weight = 0;
        }
        m.states.clear();
        for (const LayerNow& now : layers) m.states.push_back(now.parts);
        m.states_of.id = in.graph;
    } else for (LayerParts& was : m.states) {
        if (was.works == 0) continue;
        tell(before(was), was.works, false, 1, was.weight, nullptr);
        was.works = 0;
        was.weight = 0;
    }
    for (std::size_t i = 0; i < m.active.size(); ++i) {
        ActiveModifier& a = m.active[i];
        const std::uint32_t now = i < works.size() ? works[i] : 0;
        const MoveModifier *is = docs.find(a.modifier.id), *was = docs.before(a.modifier.id);
        const std::span<const MovePart> parts_now = is != nullptr ? std::span<const MovePart>(is->parts) : std::span<const MovePart>{}, parts_before = was != nullptr ? std::span<const MovePart>(was->parts) : parts_now;
        std::uint32_t stays = a.works & now;
        if (was != is) for (std::size_t p = 0; p < kMostParts; ++p) if (has(stays, p) && (p >= parts_before.size() || p >= parts_now.size() || !same_part(parts_before[p], parts_now[p]))) stays &= ~(1u << p);
        tell(parts_before, a.works & ~stays, false, a.worked, 1, &a);
        tell(parts_now, now & ~stays, true, a.strength, 1, &a);
        a.works = now;
        a.worked = now != 0 ? a.strength : 0;
    }
    out.insert(out.end(), begun.begin(), begun.end());
}
void say(const ToldPart& t, bool begins, std::vector<PartEvent>& out) {
    PartTurn turn = t.last;
    turn.begins = begins;
    const std::size_t from = out.size();
    t.part.kind->turn(turn, out);
    for (std::size_t k = from; k < out.size(); ++k) out[k].kind = begins ? AnimationEventKind::Start : AnimationEventKind::End;
}
}  // namespace

PartPlaces part_places(std::span<const MovePart> was, std::span<const MovePart> is) {
    PartPlaces out;
    std::vector<bool> taken(is.size());
    out.same.assign(was.size(), -1);
    // of parts that are alike one that is on stays with one that is on
    for (const bool eye : {true, false}) {
        const auto alike = [&](std::size_t i, std::size_t k) { return (!eye || was[i].enabled == is[k].enabled) && same_part(was[i], is[k]); };
        pair_up(out.same, taken, [&](std::size_t i, std::size_t k) { return i == k && alike(i, k); });
        pair_up(out.same, taken, alike);
    }
    out.like = out.same;
    pair_up(out.like, taken, [&](std::size_t i, std::size_t k) { return i == k && was[i].kind == is[k].kind; });
    return out;
}
std::uint32_t moved_key(const GraphEdit& edit, std::uint32_t key, bool strict) {
    const std::size_t layer = layer_of_key(key), part = place_of_key(key);
    const auto state = static_cast<std::int32_t>(state_of_key(key));
    const int to = state_place(edit.places, layer, state);
    if (to < 0) return kNoKey;
    const auto now = static_cast<std::size_t>(edit.places.layers[layer]);
    const PartPlaces& places = edit.places.parts[layer][static_cast<std::size_t>(state)];
    const std::vector<int>& parts = strict ? places.same : places.like;
    return part < parts.size() && parts[part] >= 0 ? key_of(now, static_cast<std::size_t>(to), static_cast<std::size_t>(parts[part])) : kNoKey;
}
void move_record(const GraphEdit& edit, MoveModifiers& m) {
    std::vector<LayerParts> now;
    for (std::size_t li = 0; li < edit.to.layers.size(); ++li) now.push_back({.layer = static_cast<std::uint16_t>(li)});
    if (m.states_of.id == edit.id) for (const LayerParts& was : m.states) {
        const int layer = was.layer < edit.places.layers.size() ? edit.places.layers[was.layer] : -1;
        if (layer < 0) continue;
        LayerParts& is = now[static_cast<std::size_t>(layer)];
        is.state = static_cast<std::int16_t>(state_place(edit.places, was.layer, was.state));
        for (std::uint32_t p = 0; p < kMostParts; ++p) {
            const std::uint32_t key = has(was.works, p) && is.state >= 0 ? moved_key(edit, key_of(was.layer, static_cast<std::size_t>(was.state), p), true) : kNoKey;
            if (key != kNoKey) is.works |= 1u << place_of_key(key);
        }
        if (is.works != 0) is.weight = was.weight;
    }
    m.states.clear();
    for (const LayerParts& l : now) m.states.push_back(l);
    m.states_of.id = edit.id;
}
void move_told(const GraphEdit& edit, Told& told) {
    for (ToldPart& t : told.parts) if (t.last.serial == 0 && t.of == edit.id) t.index = moved_key(edit, t.index, true);
    told.graph = edit.id;
}

void tell_ends(Told& told, std::vector<PartEvent>& out) {
    for (const ToldPart& t : told.parts) say(t, false, out);
    told.parts.clear();
}
void tell_parts(Told& told, const MoveModifiers& m, const ModifierDocs& docs, const Graph* graph, const AnimatorState* state, bool loud, bool known, std::vector<PartEvent>& out) {
    // of a graph it finds the figure in, the states are there without a start
    const bool turned = known && told.graph == m.states_of.id;
    if (!loud) {
        tell_ends(told, out);
        if (graph != nullptr) told.graph = m.states_of.id;
        return;
    }
    struct Now { ToldPart part; bool starts = false; };
    thread_local std::vector<Now> now;
    now.clear();
    const auto add = [&](std::span<const MovePart> parts, std::uint32_t bits, ToldPart t, float asked, float layer, bool starts) {
        const std::uint32_t first = t.index;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (!has(bits, i) || parts[i].kind == nullptr || parts[i].kind->turn == nullptr) continue;
            t.part = parts[i];
            t.index = first + static_cast<std::uint32_t>(i);
            t.last.fields = t.part.fields.get();
            t.last.strength = own_strength(parts[i], asked);
            t.last.weight = share_at(parts[i], asked) * layer;
            now.push_back({t, starts});
        }
    };
    if (graph != nullptr) for (const LayerParts& l : m.states)
        if (l.works != 0) add(parts_of_state(*graph, l.layer, l.state), l.works, {.of = m.states_of.id, .index = key_of(l.layer, static_cast<std::size_t>(l.state), 0), .entries = state != nullptr && l.layer < state->layers.size() ? state->layers[l.layer].entries : std::uint16_t{0}}, 1, l.weight, turned);
    for (const ActiveModifier& a : m.active) {
        const MoveModifier* doc = a.works != 0 ? docs.find(a.modifier.id) : nullptr;
        if (doc != nullptr) add(doc->parts, a.works, {.of = a.modifier.id, .last = {.serial = a.serial, .direction = direction_of(a), .seed = a.seed}}, a.worked, 1, known || m.clock - a.since == 1);
    }
    std::size_t kept = 0;
    for (std::size_t i = 0; i < told.parts.size(); ++i) {
        ToldPart& t = told.parts[i];
        const auto same = std::ranges::find_if(now, [&](const Now& n) { return n.part.of == t.of && n.part.index == t.index && n.part.entries == t.entries && same_part(t.part, n.part.part); });
        if (same == now.end()) { say(t, false, out); continue; }
        ToldPart still = std::move(same->part);
        now.erase(same);
        told.parts[kept++] = std::move(still);
    }
    told.parts.resize(kept);
    for (Now& n : now) {
        if (n.starts) say(n.part, true, out);
        told.parts.push_back(std::move(n.part));
    }
    told.graph = m.states_of.id;
}

void step_modifiers(MoveModifiers& m, const ModifierDocs& docs, const FigureTick& in, std::vector<WorkingPart>& scratch, MoveEffect& out) {
    out.pace = MovePace{.lowest_speed = m.lowest_speed};
    out.balance = {};
    out.takes.clear();
    out.events.clear();
    out.puts.clear();
    out.fall = {};
    m.tick_seconds = in.dt;
    for (const FollowedStrength& f : in.followed) {
        const MoveModifier* doc = docs.find(f.modifier);
        if (doc == nullptr) continue;
        ActiveModifier* a = find_active(m, f.modifier);
        if (f.strength <= 0) { if (a != nullptr && a->follows) leave(m, *a, *doc); }
        else if (a == nullptr || a->leaving) (void)put_on(m, f.modifier, *doc, {.strength = f.strength}, true);
        else if (a->follows) a->strength = f.strength;
    }
    scratch.clear();
    if (m.active.empty() && in.states.empty()) {  // as a figure nothing was ever put on, but for the states its layers are in
        turn_parts(m, docs, in, scratch, out.events);
        if (m.clock != 0) {
            MoveModifiers none;
            none.lowest_speed = m.lowest_speed;
            none.follows = m.follows;
            none.states = m.states;
            none.states_of = m.states_of;
            none.beside = m.beside, none.beside_before = m.beside_before, none.step_rate = m.step_rate;
            m = none;
        }
        m.tick_seconds = 0;
        m.pace.lowest_speed = m.lowest_speed;
        return;
    }
    ++m.clock;
    const std::uint8_t landed = m.clock == 1 ? std::uint8_t{0} : feet_down(m, in);
    if (in.works) m.feet = in.feet, m.phase = in.phase;  // off, the figure stands in its step
    else if (m.clock == 1) m.feet = 3;                   // and one that was not seen before on both feet
    m.still_before = m.still;
    m.still = m.clock == 1 ? (in.speed < kStillSpeed ? 1.0f : 0.0f) : toward(m.still, in.speed < kStillSpeed ? 1.0f : 0.0f, in.dt / kStillSeconds);
    if (m.clock == 1) m.still_before = m.still;
    for (ActiveModifier& a : m.active) {
        const MoveModifier* doc = docs.find(a.modifier.id);
        a.before = a.now;
        a.recorded_before = a.recorded;
        if (doc == nullptr) continue;
        a.now = toward(a.now, a.strength, doc->in > in.dt ? in.dt / doc->in : 1.0f);
        if (in.works) a.recorded = toward(a.recorded, in.recorded != 0 && in.recorded == a.serial ? 1.0f : 0.0f, in.dt / kTakeSeconds);
        const float held = static_cast<float>(m.clock - a.begun) * in.dt - doc->in;
        if (doc->hold == ModifierHold::Steps && held >= 0) a.steps += static_cast<std::uint32_t>((landed & 1) + ((landed >> 1) & 1));
        const bool over = doc->hold == ModifierHold::Time ? held + in.dt * 0.5f >= doc->hold_seconds : doc->hold == ModifierHold::Steps ? a.steps >= doc->hold_steps
            : doc->hold == ModifierHold::Parts && parts_over(*doc, a, static_cast<float>(m.clock - a.begun) * in.dt + in.dt * 0.5f, a.fell && in.lies);
        if (!over || a.leaving) continue;
        for (const MovePart& p : doc->parts)
            if (p.kind != nullptr && p.kind->over != nullptr && p.enabled && a.to > 0 && share_at(p, a.strength) > 0)
                p.kind->over({.fields = p.fields.get(), .begins = false, .strength = own_strength(p, a.strength), .weight = share_at(p, a.strength), .serial = a.serial, .direction = direction_of(a), .seed = a.seed}, out);
        std::erase_if(out.puts, [&](const PutAsk& put) { return put.modifier == a.modifier.id; });  // it never follows itself
        leave(m, a, *doc);
    }
    // of a group the strongest works; the others wait below it and come back
    for (ActiveModifier& a : m.active) {
        const MoveModifier* doc = docs.find(a.modifier.id);
        if (doc == nullptr || a.leaving || doc->group.empty()) continue;
        bool strongest = true;
        for (const ActiveModifier& b : m.active) {
            const MoveModifier* other = &b != &a && !b.leaving ? docs.find(b.modifier.id) : nullptr;
            if (other == nullptr || other->group != doc->group) continue;
            if (b.strength != a.strength ? b.strength > a.strength : other->rank != doc->rank ? other->rank > doc->rank : b.serial > a.serial) strongest = false;
        }
        if (strongest != (a.to > 0)) fade(m, a, strongest ? 1.0f : 0.0f, strongest ? doc->in : doc->out);
    }
    working_parts(m, docs, in.states, 1, scratch);
    for (const WorkingPart& w : scratch) {
        if (w.part->kind->tick == nullptr) continue;
        w.part->kind->tick({.fields = w.part->fields.get(), .strength = w.strength, .weight = w.weight, .age = w.age, .dt = in.dt, .landed = landed, .serial = w.serial, .direction = w.direction, .seed = w.seed, .leaving = w.rests == PartRests::GoesOut, .falls = in.falls, .lies = in.lies, .fell = w.fell}, out);
    }
    // from the tick after it dropped the bodies go by themselves
    if (out.fall.lies && !out.fall.drops) out.pace.push = out.pace.way = {};
    for (ActiveModifier& a : m.active) a.fell = (a.fell && in.lies) || (out.fall.drops && a.serial == out.fall.serial);
    if (in.lies && std::ranges::any_of(m.active, &ActiveModifier::fell)) hold_down(out.pace);  // whatever else hit it since
    turn_parts(m, docs, in, scratch, out.events);
    m.pace = out.pace;
    m.balance = out.balance;
    std::ranges::reverse(out.takes);
    m.takes.clear();
    for (const TakesAsk& t : out.takes) m.takes.push_back(t);
    for (std::size_t i = m.active.size(); i-- > 0;) {
        const ActiveModifier& a = m.active[i];
        if (a.leaving && m.clock > a.since && presence(a, m.clock, 1, in.dt) <= 0) (void)m.active.erase(&m.active[i]);
    }
}

}  // namespace detail

namespace {
template <class Balance> auto& muscles_of(Balance& b, BodyPart part) noexcept {
    switch (part) {
        case BodyPart::Hips: return b.hips;
        case BodyPart::Spine: return b.spine;
        case BodyPart::Head: return b.head;
        case BodyPart::LeftArm: case BodyPart::LeftFingers: return b.left_arm;
        case BodyPart::RightArm: case BodyPart::RightFingers: return b.right_arm;
        case BodyPart::LeftLeg: return b.left_leg;
        case BodyPart::RightLeg: return b.right_leg;
    }
    return b.hips;
}
}  // namespace
float MoveBalance::of(BodyPart part) const noexcept { return muscles_of(*this, part); }
void MoveBalance::scale(BodyPart part, float factor) noexcept { muscles_of(*this, part) *= factor; }
bool MoveBalance::own_muscles() const noexcept { return hips == 1 && spine == 1 && head == 1 && left_arm == 1 && right_arm == 1 && left_leg == 1 && right_leg == 1; }
MoveBalance balance_of(const ecs::World& world, ecs::Entity figure) noexcept {
    const auto* m = world.get_read<MoveModifiers>(figure);
    return m != nullptr ? m->balance : MoveBalance{};
}
MovePace pace_of(const ecs::World& world, ecs::Entity figure) noexcept {
    const auto* m = world.get_read<MoveModifiers>(figure);
    return m != nullptr ? m->pace : MovePace{};
}
std::string_view text_of(PartRests rests) noexcept {
    constexpr std::string_view kText[] = {"works", "off", "below_from", "while", "beside_take", "waits_in_group", "goes_out", "covered"};
    return kText[static_cast<std::size_t>(rests)];
}
float modifier_share(const MoveModifiers& m, const ActiveModifier& a) noexcept { return detail::presence(a, m.clock, 1, m.tick_seconds); }
float modifier_strength(const ecs::World& world, ecs::Entity figure, std::uint64_t modifier) {
    const auto* m = world.get_read<MoveModifiers>(figure);
    const ActiveModifier* a = m != nullptr ? detail::find_active(*m, modifier) : nullptr;
    return a != nullptr ? a->now * detail::presence(*a, m->clock, 1, m->tick_seconds) : 0;
}

namespace {
// The stretch between two foot falls a time lies in.
struct Stretch { double phase = 0, per_second = 0, left = 0; };
bool stretch_at(const Clip& clip, double at, Stretch& out) {
    const double length = static_cast<double>(clip.duration);
    if (!(length > 0)) return false;
    if (clip.settings.loop) at -= length * std::floor(at / length);
    struct Fall { double at = 0; bool right = false, any = false; };
    Fall before, after, first, last;
    std::size_t count = 0;
    for (const ClipMarker& m : clip.markers) {
        const bool right = m.name == "plant.R";
        if (!right && m.name != "plant.L") continue;
        const Fall f{static_cast<double>(m.time), right, true};
        ++count;
        if (!first.any || f.at < first.at) first = f;
        if (!last.any || f.at > last.at) last = f;
        if (f.at <= at && (!before.any || f.at > before.at)) before = f;
        if (f.at > at && (!after.any || f.at < after.at)) after = f;
    }
    if (count < 2) {
        if (!clip.settings.loop) return false;
        out = {at / length, 1 / length, length - at};
        return true;
    }
    // past the ends a loop goes round, a take goes on at its own pace
    const double usual = (last.at - first.at) / static_cast<double>(count - 1);
    if (!before.any) before = clip.settings.loop ? Fall{last.at - length, last.right, true} : Fall{after.at - usual, !after.right, true};
    if (!after.any) after = clip.settings.loop ? Fall{first.at + length, first.right, true} : Fall{before.at + usual, !before.right, true};
    const double seconds = after.at - before.at, turn = before.right == after.right ? 1.0 : 0.5;
    if (!(seconds > 0)) return false;
    out.per_second = turn / seconds;
    out.phase = (before.right ? 0.5 : 0.0) + (at - before.at) * out.per_second;
    out.phase -= std::floor(out.phase);
    out.left = after.at - at;
    return true;
}
}  // namespace
bool step_phase(const Clip& clip, float seconds, double& phase) {
    Stretch s;
    if (!stretch_at(clip, static_cast<double>(seconds), s)) return false;
    phase = s.phase;
    return true;
}
bool detail::steps_at(const Clip& clip, float seconds, float speed, double& phase) {
    const auto falls = std::ranges::count_if(clip.markers, [](const ClipMarker& m) { return m.name == "plant.L" || m.name == "plant.R"; });
    return (falls > 1 || speed >= kStillSpeed) && step_phase(clip, seconds, phase);
}
float seconds_after(const Clip& clip, float seconds, double steps) {
    double at = static_cast<double>(seconds);
    Stretch s;
    for (int falls = 0; falls < 8 && steps > 0 && stretch_at(clip, at, s); ++falls) {
        const double rest = s.left * s.per_second;
        if (steps <= rest) return static_cast<float>(at + steps / s.per_second);
        at += s.left;
        steps -= rest;
    }
    return static_cast<float>(at);
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
