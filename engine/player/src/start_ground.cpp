#include "start_ground.hpp"

#include <algorithm>
#include <cmath>

#include "jage/physics/physics.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"

namespace jage::player {

std::int32_t start_ground_cells(double cell, std::int32_t activate_radius) noexcept {
    const double cells = cell > 0 ? std::clamp(std::ceil(kStartGroundMetres / cell), 1.0, 64.0) : 1.0;
    return std::clamp(static_cast<std::int32_t>(cells), 0, std::max(activate_radius, 0));
}

double start_ground_distance(const streaming::ChunkRecord& chunk, const streaming::GridLookup& grid, const schema::Vec3d& at) noexcept {
    const auto off = [&](double p, double origin, std::uint16_t cell, float low, float high) {
        double from = origin + static_cast<double>(cell) * grid.cell, to = from + grid.cell;
        if (high > low) {  // none for a chunk without content
            from = std::min(from, static_cast<double>(low));
            to = std::max(to, static_cast<double>(high));
        }
        return std::max({from - p, p - to, 0.0});
    };
    return std::hypot(off(at.x, grid.origin_x, chunk.x, chunk.min[0], chunk.max[0]), off(at.z, grid.origin_z, chunk.z, chunk.min[2], chunk.max[2]));
}

std::vector<std::uint32_t> chunks_under_bodies(ecs::World& world, const streaming::WorldIndex& index) {
    std::vector<std::uint32_t> out;
    const scene::GridFrame grid(world);
    for (const ecs::TypeId falls : {ecs::type_id<physics::RigidBody>(), ecs::type_id<physics::CharacterMotor>()}) {
        ecs::Query bodies(world, ecs::QueryDesc{.all = {falls, ecs::type_id<scene::LocalToWorld>()}});
        for (ecs::ChunkView& v : bodies.chunks()) {
            const auto at = v.get_read<scene::LocalToWorld>();
            const physics::RigidBody* body = falls == ecs::type_id<physics::RigidBody>() ? v.get_read<physics::RigidBody>().data() : nullptr;
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (!v.matches(r) || (body != nullptr && body[r].motion != physics::MotionType::Dynamic)) continue;
                const schema::Vec3d p = grid.from_local(at[r].position());
                if (const std::uint32_t c = index.locate(p.x, p.y, p.z); c != streaming::kNoChunk) out.push_back(c);
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

StartGround start_ground(const ecs::World& world, const streaming::Residency& residency, const streaming::WorldIndex& index, ecs::Query& sources, std::span<const std::uint32_t> bodies, const std::optional<schema::Vec3>& pose) {
    StartGround out;
    const scene::GridFrame grid(world);
    std::vector<std::uint32_t> under, near, seen;  // chunks: under a source, the others, all that are drawn around it
    const auto add = [&](std::uint32_t chunk, std::vector<std::uint32_t>& missing) {
        for (std::uint32_t u = chunk; u < index.unit_count(); u += index.chunk_count()) {
            if (&missing == &out.own && residency.failed(u)) out.lost.push_back(u);
            if (!residency.can_activate(u) || residency.failed(u)) continue;
            ++out.needed;
            if (residency.ground_in(u)) ++out.active;
            else missing.push_back(u);
        }
    };
    for (ecs::ChunkView& v : sources.chunks()) {
        const auto source = v.get_read<streaming::StreamingSource>();
        const auto at = v.get_read<scene::LocalToWorld>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (source[r].target != streaming::SourceTarget::Activated) continue;
            const schema::Vec3d p = grid.from_local(at[r].position());
            const std::uint32_t own = index.locate(p.x, p.y, p.z);
            if (own == streaming::kNoChunk) continue;
            under.push_back(own);
            if (index.is_graph(own)) continue;
            const std::int32_t reach = start_ground_cells(index.grid().cell, source[r].activate_radius);
            const streaming::ChunkRecord& c = index.record(own);
            for (std::int32_t z = -reach; z <= reach; ++z)
                for (std::int32_t x = -reach; x <= reach; ++x)
                    if (const std::uint32_t n = index.chunk_at(static_cast<std::int32_t>(c.x) + x, static_cast<std::int32_t>(c.z) + z);
                        n != own && n != streaming::kNoChunk) (start_ground_distance(index.record(n), index.grid(), p) <= kStartGroundMetres ? near : seen).push_back(n);
        }
    }
    for (const std::uint32_t c : bodies) if (residency.activated(c) || residency.requested(c)) near.push_back(c);  // no ring brings the others in
    for (const std::vector<std::uint32_t>* chunks : {&under, &near}) seen.insert(seen.end(), chunks->begin(), chunks->end());
    for (std::vector<std::uint32_t>* chunks : {&under, &near, &seen}) {
        std::sort(chunks->begin(), chunks->end());
        chunks->erase(std::unique(chunks->begin(), chunks->end()), chunks->end());
    }
    for (const std::uint32_t c : under) add(c, out.own);
    for (const std::uint32_t c : near) if (!std::binary_search(under.begin(), under.end(), c)) add(c, out.around);
    for (const std::uint32_t c : seen)
        for (std::uint32_t u = c; u < index.unit_count(); u += index.chunk_count())
            if (residency.can_activate(u) && !residency.activated(u)) out.picture.push_back(u);
    if (pose) {
        const schema::Vec3d p = grid.from_local(*pose);
        const std::uint32_t at = index.locate(p.x, p.y, p.z);
        for (std::uint32_t u = at; at != streaming::kNoChunk && u < index.unit_count(); u += index.chunk_count()) {
            if (!residency.requested(u) || residency.ground_in(u) || std::find(out.own.begin(), out.own.end(), u) != out.own.end()) continue;
            ++out.needed;
            out.own.push_back(u);
        }
    }
    std::erase_if(out.around, [&](std::uint32_t u) { return std::find(out.own.begin(), out.own.end(), u) != out.own.end(); });
    return out;
}

std::string start_ground_names(const std::vector<std::uint32_t>& units, const streaming::WorldIndex& index) {
    constexpr std::size_t kNamed = 4;
    std::string out;
    for (std::size_t i = 0; i < std::min(units.size(), kNamed); ++i) out += (i == 0 ? "" : ", ") + std::string(index.unit_name(units[i]));
    return units.size() > kNamed ? out + " and " + std::to_string(units.size() - kNamed) + " more" : out;
}

std::string start_ground_text(const StartGround& ground, const streaming::Residency& residency, const streaming::WorldIndex& index) {
    if (!ground.lost.empty()) return "chunk " + std::string(index.unit_name(ground.lost.front())) + " did not load: " + std::string(residency.failure(ground.lost.front()));
    std::vector<std::uint32_t> units = ground.own;
    units.insert(units.end(), ground.around.begin(), ground.around.end());
    return start_ground_names(units, index);
}

double StartGroundClock::idle_seconds(std::int64_t now_ns, std::uint64_t progress) noexcept {
    const bool moved = !begun_ || progress != progress_;
    begun_ = true;
    progress_ = progress;
    return static_cast<double>(idle_.sample(now_ns, moved)) * 1e-9;
}

}  // namespace jage::player
