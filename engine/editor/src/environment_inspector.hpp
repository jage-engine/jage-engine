#pragma once
#include <cstdint>
#include <string>

#include "jage/editor/session.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/schema/schema.hpp"

namespace jage::ui { class Element; }

namespace jage::editor {

inline bool environment_document(const scene::Document& doc) {
    return doc.kind() == scene::DocumentKind::Scene || doc.kind() == scene::DocumentKind::World;
}

inline core::json::Value environment_fields(const scene::Document& doc, const schema::Type& type) {
    auto fields = schema::to_json(type, type.defaults, scene::scene_ref_codec());
    const auto it = doc.singletons().find("Environment");
    if (it != doc.singletons().end() && it->second.type() == core::json::Type::Object)
        for (const auto& [key, value] : it->second.as_object()) fields.set(key, value);
    return fields;
}

// The Weather's line in the inspector: the highest ground of the shown world beside the clouds' undersides over its summits, empty without terrain.
std::string weather_land_line(Session& s);
void refresh_weather_land_line(Session& s, ui::Element& root);
// Clouds and mist are drawn under a Sky only. The running world of Play answers, and the shown one of a streamed world for chunks without a document.
[[nodiscard]] bool live_world_has_sky(Session& s);
[[nodiscard]] bool documents_lack_sky(Session& s);  // the active scene, with a streamed world its open documents; reads every object, true in Play
void add_weather_sky_notice(Session& s, ui::Element& card);  // the Weather card's line about a missing Sky and what is drawn without one, with the button Set Sky
void refresh_weather_sky_notice(Session& s, ui::Element& root);

struct EffectiveEnvironment {
    bool valid = false;
    std::string scene;
    std::string entity;
    scene::LocalId local_id{};
    std::uint64_t world_entity = 0;
    std::int32_t priority = 0;
    std::size_t candidates = 0;
    std::string reason = "default";
    std::string summary = "In effect: engine default (no authored Environment)";
};

inline std::int32_t environment_json_priority(const core::json::Value& v) {
    if (v.type() != core::json::Type::Object) return 0;
    const core::json::Value* p = v.find("priority");
    if (p == nullptr || !p->is_number()) return 0;
    return static_cast<std::int32_t>(p->as_int());
}

inline bool environment_entity_enabled(const scene::Document& doc, scene::LocalId id) {
    for (const scene::Entity* e = doc.find(id); e != nullptr; e = e->parent.valid() ? doc.find(e->parent) : nullptr) {
        const auto en = e->components.find("Enabled");
        const core::json::Value* v = en != e->components.end() ? en->second.find("value") : nullptr;
        if (v != nullptr && v->type() == core::json::Type::Bool && !v->as_bool()) return false;
    }
    return true;
}

inline EffectiveEnvironment resolve_effective_environment(Session& s) {
    EffectiveEnvironment out;
    if (s.playing() && s.world() != nullptr) {
        ecs::World& world = *s.world();
        const renderer::ExtractedEnvironment win = renderer::select_environment(world);
        std::size_t count = 0, level = 0;  // level: those at the winner's priority
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<renderer::Environment>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) {
            const std::span<const renderer::Environment> envs = v.get_read<renderer::Environment>();
            for (std::uint32_t row = 0; row < v.count; ++row) {
                if (!v.enabled(row)) continue;
                ++count;
                if (win.valid && envs[row].priority == win.environment.priority) ++level;
            }
        }
        out.candidates = count;
        if (!win.valid) return out;
        out.valid = true;
        out.world_entity = win.entity;
        out.priority = win.environment.priority;
        const std::uint32_t active_id = scene::active_scene_id(world.id());
        if (win.owner_scene != 0) {
            out.scene = scene::scene_name_of_world(world, win.owner_scene);
            if (out.scene.empty()) out.scene = "scene #" + std::to_string(win.owner_scene);
        } else {
            out.scene = s.active() != nullptr ? s.active()->name : std::string("runtime");
        }
        if (const scene::EntityName* en = world.get_read<scene::EntityName>(ecs::Entity::from_id(win.entity)); en != nullptr && !en->name.empty())
            out.entity = std::string(schema::intern_text(en->name));
        const bool in_active = active_id != 0 ? (win.owner_scene == active_id) : (win.owner_scene == 0 && s.active() != nullptr);
        out.reason = count > 1 && level < 2 ? "higher priority" : (in_active ? "active scene" : "fallback");
        const std::string label = out.entity.empty() ? out.scene : (out.entity + " in " + out.scene);
        out.summary = "In effect: " + label + " (" + out.reason + ", priority " + std::to_string(out.priority) +
                      (out.candidates > 1 ? "; " + std::to_string(out.candidates) + " loaded)" : ")");
        return out;
    }

    struct Candidate {
        std::int32_t priority = 0;
        bool active = false;
        std::size_t doc_order = 0;
        std::size_t item_order = 0;
        std::string scene;
        std::string entity;
        scene::LocalId local_id{};
    };
    const OpenDocument* active = s.active();
    bool has_best = false;
    Candidate best;
    std::size_t count = 0, level = 0;
    const auto consider = [&](const Candidate& c) {
        ++count;
        level = !has_best || c.priority > best.priority ? 1 : level + (c.priority == best.priority ? 1 : 0);
        bool beats = !has_best;
        if (!beats) {
            if (c.priority != best.priority) beats = c.priority > best.priority;
            else if (c.active != best.active) beats = c.active;
            else if (c.doc_order != best.doc_order) beats = c.doc_order < best.doc_order;
            else beats = c.item_order < best.item_order;
        }
        if (beats) { best = c; has_best = true; }
    };
    const auto& docs = s.documents();
    for (std::size_t di = 0; di < docs.size(); ++di) {
        const OpenDocument* d = docs[di].get();
        if (d == nullptr || d->doc == nullptr || !environment_document(*d->doc)) continue;
        const bool is_active = d == active;
        std::size_t order = 0;
        for (const scene::LocalId id : d->doc->all()) {
            const scene::Entity* e = d->doc->find(id);
            if (e == nullptr) continue;
            const auto it = e->components.find("Environment");
            if (it == e->components.end() || !environment_entity_enabled(*d->doc, id)) continue;
            consider({environment_json_priority(it->second), is_active, di, order++, d->name, e->name, id});
        }
        if (const auto it = d->doc->singletons().find("Environment"); it != d->doc->singletons().end())
            consider({environment_json_priority(it->second), is_active, di, order++, d->name, {}, {}});
    }
    out.candidates = count;
    if (!has_best) return out;
    out.valid = true;
    out.scene = best.scene;
    out.entity = best.entity;
    out.local_id = best.local_id;
    out.priority = best.priority;
    out.reason = count > 1 && level < 2 ? "higher priority" : (best.active ? "active scene" : "fallback");
    const std::string label = out.entity.empty() ? out.scene : (out.entity + " in " + out.scene);
    out.summary = "In effect: " + label + " (" + out.reason + ", priority " + std::to_string(out.priority) +
                  (out.candidates > 1 ? "; " + std::to_string(out.candidates) + " loaded)" : ")");
    return out;
}

inline core::json::Value effective_environment_json(const EffectiveEnvironment& eff) {
    core::json::Object o;
    o.emplace_back("valid", core::json::Value(eff.valid));
    o.emplace_back("scene", core::json::Value(eff.scene));
    o.emplace_back("entity", core::json::Value(eff.entity));
    o.emplace_back("priority", core::json::Value(static_cast<std::int64_t>(eff.priority)));
    o.emplace_back("candidates", core::json::Value(static_cast<std::int64_t>(eff.candidates)));
    o.emplace_back("reason", core::json::Value(eff.reason));
    o.emplace_back("summary", core::json::Value(eff.summary));
    return core::json::Value(std::move(o));
}

}  // namespace jage::editor
