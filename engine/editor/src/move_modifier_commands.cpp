// The commands of movement modifiers (manual chapter 32, "Movement modifiers"): their documents, and putting them on a figure of the running play.
#include <algorithm>

#include "animation_docs.hpp"
#include "animation_preview.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/reaction.hpp"
#include "jage/animation/system.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {
using namespace anim_docs;
using core::json::Array;
using core::json::Object;
using core::json::Type;
namespace an = animation;

constexpr std::string_view kEnding = ".movemod.json";

struct Doc {
    std::string path, before;
    std::optional<core::ContentHash> read_as;
    Value v;
    an::MoveModifier m;
    std::vector<std::string> issues;
};
bool open(Session& s, const CommandArgs& a, Doc& d, std::string& error) {
    d.path = a.str("path");
    if (!below_assets(s, d.path, kEnding)) { error = "path must name a .movemod.json below the assets folder"; return false; }
    if (!read_doc(s, d.path, d.v, error, &d.before, &d.read_as)) return false;
    if (an::modifier_from_json(d.v, d.m, d.issues)) return true;
    error = d.path + ": " + (d.issues.empty() ? std::string("no movement modifier") : d.issues.front());
    return false;
}
Value issues_json(const std::vector<std::string>& issues) {
    Array out;
    for (const std::string& i : issues) out.emplace_back(i);
    return Value(std::move(out));
}
Value told(const Doc& d) {
    return obj({{"path", Value(d.path)}, {"modifier", an::modifier_to_json(d.m)}, {"parts", num(static_cast<double>(d.m.parts.size()))}, {"issues", issues_json(d.issues)}});
}
CommandResult keep(Session& s, const Doc& d) { return write_doc(s, d.path, an::modifier_to_json(d.m), d.before, d.read_as, told(d)); }

CommandResult cmd_new(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, kEnding)) return CommandResult::fail("path must name a .movemod.json below the assets folder");
    if (platform::exists(file_of(s, path))) return CommandResult::fail(path + " exists");
    const std::string_view file = platform::file_name(path);
    Doc d;
    d.path = path;
    d.m.name = a.str("name", std::string(file.substr(0, file.size() - kEnding.size())));
    return keep(s, d);
}
CommandResult cmd_get(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    return open(s, a, d, error) ? CommandResult::success(told(d)) : CommandResult::fail(error);
}
CommandResult cmd_set(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    if (!open(s, a, d, error)) return CommandResult::fail(error);
    bool any = false;
    for (const char* key : {"name", "group", "rank", "in", "out", "hold", "again", "strength_from"}) {
        const Value* v = a.get(key);
        if (v == nullptr) continue;
        any = true;
        if (v->type() == Type::Null) (void)d.v.erase(key);
        else d.v.set(key, *v);
    }
    if (!any) return CommandResult::fail("nothing to set: name, group, rank, in, out, hold, again or strength_from");
    const std::size_t had = d.issues.size();
    d.issues.clear();
    an::MoveModifier next;
    if (!an::modifier_from_json(d.v, next, d.issues) || d.issues.size() > had) return CommandResult::fail(d.issues.empty() ? "no movement modifier" : d.issues.front());
    d.m = std::move(next);
    return keep(s, d);
}

bool place_of(const Doc& d, const CommandArgs& a, const char* key, std::size_t& at, std::string& error) {
    std::uint64_t n = 0;
    if (!a.whole(key, 0, 0, an::kMostParts, n, error)) return false;
    if (a.get(key) == nullptr || n >= d.m.parts.size()) { error = std::string(key) + ": the modifier has " + std::to_string(d.m.parts.size()) + " parts, counted from 0"; return false; }
    at = static_cast<std::size_t>(n);
    return true;
}
CommandResult cmd_add_part(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    if (!open(s, a, d, error)) return CommandResult::fail(error);
    if (d.m.parts.size() >= an::kMostParts) return CommandResult::fail("a modifier holds at most " + std::to_string(an::kMostParts) + " parts");
    an::MovePart part;
    if (a.get("part") == nullptr || !an::part_from_json(*a.get("part"), part, error, &d.issues)) return CommandResult::fail("part: " + (error.empty() ? std::string("missing") : error));
    std::size_t at = d.m.parts.size();
    std::uint64_t place = at;
    if (!a.whole("at", at, 0, at, place, error)) return CommandResult::fail(error);
    at = static_cast<std::size_t>(place);
    d.m.parts.insert(d.m.parts.begin() + static_cast<std::ptrdiff_t>(at), std::move(part));
    return keep(s, d);
}
CommandResult change_part(Session& s, Doc& d, std::size_t at, const Value& given) {
    std::string error;
    Value merged(Object{});
    const Value* kind = given.find("kind");
    const Value old = an::part_to_json(d.m.parts[at]);
    // a part of another kind has none of the old one's fields
    if (kind == nullptr || (old.find("kind") != nullptr && core::json::write(*kind) == core::json::write(*old.find("kind"))))
        for (const auto& [key, v] : old.as_object()) if (const Value* g = given.find(key); g == nullptr) merged.set(key, v);
    for (const auto& [key, v] : given.as_object()) if (v.type() != Type::Null) merged.set(key, v);
    an::MovePart part;
    if (!an::part_from_json(merged, part, error, &d.issues)) return CommandResult::fail("part: " + error);
    d.m.parts[at] = std::move(part);
    return keep(s, d);
}
CommandResult cmd_set_part(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    std::size_t at = 0;
    if (!open(s, a, d, error) || !place_of(d, a, "index", at, error)) return CommandResult::fail(error);
    const Value* given = a.get("part");
    if (given == nullptr || given->type() != Type::Object) return CommandResult::fail("part: the fields to change; null takes one back to its default");
    return change_part(s, d, at, *given);
}
// One value of a part at strength 0, at strength 1 or both; of one that runs along keys the first and the last.
CommandResult cmd_set_value(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    std::size_t at = 0;
    if (!open(s, a, d, error) || !place_of(d, a, "index", at, error)) return CommandResult::fail(error);
    const an::MovePart& part = d.m.parts[at];
    const std::string field = a.str("field");
    const schema::Type* t = part.kind != nullptr ? schema::find_type(part.kind->fields) : nullptr;
    const schema::Type* over = schema::find_type(schema::StructTraits<an::StrengthValue>::name);
    std::string names;
    bool known = false;
    if (t != nullptr && over != nullptr) for (const schema::Field& f : t->fields) {
        if (f.kind != schema::Kind::Struct || f.type != over->hash) continue;
        names += (names.empty() ? "" : ", ") + std::string(f.name);
        known = known || f.name == field;
    }
    if (!known) return CommandResult::fail("field: the values of this part that go with the strength are " + (names.empty() ? std::string("none") : names));
    const Value *at0 = a.get("at0"), *at1 = a.get("at1");
    if (at0 == nullptr && at1 == nullptr) return CommandResult::fail("at0, at1 or both: the value at strength 0 and the one at strength 1");
    const Value fields = an::part_fields_json(part);
    const Value* now = fields.find(field);
    const Value *low = now != nullptr ? now->find("low") : nullptr, *high = now != nullptr ? now->find("high") : nullptr, *keys = now != nullptr ? now->find("keys") : nullptr;
    if (low == nullptr || high == nullptr) return CommandResult::fail("field: " + field + " cannot be read");
    Array next;
    if (keys != nullptr && keys->type() == Type::Array) for (const Value& key : keys->as_array()) next.emplace_back(Array{*key.find("at"), *key.find("value")});
    if (next.empty()) next = {at0 != nullptr ? *at0 : *low, at1 != nullptr ? *at1 : *high};
    else {
        if (at0 != nullptr) next.front().as_array()[1] = *at0;
        if (at1 != nullptr) next.back().as_array()[1] = *at1;
    }
    return change_part(s, d, at, obj({{field.c_str(), Value(std::move(next))}}));
}
CommandResult cmd_move_part(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    std::size_t from = 0, to = 0;
    if (!open(s, a, d, error) || !place_of(d, a, "index", from, error) || !place_of(d, a, "to", to, error)) return CommandResult::fail(error);
    const auto first = d.m.parts.begin();
    const auto f = static_cast<std::ptrdiff_t>(from), t = static_cast<std::ptrdiff_t>(to);
    if (f < t) std::rotate(first + f, first + f + 1, first + t + 1);
    else std::rotate(first + t, first + f, first + f + 1);
    return keep(s, d);
}
CommandResult cmd_remove_part(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    std::size_t at = 0;
    if (!open(s, a, d, error) || !place_of(d, a, "index", at, error)) return CommandResult::fail(error);
    d.m.parts.erase(d.m.parts.begin() + static_cast<std::ptrdiff_t>(at));
    return keep(s, d);
}

CommandResult cmd_kinds(Session&, const CommandArgs&) {
    Array out;
    auto& kinds = an::move_part_kinds();
    for (const an::MovePartKind& k : kinds.all()) {
        Array fields;
        if (const schema::Type* t = schema::find_type(k.fields); t != nullptr)
            for (const schema::Field& f : t->fields) fields.emplace_back(obj({{"name", Value(std::string(f.name))}, {"doc", Value(std::string(f.doc))}}));
        out.emplace_back(obj({{"kind", Value(std::string(k.name))}, {"title", Value(std::string(k.title))}, {"doc", Value(std::string(k.doc))}, {"on_state", Value(k.on_state)}, {"fields", Value(std::move(fields))}}));
    }
    return CommandResult::success(obj({{"kinds", Value(std::move(out))}}));
}

// --- on a figure of the scene ---

CommandResult cmd_uses(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    if (!open(s, a, d, error)) return CommandResult::fail(error);
    const auto record = record_at(s, "modifier", d.path, error);
    if (!record) return CommandResult::fail(error);
    const std::string asset = record->id.str();
    Array figures;
    for (const auto& scene_doc : s.documents()) {
        for (const auto id : scene_doc->doc->all()) {
            const auto* figure = scene_doc->doc->find(id);
            const auto found = figure->components.find("MoveModifiers");
            if (found == figure->components.end()) continue;
            const auto* follows = found->second.find("follows");
            if (!follows || follows->type() != Type::Array) continue;
            if (std::ranges::any_of(follows->as_array(), [&](const Value& v) { return v.type() == Type::String && v.as_string() == asset; }))
                figures.emplace_back(obj({{"scene", Value(scene_doc->name)}, {"entity", Value(id.str())}, {"name", Value(figure->name)}}));
        }
    }
    return CommandResult::success(obj({{"modifier", Value(d.path)}, {"figures", Value(std::move(figures))}}));
}

// The figure's component names the modifier; the field it is bound to does the rest, in every run of the game.
CommandResult cmd_use(Session& s, const CommandArgs& a) {
    Doc d;
    std::string error;
    if (!open(s, a, d, error)) return CommandResult::fail(error);
    if (s.playing()) return CommandResult::fail("the game runs: stop it first, or put the modifier on the running figure with anim.modifier.put");
    const auto record = record_at(s, "modifier", d.path, error);
    if (record == nullptr) return CommandResult::fail(error);
    const std::string id = record->id.str(), ref = a.str("id");
    const scene::LocalId on = ref.empty() || ref == "primary" ? s.primary() : scene::LocalId::parse(ref);
    const scene::Entity* figure = s.active() != nullptr && s.active()->doc != nullptr ? s.active()->doc->find(on) : nullptr;
    if (figure == nullptr) return CommandResult::fail(ref.empty() ? "select the figure, or name it with id" : "no entity " + ref);
    if (!figure->components.contains("Animator")) return CommandResult::fail(figure->name + " has no Animator: a modifier changes how an animated figure moves");
    const bool wears = a.flag("on", true);
    const an::StrengthSource& from = d.m.strength_from;
    if (wears && from.empty()) return CommandResult::fail(d.m.name + " has no strength_from: bind its strength to a component field first, or let the game put it on (Movement.Put in C#, anim.modifier.put while it runs)");
    const auto has = figure->components.find("MoveModifiers");
    const Value* follows = has != figure->components.end() ? has->second.find("follows") : nullptr;
    Array next;
    if (follows != nullptr && follows->type() == Type::Array) for (const Value& v : follows->as_array()) if (v.type() != Type::String || v.as_string() != id) next.push_back(v);
    const bool wore = follows != nullptr && follows->type() == Type::Array && next.size() != follows->as_array().size();
    if (wears && wore) next = follows->as_array();
    else if (wears) next.emplace_back(id);
    if (next.size() > an::kMostModifiers) return CommandResult::fail(figure->name + " has " + std::to_string(an::kMostModifiers) + " modifiers already");
    Value out = obj({{"entity", Value(on.str())}, {"name", Value(figure->name)}, {"modifier", Value(d.path)}, {"on", Value(wears)}, {"follows", Value(next)}});
    if (wears && !figure->components.contains(from.component)) out.set("note", Value(figure->name + " has no " + from.component + " yet: until it gets one the strength stays 0"));
    if (wears == wore) return CommandResult::success(std::move(out));
    const CommandResult r = has == figure->components.end()
        ? s.run("component.add", obj({{"id", Value(on.str())}, {"type", Value("MoveModifiers")}, {"value", obj({{"follows", Value(std::move(next))}})}}))
        : s.run("property.set", obj({{"id", Value(on.str())}, {"type", Value("MoveModifiers")}, {"field", Value("follows")}, {"value", Value(std::move(next))}}));
    return r.ok ? CommandResult::success(std::move(out)) : r;
}

// --- on the small figure ---

CommandResult cmd_preview(Session& s, const CommandArgs& a) {
    std::string error, name;
    const Value* list = a.get("modifiers");
    std::vector<TriedModifier> tried;
    if (list != nullptr && list->type() != Type::Array) return CommandResult::fail("modifiers: a list of {modifier, strength, direction, seed}");
    if (list != nullptr) for (const Value& v : list->as_array()) {
        const Value* ref = v.type() == Type::Object ? v.find("modifier") : &v;
        if (ref == nullptr || ref->type() != Type::String) return CommandResult::fail("modifiers: each names its modifier, a .movemod.json below the assets folder or its asset id");
        std::string path = ref->as_string();
        if (is_asset_id(path)) {
            const auto r = s.assets() != nullptr ? s.assets()->find(assets::AssetId::parse(path)) : nullptr;
            if (r == nullptr) return CommandResult::fail("no modifier with the asset id " + path);
            path = r->path;
        }
        const auto record = record_at(s, "modifier", path, error);
        Value doc;
        std::vector<std::string> issues;
        TriedModifier t;
        if (record == nullptr || !read_doc(s, path, doc, error)) return CommandResult::fail(error);
        if (!an::modifier_from_json(doc, t.modifier, issues)) return CommandResult::fail(path + ": " + (issues.empty() ? std::string("no movement modifier") : issues.front()));
        t.asset = record->id.value;
        const auto number = [&](const char* key, double other) { const Value* n = v.type() == Type::Object ? v.find(key) : nullptr; return n != nullptr && n->is_number() ? n->as_double() : other; };
        t.strength = static_cast<float>(std::clamp(number("strength", 1), 0.0, 1.0));
        t.direction = static_cast<float>(number("direction", 0));
        t.seed = static_cast<std::uint32_t>(std::clamp(number("seed", 0), 0.0, 4294967295.0));
        tried.push_back(std::move(t));
    }
    if (tried.size() > an::kMostModifiers) return CommandResult::fail("a figure holds at most " + std::to_string(an::kMostModifiers) + " modifiers");
    constexpr std::pair<std::string_view, BaseMotion> kMotions[] = {{"stand", BaseMotion::Stand}, {"walk", BaseMotion::Walk}, {"run", BaseMotion::Run}};
    const std::string asked = a.str("motion");
    const auto motion = std::ranges::find(kMotions, asked, &std::pair<std::string_view, BaseMotion>::first);
    if (!asked.empty() && motion == std::end(kMotions)) return CommandResult::fail("motion: stand, walk or run");
    MotionSubject what;
    if (a.get("clip") != nullptr) {
        if (!clip_id_of(s, a.str("clip"), a.str("clip_name"), what.clip, error)) return CommandResult::fail(error);
        name = a.str("clip_name", std::string(platform::file_name(a.str("clip"))));
        what.motion = !asked.empty() ? motion->second : base_motion_of(name);
    } else {
        what.motion = asked.empty() ? BaseMotion::Walk : motion->second;
        if (!clip_of_motion(s, what.motion, a.str("figure"), what.clip, name)) return CommandResult::fail(no_clip_of(what.motion) + ", or name one with clip");
    }
    what.key = "clip|" + what.clip;
    MotionPreview figure;
    figure.wait_for_all(true);
    figure.playing = false;
    figure.set_size(static_cast<std::uint32_t>(std::clamp(a.num("size", 320), 64.0, 768.0)));
    if (a.get("yaw") != nullptr) figure.yaw = static_cast<float>(a.num("yaw") * 3.14159265358979 / 180);
    figure.try_on(std::move(tried));
    figure.show(s, {}, {}, what, {}, a.str("figure"));
    CommandResult r = answer_of(s, a, figure);
    if (r.ok) r.value.set("clip", Value(name));
    return r;
}

// --- on a figure of the play ---

struct Aim { ecs::World* world = nullptr; ecs::Entity figure; std::uint64_t modifier = 0; };
bool aim_figure(Session& s, const CommandArgs& a, Aim& out, std::string& error) {
    out.world = s.world();
    if (out.world == nullptr) { error = "not playing: a modifier is put on a figure of the running play"; return false; }
    std::uint64_t entity = 0;
    if (!a.whole("entity", 0, 0, kMaxWholeArg, entity, error)) return false;
    out.figure = ecs::Entity::from_id(entity);
    if (!out.world->alive(out.figure) || !out.world->has<an::Animator>(out.figure)) { error = "no figure with an Animator at that entity"; return false; }
    return true;
}
bool aim(Session& s, const CommandArgs& a, Aim& out, std::string& error) {
    if (!aim_figure(s, a, out, error)) return false;
    const std::string ref = a.str("modifier");
    if (is_asset_id(ref)) { out.modifier = assets::AssetId::parse(ref).value; return true; }
    const auto r = record_at(s, "modifier", ref, error);
    if (r == nullptr) return false;
    out.modifier = r->id.value;
    return true;
}
Value lying(const Aim& at) {
    Array rows;
    if (const an::MoveModifiers* m = at.world->get_read<an::MoveModifiers>(at.figure))
        for (const an::ActiveModifier& on : m->active) {
            const auto asset = an::modifier_asset(on.modifier.id);
            rows.emplace_back(obj({{"modifier", Value(assets::AssetId{on.modifier.id}.str())}, {"name", Value(asset != nullptr ? asset->name : std::string())}, {"strength", num(static_cast<double>(on.strength))},
                                   {"works_at", num(static_cast<double>(an::modifier_strength(*at.world, at.figure, on.modifier.id)))}, {"leaving", Value(on.leaving)}, {"parts", modifier_parts(*at.world, at.figure, on.modifier.id)}}));
        }
    return Value(std::move(rows));
}
CommandResult cmd_together(Session& s, const CommandArgs& a) {
    Aim at;
    std::string error;
    at.world = s.world();
    std::vector<ecs::Entity> figures;
    if (a.get("entity") != nullptr) {
        if (!aim_figure(s, a, at, error)) return CommandResult::fail(error);
        figures.push_back(at.figure);
    } else if (at.world == nullptr) return CommandResult::fail("not playing: the figures of the running play carry modifiers");
    else {
        ecs::Query q(*at.world, ecs::QueryDesc{{ecs::type_id<an::MoveModifiers>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) figures.push_back(v.entities()[r]);
    }
    Array out;
    for (const ecs::Entity e : figures) {
        at.figure = e;
        const std::vector<an::TogetherRow> rows = an::together_on(*at.world, e);
        if (rows.empty() && a.get("entity") == nullptr) continue;
        const auto* name = at.world->get_read<scene::EntityName>(e);
        out.emplace_back(obj({{"entity", num(static_cast<double>(e.id()))}, {"name", Value(name != nullptr ? std::string(schema::intern_text(name->name)) : std::string())}, {"modifiers", lying(at)},
                              {"together", together_json(rows, [](std::uint64_t id) -> ModifierName {
                                  const auto doc = an::modifier_asset(id);
                                  return {assets::AssetId{id}.str(), doc != nullptr ? doc->name : std::string()};
                              })}}));
    }
    return CommandResult::success(obj({{"figures", Value(std::move(out))}}));
}
CommandResult cmd_put(Session& s, const CommandArgs& a) {
    Aim at;
    std::string error;
    if (!aim(s, a, at, error)) return CommandResult::fail(error);
    if (an::modifier_asset(at.modifier, &error) == nullptr) return CommandResult::fail(error);
    std::uint64_t seed = 0;
    if (!a.whole("seed", 0, 0, 0xFFFFFFFFu, seed, error)) return CommandResult::fail(error);
    if (!an::put_modifier(*at.world, at.figure, at.modifier, {.strength = static_cast<float>(a.num("strength", 1)), .direction = static_cast<float>(a.num("direction", 0)), .seed = static_cast<std::uint32_t>(seed)}))
        return CommandResult::fail("the figure holds " + std::to_string(an::kMostModifiers) + " modifiers already");
    return CommandResult::success(obj({{"modifiers", lying(at)}}));
}
bool place_in(const CommandArgs& a, const char* key, an::Vec3& out, bool& given, std::string& error) {
    const Value* v = a.get(key);
    given = v != nullptr;
    if (!given) return true;
    if (v->type() != Type::Array || v->as_array().size() != 3 || !std::ranges::all_of(v->as_array(), [](const Value& n) { return n.is_number(); })) { error = std::string(key) + ": expected [x, y, z]"; return false; }
    out = {static_cast<float>(v->as_array()[0].as_double()), static_cast<float>(v->as_array()[1].as_double()), static_cast<float>(v->as_array()[2].as_double())};
    return true;
}
CommandResult cmd_react(Session& s, const CommandArgs& a) {
    Aim at;
    std::string error;
    if (!aim(s, a, at, error)) return CommandResult::fail(error);
    if (an::modifier_asset(at.modifier, &error) == nullptr) return CommandResult::fail(error);
    std::uint64_t seed = 0;
    an::Vec3 place{}, way{};
    bool from = false, along = false;
    if (!a.whole("seed", 0, 0, 0xFFFFFFFFu, seed, error) || !place_in(a, "from", place, from, error) || !place_in(a, "way", way, along, error)) return CommandResult::fail(error);
    const bool turned = a.get("direction") != nullptr;
    if (static_cast<int>(from) + static_cast<int>(along) + static_cast<int>(turned) > 1) return CommandResult::fail("one of from, way and direction");
    if (turned) way = an::way_of(static_cast<float>(a.num("direction", 0)));
    const an::ReactOptions options{.strength = static_cast<float>(a.num("strength", 1)), .seed = static_cast<std::uint32_t>(seed)};
    if (!(from ? an::react_from(*at.world, at.figure, at.modifier, place, options) : an::react(*at.world, at.figure, at.modifier, way, options)))
        return CommandResult::fail("the figure holds " + std::to_string(an::kMostModifiers) + " modifiers already");
    return CommandResult::success(obj({{"modifiers", lying(at)}}));
}
CommandResult cmd_break_off(Session& s, const CommandArgs& a) {
    Aim at;
    std::string error;
    if (!aim_figure(s, a, at, error)) return CommandResult::fail(error);
    if (!an::break_off(*at.world, at.figure)) return CommandResult::fail("a reaction on the figure does not allow a dodge yet (dodge_from of its stagger)");
    return CommandResult::success(obj({{"modifiers", lying(at)}}));
}
CommandResult cmd_strength(Session& s, const CommandArgs& a) {
    Aim at;
    std::string error;
    if (!aim(s, a, at, error)) return CommandResult::fail(error);
    if (!an::set_modifier_strength(*at.world, at.figure, at.modifier, static_cast<float>(a.num("strength", 1)))) return CommandResult::fail("the modifier is not on the figure, or a component field holds its strength");
    return CommandResult::success(obj({{"modifiers", lying(at)}}));
}
CommandResult cmd_take(Session& s, const CommandArgs& a) {
    Aim at;
    std::string error;
    if (!aim(s, a, at, error)) return CommandResult::fail(error);
    if (!an::take_modifier(*at.world, at.figure, at.modifier)) return CommandResult::fail("the modifier is not on the figure");
    return CommandResult::success(obj({{"modifiers", lying(at)}}));
}

constexpr CommandParam kPath{"path", "string", "a .movemod.json below the assets folder", true};
constexpr CommandParam kNew[] = {{"path", "string", "the new .movemod.json below the assets folder", true}, {"name", "string", "its name (default: the file's)", false}};
constexpr CommandParam kGet[] = {kPath};
constexpr CommandParam kSet[] = {kPath, {"name", "string", "its name", false}, {"group", "string", "of the modifiers of a group on a figure the strongest works", false},
                                 {"rank", "number", "of two that ask for the same, the higher one gets it", false}, {"in", "number", "seconds to come in", false}, {"out", "number", "seconds to go out", false},
                                 {"hold", "any", "until_removed, seconds, {\"steps\": n}, or parts: until the last part with a length of its own has ended", false}, {"again", "string", "put on again while it is on: refresh, stronger, add or ignore", false},
                                 {"strength_from", "any", "the component field that holds the strength: {component, field, from, to}; null for none", false}};
constexpr CommandParam kAdd[] = {kPath, {"part", "object", "the part: its kind (anim.modifier.kinds lists them) and that kind's fields", true}, {"at", "number", "the place it takes, from 0 (default: the end)", false}};
constexpr CommandParam kSetPart[] = {kPath, {"index", "number", "the part, from 0", true}, {"part", "object", "the fields to change; null takes one back to its default", true}};
constexpr CommandParam kSetValue[] = {kPath, {"index", "number", "the part, from 0", true}, {"field", "string", "a value of the part that goes with the strength, like walk of a pace", true},
                                      {"at0", "number", "its value at strength 0", false}, {"at1", "number", "its value at strength 1", false}};
constexpr CommandParam kUse[] = {kPath, {"id", "string", "the figure in the scene (default: the selected one)", false}, {"on", "bool", "false takes it off again (default true)", false}};
constexpr CommandParam kPreview[] = {{"modifiers", "array", "what lies on the figure: {modifier: a .movemod.json or its asset id, strength 0 to 1, direction in degrees, seed}, several at once", false},
                                     {"motion", "string", "stand, walk or run: the project's clip that is named after it plays (default walk)", false},
                                     {"clip", "string", "another clip in its place: its path or asset id", false}, {"clip_name", "string", "which clip of a model with several", false},
                                     {"time", "number", "seconds from the start (default 0); what stays on the figure is there from the start, what has a time of its own begins there", false},
                                     {"figure", "string", "a model below the assets folder to play it on (default: the clip's own)", false}, {"size", "number", "the picture's width and height in pixels (default 320)", false},
                                     {"yaw", "number", "degrees the figure is seen from, 0 its front", false}, {"out", "string", "a PNG of the figure to write", false}};
constexpr CommandParam kTogether[] = {{"entity", "number", "a figure in the play world (default: every one on which a modifier or a part of a state works)", false}};
constexpr CommandParam kMove[] = {kPath, {"index", "number", "the part, from 0", true}, {"to", "number", "its new place, from 0", true}};
constexpr CommandParam kRemove[] = {kPath, {"index", "number", "the part, from 0", true}};
constexpr CommandParam kPut[] = {{"entity", "number", "the figure in the play world", true}, {"modifier", "string", "a .movemod.json below the assets folder, or its asset id", true}, {"strength", "number", "0 to 1 (default 1)", false},
                                 {"direction", "number", "degrees, for parts that go somewhere (default 0)", false}, {"seed", "number", "for parts that vary (default 0)", false}};
constexpr CommandParam kReact[] = {{"entity", "number", "the figure in the play world", true}, {"modifier", "string", "a .movemod.json below the assets folder, or its asset id", true}, {"strength", "number", "0 to 1 (default 1)", false},
                                   {"from", "array", "[x, y, z]: the place in the world the force comes from", false}, {"way", "array", "[x, y, z]: the way it goes, in place of from", false},
                                   {"direction", "number", "degrees, in place of from: 0 goes to +z, 90 to +x; without any of the three it goes against the figure's facing", false}, {"seed", "number", "for parts that vary (default 0)", false}};
constexpr CommandParam kBreakOff[] = {{"entity", "number", "the figure in the play world", true}};
constexpr CommandParam kStrength[] = {{"entity", "number", "the figure in the play world", true}, {"modifier", "string", "the modifier on it", true}, {"strength", "number", "0 to 1", true}};
constexpr CommandParam kTake[] = {{"entity", "number", "the figure in the play world", true}, {"modifier", "string", "the modifier on it", true}};

JAGE_EDITOR_COMMAND("anim.modifier.new", "New Movement Modifier", "Animation", "", "creates a movement modifier (.movemod.json) without parts", kNew, &cmd_new, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.get", "Movement Modifier", "Animation", "", "a modifier's times, group, rank and parts, and what in it cannot be read", kGet, &cmd_get, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.modifier.set", "Set Movement Modifier", "Animation", "", "sets a modifier's name, group, rank, times, hold, what putting it on again does, or the component field that holds its strength", kSet, &cmd_set, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.add_part", "Add Movement Modifier Part", "Animation", "", "adds a part to a modifier: a layer, takes, a pace, a signal or a kind of the game's own", kAdd, &cmd_add_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.set_part", "Set Movement Modifier Part", "Animation", "", "changes fields of a modifier's part", kSetPart, &cmd_set_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.set_value", "Set Movement Modifier Value", "Animation", "", "sets what a value of a part is at strength 0, at strength 1 or both", kSetValue, &cmd_set_value, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.use", "Use Movement Modifier", "Animation", "", "gives a modifier with a bound strength to a figure of the scene, or takes it off: the component field it is bound to brings it in and out", kUse, &cmd_use, true, true, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.uses", "Movement Modifier Uses", "Animation", "", "lists the figures bound to this modifier in open documents, in tree order", kGet, &cmd_uses, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.modifier.preview", "Preview Movement Modifiers", "Animation", "", "plays a clip with modifiers on a small figure up to a time: the speed they leave, what they come to together and who causes it, optionally its picture", kPreview, &cmd_preview, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.modifier.together", "Movement Modifiers Together", "Animation", "", "while playing: what the modifiers on each figure come to together, and which of them causes it", kTogether, &cmd_together, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.modifier.move_part", "Move Movement Modifier Part", "Animation", "", "moves a part to another place in its modifier", kMove, &cmd_move_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.remove_part", "Remove Movement Modifier Part", "Animation", "", "removes a part of a modifier", kRemove, &cmd_remove_part, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.kinds", "Movement Modifier Part Kinds", "Animation", "", "the kinds of parts there are, with their fields", {}, &cmd_kinds, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.modifier.put", "Put Movement Modifier", "Animation", "", "while playing: puts a modifier on a figure, at a strength", kPut, &cmd_put, false, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.react", "Let Figure React", "Animation", "", "while playing: puts a reaction on a figure, with the place or the way of the force", kReact, &cmd_react, false, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.break_off", "Break Off Reaction", "Animation", "", "while playing: ends the reactions on a figure as a dodge does, from the moment they allow it", kBreakOff, &cmd_break_off, false, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.strength", "Set Movement Modifier Strength", "Animation", "", "while playing: gives a modifier on a figure a new strength", kStrength, &cmd_strength, false, false, true, None);
JAGE_EDITOR_COMMAND("anim.modifier.take", "Take Movement Modifier", "Animation", "", "while playing: takes a modifier off a figure; it goes out over its own time", kTake, &cmd_take, false, false, true, None);
}  // namespace

core::json::Value anim_docs::modifier_parts(const ecs::World& world, ecs::Entity figure, std::uint64_t modifier) {
    Array out;
    const std::vector<an::PartOnFigure> parts = an::parts_on(world, figure);
    for (const an::PartOnFigure& p : parts) {
        if (p.modifier != modifier) continue;
        Value row = obj({{"part", num(static_cast<double>(p.part))}, {"kind", Value(std::string(p.kind != nullptr ? p.kind->name : "unknown"))}, {"weight", num(static_cast<double>(p.weight))}, {"rests", Value(std::string(an::text_of(p.rests)))}});
        if (p.by != 0) (void)row.set("by", Value(assets::AssetId{p.by}.str()));
        out.push_back(std::move(row));
    }
    return Value(std::move(out));
}
}  // namespace jage::editor
