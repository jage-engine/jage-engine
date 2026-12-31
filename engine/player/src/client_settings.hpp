#pragma once
#include <string_view>

#include "jage/core/json.hpp"
#include "jage/scene/project.hpp"

// The project's streaming.client settings as the player and the world terrain read them (manual 26, "Streamed worlds").
namespace jage::player {

inline const core::json::Value* client_section(const core::json::Value& settings) {
    const core::json::Value* s = settings.find("streaming");
    if (s == nullptr || s->type() != core::json::Type::Object) return nullptr;
    const core::json::Value* c = s->find("client");
    return c != nullptr && c->type() == core::json::Type::Object ? c : nullptr;
}

// streaming.client.<key> of the profile, else of the project
inline const core::json::Value* client_key(const scene::Project& project, std::string_view profile, std::string_view key) {
    for (const scene::Profile& p : project.profiles())
        if (p.name == profile)
            if (const core::json::Value* c = client_section(p.settings))
                if (const core::json::Value* v = c->find(key)) return v;
    if (const core::json::Value* c = client_section(project.settings())) return c->find(key);
    return nullptr;
}

inline double number(const scene::Project& project, std::string_view profile, std::string_view key, double fallback) {
    const core::json::Value* v = client_key(project, profile, key);
    return v != nullptr && v->is_number() ? v->as_double() : fallback;
}

}  // namespace jage::player
