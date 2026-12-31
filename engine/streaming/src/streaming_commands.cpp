// jage streaming: the world index, its JSON twin, the validator and the cell lookup, plus the test-scene probes.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/proxy_package.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/schema/schema.hpp"

namespace jage::streaming {
namespace {

struct Flags {
    std::vector<std::string_view> positional, toggles;
    std::string out, chunk, frame_times, target;
    double speed = 40, height = 300, pitch = -20, walk = 6;
    std::uint32_t hz = 60, dense = 4, settle = 120;
    unsigned workers = 0;
    std::int32_t radius = 1;
    std::uint32_t sources = 100;
    std::uint64_t ticks = 18000, seed = 1;
    double read_delay_ms = 0;
    bool json = false, clean = false, moving = false, unpaced = false, sequence_hash = false, portals = false, ok = true;
    ConvertOptions convert;
    std::string report;
};

// "a,b" into two numbers
bool pair_of(std::string_view text, double& a, double& b) {
    const std::size_t comma = text.find(',');
    if (comma == std::string_view::npos) return false;
    const std::string l(text.substr(0, comma)), r(text.substr(comma + 1));
    char* end = nullptr;
    a = std::strtod(l.c_str(), &end);
    if (end == l.c_str() || *end != 0) return false;
    b = std::strtod(r.c_str(), &end);
    return end != r.c_str() && *end == 0 && std::isfinite(a) && std::isfinite(b);
}

bool number_of(std::string_view text, double& v) {
    const std::string t(text);
    char* end = nullptr;
    v = std::strtod(t.c_str(), &end);
    return end != t.c_str() && *end == 0 && std::isfinite(v);
}

Flags parse_flags(std::span<const std::string_view> args) {
    Flags f;
    const auto value = [&](std::size_t& i) { if (i + 1 >= args.size()) { f.ok = false; return std::string_view{}; } return args[++i]; };
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--json") f.json = true;
        else if (a == "--clean") f.clean = true;
        else if (a == "--out") f.out = std::string(value(i));
        else if (a == "--chunk") f.chunk = std::string(value(i));
        else if (a == "--workers") f.workers = static_cast<unsigned>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--radius") f.radius = static_cast<std::int32_t>(std::strtol(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--sources") f.sources = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--ticks") f.ticks = std::strtoull(std::string(value(i)).c_str(), nullptr, 10);
        else if (a == "--seed") f.seed = std::strtoull(std::string(value(i)).c_str(), nullptr, 10);
        else if (a == "--read-delay-ms") f.read_delay_ms = std::strtod(std::string(value(i)).c_str(), nullptr);
        else if (a == "--frame-times") f.frame_times = std::string(value(i));
        else if (a == "--toggle") f.toggles.push_back(value(i));
        else if (a == "--moving") f.moving = true;
        else if (a == "--unpaced") f.unpaced = true;
        else if (a == "--sequence-hash") f.sequence_hash = true;
        else if (a == "--target") f.target = std::string(value(i));
        else if (a == "--speed") f.speed = std::strtod(std::string(value(i)).c_str(), nullptr);
        else if (a == "--height") f.height = std::strtod(std::string(value(i)).c_str(), nullptr);
        else if (a == "--pitch") f.pitch = std::strtod(std::string(value(i)).c_str(), nullptr);
        else if (a == "--hz") f.hz = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--dense") f.dense = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--portals") f.portals = true;
        else if (a == "--walk") f.walk = std::strtod(std::string(value(i)).c_str(), nullptr);
        else if (a == "--settle") f.settle = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--cell") f.ok = number_of(value(i), f.convert.cell) && f.ok;
        else if (a == "--origin") { f.convert.grid_set = true; f.ok = pair_of(value(i), f.convert.origin_x, f.convert.origin_z) && f.ok; }
        else if (a == "--count") {
            double x = 0, z = 0;
            const bool good = pair_of(value(i), x, z) && x >= 1 && z >= 1 && x <= scene::kMaxGridCount && z <= scene::kMaxGridCount && x == std::floor(x) && z == std::floor(z);
            f.ok = good && f.ok;
            f.convert.count_x = good ? static_cast<std::uint32_t>(x) : 0;
            f.convert.count_z = good ? static_cast<std::uint32_t>(z) : 0;
        }
        else if (a == "--key") f.convert.key = std::string(value(i));
        else if (a == "--layer") {
            const std::string_view v = value(i);
            const std::size_t eq = v.find('=');
            if (eq == std::string_view::npos || eq == 0 || eq + 1 == v.size()) f.ok = false;
            else f.convert.layer_scenes.emplace_back(std::string(v.substr(0, eq)), std::string(v.substr(eq + 1)));
        }
        else if (a == "--base-layer") f.convert.base_layer = std::string(value(i));
        else if (a == "--terrain-fill") { f.convert.fill_set = true; f.ok = number_of(value(i), f.convert.fill) && f.ok; }
        else if (a == "--terrain-grid") { f.convert.grid_heights_set = true; f.ok = pair_of(value(i), f.convert.base, f.convert.quantum) && f.ok; }
        else if (a == "--replace") f.convert.replace = true;
        else if (a == "--verify") f.convert.verify = true;
        else if (a == "--report") f.report = std::string(value(i));
        else if (a.starts_with("--")) f.ok = false;
        else f.positional.push_back(a);
    }
    return f;
}

void print_result(std::string_view world, const BuildResult& r, std::string_view verb) {
    std::size_t warnings = 0;
    for (const BuildIssue& i : r.issues) { std::printf("  %s\n", i.text().c_str()); if (!i.error) ++warnings; }
    std::printf("%.*s world %.*s: %u chunks (%u parsed, %u reused, %u failed, %u absent), %llu entities, %llu shapes, %u outliers, %u far-reaching, %zu errors, %zu warnings, %u workers, %.2f s\n",
                static_cast<int>(verb.size()), verb.data(), static_cast<int>(world.size()), world.data(), r.chunks, r.parsed, r.reused, r.failed, r.absent,
                static_cast<unsigned long long>(r.entities), static_cast<unsigned long long>(r.shapes), r.outliers, r.far_reaching, r.errors(), warnings, r.workers, r.seconds);
    if (r.terrain.terrain) std::printf("terrain: %s\n", terrain::summary(r.terrain).c_str());
}

int build(const Flags& f, bool write) {
    if (f.positional.size() < 2) { std::printf("usage: jage streaming %s <project> <world> [--workers N]%s\n", write ? "index" : "validate", write ? " [--out <file>] [--clean]" : ""); return 2; }
    scene::Project project;
    scene::FileStepSnapshot file_step_snap;
    std::string error;
    std::string out;
    BuildResult r;
    for (int attempt = 0; attempt < 2; ++attempt) {
        project = scene::Project{};
        error.clear();
        if (!scene::begin_project_read(f.positional[0], file_step_snap, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!project.open(f.positional[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
        out = f.out;
        if (out.empty() && !default_index_path(project, f.positional[1], out, error)) { std::printf("%s\n", error.c_str()); return 1; }
        BuildOptions options;
        options.workers = f.workers;
        options.state = out + ".state";
        if (f.clean && attempt == 0) (void)platform::remove_file(options.state);
        r = BuildResult{};
        const bool ok = build_world_index(project, f.positional[1], options, r, error);
        std::vector<std::string> step_changed;
        std::string step_err;
        bool dead_step = false;
        if (!scene::end_project_read(file_step_snap, step_changed, step_err, &dead_step)) {
            if (!dead_step && attempt == 0) continue;
            std::printf("%s\n", step_err.c_str());
            return 1;
        }
        if (!ok) { std::printf("%s\n", error.c_str()); return 1; }
        break;
    }
    print_result(f.positional[1], r, write ? "indexed" : "validated");
    if (write) {
        if (!platform::create_directories(platform::parent_path(out)) || !platform::write_file(out, r.bytes)) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        std::printf("wrote %s: %zu bytes, sha256 %s\n", out.c_str(), r.bytes.size(), core::sha256(std::span<const std::uint8_t>(r.bytes).first(r.bytes.size() - 32)).hex().c_str());
    }
    return r.errors() == 0 ? 0 : 1;
}

void print_chunk(const WorldIndex& w, std::uint32_t c) {
    const ChunkRecord& r = w.record(c);
    const std::string f = flag_names(r.flags);
    std::printf("chunk %.*s (%u): cell %u %u, %u entities, %u shapes, layers %08x, flags %s, bounds %.2f %.2f %.2f to %.2f %.2f %.2f, covers %u %u to %u %u\n",
                static_cast<int>(w.name(c).size()), w.name(c).data(), c, r.x, r.z, r.entities, r.shapes, r.layers, f.empty() ? "none" : f.c_str(),
                static_cast<double>(r.min[0]), static_cast<double>(r.min[1]), static_cast<double>(r.min[2]), static_cast<double>(r.max[0]), static_cast<double>(r.max[1]), static_cast<double>(r.max[2]),
                r.cover[0], r.cover[1], r.cover[2], r.cover[3]);
    for (const Neighbour& n : w.neighbours(c)) {
        const std::string_view kind = portal_kind_name(n.kind);
        std::printf("  neighbour %.*s, %.*s, %s %u\n", static_cast<int>(w.name(n.chunk).size()), w.name(n.chunk).data(), static_cast<int>(kind.size()), kind.data(),
                    n.kind == static_cast<std::uint16_t>(PortalKind::TerrainEdge) ? "side" : "portal", n.side);
    }
}

int info(const Flags& f) {
    if (f.positional.empty()) { std::printf("usage: jage streaming info <index.jageworld> [--json] [--chunk <name>]\n"); return 2; }
    WorldIndex w;
    std::string error;
    if (!WorldIndex::read(f.positional[0], w, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (f.json) { std::printf("%s\n", core::json::write(index_json(w)).c_str()); return 0; }
    if (!f.chunk.empty()) {
        const std::uint32_t c = w.find(f.chunk);
        if (c == kNoChunk) { std::printf("no chunk named %s\n", f.chunk.c_str()); return 1; }
        print_chunk(w, c);
        return 0;
    }
    std::uint64_t entities = 0, shapes = 0;
    std::uint32_t failed = 0, absent = 0, outliers = 0;
    for (const ChunkRecord& r : w.records()) {
        entities += r.entities;
        shapes += r.shapes;
        failed += (r.flags & flags::kFailed) != 0 ? 1u : 0u;
        absent += (r.flags & flags::kAbsent) != 0 ? 1u : 0u;
        outliers += (r.flags & flags::kOutlier) != 0 ? 1u : 0u;
    }
    std::uint32_t doors = 0, teleporters = 0;
    for (const PortalRecord& p : w.portals()) (p.kind == static_cast<std::uint16_t>(PortalKind::Door) ? doors : teleporters) += 1;
    std::printf("world index version %u, %s, %d x %d cells of %.2f m from %.2f %.2f, key %.*s, %u chunks (%u graph), %u portals (%u terrain edges, %u doors, %u teleporters), %llu entities, %llu shapes, %u failed, %u absent, %u outliers, %zu far-reaching, %zu bytes, %zu resident, sha256 %s\n",
                w.version(), w.kind() == IndexKind::Grid ? "grid" : "graph", w.grid().nx, w.grid().nz, w.grid().cell, w.grid().origin_x, w.grid().origin_z,
                static_cast<int>(w.key_pattern().size()), w.key_pattern().data(), w.chunk_count(), w.chunk_count() - w.grid_chunk_count(), w.portal_count(), w.terrain_edge_count(), doors, teleporters,
                static_cast<unsigned long long>(entities),
                static_cast<unsigned long long>(shapes), failed, absent, outliers, w.far_reaching().size(), w.file_bytes(), w.resident_bytes(), w.hash().hex().c_str());
    std::string layers;
    for (std::uint32_t l = 0; l < w.layer_names().size(); ++l) {
        std::uint32_t units = 0;
        for (std::uint32_t u = 0; u < w.unit_count(); ++u) units += w.unit_present(u) && w.unit_layer(u) == l ? 1u : 0u;
        layers += (l == 0 ? "" : ", ") + w.layer_names()[l] + " " + std::to_string(units);
    }
    std::printf("layers (units with content): %s; %u units\n", layers.c_str(), w.unit_count());
    return 0;
}

int cell(const Flags& f) {
    if (f.positional.size() < 3) { std::printf("usage: jage streaming cell <index.jageworld> <x> <z> [--radius N]\n"); return 2; }
    WorldIndex w;
    std::string error;
    if (!WorldIndex::read(f.positional[0], w, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const double x = std::strtod(std::string(f.positional[1]).c_str(), nullptr), z = std::strtod(std::string(f.positional[2]).c_str(), nullptr);
    const std::uint32_t c = w.cell_of(x, z);
    const GridLookup& g = w.grid();
    const auto cx = static_cast<std::int32_t>(g.unbounded(x, g.origin_x)), cz = static_cast<std::int32_t>(g.unbounded(z, g.origin_z));
    if (c == kNoChunk) std::printf("position %.3f %.3f: cell %d %d, outside the grid\n", x, z, cx, cz);
    else print_chunk(w, c);
    std::vector<std::uint32_t> wanted;
    w.chunks_wanted(cx, cz, f.radius, wanted);
    std::printf("wanted within %d cells: %zu chunks", f.radius, wanted.size());
    for (const std::uint32_t k : wanted) std::printf(" %.*s", static_cast<int>(w.name(k).size()), w.name(k).data());
    std::printf("\n");
    return 0;
}

// The walk of a source at a position: what the residency wants and in how many hops.
int walk(const Flags& f) {
    if (f.positional.size() < 4) { std::printf("usage: jage streaming walk <index.jageworld> <x> <y> <z> [--radius N] [--json]\n"); return 2; }
    WorldIndex w;
    std::string error;
    if (!WorldIndex::read(f.positional[0], w, error)) { std::printf("%s\n", error.c_str()); return 1; }
    double v[3];
    for (int i = 0; i < 3; ++i) v[i] = std::strtod(std::string(f.positional[static_cast<std::size_t>(i) + 1]).c_str(), nullptr);
    const Place at = w.place_of(v[0], v[1], v[2]);
    WalkScratch scratch;
    std::vector<Reach> reached;
    const std::int64_t t0 = platform::thread_cpu_ns();
    w.walk(at, f.radius, scratch, reached);
    const double us = static_cast<double>(platform::thread_cpu_ns() - t0) / 1e3;
    const std::string here = at.chunk == kNoChunk ? "outside every chunk" : std::string(w.name(at.chunk));
    if (f.json) {
        using core::json::Value;
        core::json::Array list;
        for (const Reach& r : reached) list.emplace_back(core::json::Object{{"chunk", Value(std::string(w.name(r.chunk)))}, {"hops", Value(static_cast<std::int64_t>(r.hops))}, {"own", Value(static_cast<std::int64_t>(r.own))}});
        std::printf("%s\n", core::json::write(Value(core::json::Object{{"place", Value(here)}, {"cell", Value(core::json::Array{Value(static_cast<std::int64_t>(at.x)), Value(static_cast<std::int64_t>(at.z))})},
                                                                       {"radius", Value(static_cast<std::int64_t>(f.radius))}, {"chunks", Value(std::move(list))}})).c_str());
        return 0;
    }
    std::printf("position %.3f %.3f %.3f: %s, cell %d %d; %zu chunks within %d hops (walk %.1f us thread CPU)\n", v[0], v[1], v[2], here.c_str(), at.x, at.z, reached.size(), f.radius, us);
    for (const Reach& r : reached) std::printf("  %.*s: %d hops\n", static_cast<int>(w.name(r.chunk).size()), w.name(r.chunk).data(), r.hops);
    return 0;
}

core::json::Value package_json(std::string_view chunk, const ServerPackage& p, std::span<const std::uint8_t> bytes, const core::Sha256& key, double bake_ms) {
    using core::json::Object;
    using core::json::Value;
    const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
    const std::uint64_t statics = sizeof(StaticHead) + p.statics.size_bytes();
    const std::uint64_t heights = p.header.samples == 0 ? 0 : sizeof(scene::HeightsHead) + sizeof(TerrainHead) + ((p.holes.size() + 3) & ~std::size_t{3}) + p.heights.size_bytes();
    Object o{{"chunk", Value(std::string(chunk))},
             {"version", u(p.header.version)},
             {"cell", Value(core::json::Array{u(p.header.x), u(p.header.z)})},
             {"bytes", u(p.bytes)},
             {"entity_bytes", u(p.entities.size())},
             {"static_bytes", u(statics)},
             {"heightfield_bytes", u(heights)},
             {"table_bytes", u(p.stable.size_bytes() + p.referrers.size_bytes())},
             {"shape_bytes", u(p.shapes.size())},
             {"shape_format", Value(std::to_string(p.shapes_format))},
             {"shapes_restore", Value(!p.shapes.empty() && p.shapes_format == physics::static_block_format())},
             {"rows", u(p.header.rows)},
             {"static_records", u(p.header.statics)},
             {"heightfield_samples", u(p.header.samples)},
             {"terrain_apron", u(p.terrain_head.apron)},
             {"terrain_quantum", Value(p.terrain_head.quantum)},
             {"terrain_hole_quads", u(p.terrain_head.hole_quads)},
             {"stable_ids", u(p.header.stable)},
             {"external_targets", u(p.header.externals)},
             {"referrers", u(p.referrers.size())},
             {"entities_left_out", u(p.header.dropped)},
             {"sha256", Value(core::sha256(bytes).hex())},
             {"schema", Value(std::to_string(p.header.schema))}};
    if (!(key == core::Sha256{})) o.emplace_back("derivation_key", Value(key.hex()));
    if (bake_ms >= 0) o.emplace_back("bake_ms", Value(bake_ms));
    return Value(std::move(o));
}

// a chunk's server package: baked from the project as the pack builder bakes it, or read from a .jagechunk file
int client_package_listing(const Flags& f, const std::string& chunk, std::span<const std::uint8_t> raw, const core::Sha256& key, double bake_ms) {
    ClientPackage p;
    std::string error;
    if (!decode_client_package(raw, p, error)) { std::printf("%s: %s\n", chunk.c_str(), error.c_str()); return 1; }
    const std::string sha = core::sha256(raw).hex();
    // the static colliders the prediction stands on, a server package of their own; the terrain in section 6
    std::uint32_t statics = 0;
    const std::uint32_t samples = p.terrain.head != nullptr ? p.terrain.head->samples : 0;
    if (!p.statics.empty()) {
        const std::vector<std::uint8_t> ground_bytes(p.statics.begin(), p.statics.end());
        ServerPackage ground;
        if (!decode_server_package(ground_bytes, ground, error)) { std::printf("%s: the statics: %s\n", chunk.c_str(), error.c_str()); return 1; }
        statics = ground.header.statics;
    }
    if (f.json) {
        using core::json::Value;
        const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
        core::json::Array assets;
        char hex[17];
        for (const std::uint64_t id : p.assets) { std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id)); assets.emplace_back(std::string(hex)); }
        core::json::Object o{{"chunk", Value(chunk)}, {"target", Value(std::string("client"))}, {"version", u(p.header.version)}, {"x", u(p.header.x)}, {"z", u(p.header.z)}, {"bytes", u(p.bytes)},
                             {"entity_bytes", u(p.entities.size())}, {"rows", u(p.header.rows)}, {"batched", u(p.header.batched)}, {"stable", u(p.header.stable)}, {"externals", u(p.header.externals)},
                             {"referrers", u(p.referrers.size())}, {"dropped", u(p.header.dropped)}, {"assets", Value(std::move(assets))}, {"statics", u(statics)}, {"terrain_samples", u(samples)},
                             {"static_bytes", u(p.statics.size())}, {"terrain_bytes", u(p.terrain_bytes)}, {"sha256", Value(sha)}};
        if (!(key == core::Sha256{})) { o.emplace_back("key", Value(key.hex())); o.emplace_back("bake_ms", Value(bake_ms)); }
        std::printf("%s\n", core::json::write(Value(std::move(o))).c_str());
        return 0;
    }
    std::printf("client package %s, version %u, cell %u %u: %zu bytes (entities %zu), %u rows (%u in render batches), %u assets to bind, %u stable ids, %u external targets, %zu referrers, %u entities left out, %u static colliders in %zu bytes, %u terrain samples per axis in %zu bytes, sha256 %s\n",
                chunk.c_str(), p.header.version, p.header.x, p.header.z, p.bytes, p.entities.size(), p.header.rows, p.header.batched, p.header.assets, p.header.stable, p.header.externals, p.referrers.size(),
                p.header.dropped, statics, p.statics.size(), samples, p.terrain_bytes, sha.c_str());
    if (!(key == core::Sha256{})) std::printf("derivation key %s, baked in %.2f ms\n", key.hex().c_str(), bake_ms);
    return 0;
}

int package(const Flags& f) {
    if ((f.positional.size() != 1 && f.positional.size() != 3) || (!f.target.empty() && f.target != "client" && f.target != "server")) {
        std::printf("usage: jage streaming package <project> <world> <chunk> [--target client|server] [--json] | package <file.jagechunk> [--json]\n");
        return 2;
    }
    const bool client = f.target == "client";
    std::vector<std::uint8_t> raw;
    std::string error, chunk;
    core::Sha256 key;
    double bake_ms = -1;
    if (f.positional.size() == 1) {
        if (!platform::read_file(f.positional[0], raw)) { std::printf("cannot read %.*s\n", static_cast<int>(f.positional[0].size()), f.positional[0].data()); return 1; }
        chunk = std::string(platform::file_name(f.positional[0]));
    } else {
        scene::Project project;
        if (!project.open(f.positional[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::string world(f.positional[1]);
        chunk = std::string(f.positional[2]);
        scene::Document world_doc;
        std::vector<scene::Issue> issues;
        if (!project.load_document(world, world_doc, issues, error) || world_doc.kind() != scene::DocumentKind::World) { std::printf("%s is not a world of the project\n", world.c_str()); return 1; }
        // the slot and the key come from the world's index, built through its state, as the pack builder's do
        BuildOptions bo;
        std::string index_path;
        if (!default_index_path(project, world, index_path, error)) { std::printf("%s\n", error.c_str()); return 1; }
        bo.state = index_path + ".state";
        BuildResult built;
        WorldIndex index;
        if (!build_world_index(project, world, bo, built, error) || !WorldIndex::parse(built.bytes, index, error)) { std::printf("%s\n", error.c_str()); return 1; }
        digest_collider_meshes(project, built);
        const std::uint32_t at = index.find(chunk);
        if (at == kNoChunk || !index.unit_present(at)) { std::printf("%s is no chunk of world %s (a key %s or a graph chunk)\n", chunk.c_str(), world.c_str(), world_doc.grid().key.c_str()); return 1; }
        const scene::WorldGrid grid = index_grid(index);
        const ChunkSlot slot = unit_slot(index, at, grid, built);
        std::string dir;
        if (!project.scene_path(world + "/" + chunk, "", dir, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const core::Sha256 context = client ? client_bake_context(grid, client_schema_fingerprint()) : bake_context(grid, server_schema_fingerprint());
        key = unit_package_key(context, index, at, built, client ? PackageTarget::Client : PackageTarget::Server);
        PackageStats stats;
        ClientStats client_stats;
        const std::int64_t t0 = platform::monotonic_ns();
        if (client ? !bake_client_chunk(project, dir, slot, raw, client_stats, issues) : !bake_server_chunk(project, dir, slot, raw, stats, issues)) {
            for (const scene::Issue& i : issues) std::printf("  %s\n", i.text().c_str());
            std::printf("chunk %s does not bake\n", chunk.c_str());
            return 1;
        }
        bake_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    }
    // decode needs 16-byte alignment, which a vector's block has
    if (raw.size() >= 8 && std::memcmp(raw.data(), kClientPackageMagic, 8) == 0) return client_package_listing(f, chunk, raw, key, bake_ms);
    if (raw.size() >= 8 && std::memcmp(raw.data(), "JAGEPRXY", 8) == 0) {
        // a far-field proxy package: its index and cell files
        ProxyPackage pp;
        if (!decode_proxy_package(raw, pp, error)) { std::printf("%s: %s\n", chunk.c_str(), error.c_str()); return 1; }
        const std::string sha = core::sha256(raw).hex();
        if (f.json) {
            using core::json::Value;
            const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
            core::json::Array cells;
            for (std::size_t i = 1; i < pp.files.size(); ++i) cells.emplace_back(core::json::Object{{"x", Value(static_cast<std::int64_t>(pp.files[i].x))}, {"z", Value(static_cast<std::int64_t>(pp.files[i].z))}, {"bytes", u(pp.files[i].bytes.size())}});
            std::printf("%s\n", core::json::write(Value(core::json::Object{{"chunk", Value(chunk)}, {"target", Value(std::string("proxy"))}, {"x", u(pp.x)}, {"z", u(pp.z)}, {"bytes", u(raw.size())},
                                                                            {"index_bytes", u(pp.files.front().bytes.size())}, {"cells", Value(std::move(cells))}, {"baked_from", Value(pp.chunk.hex())}, {"sha256", Value(sha)}})).c_str());
            return 0;
        }
        std::uint64_t cell_bytes = 0;
        for (std::size_t i = 1; i < pp.files.size(); ++i) cell_bytes += pp.files[i].bytes.size();
        std::printf("proxy package %s, cell %u %u: %zu bytes, %u far-field cells (%llu bytes) and their index (%zu bytes), baked from chunk directory %s, sha256 %s\n", chunk.c_str(), pp.x, pp.z, raw.size(), pp.cells(),
                    static_cast<unsigned long long>(cell_bytes), pp.files.front().bytes.size(), pp.chunk.hex().c_str(), sha.c_str());
        return 0;
    }
    ServerPackage p;
    if (!decode_server_package(raw, p, error)) { std::printf("%s: %s\n", chunk.c_str(), error.c_str()); return 1; }
    const core::json::Value v = package_json(chunk, p, raw, key, bake_ms);
    if (f.json) { std::printf("%s\n", core::json::write(v).c_str()); return 0; }
    std::printf("server package %s, version %u, cell %u %u: %zu bytes (entities %zu, static block %lld, heightfield %lld, tables %lld, saved shapes %zu), %u rows, %u static records, %u heightfield samples per axis, "
                "%u stable ids, %u external targets, %zu referrers, %u entities left out, sha256 %s\n",
                chunk.c_str(), p.header.version, p.header.x, p.header.z, p.bytes, p.entities.size(), static_cast<long long>(v.find("static_bytes")->as_int()), static_cast<long long>(v.find("heightfield_bytes")->as_int()),
                static_cast<long long>(v.find("table_bytes")->as_int()), p.shapes.size(), p.header.rows, p.header.statics, p.header.samples, p.header.stable, p.header.externals, p.referrers.size(), p.header.dropped,
                v.find("sha256")->as_string().c_str());
    if (!p.shapes.empty())
        std::printf("saved shapes of physics format %llu: %s\n", static_cast<unsigned long long>(p.shapes_format),
                    p.shapes_format == physics::static_block_format() ? "this engine restores them" : "another physics format, this engine builds the block from the records");
    if (!(key == core::Sha256{})) std::printf("derivation key %s, baked in %.2f ms\n", key.hex().c_str(), bake_ms);
    return 0;
}

// Runs the job pool with `workers` for its lifetime and restores the caller's pool afterwards.
class Pool {
public:
    explicit Pool(unsigned workers) : was_(jobs::started()), previous_(jobs::worker_count()) {
        if (was_) jobs::stop();
        jobs::start(workers);
    }
    ~Pool() {
        jobs::stop();
        if (was_) jobs::start(previous_);
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
private:
    bool was_;
    unsigned previous_;
};

double rank_ms(std::vector<std::int64_t> v, unsigned percent) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const std::size_t r = (static_cast<std::size_t>(percent) * v.size() + 99) / 100;
    return static_cast<double>(v[r == 0 ? 0 : r - 1]) / 1e6;
}

int soak(const Flags& f) {
    if (f.positional.size() < 2) { std::printf("usage: jage streaming soak <build> <world> [--sources M] [--moving] [--ticks T] [--frame-times <csv>] [--sequence-hash] [--toggle <layer>=<state>@<tick>]... [--workers N] [--unpaced] [--read-delay-ms D] [--seed S] [--json]\n"); return 2; }
    const BuildOpener open = build_opener();
    if (open == nullptr) { std::printf("this jage cannot open builds (the build library is not linked)\n"); return 1; }
    OpenedBuild build;
    std::string error;
    if (!open(f.positional[0], f.positional[1], build, error)) { std::printf("%s\n", error.c_str()); return 1; }
    WorldIndex index;
    if (!WorldIndex::parse(build.index, index, error)) { std::printf("world %.*s: %s\n", static_cast<int>(f.positional[1].size()), f.positional[1].data(), error.c_str()); return 1; }
    SoakOptions o;
    o.sources = f.sources;
    o.moving = f.moving;
    o.ticks = f.ticks;
    o.paced = !f.unpaced;
    o.seed = f.seed;
    o.read_delay_ns = static_cast<std::int64_t>(f.read_delay_ms * 1e6);
    // --toggle <layer>=<unloaded|loaded|activated>@<tick>
    for (const std::string_view t : f.toggles) {
        const std::size_t eq = t.find('='), at = t.find('@');
        const std::vector<std::string>& names = index.layer_names();
        const auto it = eq == std::string_view::npos ? names.end() : std::find(names.begin(), names.end(), t.substr(0, eq));
        const std::string_view state = eq == std::string_view::npos || at == std::string_view::npos || at < eq ? std::string_view{} : t.substr(eq + 1, at - eq - 1);
        SoakOptions::Toggle tg;
        tg.state = state == "unloaded" ? LayerState::Unloaded : state == "loaded" ? LayerState::Loaded : LayerState::Activated;
        if (it == names.end() || (state != "unloaded" && state != "loaded" && state != "activated")) { std::printf("--toggle %.*s: <layer>=<unloaded|loaded|activated>@<tick> with a layer of the world\n", static_cast<int>(t.size()), t.data()); return 2; }
        tg.layer = static_cast<std::uint32_t>(it - names.begin());
        tg.tick = std::strtoull(std::string(t.substr(at + 1)).c_str(), nullptr, 10);
        o.toggles.push_back(tg);
    }
    SoakResult r;
    unsigned workers = 0;
    {
        const Pool pool(f.workers);
        workers = jobs::worker_count();
        if (!run_soak(index, build.reader, o, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
    }
    if (!f.frame_times.empty() && !write_frame_times(r.frame_ns, f.frame_times)) { std::printf("cannot write %s\n", f.frame_times.c_str()); return 1; }
    const ResidencyCounters& c = r.counters;
    std::size_t over = 0;
    for (const std::int64_t ns : r.frame_ns) over += ns > 33'333'333 ? 1u : 0u;
    std::int64_t idle_sum = 0;
    for (const std::int64_t ns : r.idle_cpu_ns) idle_sum += ns;
    const double idle_mean_us = r.idle_cpu_ns.empty() ? 0.0 : static_cast<double>(idle_sum) / static_cast<double>(r.idle_cpu_ns.size()) / 1e3;
    const double mib = 1024.0 * 1024.0;
    char world_hex[17];
    std::snprintf(world_hex, sizeof world_hex, "%016llx", static_cast<unsigned long long>(r.world_hash));
    if (f.json) {
        using core::json::Value;
        const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
        core::json::Array toggles;
        for (const ToggleResult& t : r.toggles)
            toggles.emplace_back(core::json::Object{{"layer", Value(index.layer_names()[t.layer])}, {"state", Value(std::string(layer_state_name(t.state)))}, {"tick", u(t.tick)}, {"units", u(t.units)},
                                                    {"reached", u(t.reached)}, {"toggle_cpu_ms", Value(static_cast<double>(t.toggle_cpu_ns) / 1e6)}, {"max_cpu_ms", Value(static_cast<double>(t.max_cpu_ns) / 1e6)}});
        core::json::Object j{{"world", Value(std::string(f.positional[1]))}, {"ticks", u(o.ticks)}, {"sources", u(o.sources)}, {"moving", Value(o.moving)}, {"paced", Value(o.paced)}, {"workers", u(workers)},
                             {"seconds", Value(r.seconds)}, {"transitions", u(c.transitions)}, {"loads", u(c.loads)}, {"requests", u(c.requests)}, {"activations", u(c.activations)},
                             {"deactivations", u(c.deactivations)}, {"unloads", u(c.unloads)}, {"failures", u(c.failures)}, {"stream_late", u(c.late)}, {"reads", u(c.reads)}, {"read_bytes", u(c.read_bytes)},
                             {"cpu_p50_ms", Value(rank_ms(r.streaming_cpu_ns, 50))}, {"cpu_p99_ms", Value(rank_ms(r.streaming_cpu_ns, 99))}, {"cpu_max_ms", Value(rank_ms(r.streaming_cpu_ns, 100))},
                             {"commit_p99_ms", Value(rank_ms(r.commit_cpu_ns, 99))}, {"commit_max_ms", Value(rank_ms(r.commit_cpu_ns, 100))},
                             {"frame_p50_ms", Value(rank_ms(r.frame_ns, 50))}, {"frame_p99_ms", Value(rank_ms(r.frame_ns, 99))}, {"frame_max_ms", Value(rank_ms(r.frame_ns, 100))}, {"frames_over_33ms", u(over)},
                             {"idle_ticks", u(r.idle_cpu_ns.size())}, {"idle_mean_us", Value(idle_mean_us)}, {"idle_max_us", Value(rank_ms(r.idle_cpu_ns, 100) * 1e3)},
                             {"resident_peak", u(c.resident_peak)}, {"charged_peak", u(c.charged_peak)}, {"budget", u(o.profile.memory_budget)}, {"teleports", u(r.teleports)},
                             {"teleports_exact", u(r.teleports_exact)}, {"teleports_active", u(r.teleports_active)}, {"teleports_requested", u(r.teleports_requested)}, {"teleports_off", u(r.teleports_off)}, {"held_ticks", u(r.held_ticks)},
                             {"interior_visits", u(r.interior_visits)}, {"portal_arrivals", u(r.portal_arrivals)}, {"portal_arrivals_active", u(r.portal_arrivals_active)}, {"portal_arrivals_held", u(r.portal_arrivals_held)},
                             {"crossing_ticks", u(r.crossing_cpu_ns.size())}, {"crossing_p99_ms", Value(rank_ms(r.crossing_cpu_ns, 99))}, {"crossing_max_ms", Value(rank_ms(r.crossing_cpu_ns, 100))},
                             {"recompute_ticks", u(r.recompute_cpu_ns.size())}, {"wanted_mean_us", Value(c.recomputes == 0 ? 0.0 : static_cast<double>(c.wanted_ns) / static_cast<double>(c.recomputes) / 1e3)}, {"wanted_max_us", Value(static_cast<double>(c.wanted_max_ns) / 1e3)}, {"recompute_p50_ms", Value(rank_ms(r.recompute_cpu_ns, 50))}, {"recompute_p99_ms", Value(rank_ms(r.recompute_cpu_ns, 99))}, {"recompute_max_ms", Value(rank_ms(r.recompute_cpu_ns, 100))},
                             {"toggles", Value(toggles)}, {"health", Value(std::string(r.health == Health::Ok ? "ok" : "degraded"))}, {"sequence", Value(r.sequence.hex())}, {"world_hash", Value(std::string(world_hex))}};
        std::printf("%s\n", core::json::write(Value(std::move(j))).c_str());
        return 0;
    }
    std::printf("soak world %.*s: %llu ticks at %.0f Hz (%s), %u sources %s, %u workers, %.1f s\n", static_cast<int>(f.positional[1].size()), f.positional[1].data(),
                static_cast<unsigned long long>(o.ticks), o.profile.tick_hz, o.paced ? "paced" : "unpaced", o.sources, o.moving ? "moving at 5 to 40 m/s" : "standing", workers, r.seconds);
    std::printf("transitions %llu: %llu loads, %llu requests, %llu activations, %llu deactivations, %llu unloads, %llu failures; stream-late %llu; %llu reads, %.1f MiB\n",
                static_cast<unsigned long long>(c.transitions), static_cast<unsigned long long>(c.loads), static_cast<unsigned long long>(c.requests), static_cast<unsigned long long>(c.activations),
                static_cast<unsigned long long>(c.deactivations), static_cast<unsigned long long>(c.unloads), static_cast<unsigned long long>(c.failures), static_cast<unsigned long long>(c.late),
                static_cast<unsigned long long>(c.reads), static_cast<double>(c.read_bytes) / mib);
    std::printf("streaming CPU per tick (thread): p50 %.3f ms, p99 %.3f ms, max %.3f ms (the commit's p99 %.3f ms, max %.3f ms); idle ticks %zu: mean %.2f us, max %.2f us\n", rank_ms(r.streaming_cpu_ns, 50),
                rank_ms(r.streaming_cpu_ns, 99), rank_ms(r.streaming_cpu_ns, 100), rank_ms(r.commit_cpu_ns, 99), rank_ms(r.commit_cpu_ns, 100), r.idle_cpu_ns.size(), idle_mean_us, rank_ms(r.idle_cpu_ns, 100) * 1e3);
    std::printf("frame (wall): p50 %.3f ms, p99 %.3f ms, max %.3f ms, %zu frames above 33.3 ms\n", rank_ms(r.frame_ns, 50), rank_ms(r.frame_ns, 99), rank_ms(r.frame_ns, 100), over);
    std::printf("chunk data: resident peak %.1f MiB, charged peak %.1f MiB, budget %.1f MiB; at the end %u activated, %u loaded, %u loading, %u failed, health %s\n", static_cast<double>(c.resident_peak) / mib,
                static_cast<double>(c.charged_peak) / mib, static_cast<double>(o.profile.memory_budget) / mib, c.activated, c.loaded, c.loading, c.failed, r.health == Health::Ok ? "ok" : "degraded");
    std::printf("teleports %llu: %llu activated at t + %u, %llu found their chunk active, %llu already requested, %llu off; %llu source ticks held\n", static_cast<unsigned long long>(r.teleports),
                static_cast<unsigned long long>(r.teleports_exact), o.profile.lead_ticks, static_cast<unsigned long long>(r.teleports_active), static_cast<unsigned long long>(r.teleports_requested),
                static_cast<unsigned long long>(r.teleports_off), static_cast<unsigned long long>(r.held_ticks));
    std::printf("wanted set recomputed on %zu ticks: %.2f us mean, %.2f us max (thread CPU of the recompute); those ticks' streaming CPU p50 %.3f ms, p99 %.3f ms, max %.3f ms\n", r.recompute_cpu_ns.size(),
                c.recomputes == 0 ? 0.0 : static_cast<double>(c.wanted_ns) / static_cast<double>(c.recomputes) / 1e3, static_cast<double>(c.wanted_max_ns) / 1e3,
                rank_ms(r.recompute_cpu_ns, 50), rank_ms(r.recompute_cpu_ns, 99), rank_ms(r.recompute_cpu_ns, 100));
    if (r.interior_visits != 0 || r.portal_arrivals != 0)
        std::printf("graph: %llu teleports into graph chunks; %llu arrivals through teleporters, %llu found their chunk activated, %llu waited; ticks after a crossing %zu: p99 %.3f ms, max %.3f ms\n",
                    static_cast<unsigned long long>(r.interior_visits), static_cast<unsigned long long>(r.portal_arrivals), static_cast<unsigned long long>(r.portal_arrivals_active),
                    static_cast<unsigned long long>(r.portal_arrivals_held), r.crossing_cpu_ns.size(), rank_ms(r.crossing_cpu_ns, 99), rank_ms(r.crossing_cpu_ns, 100));
    for (std::size_t i = 0; i < r.late.size() && i < 8; ++i)
        std::printf("late: tick %llu chunk %u waited %.3f ms for %.*s\n", static_cast<unsigned long long>(r.late[i].tick), r.late[i].chunk, static_cast<double>(r.late[i].waited_ns) / 1e6,
                    static_cast<int>(late_stage_name(r.late[i].stage).size()), late_stage_name(r.late[i].stage).data());
    for (const ToggleResult& t : r.toggles)
        std::printf("layer %s %.*s at tick %llu: %u units to change, %s; the toggle tick's streaming CPU %.3f ms, the largest until then %.3f ms\n", index.layer_names()[t.layer].c_str(),
                    static_cast<int>(layer_state_name(t.state).size()), layer_state_name(t.state).data(), static_cast<unsigned long long>(t.tick), t.units,
                    t.reached == 0 ? std::string("not reached").c_str() : ("reached at tick " + std::to_string(t.reached) + " (" + std::to_string(t.reached - t.tick) + " ticks)").c_str(),
                    static_cast<double>(t.toggle_cpu_ns) / 1e6, static_cast<double>(t.max_cpu_ns) / 1e6);
    if (f.sequence_hash) std::printf("sequence %s world %s\n", r.sequence.hex().c_str(), world_hex);
    return 0;
}

int pack(const Flags& f) {
    if (f.positional.size() < 2 || (!f.target.empty() && f.target != "client" && f.target != "server")) { std::printf("usage: jage streaming pack <project> <world> [--target client|server] [--workers N]\n"); return 2; }
    scene::Project project;
    std::string error;
    if (!project.open(f.positional[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
    const PackageTarget target = f.target == "server" ? PackageTarget::Server : PackageTarget::Client;
    PackResult r;
    if (!pack_world(project, f.positional[1], target, f.workers, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("packed world %.*s for the %s: %u chunks (%u baked, %u reused), %.1f MiB of packages, %.2f s, index %s\n", static_cast<int>(f.positional[1].size()), f.positional[1].data(),
                target_name(target).data(), r.chunks, r.baked, r.reused, static_cast<double>(r.bytes) / 1048576.0, r.seconds, r.index.c_str());
    if (target == PackageTarget::Client && r.far.terrain)
        std::printf("far terrain: %u far tiles, %.1f MiB, %s in %.2f s, %s\n", r.far.tiles, static_cast<double>(r.far.bytes) / 1048576.0, r.far.reused ? "reused" : "baked", r.far.seconds, far_terrain_path(project, f.positional[1]).c_str());
    if (target == PackageTarget::Client)
        std::printf("far-field proxy packages: %u (%u packed, %u reused), %.1f MiB; %u chunks without a bake, %u baked from older files%s%s\n", r.proxies, r.proxies_packed, r.proxies_reused, static_cast<double>(r.proxy_bytes) / 1048576.0,
                    r.proxies_absent, r.proxies_stale, r.stale.empty() ? "" : ", first ", r.stale.empty() ? "" : r.stale.front().c_str());
    return 0;
}

int convert(Flags f) {
    if (f.positional.size() < 2 || f.out.empty()) {
        std::printf("usage: jage streaming convert <project> <scene>... --out <world> [--cell <m>] [--origin <x,z> --count <nx,nz>] [--key <pattern>] [--layer <layer>=<scene>]... [--base-layer <name>] "
                    "[--terrain-fill <m>] [--terrain-grid <base,quantum>] [--workers N] [--replace] [--verify] [--report <file.json>] [--json]\n");
        return 2;
    }
    if (f.convert.grid_set != (f.convert.count_x != 0)) { std::printf("--origin and --count go together\n"); return 2; }
    scene::Project project;
    std::string error;
    if (!project.open(f.positional[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
    f.convert.world = f.out;
    f.convert.workers = f.workers;
    for (std::size_t i = 1; i < f.positional.size(); ++i) f.convert.scenes.emplace_back(f.positional[i]);
    ConvertResult r;
    if (!convert_to_world(project, f.convert, r, error)) {
        // a refused conversion names its validation issues; the old world stays
        if (f.json) {
            core::json::Array issues;
            for (const BuildIssue& i : r.index.issues) issues.emplace_back(i.text());
            core::json::Object o{{"world", core::json::Value(f.out)}, {"error", core::json::Value(error)}, {"issues", core::json::Value(std::move(issues))}};
            if (r.verified) {
                o.emplace_back("source_hash", core::json::Value(r.source_hash.hex()));
                o.emplace_back("world_hash", core::json::Value(r.world_hash.hex()));
                o.emplace_back("terrain_wrong", core::json::Value(r.terrain_wrong));
            }
            std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        } else {
            for (const BuildIssue& i : r.index.issues) std::printf("  %s\n", i.text().c_str());
            std::printf("%s\n", error.c_str());
        }
        return 1;
    }
    const std::size_t errors = r.index.errors();
    std::map<std::string, std::uint64_t> by_unit;
    for (const ConvertMove& m : r.moves) by_unit[m.unit.empty() ? std::string("(always-loaded)") : m.unit] += m.entities;
    if (!f.report.empty()) {
        core::json::Array list;
        for (const ConvertMove& m : r.moves)
            list.emplace_back(core::json::Object{{"stable", core::json::Value(scene::stable_ref_text(m.stable))}, {"name", core::json::Value(m.name)}, {"scene", core::json::Value(m.scene)},
                                                 {"unit", core::json::Value(m.unit)}, {"placement", core::json::Value(placement_name(m.placement))}, {"entities", core::json::Value(static_cast<std::int64_t>(m.entities))},
                                                 {"x", std::isfinite(m.x) ? core::json::Value(m.x) : core::json::Value()}, {"z", std::isfinite(m.z) ? core::json::Value(m.z) : core::json::Value()}});
        core::json::Array warn;
        for (const std::string& w : r.warnings) warn.emplace_back(w);
        const core::json::Value doc(core::json::Object{{"world", core::json::Value(f.out)}, {"roots", core::json::Value(std::move(list))}, {"warnings", core::json::Value(std::move(warn))}});
        if (!platform::write_text(f.report, core::json::write(doc) + "\n")) { std::printf("cannot write %s\n", f.report.c_str()); return 1; }
    }
    const auto hex = [](const core::Sha256& h) { return h.hex(); };
    if (f.json) {
        core::json::Object units;
        for (const auto& [u, n] : by_unit) units.emplace_back(u, core::json::Value(static_cast<std::int64_t>(n)));
        core::json::Array src, issues, warn;
        for (const std::string& s : r.sources) src.emplace_back(s);
        for (const BuildIssue& i : r.index.issues) issues.emplace_back(i.text());
        for (const std::string& w : r.warnings) warn.emplace_back(w);
        core::json::Object o{{"world", core::json::Value(f.out)}, {"sources", core::json::Value(std::move(src))},
                             {"grid", core::json::Value(core::json::Object{{"origin", core::json::Value(core::json::Array{core::json::Value(r.grid.origin_x), core::json::Value(r.grid.origin_z)})}, {"cell", core::json::Value(r.grid.cell)},
                                                                           {"count", core::json::Value(core::json::Array{core::json::Value(static_cast<std::int64_t>(r.grid.count_x)), core::json::Value(static_cast<std::int64_t>(r.grid.count_z))})}})},
                             {"entities", core::json::Value(r.entities)}, {"roots", core::json::Value(r.roots)}, {"units", core::json::Value(static_cast<std::int64_t>(r.units))}, {"always_loaded", core::json::Value(r.always_loaded)},
                             {"outliers", core::json::Value(r.outliers)}, {"unplaced", core::json::Value(r.unplaced)}, {"referenced", core::json::Value(r.referenced)}, {"tiles", core::json::Value(static_cast<std::int64_t>(r.tiles))},
                             {"tiles_kept", core::json::Value(static_cast<std::int64_t>(r.tiles_kept))}, {"filled", core::json::Value(r.filled)}, {"bytes", core::json::Value(r.bytes)}, {"files", core::json::Value(r.files)},
                             {"seconds", core::json::Value(r.seconds)}, {"load_seconds", core::json::Value(r.load_seconds)}, {"write_seconds", core::json::Value(r.write_seconds)}, {"index_seconds", core::json::Value(r.index.seconds)},
                             {"entities_per_unit", core::json::Value(std::move(units))}, {"errors", core::json::Value(static_cast<std::int64_t>(errors))}, {"issues", core::json::Value(std::move(issues))}, {"warnings", core::json::Value(std::move(warn))}};
        if (r.verified) {
            o.emplace_back("source_hash", core::json::Value(hex(r.source_hash)));
            o.emplace_back("world_hash", core::json::Value(hex(r.world_hash)));
            o.emplace_back("equal", core::json::Value(r.source_hash == r.world_hash));
            o.emplace_back("terrain_checked", core::json::Value(r.terrain_checked));
        }
        std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
    } else {
        for (const BuildIssue& i : r.index.issues) std::printf("  %s\n", i.text().c_str());
        for (std::size_t i = 0; i < r.warnings.size() && i < 8; ++i) std::printf("  warning %s\n", r.warnings[i].c_str());
        if (r.warnings.size() > 8) std::printf("  ... %zu warnings in all\n", r.warnings.size());
        std::printf("converted %zu scenes into world %s: grid %u x %u cells of %g m at %g, %g; %llu entities in %llu roots: %u chunk and layer directories, %llu roots always loaded (%llu referenced across chunks, %llu with a non-finite position), %llu outliers\n",
                    r.sources.size(), f.out.c_str(), r.grid.count_x, r.grid.count_z, r.grid.cell, r.grid.origin_x, r.grid.origin_z, static_cast<unsigned long long>(r.entities), static_cast<unsigned long long>(r.roots), r.units,
                    static_cast<unsigned long long>(r.always_loaded), static_cast<unsigned long long>(r.referenced), static_cast<unsigned long long>(r.unplaced), static_cast<unsigned long long>(r.outliers));
        if (r.tiles != 0) std::printf("terrain: %u tiles (%u kept from a source tile), %llu samples filled\n", r.tiles, r.tiles_kept, static_cast<unsigned long long>(r.filled));
        std::printf("written: %llu files, %.1f MiB; load %.2f s, place %.2f s, write %.2f s, index %.2f s, total %.2f s; index %s with %zu errors\n", static_cast<unsigned long long>(r.files), static_cast<double>(r.bytes) / 1048576.0,
                    r.load_seconds, r.place_seconds, r.write_seconds, r.index.seconds, r.seconds, default_index_path(project, f.out).c_str(), errors);
        if (r.verified)
            std::printf("verify: %llu source entities %s, %llu world entities %s: equal; %llu terrain samples and quads as their sources (%.2f s)\n", static_cast<unsigned long long>(r.source_entities), hex(r.source_hash).c_str(),
                        static_cast<unsigned long long>(r.world_entities), hex(r.world_hash).c_str(), static_cast<unsigned long long>(r.terrain_checked), r.verify_seconds);
    }
    return 0;
}

// A walk through the portal graph: into an interior through a hatch door over its cell, out again, then through a teleporter into the
// start region and through its way out. Near a portal at --walk m/s, between them at --speed; a teleport is one frame.
int route_portals(const Flags& f, const WorldIndex& w) {
    const PortalRecord* door = nullptr;
    const PortalRecord* in = nullptr;
    const PortalRecord* out = nullptr;
    const auto over = [&](const PortalRecord& p, std::uint32_t cell) { return w.cell_of(static_cast<double>(p.position[0]), static_cast<double>(p.position[2])) == cell; };
    for (const PortalRecord& p : w.portals()) {
        const std::uint32_t grid_side = w.is_graph(p.from) ? p.to : p.from, graph_side = w.is_graph(p.from) ? p.from : p.to;
        if (door == nullptr && p.kind == static_cast<std::uint16_t>(PortalKind::Door) && !w.is_graph(grid_side) && w.is_graph(graph_side) && over(p, grid_side)) door = &p;
        if (in == nullptr && p.kind == static_cast<std::uint16_t>(PortalKind::Teleporter) && !w.is_graph(p.from) && w.is_graph(p.to) && over(p, p.from)) in = &p;
    }
    if (in != nullptr)
        for (const PortalRecord& p : w.portals())
            if (p.kind == static_cast<std::uint16_t>(PortalKind::Teleporter) && p.from == in->to && !w.is_graph(p.to)) { out = &p; break; }
    if (door == nullptr || in == nullptr || out == nullptr) { std::printf("the world has no hatch door over its cell, or no teleporter into a graph chunk and out of it again (jage scene generate --interiors --start-region)\n"); return 1; }
    struct Point { double p[3]; double speed; };  // speed 0: a teleport, the next frame
    std::vector<Point> legs;
    const std::uint32_t cell = w.is_graph(door->from) ? door->to : door->from, interior = w.is_graph(door->from) ? door->from : door->to;
    const ChunkRecord& host = w.record(cell);
    const GridLookup& g = w.grid();
    const double h = f.height;
    const double dx = static_cast<double>(door->position[0]), dz = static_cast<double>(door->position[2]);
    // start a cell beside the door's cell, walk over the hatch, down into the interior's middle and back up
    const std::int32_t sx = host.x + 1 < g.nx ? host.x + 1 : host.x - 1;
    legs.push_back({{g.origin_x + (sx + 0.5) * g.cell, h, g.origin_z + (host.z + 0.5) * g.cell}, f.walk});
    legs.push_back({{dx, h, dz}, f.walk});
    legs.push_back({{dx, static_cast<double>(door->position[1]), dz}, f.walk});
    const ChunkRecord& room = w.record(interior);
    legs.push_back({{(static_cast<double>(room.min[0]) + static_cast<double>(room.max[0])) * 0.5, (static_cast<double>(room.min[1]) + static_cast<double>(room.max[1])) * 0.5, (static_cast<double>(room.min[2]) + static_cast<double>(room.max[2])) * 0.5}, f.walk});
    legs.push_back({{dx, static_cast<double>(door->position[1]), dz}, f.walk});
    legs.push_back({{dx, h, dz}, f.walk});
    // over the ground to 64 m before the teleporter, the rest walked, then through it and the start region's way out
    const double tx = static_cast<double>(in->position[0]), tz = static_cast<double>(in->position[2]);
    const double ax = tx - dx, az = tz - dz, len = std::sqrt(ax * ax + az * az);
    if (len > 64) legs.push_back({{tx - ax / len * 64, h, tz - az / len * 64}, f.speed});
    legs.push_back({{tx, h, tz}, f.walk});
    legs.push_back({{static_cast<double>(in->destination[0]), static_cast<double>(in->destination[1]) + h, static_cast<double>(in->destination[2])}, 0});
    legs.push_back({{static_cast<double>(out->position[0]), static_cast<double>(out->position[1]) + h, static_cast<double>(out->position[2])}, f.walk});
    legs.push_back({{static_cast<double>(out->destination[0]), static_cast<double>(out->destination[1]) + h, static_cast<double>(out->destination[2])}, 0});
    using core::json::Value;
    core::json::Array steps;
    const auto key = [&](std::uint64_t frame, const double* p, double yaw) {
        steps.emplace_back(core::json::Object{{"frame", Value(static_cast<std::int64_t>(frame))}, {"camera", Value(core::json::Array{Value(p[0]), Value(p[1]), Value(p[2])})}, {"yaw", Value(yaw)}, {"pitch", Value(f.pitch)}});
    };
    const auto heading = [](double x, double z) { return core::detmath::atan2(-x, -z) * 180.0 / 3.14159265358979323846; };
    double yaw = heading(legs[1].p[0] - legs[0].p[0], legs[1].p[2] - legs[0].p[2]);
    key(1, legs[0].p, yaw);
    std::uint64_t frame = std::max<std::uint64_t>(1, f.settle);
    key(frame, legs[0].p, yaw);
    double length = 0;
    for (std::size_t i = 1; i < legs.size(); ++i) {
        const double* a = legs[i - 1].p;
        const double* b = legs[i].p;
        if (legs[i].speed <= 0) {
            key(frame + 1, b, yaw);
            frame += 1 + f.hz;
            key(frame, b, yaw);
            continue;
        }
        const double vx = b[0] - a[0], vy = b[1] - a[1], vz = b[2] - a[2];
        const double l = std::sqrt(vx * vx + vy * vy + vz * vz);
        if (l <= 0) continue;
        if (vx * vx + vz * vz > 1e-6) {
            double next = heading(vx, vz);
            while (next - yaw > 180) next -= 360;
            while (next - yaw < -180) next += 360;
            yaw = next;
        }
        const auto frames = core::saturate_cast<std::uint64_t>(std::ceil(l / (legs[i].speed / f.hz)));
        for (std::uint64_t k = f.hz; k < frames; k += f.hz) {
            const double t = static_cast<double>(k) / static_cast<double>(frames);
            const double p[3] = {a[0] + vx * t, a[1] + vy * t, a[2] + vz * t};
            key(frame + k, p, yaw);
        }
        frame += frames;
        key(frame, b, yaw);
        length += l;
    }
    frame += f.settle;
    key(frame, legs.back().p, yaw);
    steps.emplace_back(core::json::Object{{"frame", Value(static_cast<std::int64_t>(frame + 1))}, {"quit", Value(true)}});
    if (!platform::write_text(f.out, core::json::write(Value(std::move(steps))) + "\n")) { std::printf("cannot write %s\n", f.out.c_str()); return 1; }
    std::printf("route %s: %.0f m walked and moved, %llu frames at %u Hz: from cell %s through the door into %s, through the teleporter in %s into %s and out to %s\n", f.out.c_str(), length,
                static_cast<unsigned long long>(frame + 1), f.hz, std::string(w.name(cell)).c_str(), std::string(w.name(interior)).c_str(), std::string(w.name(in->from)).c_str(),
                std::string(w.name(in->to)).c_str(), std::string(w.name(out->to)).c_str());
    return 0;
}

// A camera flight over the densest chunks: held at its start for --settle frames, then at --speed along straight legs, one key a second.
int route(const Flags& f) {
    if (f.positional.empty() || f.out.empty() || f.speed <= 0 || f.walk <= 0 || f.hz == 0 || f.dense == 0) {
        std::printf("usage: jage streaming route <index.jageworld> --out <flight.json> [--speed M/S] [--height M] [--pitch DEG] [--hz N] [--dense N] [--settle FRAMES] [--portals [--walk M/S]]\n");
        return 2;
    }
    WorldIndex w;
    std::string error;
    if (!WorldIndex::read(f.positional[0], w, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (f.portals) return route_portals(f, w);
    const GridLookup& g = w.grid();
    std::vector<std::uint32_t> order;
    for (std::uint32_t c = 0; c < w.chunk_count(); ++c) if ((w.record(c).flags & (flags::kAbsent | flags::kFailed)) == 0) order.push_back(c);
    if (order.empty()) { std::printf("the world has no chunk\n"); return 1; }
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return w.record(a).entities != w.record(b).entities ? w.record(a).entities > w.record(b).entities : a < b; });
    order.resize(std::min<std::size_t>(order.size(), f.dense));
    const auto centre = [&](std::int32_t x, std::int32_t z) { return std::pair<double, double>{g.origin_x + (x + 0.5) * g.cell, g.origin_z + (z + 0.5) * g.cell}; };
    std::vector<std::uint32_t> legs{order.front()};
    std::vector<bool> taken(order.size(), false);
    taken[0] = true;
    for (std::size_t n = 1; n < order.size(); ++n) {
        const ChunkRecord& at = w.record(legs.back());
        std::size_t best = 0;
        std::int64_t best_d = -1;
        for (std::size_t i = 0; i < order.size(); ++i) {
            if (taken[i]) continue;
            const ChunkRecord& r = w.record(order[i]);
            const std::int64_t dx = static_cast<std::int64_t>(r.x) - at.x, dz = static_cast<std::int64_t>(r.z) - at.z;
            if (best_d < 0 || dx * dx + dz * dz < best_d) { best_d = dx * dx + dz * dz; best = i; }
        }
        taken[best] = true;
        legs.push_back(order[best]);
    }
    std::vector<std::pair<double, double>> points;
    for (const std::uint32_t c : legs) points.push_back(centre(w.record(c).x, w.record(c).z));
    // three cells before the first and after the last, inside the grid
    const auto beyond = [&](std::pair<double, double> from, std::pair<double, double> towards) {
        double dx = from.first - towards.first, dz = from.second - towards.second;
        const double len = std::sqrt(dx * dx + dz * dz);
        if (len <= 0) { dx = -1; dz = 0; } else { dx /= len; dz /= len; }
        const double lo_x = g.origin_x + 0.5 * g.cell, hi_x = g.origin_x + (g.nx - 0.5) * g.cell, lo_z = g.origin_z + 0.5 * g.cell, hi_z = g.origin_z + (g.nz - 0.5) * g.cell;
        return std::pair<double, double>{std::clamp(from.first + dx * 3 * g.cell, lo_x, hi_x), std::clamp(from.second + dz * 3 * g.cell, lo_z, hi_z)};
    };
    points.insert(points.begin(), beyond(points.front(), points.size() > 1 ? points[1] : std::pair<double, double>{points.front().first + 1, points.front().second}));
    points.push_back(beyond(points.back(), points[points.size() - 2]));
    using core::json::Value;
    core::json::Array steps;
    const auto key = [&](std::uint64_t frame, double x, double z, double yaw) {
        core::json::Object o{{"frame", Value(static_cast<std::int64_t>(frame))}, {"camera", Value(core::json::Array{Value(x), Value(f.height), Value(z)})}, {"yaw", Value(yaw)}, {"pitch", Value(f.pitch)}};
        steps.emplace_back(std::move(o));
    };
    const auto heading = [](double dx, double dz) { return core::detmath::atan2(-dx, -dz) * 180.0 / 3.14159265358979323846; };  // the camera looks along -z
    double yaw = heading(points[1].first - points[0].first, points[1].second - points[0].second);
    key(1, points[0].first, points[0].second, yaw);
    std::uint64_t frame = std::max<std::uint64_t>(1, f.settle);
    key(frame, points[0].first, points[0].second, yaw);
    const double step = f.speed / f.hz;
    double length = 0;
    for (std::size_t i = 1; i < points.size(); ++i) {
        const double dx = points[i].first - points[i - 1].first, dz = points[i].second - points[i - 1].second;
        const double len = std::sqrt(dx * dx + dz * dz);
        if (len <= 0) continue;
        double next = heading(dx, dz);
        while (next - yaw > 180) next -= 360;
        while (next - yaw < -180) next += 360;
        yaw = next;
        const auto frames = core::saturate_cast<std::uint64_t>(std::ceil(len / step));
        for (std::uint64_t k = f.hz; k < frames; k += f.hz) {
            const double t = static_cast<double>(k) / static_cast<double>(frames);
            key(frame + k, points[i - 1].first + dx * t, points[i - 1].second + dz * t, yaw);
        }
        frame += frames;
        key(frame, points[i].first, points[i].second, yaw);
        length += len;
    }
    steps.emplace_back(core::json::Object{{"frame", Value(static_cast<std::int64_t>(frame + 1))}, {"quit", Value(true)}});
    const std::string text = core::json::write(Value(std::move(steps))) + "\n";
    if (!platform::write_text(f.out, text)) { std::printf("cannot write %s\n", f.out.c_str()); return 1; }
    std::printf("route %s: %.0f m at %.1f m/s and %.0f m height, %llu frames at %u Hz (flight from frame %u), over", f.out.c_str(), length, f.speed, f.height,
                static_cast<unsigned long long>(frame + 1), f.hz, std::max<std::uint32_t>(1, f.settle));
    for (const std::uint32_t c : legs) std::printf(" %.*s (%u)", static_cast<int>(w.name(c).size()), w.name(c).data(), w.record(c).entities);
    std::printf("\n");
    return 0;
}

int cmd_streaming(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("streaming")).c_str(), stdout); return 2; }
    const Flags f = parse_flags(args);
    if (!f.ok) { std::printf("bad arguments for streaming %.*s\n", static_cast<int>(args[0].size()), args[0].data()); return 2; }
    if (args[0] == "index") return build(f, true);
    if (args[0] == "validate") return build(f, false);
    if (args[0] == "info") return info(f);
    if (args[0] == "cell") return cell(f);
    if (args[0] == "walk") return walk(f);
    if (args[0] == "package") return package(f);
    if (args[0] == "soak") return soak(f);
    if (args[0] == "pack") return pack(f);
    if (args[0] == "convert") return convert(f);
    if (args[0] == "route") return route(f);
    std::printf("unknown streaming subcommand %.*s\n", static_cast<int>(args[0].size()), args[0].data());
    return 2;
}

// a 4 x 4 world of the generator in a temp folder
bool probe_world(const char* tag, platform::ScopedTempDir& dir) {
    dir = platform::ScopedTempDir(std::string("streaming-") + tag);
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.cell = 64;
    spec.entities = scene::Distribution{3, 20, 40, 40, 160};
    spec.colliders = scene::Distribution{1, 5, 10, 10, 40};
    spec.far_reaching = 1;
    spec.outliers = 1;
    scene::WorldReport report;
    std::string error;
    if (!scene::generate_synthetic_world(dir.path(), spec, report, error)) { core::emit(core::Severity::Error, "streaming", "the probe world: " + error); return false; }
    return true;
}

// streaming/index: one world indexed on one and on three workers gives the same bytes, and every cell border finds its cell
bool probe_index() {
    platform::ScopedTempDir temp("streaming-index", false);
    if (!probe_world("index", temp)) return false;
    const std::string& folder = temp.path();
    scene::Project project;
    std::string error;
    BuildResult one, three;
    BuildOptions o1, o3;
    o1.workers = 1;
    o3.workers = 3;
    bool ok = project.open(folder, error) && build_world_index(project, "world", o1, one, error) && build_world_index(project, "world", o3, three, error);
    WorldIndex w;
    ok = ok && one.bytes == three.bytes && one.entities == 160 && one.errors() == 0 && one.outliers == 1 && WorldIndex::parse(one.bytes, w, error);
    ok = ok && w.chunk_count() == 16 && w.portal_count() == 24;
    for (std::int32_t i = 0; ok && i < 4; ++i)
        ok = w.cell_of(64.0 * i, 64.0 * i) == static_cast<std::uint32_t>(i * 4 + i) && w.cell_of(std::nextafter(64.0 * (i + 1), 0.0), 0.0) == static_cast<std::uint32_t>(i);
    ok = ok && w.cell_of(256.0, 0.0) == kNoChunk && w.cell_of(-0.001, 0.0) == kNoChunk;
    if (!ok) core::emit(core::Severity::Error, "streaming", "streaming/index: " + (error.empty() ? std::string("the index differs between worker counts or a border cell is wrong") : error));
    return ok;
}

// streaming/references: a reference into another chunk is one error naming both chunks, one into the always-loaded set none
bool probe_references() {
    platform::ScopedTempDir temp("streaming-references", false);
    if (!probe_world("references", temp)) return false;
    const std::string& folder = temp.path();
    scene::Project project;
    std::string error;
    bool ok = project.open(folder, error);
    scene::Document a, b, always;
    std::vector<scene::Issue> issues;
    ok = ok && project.load_document("world/000_000", a, issues, error) && project.load_document("world/001_000", b, issues, error) && project.load_document("world", always, issues, error);
    if (ok) {
        const scene::Entity* target = b.find(b.roots().front());
        const scene::Entity* anchor = always.find(always.roots().front());
        scene::Entity& e = a.create("linked", {});
        e.components["Transform"] = core::json::Value(core::json::Object{{"position", core::json::Value(core::json::Array{core::json::Value(1.0), core::json::Value(0.0), core::json::Value(1.0)})}});
        scene::Entity& f = a.create("anchored", {});
        f.components["Transform"] = e.components["Transform"];
        e.components["FollowCamera"] = core::json::Value(core::json::Object{{"target", core::json::Value(scene::stable_ref_text(target->stable))}});
        f.components["FollowCamera"] = core::json::Value(core::json::Object{{"target", core::json::Value(scene::stable_ref_text(anchor->stable))}});
        ok = a.save();
    }
    BuildResult r;
    BuildOptions o;
    o.workers = 2;
    ok = ok && build_world_index(project, "world", o, r, error);
    std::size_t cross = 0;
    for (const BuildIssue& i : r.issues) if (i.error && i.issue.message.find("from chunk 000_000") != std::string::npos && i.issue.message.find("in chunk 001_000") != std::string::npos) ++cross;
    ok = ok && cross == 1 && r.errors() == 1;
    if (!ok) core::emit(core::Severity::Error, "streaming", "streaming/references: " + (error.empty() ? "expected one cross-chunk error, got " + std::to_string(r.errors()) + " errors" : error));
    return ok;
}

// streaming/package: a chunk with a stateful entity, static colliders and terrain bakes to the same bytes twice, decodes, commits, restores its block
bool probe_package() {
    platform::ScopedTempDir temp("streaming-package");
    const std::string& folder = temp.path();
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = scene::Distribution{20, 20, 20, 20, 61};
    spec.colliders = scene::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 17;
    scene::WorldReport report;
    std::string error;
    scene::Project project;
    bool ok = scene::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error);
    std::string dir;
    ok = ok && project.scene_path("world/001_000", "", dir, error);
    const schema::Type* body = schema::find_type("RigidBody");
    std::uint64_t moving = 0;
    if (ok && body != nullptr) {
        scene::Document doc;
        std::vector<scene::Issue> issues;
        ok = project.load_document("world/001_000", doc, issues, error);
        scene::Entity* e = ok ? doc.find(doc.roots().front()) : nullptr;
        if (e != nullptr) { e->components["RigidBody"] = schema::to_json(*body, body->defaults); moving = e->stable; }
        ok = ok && doc.save();
    }
    scene::WorldGrid grid;
    grid.cell = 64;
    grid.count_x = grid.count_z = 2;
    std::vector<std::uint8_t> a, b;
    PackageStats stats;
    std::vector<scene::Issue> issues;
    ok = ok && bake_server_chunk(project, dir, grid, 1, 0, a, stats, issues) && bake_server_chunk(project, dir, grid, 1, 0, b, stats, issues) && a == b;
    ServerPackage p;
    ok = ok && decode_server_package(a, p, error);
    ok = ok && p.header.samples == 17 && p.heights.empty() && !p.shapes.empty() && p.header.rows + p.header.statics + p.header.dropped == report.entities[1] && p.statics_head.origin[0] == 64.0;
    for (const StaticRecord& r : p.statics) ok = ok && p.find(r.stable) != nullptr && p.find(r.stable)->kind == static_cast<std::uint32_t>(StableKind::Static);
    ecs::World world;
    std::vector<ecs::Entity> rows;
    ok = ok && commit_server_package(world, p, rows, error) && rows.size() == p.header.rows;
    physics::PreparedBlock block;
    bool restored = false;
    ok = ok && prepare_package_block(p, 1, block, restored, error) && restored && block.bodies() == (p.header.statics != 0 ? 2u : 1u);
    if (ok && moving != 0) {
        const StableEntry* m = p.find(moving);
        ok = m != nullptr && m->kind == static_cast<std::uint32_t>(StableKind::Row) && world.get_read<ecs::StableId>(rows[m->index]) != nullptr && world.get_read<ecs::StableId>(rows[m->index])->value == moving;
    }
    if (!ok) core::emit(core::Severity::Error, "streaming", "streaming/package: " + (!error.empty() ? error : !issues.empty() ? issues.front().text() : std::string("the package's bytes, counts or commit differ from the chunk")));
    return ok;
}

// streaming/convert: a 4 x 4 world written as one scene with its terrain converts back into 16 chunks with 16 tiles, validates and
// instantiates to the scene's content hash
bool probe_convert() {
    platform::ScopedTempDir temp("streaming-convert");
    const std::string& folder = temp.path();
    physics::link_physics_components();
    scene::WorldSpec spec;
    spec.layout = scene::WorldLayout::Scene;
    spec.name = "flat";
    spec.count_x = spec.count_z = 4;
    spec.cell = 64;
    spec.entities = scene::Distribution{3, 20, 40, 40, 160};
    spec.colliders = scene::Distribution{1, 5, 10, 10, 40};
    spec.far_reaching = 1;
    spec.outliers = 1;
    spec.terrain = 9;
    spec.holes = 1;
    scene::WorldReport report;
    scene::Project project;
    std::string error;
    ConvertOptions o;
    o.scenes = {"flat"};
    o.world = "world";
    o.cell = 64;
    o.grid_set = true;
    o.count_x = o.count_z = 4;
    o.grid_heights_set = true;
    o.quantum = 1.0 / 1024.0;
    o.verify = true;
    ConvertResult r;
    bool ok = scene::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error) && convert_to_world(project, o, r, error);
    ok = ok && r.index.errors() == 0 && r.units == 16 && r.tiles == 16 && r.outliers == 1 && r.entities == 161 && r.source_hash == r.world_hash && r.terrain_checked != 0 && r.terrain_wrong == 0 && r.index.terrain.terrain;
    if (!ok) core::emit(core::Severity::Error, "streaming", "streaming/convert: " + (!error.empty() ? error : std::string("the converted world differs: ") + std::to_string(r.units) + " units, " + std::to_string(r.tiles) + " tiles, " + std::to_string(r.index.errors()) + " errors, hashes " + (r.source_hash == r.world_hash ? "equal" : "different")));
    return ok;
}

// streaming/portals: two interiors and a start region over a 4 x 4 world; the doors, the teleporters, the walk through them, a soak
// into them with reads delayed or not giving the same transitions
bool probe_portals() {
    platform::ScopedTempDir temp("streaming-portals");
    const std::string& folder = temp.path();
    physics::link_physics_components();
    link_streaming_components();
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.cell = 128;
    spec.entities = scene::Distribution{3, 20, 40, 40, 160};
    spec.colliders = scene::Distribution{1, 5, 10, 10, 40};
    spec.interiors = 2;
    spec.interior_entities = 6;
    spec.start_region = "start";
    spec.teleporters = 1;
    scene::WorldReport report;
    scene::Project project;
    std::string error;
    MemoryWorld world;
    bool ok = scene::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error) && bake_memory_world(project, "world", world, error);
    const WorldIndex& w = world.parsed;
    ok = ok && w.chunk_count() == 19 && w.terrain_edge_count() == 24 && w.portals().size() == 4 && w.kind() == IndexKind::Graph;
    WalkScratch scratch;
    std::vector<Reach> reached;
    if (ok) {
        // from the hatch interior's cell the interior is one hop away; from the start region its way out is one hop
        Place at;
        at.chunk = report.interior_cells[0];
        w.walk(at, 1, scratch, reached);
        ok = std::any_of(reached.begin(), reached.end(), [&](const Reach& r) { return r.chunk == w.find("interior-000") && r.hops == 1; });
        at.chunk = w.find("start");
        w.walk(at, 1, scratch, reached);
        ok = ok && std::any_of(reached.begin(), reached.end(), [&](const Reach& r) { return r.chunk == report.start_exit && r.hops == 1; });
    }
    if (!jobs::started()) jobs::start();
    SoakResult runs[2];
    for (int i = 0; ok && i < 2; ++i) {
        SoakOptions o;
        o.sources = 4;
        o.moving = true;
        o.ticks = 600;
        o.paced = false;
        o.teleport_ticks = 100;
        o.read_delay_ns = i == 0 ? 0 : 2'000'000;
        o.profile.lead_ticks = 10;
        o.source.linger_s = 1;
        ok = run_soak(w, world.reader(), o, runs[i], error);
    }
    ok = ok && runs[0].sequence == runs[1].sequence && runs[0].world_hash == runs[1].world_hash && runs[0].interior_visits > 0 && runs[0].portal_arrivals_active == runs[0].portal_arrivals;
    if (!ok && error.empty()) error = "the graph, the walk through its portals or the soak into them is not as built (sequences " + std::string(runs[0].sequence == runs[1].sequence ? "equal" : "differ") + ")";
    if (!ok) core::emit(core::Severity::Error, "streaming", "streaming/portals: " + error);
    return ok;
}

// streaming/client: a chunk drawing two (mesh, material) pairs bakes the same twice: two batches, four asset ids, its ten colliders
// as statics, rows owned by the chunk; a ring of one cell cannot hold a 600 m interest
bool probe_client() {
    std::string error;
    bool ok = !client_ring_covers_interest(1, 512, 600, 0, error) && client_ring_covers_interest(2, 512, 600, 0, error) && !client_ring_covers_interest(1, 512, 104, 1, error);
    error.clear();
    // the server profile has no renderer: the ring rule is its part
    if (schema::find_type("MeshRenderer") == nullptr) return ok;
    platform::ScopedTempDir temp("streaming-client");
    const std::string& folder = temp.path();
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = scene::Distribution{20, 20, 20, 20, 61};
    spec.colliders = scene::Distribution{10, 10, 10, 10, 31};
    scene::WorldReport report;
    scene::Project project;
    ok = ok && scene::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error);
    const std::uint32_t k = static_cast<std::uint32_t>(std::find(report.entities.begin(), report.entities.end(), 20u) - report.entities.begin());
    scene::WorldGrid grid;
    grid.cell = 64;
    grid.count_x = grid.count_z = 2;
    const std::string chunk_name = "world/" + grid.key_of(k % 2, k / 2);
    std::string dir;
    ok = ok && project.scene_path(chunk_name, "", dir, error);
    std::vector<scene::Issue> issues;
    if (ok) {
        scene::Document doc;
        ok = project.load_document(chunk_name, doc, issues, error);
        std::uint32_t i = 0;
        for (const scene::LocalId id : doc.all()) {
            char mesh[17], material[17];
            std::snprintf(mesh, sizeof mesh, "%016llx", static_cast<unsigned long long>(0x1000 + i % 2));
            std::snprintf(material, sizeof material, "%016llx", static_cast<unsigned long long>(0x2000 + i % 2));
            ++i;
            doc.find(id)->components["MeshRenderer"] = core::json::Value(core::json::Object{{"mesh", core::json::Value(std::string(mesh))}, {"material", core::json::Value(std::string(material))}});
        }
        ok = ok && doc.save();
    }
    std::vector<std::uint8_t> a, b;
    ClientStats stats;
    ok = ok && bake_client_chunk(project, dir, grid, k % 2, k / 2, a, stats, issues) && bake_client_chunk(project, dir, grid, k % 2, k / 2, b, stats, issues) && a == b;
    ClientPackage p;
    ok = ok && decode_client_package(a, p, error);
    const std::uint64_t want[] = {0x1000, 0x1001, 0x2000, 0x2001};
    ok = ok && p.header.rows == 20 && p.header.batched == 20 && p.assets.size() == 4 && std::equal(p.assets.begin(), p.assets.end(), std::begin(want));
    ok = ok && stats.statics == 10 && !p.statics.empty();
    ecs::World world;
    std::vector<ecs::Entity> rows;
    ok = ok && commit_client_package(world, p, rows, error) && rows.size() == 20;
    std::vector<std::uint64_t> batches;
    for (const ecs::Entity r : rows) {
        const ecs::Archetype* at = world.archetype_of(r);
        if (at == nullptr) { ok = false; continue; }
        for (const ecs::SharedValue& v : at->shared()) if (v.type == kRenderBatchKey) batches.push_back(v.value);
        const scene::SceneOwner* owner = world.get_read<scene::SceneOwner>(r);
        ok = ok && owner != nullptr && owner->scene == scene::chunk_owner(k);
    }
    std::sort(batches.begin(), batches.end());
    ok = ok && batches.size() == 20 && std::unique(batches.begin(), batches.end()) - batches.begin() == 2;
    if (!ok) core::emit(core::Severity::Error, "streaming", "streaming/client: " + (!error.empty() ? error : !issues.empty() ? issues.front().text() : std::string("the client package's bytes, batches, assets or commit differ from the chunk")));
    return ok;
}

// streaming/residency: three walking and teleporting sources over a 4 x 4 world; reads delayed or not, the same transitions and world
bool probe_residency() {
    platform::ScopedTempDir temp("streaming-residency", false);
    if (!probe_world("residency", temp)) return false;
    const std::string& folder = temp.path();
    physics::link_physics_components();
    link_streaming_components();
    scene::Project project;
    std::string error;
    MemoryWorld world;
    bool ok = project.open(folder, error) && bake_memory_world(project, "world", world, error);
    if (!jobs::started()) jobs::start();
    SoakResult runs[2];
    for (int i = 0; ok && i < 2; ++i) {
        SoakOptions o;
        o.sources = 3;
        o.moving = true;
        o.ticks = 300;
        o.paced = false;
        o.teleport_ticks = 100;
        o.read_delay_ns = i == 0 ? 0 : 2'000'000;
        o.profile.lead_ticks = 10;
        o.source.linger_s = 1;
        o.source.activate_radius = 0;
        o.source.load_radius = 1;
        ok = run_soak(world.parsed, world.reader(), o, runs[i], error);
    }
    ok = ok && runs[0].sequence == runs[1].sequence && runs[0].world_hash == runs[1].world_hash && runs[0].counters.activations > 0 && runs[0].counters.deactivations > 0 &&
         runs[1].counters.late > 0 && runs[0].health == Health::Ok;
    if (!ok && error.empty())
        error = "sequences " + std::string(runs[0].sequence == runs[1].sequence ? "equal" : "differ") + ", worlds " + (runs[0].world_hash == runs[1].world_hash ? "equal" : "differ") + ", " +
                std::to_string(runs[0].counters.activations) + " activations, " + std::to_string(runs[0].counters.deactivations) + " deactivations, " + std::to_string(runs[1].counters.late) +
                " late with slow reads (the transitions must be equal, and some activated, deactivated and late)";
    if (!ok) core::emit(core::Severity::Error, "streaming", "streaming/residency: " + error);
    return ok;
}

}  // namespace
}  // namespace jage::streaming

JAGE_COMMAND("streaming", "streaming", "index a streamed world, print the index or its JSON twin, validate the chunks' references and portals, find the chunk of a position, walk the portal graph, list a chunk's server or client package, pack a world's packages for a project run, convert scenes into a world by position, write a camera flight over its densest chunks or a walk through its portals and soak the residency of a server build",
             "index <project> <world> [--out <file>] [--workers N] [--clean] | validate <project> <world> [--workers N] | info <index.jageworld> [--json] [--chunk <name>] | "
             "cell <index.jageworld> <x> <z> [--radius N] | walk <index.jageworld> <x> <y> <z> [--radius N] [--json] | package <project> <world> <chunk> [--target client|server] [--json] | package <file.jagechunk> [--json] | "
             "pack <project> <world> [--target client|server] [--workers N] | "
             "convert <project> <scene>... --out <world> [--cell <m>] [--origin <x,z> --count <nx,nz>] [--key <pattern>] [--layer <layer>=<scene>]... [--base-layer <name>] [--terrain-fill <m>] [--terrain-grid <base,quantum>] [--workers N] [--replace] [--verify] [--report <file.json>] [--json] | route <index.jageworld> --out <flight.json> [--speed M/S] [--height M] [--pitch DEG] [--hz N] [--dense N] [--settle FRAMES] [--portals [--walk M/S]] | "
             "soak <build> <world> [--sources M] [--moving] [--ticks T] [--frame-times <csv>] [--sequence-hash] [--toggle <layer>=<state>@<tick>]... [--workers N] [--unpaced] [--read-delay-ms D] [--seed S] [--json]", &jage::streaming::cmd_streaming, None,
             {.values = "workers chunk radius target cell origin count key layer base-layer terrain-fill terrain-grid speed height pitch hz dense settle walk sources ticks "
                          "toggle read-delay-ms seed",
              .paths = "out report frame-times",
              .flags = "clean json replace verify portals moving sequence-hash unpaced"});
JAGE_TEST_SCENE_PROBE("index", "streaming", &jage::streaming::probe_index);
JAGE_TEST_SCENE_PROBE("references", "streaming", &jage::streaming::probe_references);
JAGE_TEST_SCENE_PROBE("package", "streaming", &jage::streaming::probe_package);
JAGE_TEST_SCENE_PROBE("client", "streaming", &jage::streaming::probe_client);
JAGE_TEST_SCENE_PROBE("residency", "streaming", &jage::streaming::probe_residency);
JAGE_TEST_SCENE_PROBE("portals", "streaming", &jage::streaming::probe_portals);
JAGE_TEST_SCENE_PROBE("convert", "streaming", &jage::streaming::probe_convert);
