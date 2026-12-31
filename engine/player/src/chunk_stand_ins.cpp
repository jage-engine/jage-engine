#include "jage/player/chunk_stand_ins.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::player {

void ChunkStandIns::start(renderer::Renderer& renderer, const streaming::WorldIndex& index) {
    renderer_ = &renderer;
    renderer.draw_all_entities();
    query_.reset();
    hidden_.clear();
    hidden_stand_ins_ = 0;
    drawn_.assign(index.chunk_count(), 0);
    chunks_.clear();
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) chunks_.emplace(schema::intern(index.name(c)).hash, c);
}

void ChunkStandIns::switched(std::uint32_t unit, bool drawn) {
    if (unit >= drawn_.size() || (drawn_[unit] != 0) == drawn) return;
    drawn_[unit] = drawn ? 1 : 0;
    switched_ = true;
}

void ChunkStandIns::list(ecs::World& world) {
    list_.clear();
    entities_.clear();
    for (ecs::ChunkView& v : query_->chunks()) {
        const auto rows = v.get_read<streaming::ChunkStandIn>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const auto chunk = chunks_.find(rows[r].chunk.hash);
            if (chunk == chunks_.end()) {
                core::emit(core::Severity::Warning, "streaming", "a ChunkStandIn names no chunk of the world (\"" + std::string(schema::intern_text(rows[r].chunk)) + "\"); it always draws");
                continue;
            }
            StandIn s{chunk->second, static_cast<std::uint32_t>(entities_.size()), 0};
            entities_.push_back(v.entities()[r].id());
            for (std::size_t at = s.first; at < entities_.size(); ++at) for (const schema::EntityRef& c : ecs::children_of(world, ecs::Entity::from_id(entities_[at]))) entities_.push_back(c.id);
            s.count = static_cast<std::uint32_t>(entities_.size()) - s.first;
            list_.push_back(s);
        }
    }
}

void ChunkStandIns::frame(ecs::World& world) {
    if (renderer_ == nullptr) return;
    if (query_ == nullptr || world_ != world.id()) {
        query_ = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<streaming::ChunkStandIn>()}, {}, {}, {}, true});
        world_ = world.id();
        placed_ = true;
    }
    bool same = !placed_;
    std::size_t n = 0;
    for (const ecs::ChunkView& v : query_->chunks()) {
        if (v.count == 0) continue;
        const Seen now{v.chunk_serial(), v.count, v.change_version(ecs::type_id<streaming::ChunkStandIn>())};
        if (n < seen_.size() && seen_[n] == now) { ++n; continue; }
        same = false;
        seen_.resize(std::max(seen_.size(), n + 1));
        seen_[n++] = now;
    }
    if (n != seen_.size()) { seen_.resize(n); same = false; }
    if (same && !switched_) return;
    JAGE_PROFILE_ZONE("stand-ins", "player");
    if (!same) list(world);
    placed_ = switched_ = false;
    std::vector<std::uint64_t> hidden, back, gone;
    hidden_stand_ins_ = 0;
    for (const StandIn& s : list_) {
        if (drawn_[s.chunk] == 0) continue;
        ++hidden_stand_ins_;
        const auto first = static_cast<std::ptrdiff_t>(s.first);
        hidden.insert(hidden.end(), entities_.begin() + first, entities_.begin() + first + static_cast<std::ptrdiff_t>(s.count));
    }
    std::sort(hidden.begin(), hidden.end());
    hidden.erase(std::unique(hidden.begin(), hidden.end()), hidden.end());
    std::set_difference(hidden_.begin(), hidden_.end(), hidden.begin(), hidden.end(), std::back_inserter(back));
    std::set_difference(hidden.begin(), hidden.end(), hidden_.begin(), hidden_.end(), std::back_inserter(gone));
    renderer_->set_entities_drawn(world_, back, true);
    renderer_->set_entities_drawn(world_, gone, false);
    hidden_ = std::move(hidden);
}

}  // namespace jage::player
