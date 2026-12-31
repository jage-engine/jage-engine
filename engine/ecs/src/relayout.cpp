// Component relayout for hot reload (header jage/ecs/relayout.hpp).
#include <algorithm>

#include "jage/ecs/relayout.hpp"

namespace jage::ecs {

struct Relayout {
    static bool stash(World& w, TypeId type, ComponentStash& out, std::string& error) {
        if (w.pending_command_count() != 0) {
            error = "commands are pending: play them back before a component changes its layout";
            return false;
        }
        const schema::Type* t = schema::find_type(type);
        out.type = type;
        out.values.clear();
        out.disabled.clear();
        std::vector<Archetype*> holding;
        for (const auto& a : w.archetypes_)
            if (a->has(type)) holding.push_back(a.get());
        for (Archetype* a : holding) {
            const Archetype::Column& c = a->columns()[static_cast<std::size_t>(a->column_index(type))];
            for (std::uint32_t ch = 0; ch < a->chunk_count(); ++ch)
                for (std::uint32_t row = 0; row < a->chunk_rows(ch); ++row) {
                    const void* cell = a->chunk_data(ch) + c.offset + static_cast<std::size_t>(c.size) * row;
                    out.values.emplace_back(a->entity_at(ch, row), t != nullptr ? schema::to_json(*t, cell) : core::json::Value());
                    if (c.enable_slot >= 0 && ((a->component_bits(ch, static_cast<std::uint32_t>(c.enable_slot))[row / 64] >> (row % 64)) & 1u) == 0)
                        out.disabled.push_back(a->entity_at(ch, row));
                }
        }
        // entity order, so the restored rows land in a fixed order whatever the archetype order was
        std::sort(out.values.begin(), out.values.end(), [](const auto& a, const auto& b) { return a.first.index < b.first.index; });
        for (const auto& [e, value] : out.values) w.remove(e, type);
        for (auto it = w.archetype_index_.begin(); it != w.archetype_index_.end();) {
            if (std::find(holding.begin(), holding.end(), it->second) != holding.end()) it = w.archetype_index_.erase(it);
            else ++it;
        }
        std::erase_if(w.archetypes_, [&](const std::unique_ptr<Archetype>& a) { return std::find(holding.begin(), holding.end(), a.get()) != holding.end(); });
        w.archetypes_replaced();
        return true;
    }
};

bool stash_component(World& w, TypeId type, ComponentStash& out, std::string& error) { return Relayout::stash(w, type, out, error); }

void restore_component(World& w, ComponentStash& stash, std::vector<schema::Issue>& issues) {
    const schema::Type* t = schema::find_type(stash.type);
    for (auto& [e, value] : stash.values) {
        if (!w.alive(e)) continue;
        w.add(e, stash.type);
        if (t == nullptr || value.type() != core::json::Type::Object) continue;
        // without a registered ladder the fields map by name
        if (t->migrations.empty()) value.set("$v", core::json::Value(static_cast<std::int64_t>(t->version)));
        (void)schema::from_json(*t, value, w.get(e, stash.type), issues);
    }
    // a type that kept its enable bit gets it back; one that lost it has none to set
    if (t != nullptr && t->enableable)
        for (const Entity e : stash.disabled) w.set_component_enabled(e, stash.type, false);
    stash.values.clear();
    stash.disabled.clear();
}

}  // namespace jage::ecs
