#include "jage/streaming/soak.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/package.hpp"

namespace jage::streaming {
namespace {

enum class Mode : std::uint8_t { Ground, Inside, Seek };

struct Walker {
    core::Rng rng;
    double x = 0, y = 0, z = 0, hx = 1, hz = 0, speed = 0;
    Mode mode = Mode::Ground;
    std::uint32_t inside = kNoChunk;       // the graph chunk an Inside walker stays in
    std::uint32_t portal = 0;              // the teleporter a Seek walker walks to
    std::uint64_t visits = 0;              // teleports so far: a graph world alternates their kind
    std::uint64_t offset = 0;      // spreads the teleports and turns of the sources over the period
    ecs::Entity entity;
    bool held = false;             // a teleport waits for its chunk
    bool was_active = false, was_requested = false;
    std::uint64_t teleported_at = 0;
    std::uint32_t target = kNoChunk;
};

void heading(Walker& w) {
    for (;;) {
        const double a = w.rng.uniform(-1.0, 1.0);
        const double b = w.rng.uniform(-1.0, 1.0);
        const double r2 = a * a + b * b;
        if (r2 < 1e-6 || r2 > 1.0) continue;
        const double r = std::sqrt(r2);
        w.hx = a / r;
        w.hz = b / r;
        return;
    }
}

// Whether unit `u` is not yet where `state` puts it; Activated asks it of a unit whose activation the sources have queued.
bool unit_off(const Residency& r, std::uint32_t u, LayerState state) {
    const ChunkState s = r.state(u);
    if (state == LayerState::Unloaded) return s != ChunkState::Unloaded && s != ChunkState::Failed;
    if (state == LayerState::Loaded) return s == ChunkState::Activated || s == ChunkState::Deactivating;
    return s != ChunkState::Activated && r.requested(u);
}

}  // namespace

PackageReader MemoryWorld::reader() noexcept {
    PackageReader r;
    r.context = this;
    r.exact_lengths = true;
    r.read = [](void* context, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) {
        const MemoryWorld& w = *static_cast<const MemoryWorld*>(context);
        const PackageEntry* e = w.parsed.package(PackageTarget::Server, chunk);
        if (chunk >= w.packages.size() || e == nullptr || !e->present()) { error = "chunk " + std::to_string(chunk) + " has no package"; return false; }
        out = w.packages[chunk];
        if (std::memcmp(core::sha256(out).bytes.data(), e->sha256, 32) != 0) { error = "the package of chunk " + std::to_string(chunk) + " does not match its hash"; out.clear(); return false; }
        return true;
    };
    return r;
}

bool reindex_memory_world(MemoryWorld& w, std::string& error) {
    WorldIndex plain;
    if (!WorldIndex::parse(w.index, plain, error)) return false;
    TargetPackages target;
    target.target = PackageTarget::Server;
    target.chunks.resize(plain.unit_count());
    for (std::uint32_t k = 0; k < plain.unit_count() && k < w.packages.size(); ++k) {
        if (w.packages[k].empty()) continue;
        const core::Sha256 h = core::sha256(w.packages[k]);
        std::memcpy(target.chunks[k].sha256, h.bytes.data(), 32);
        target.chunks[k].stored = w.packages[k].size();
    }
    if (!navigation_summary(w.packages, target.navigation, error)) return false;
    std::vector<std::uint8_t> bytes;
    if (!index_with_packages(w.index, std::span<const TargetPackages>(&target, 1), bytes, error)) return false;
    w.index = std::move(bytes);
    return WorldIndex::parse(w.index, w.parsed, error);
}

bool bake_memory_world(const scene::Project& project, std::string_view world, MemoryWorld& out, std::string& error, std::vector<std::uint8_t>* far_terrain) {
    BuildResult r;
    if (!build_world_index(project, world, BuildOptions{}, r, error)) return false;
    if (r.errors() != 0) { error = "the world does not validate: " + r.issues.front().text(); return false; }
    WorldIndex index;
    if (!WorldIndex::parse(r.bytes, index, error)) return false;
    const scene::WorldGrid grid = index_grid(index);
    out.packages.assign(index.unit_count(), {});
    const BakeWorld bake_world(project, world, index, r);
    for (std::uint32_t k = 0; k < index.unit_count(); ++k) {
        if (!index.unit_present(k) || r.unit_dirs[k].empty()) continue;
        PackageStats stats;
        std::vector<scene::Issue> issues;
        const std::string name = std::string(world) + "/" + index.unit_name(k);
        const ChunkSlot slot = unit_slot(index, k, grid, r);
        std::string chunk_dir, why;
        if (!project.scene_path(world, "chunks/" + r.unit_dirs[k], chunk_dir, why)) { error = "chunk " + name + ": " + why; return false; }
        if (!bake_server_chunk(project, chunk_dir, slot, out.packages[k], stats, issues, &bake_world)) {
            error = "chunk " + name + " does not bake" + (issues.empty() ? std::string() : ": " + issues.front().text());
            return false;
        }
    }
    if (far_terrain != nullptr) {
        std::string chunks_dir;
        if (!project.scene_path(world, "chunks", chunks_dir, error)) return false;
        if (r.terrain.terrain && !bake_far_terrain(chunks_dir, grid, r.terrain, 0, *far_terrain, error, project.resolved_root().get())) return false;
    }
    out.index = std::move(r.bytes);
    return reindex_memory_world(out, error);
}

bool write_frame_times(const std::vector<std::int64_t>& frame_ns, const std::string& path) {
    std::string csv = "frame,ms\n";
    for (std::size_t i = 0; i < frame_ns.size(); ++i) csv += std::to_string(i) + "," + std::to_string(static_cast<double>(frame_ns[i]) / 1e6) + "\n";
    return platform::write_text(path, csv);
}

bool run_soak(const WorldIndex& index, PackageReader reader, const SoakOptions& o, SoakResult& out, std::string& error) {
    out = SoakResult{};
    const GridLookup& g = index.grid();
    std::vector<std::uint32_t> present;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        const PackageEntry* p = index.package(PackageTarget::Server, c);
        if (p != nullptr && p->present() && index.record(c).x != kGraphCoordinate) present.push_back(c);
    }
    if (present.empty()) { error = "the world has no chunk with a server package"; return false; }
    if (o.sources == 0 || o.ticks == 0) { error = "a soak needs at least one source and one tick"; return false; }
    const double hz = o.profile.tick_hz;
    ecs::World world;
    Residency residency;
    if (!residency.attach(world, index, reader, o.profile, error)) return false;
    residency.set_read_delay_ns(o.read_delay_ns);
    scene::TransformSystem transforms;
    const double min_x = g.origin_x, min_z = g.origin_z;
    const double max_x = g.origin_x + g.cell * g.nx, max_z = g.origin_z + g.cell * g.nz;
    std::vector<std::uint32_t> graph_chunks, entries;
    for (std::uint32_t c = index.grid_chunk_count(); c < index.chunk_count(); ++c) {
        const PackageEntry* p = index.package(PackageTarget::Server, c);
        if (p != nullptr && p->present()) graph_chunks.push_back(c);
    }
    for (std::uint32_t i = 0; i < index.portals().size(); ++i)
        if (index.portals()[i].kind == static_cast<std::uint16_t>(PortalKind::Teleporter) && !index.is_graph(index.portals()[i].from)) entries.push_back(i);
    const bool graph_world = !graph_chunks.empty() || !entries.empty();
    const auto exit_of = [&](std::uint32_t chunk) {
        for (std::uint32_t i = 0; i < index.portals().size(); ++i)
            if (index.portals()[i].from == chunk && index.portals()[i].kind == static_cast<std::uint16_t>(PortalKind::Teleporter)) return i;
        return kNoChunk;
    };
    const auto place = [&](Walker& w) {
        for (;;) {
            const std::uint32_t c = present[static_cast<std::size_t>(w.rng.below(present.size()))];
            const ChunkRecord& r = index.record(c);
            const double fx = w.rng.uniform(0.05, 0.95);
            const double fz = w.rng.uniform(0.05, 0.95);
            if (!residency.enterable(c)) continue;
            w.x = g.origin_x + (static_cast<double>(r.x) + fx) * g.cell;
            w.z = g.origin_z + (static_cast<double>(r.z) + fz) * g.cell;
            w.y = 0;
            w.mode = Mode::Ground;
            return c;
        }
    };
    // into a graph chunk, anywhere inside its bounds
    const auto place_inside = [&](Walker& w, std::uint32_t c) {
        const ChunkRecord& r = index.record(c);
        const auto at = [&](int a) { return static_cast<double>(r.min[a]) + 2.0 + w.rng.uniform(0.0, 1.0) * (static_cast<double>(r.max[a] - r.min[a]) - 4.0); };
        w.x = at(0);
        w.z = at(2);
        w.y = 0.5 * (static_cast<double>(r.min[1]) + static_cast<double>(r.max[1]));
        w.mode = Mode::Inside;
        w.inside = c;
        return c;
    };
    // a cell and a half from a teleporter, walking to it; a ground place when none fits
    const auto place_seeking = [&](Walker& w) {
        const PortalRecord& p = index.portals()[entries[static_cast<std::size_t>(w.rng.below(entries.size()))]];
        heading(w);
        const double sx = static_cast<double>(p.position[0]) - w.hx * 1.5 * g.cell, sz = static_cast<double>(p.position[2]) - w.hz * 1.5 * g.cell;
        const std::uint32_t c = g.cell_of(sx, sz);
        const PackageEntry* e = c == kNoChunk ? nullptr : index.package(PackageTarget::Server, c);
        if (e == nullptr || !e->present() || !residency.enterable(c)) return place(w);
        w.x = sx;
        w.z = sz;
        w.y = 0;
        w.mode = Mode::Seek;
        w.portal = static_cast<std::uint32_t>(&p - index.portals().data());
        return c;
    };
    std::vector<Walker> walkers(o.sources);
    std::vector<std::vector<std::uint32_t>> pending;  // per toggle, the units still to change
    for (std::uint32_t i = 0; i < o.sources; ++i) {
        Walker& w = walkers[i];
        w.rng = core::Rng::stream(o.seed, "streaming-soak", i);
        (void)place(w);
        heading(w);
        w.speed = o.sources == 1 ? o.max_speed : o.min_speed + (o.max_speed - o.min_speed) * static_cast<double>(i) / static_cast<double>(o.sources - 1);
        w.offset = o.teleport_ticks == 0 ? 0 : static_cast<std::uint64_t>(i) * o.teleport_ticks / o.sources;
        w.entity = world.create<scene::Transform, StreamingSource>();
        *world.get<StreamingSource>(w.entity) = o.source;
        world.get<scene::Transform>(w.entity)->position = schema::Vec3{static_cast<float>(w.x), 0.0f, static_cast<float>(w.z)};
    }
    out.streaming_cpu_ns.reserve(static_cast<std::size_t>(o.ticks));
    out.commit_cpu_ns.reserve(static_cast<std::size_t>(o.ticks));
    out.frame_ns.reserve(static_cast<std::size_t>(o.ticks));
    const std::int64_t period = static_cast<std::int64_t>(1e9 / hz);
    const std::int64_t began = platform::monotonic_ns();
    for (std::uint64_t t = 0; t < o.ticks; ++t) {
        const std::int64_t w0 = platform::monotonic_ns();
        bool crossed = false;
        if (o.moving && t != 0) {
            for (Walker& w : walkers) {
                if (w.held) { ++out.held_ticks; continue; }
                if (o.teleport_ticks != 0 && (t + w.offset) % o.teleport_ticks == 0 && w.mode != Mode::Seek) {
                    const std::uint64_t kind = graph_world ? w.visits++ % 3 : 0;
                    if (kind == 1 && !graph_chunks.empty()) {
                        w.target = place_inside(w, graph_chunks[static_cast<std::size_t>(w.rng.below(graph_chunks.size()))]);
                        ++out.interior_visits;
                    } else if (kind == 2 && !entries.empty()) {
                        w.target = place_seeking(w);
                    } else {
                        w.target = place(w);
                    }
                    w.was_active = residency.activated(w.target);
                    w.was_requested = !w.was_active && residency.requested(w.target);
                    w.held = !w.was_active;
                    w.teleported_at = t;
                    ++out.teleports;
                    if (w.was_active) ++out.teleports_active;
                    if (w.was_requested) ++out.teleports_requested;
                } else if (w.mode == Mode::Seek) {
                    const PortalRecord& p = index.portals()[w.portal];
                    const double dx = static_cast<double>(p.position[0]) - w.x, dz = static_cast<double>(p.position[2]) - w.z;
                    const double d = std::sqrt(dx * dx + dz * dz), step = w.speed / hz;
                    if (d <= step) {
                        // through the teleporter: its destination was requested while the source walked to it
                        w.x = static_cast<double>(p.destination[0]);
                        w.y = static_cast<double>(p.destination[1]);
                        w.z = static_cast<double>(p.destination[2]);
                        crossed = true;
                        ++out.portal_arrivals;
                        if (residency.activated(p.to)) {
                            ++out.portal_arrivals_active;
                        } else {
                            ++out.portal_arrivals_held;
                            w.held = true;
                            w.target = p.to;
                            w.was_requested = true;
                        }
                        const std::uint32_t next = index.is_graph(p.to) ? exit_of(p.to) : kNoChunk;
                        if (next != kNoChunk) { w.mode = Mode::Seek; w.portal = next; }
                        else if (index.is_graph(p.to)) { w.mode = Mode::Inside; w.inside = p.to; }
                        else { w.mode = Mode::Ground; w.y = 0; }
                    } else {
                        const double nx = w.x + dx / d * step, nz = w.z + dz / d * step;
                        const std::uint32_t c = index.locate(nx, w.y, nz);
                        const PackageEntry* e = c == kNoChunk ? nullptr : index.package(PackageTarget::Server, c);
                        if (e == nullptr || !e->present() || !residency.enterable(c)) { ++out.held_ticks; w.mode = Mode::Ground; continue; }
                        w.x = nx;
                        w.z = nz;
                    }
                } else if (w.mode == Mode::Inside) {
                    if (o.turn_ticks != 0 && (t + w.offset) % o.turn_ticks == 0) heading(w);
                    const ChunkRecord& r = index.record(w.inside);
                    double nx = w.x + w.hx * w.speed / hz;
                    double nz = w.z + w.hz * w.speed / hz;
                    const double x0 = static_cast<double>(r.min[0]) + 1.0, x1 = static_cast<double>(r.max[0]) - 1.0;
                    const double z0 = static_cast<double>(r.min[2]) + 1.0, z1 = static_cast<double>(r.max[2]) - 1.0;
                    if (nx < x0 || nx > x1) { w.hx = -w.hx; nx = std::clamp(nx, x0, x1); }
                    if (nz < z0 || nz > z1) { w.hz = -w.hz; nz = std::clamp(nz, z0, z1); }
                    w.x = nx;
                    w.z = nz;
                } else {
                    if (o.turn_ticks != 0 && (t + w.offset) % o.turn_ticks == 0) heading(w);
                    double nx = w.x + w.hx * w.speed / hz;
                    double nz = w.z + w.hz * w.speed / hz;
                    if (nx < min_x + 1.0 || nx > max_x - 1.0) { w.hx = -w.hx; nx = std::clamp(nx, min_x + 1.0, max_x - 1.0); }
                    if (nz < min_z + 1.0 || nz > max_z - 1.0) { w.hz = -w.hz; nz = std::clamp(nz, min_z + 1.0, max_z - 1.0); }
                    const std::uint32_t c = g.cell_of(nx, nz);
                    const PackageEntry* p = c == kNoChunk ? nullptr : index.package(PackageTarget::Server, c);
                    if (p == nullptr || !p->present() || !residency.enterable(c)) {
                        // held at the border of a chunk that is not there or failed
                        w.hx = -w.hx;
                        w.hz = -w.hz;
                        ++out.held_ticks;
                        continue;
                    }
                    w.x = nx;
                    w.z = nz;
                }
                world.get<scene::Transform>(w.entity)->position = schema::Vec3{static_cast<float>(w.x), static_cast<float>(w.y), static_cast<float>(w.z)};
            }
        }
        (void)transforms.update(world);
        for (const SoakOptions::Toggle& tg : o.toggles) {
            if (tg.tick != t) continue;
            (void)residency.set_layer_state(tg.layer, tg.state);
            ToggleResult tr;
            tr.tick = t;
            tr.layer = tg.layer;
            tr.state = tg.state;
            pending.emplace_back();
            out.toggles.push_back(tr);
        }
        const std::uint64_t recomputes = residency.counters().recomputes;
        const bool settled = residency.settled();
        const std::int64_t c0 = platform::thread_cpu_ns();
        residency.update(world, t);
        const std::int64_t c1 = platform::thread_cpu_ns();
        residency.commit(world, t);
        const std::int64_t cpu = platform::thread_cpu_ns() - c0;
        out.commit_cpu_ns.push_back(c0 + cpu - c1);
        if (settled && residency.settled()) out.idle_cpu_ns.push_back(cpu);
        physics::step(world, static_cast<float>(1.0 / hz));
        for (Walker& w : walkers) {
            if (!w.held || !residency.activated(w.target)) continue;
            w.held = false;
            if (w.was_requested) continue;
            if (t == w.teleported_at + o.profile.lead_ticks) ++out.teleports_exact; else ++out.teleports_off;
        }
        const std::int64_t w1 = platform::monotonic_ns();
        out.streaming_cpu_ns.push_back(cpu);
        for (std::size_t k = 0; k < out.toggles.size(); ++k) {
            ToggleResult& tr = out.toggles[k];
            if (tr.reached != 0) continue;
            // the units the toggle's update set changing, each until it is where the state puts it or the sources let it go
            if (tr.tick == t) {
                tr.toggle_cpu_ns = cpu;
                for (std::uint32_t u = 0; u < index.unit_count(); ++u)
                    if (index.unit_present(u) && index.unit_layer(u) == tr.layer && unit_off(residency, u, tr.state)) pending[k].push_back(u);
                tr.units = static_cast<std::uint32_t>(pending[k].size());
            }
            tr.max_cpu_ns = std::max(tr.max_cpu_ns, cpu);
            std::erase_if(pending[k], [&](std::uint32_t u) { return !unit_off(residency, u, tr.state); });
            if (pending[k].empty()) tr.reached = t;
        }
        if (crossed) out.crossing_cpu_ns.push_back(cpu);
        if (residency.counters().recomputes != recomputes) out.recompute_cpu_ns.push_back(cpu);
        out.frame_ns.push_back(w1 - w0);
        core::mark_frame();
        if (o.paced) {
            const std::int64_t due = began + static_cast<std::int64_t>(t + 1) * period;
            if (const std::int64_t now = platform::monotonic_ns(); due > now) platform::sleep_precise_ns(due - now);
        }
    }
    out.seconds = static_cast<double>(platform::monotonic_ns() - began) / 1e9;
    out.sequence = residency.sequence_hash();
    out.world_hash = ecs::world_hash(world);
    out.counters = residency.counters();
    out.health = residency.health();
    out.late.assign(residency.late_log().begin(), residency.late_log().end());
    return true;
}

}  // namespace jage::streaming
