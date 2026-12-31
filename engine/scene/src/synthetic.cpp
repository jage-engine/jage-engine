#include "jage/scene/synthetic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {
namespace {

float quarter(std::uint64_t bits, std::uint32_t steps) { return static_cast<float>(bits % steps) * 0.25f; }

// value noise on a 32-sample lattice of the whole world, so neighbouring chunks share their border samples
float lattice(std::int64_t gx, std::int64_t gz, std::uint64_t seed) {
    const std::int64_t key[2] = {gx, gz};
    return static_cast<float>(core::xxh64(key, sizeof key, seed) % 4096) * (64.0f / 4096.0f);
}
float terrain_height(std::int64_t sx, std::int64_t sz, std::uint64_t seed) {
    constexpr std::int64_t kStep = 32;
    const std::int64_t gx = sx / kStep, gz = sz / kStep;
    const float tx = static_cast<float>(sx % kStep) / static_cast<float>(kStep), tz = static_cast<float>(sz % kStep) / static_cast<float>(kStep);
    const float a = lattice(gx, gz, seed), b = lattice(gx + 1, gz, seed), c = lattice(gx, gz + 1, seed), d = lattice(gx + 1, gz + 1, seed);
    const float top = a + (b - a) * tx, bottom = c + (d - c) * tx;
    // on the world's u16 grid of quantum 1/1024 m, as an imported tile's heights are, so its codes give every height back exactly
    return static_cast<float>(std::floor(static_cast<double>(top + (bottom - top) * tz) * 1024.0 + 0.5) / 1024.0);
}

}  // namespace

float synthetic_terrain_height(std::int64_t sx, std::int64_t sz, std::uint64_t seed) { return terrain_height(sx, sz, seed + 2); }
std::uint8_t synthetic_terrain_paint(std::int64_t qx, std::int64_t qz, std::uint64_t seed, std::uint32_t layers) {
    const std::int64_t patch[2] = {qx / 16, qz / 16};
    return static_cast<std::uint8_t>(core::xxh64(patch, sizeof patch, seed + 7) % layers);
}

std::string interior_name(std::uint32_t index) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "interior-%03u", index);
    return buf;
}

std::string synthetic_scene_name(std::uint32_t index) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "chunk-%04u", index);
    return buf;
}

bool generate_synthetic_project(std::string_view folder, const SyntheticSpec& spec, std::string& error) {
    link_builtin_components();
    if (spec.scenes == 0) { error = "a synthetic project needs at least one scene"; return false; }
    if (!Project::create(folder, "synthetic", error)) return false;
    Project project;
    if (!project.open(folder, error)) return false;
    const schema::Type* transform_type = schema::find_type("Transform");
    const schema::Type* enabled_type = schema::find_type("Enabled");
    if (transform_type == nullptr || enabled_type == nullptr) { error = "the built-in components are not registered"; return false; }
    const std::uint32_t side = jage::core::saturate_cast<std::uint32_t>(std::ceil(std::sqrt(static_cast<double>(spec.scenes))));
    std::uint64_t global = 0;
    for (std::uint32_t s = 0; s < spec.scenes; ++s) {
        const std::string name = synthetic_scene_name(s);
        if (!project.add_document(name, "scene", false, false, &error)) return false;
        const std::uint32_t count = spec.objects / spec.scenes + (s < spec.objects % spec.scenes ? 1u : 0u);
        Document doc;
        doc.set_name(name);
        const auto place = [&](Entity& e, std::uint64_t index) {
            const std::uint64_t bits = core::xxh64(&index, sizeof index, spec.seed);
            Transform t;
            t.position = schema::Vec3{static_cast<float>(s % side) * 512.0f + quarter(bits, 2048), quarter(bits >> 20, 256), static_cast<float>(s / side) * 512.0f + quarter(bits >> 40, 2048)};
            e.components["Transform"] = schema::to_json(*transform_type, &t, scene_ref_codec());
            if (index % 16 == 0) { Enabled off; off.value = false; e.components["Enabled"] = schema::to_json(*enabled_type, &off, scene_ref_codec()); }
        };
        std::uint32_t made = 0;
        for (std::uint32_t i = 0; made < count; ++i) {
            const std::uint64_t index = global + made;
            Entity& root = doc.create("object-" + std::to_string(index), {}, {}, core::xxh64(&index, sizeof index, spec.seed + 1) | 1u);
            const LocalId root_id = root.id;
            place(root, index);
            ++made;
            if (i % 5 != 0) continue;
            for (int c = 0; c < 2 && made < count; ++c) {
                const std::uint64_t child_index = global + made;
                Entity& child = doc.create("part-" + std::to_string(child_index), root_id, {}, core::xxh64(&child_index, sizeof child_index, spec.seed + 1) | 1u);
                place(child, child_index);
                ++made;
            }
        }
        global += count;
        std::vector<Issue> issues;
        if (!project.save_document(name, doc, issues, error, false)) return false;
    }
    return project.save(error);
}

std::uint32_t nearest_rank(std::uint32_t percent, std::uint32_t n) noexcept {
    const std::uint64_t r = (static_cast<std::uint64_t>(percent) * n + 99) / 100;
    return r == 0 ? 0 : static_cast<std::uint32_t>(r - 1);
}

bool distribution_counts(const Distribution& d, std::uint32_t n, std::vector<std::uint32_t>& out, std::string& error) {
    out.clear();
    if (n == 0) { error = "no chunks"; return false; }
    const std::uint32_t ranks[5] = {0, nearest_rank(50, n), nearest_rank(90, n), nearest_rank(99, n), n - 1};
    const std::uint64_t values[5] = {1, d.p50, d.p90, d.p99, d.max};
    for (int i = 0; i < 4; ++i) {
        if (values[i] > values[i + 1]) { error = "the quantiles are 1 <= p50 <= p90 <= p99 <= max"; return false; }
        if (ranks[i] == ranks[i + 1] && values[i] != values[i + 1]) { error = "with " + std::to_string(n) + " chunks two quantiles fall on one rank and must be equal"; return false; }
    }
    // 2^24 counts of at most 2^24 keep every product below 2^63
    if (n > (1u << 24) || d.max > (1u << 24)) { error = "at most 16777216 chunks and 16777216 per chunk"; return false; }
    // between two anchors: v0 + (v1 - v0) * t / (L + a * (L - t)), a = shape / 1024, convex for a > 0
    constexpr std::int64_t kScale = 1024;
    const auto value = [&](std::uint32_t r, std::int64_t shape) -> std::uint64_t {
        int s = 0;
        while (s < 3 && r > ranks[s + 1]) ++s;
        const std::int64_t length = static_cast<std::int64_t>(ranks[s + 1]) - ranks[s];
        if (length == 0) return values[s + 1];
        const std::int64_t t = static_cast<std::int64_t>(r) - ranks[s];
        const std::int64_t den = kScale * length + shape * (length - t);
        return values[s] + static_cast<std::uint64_t>(static_cast<std::int64_t>(values[s + 1] - values[s]) * t * kScale / den);
    };
    const auto sum = [&](std::int64_t shape) { std::uint64_t total = 0; for (std::uint32_t r = 0; r < n; ++r) total += value(r, shape); return total; };
    std::int64_t lo = -(kScale - 1), hi = kScale * 1'000'000;
    if (sum(hi) > d.total) { error = "the total is too small for these quantiles"; return false; }
    while (lo < hi) {
        const std::int64_t mid = lo + (hi - lo) / 2;
        if (sum(mid) <= d.total) hi = mid; else lo = mid + 1;
    }
    out.resize(n);
    for (std::uint32_t r = 0; r < n; ++r) out[r] = static_cast<std::uint32_t>(value(r, lo));
    std::uint64_t missing = d.total - sum(lo);
    // the rest one by one onto ranks between the anchors, each staying at or below the anchor above it
    const auto anchor = [&](std::uint32_t r) { for (const std::uint32_t a : ranks) if (a == r) return true; return false; };
    while (missing != 0) {
        std::uint64_t placed = 0;
        for (std::uint32_t r = n; r-- > 0 && missing != 0;) {
            if (anchor(r)) continue;
            int s = 0;
            while (s < 3 && r > ranks[s + 1]) ++s;
            if (out[r] < values[s + 1]) { ++out[r]; --missing; ++placed; }
        }
        if (placed == 0) { error = "the total is too large for these quantiles"; return false; }
    }
    std::sort(out.begin(), out.end());
    return true;
}

namespace {

std::vector<std::uint32_t> permutation(std::uint32_t n, std::uint64_t seed) {
    std::vector<std::uint32_t> p(n);
    std::iota(p.begin(), p.end(), 0u);
    for (std::uint32_t i = n; i-- > 1;) {
        const std::uint64_t at = i;
        std::swap(p[i], p[static_cast<std::uint32_t>(core::xxh64(&at, sizeof at, seed) % (static_cast<std::uint64_t>(i) + 1))]);
    }
    return p;
}

std::string hex16(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

// The boot scene of a world with a render palette: a camera to fly and a sun, so `jage play` draws the streamed chunks.
bool write_flight_scene(Project& project, const WorldSpec& spec, std::string& error) {
    const DocumentEntry* boot = nullptr;
    for (const DocumentEntry& d : project.documents()) if (d.kind == "scene" && d.boot) { boot = &d; break; }
    if (boot == nullptr) { error = "the project has no boot scene"; return false; }
    Document doc;
    std::vector<Issue> issues;
    if (!project.load_document(boot->name, doc, issues, error)) { error = "the boot scene does not load: " + error; return false; }
    using core::json::Value;
    const auto vec = [](std::initializer_list<double> v) { core::json::Array a; for (const double x : v) a.emplace_back(x); return Value(std::move(a)); };
    const double half_x = static_cast<double>(spec.count_x) * spec.cell * 0.5, half_z = static_cast<double>(spec.count_z) * spec.cell * 0.5;
    Entity& camera = doc.create("Flight Camera", {}, {}, core::xxh64("Flight Camera", 13, spec.seed + 6) | (std::uint64_t{1} << 62));
    camera.components["Camera"] = Value(core::json::Object{{"fov", Value(60.0)}, {"near_plane", Value(0.5)}, {"far_plane", Value(2000.0)}, {"priority", Value(-1)}, {"clear_flags", Value(std::string("SolidColor"))},
                                                           {"clear_color", vec({0.36, 0.5, 0.66, 1.0})}, {"main", Value(true)}});
    camera.components["Transform"] = Value(core::json::Object{{"position", vec({half_x, 300.0, half_z})}, {"rotation", vec({-0.17364818, 0.0, 0.0, 0.98480775})}, {"scale", vec({1.0, 1.0, 1.0})}});
    Entity& sun = doc.create("Sun", {}, {}, core::xxh64("Sun", 3, spec.seed + 6) | (std::uint64_t{1} << 62));
    sun.components["Light"] = Value(core::json::Object{{"kind", Value(std::string("Directional"))}, {"color", vec({1.0, 0.96, 0.9, 1.0})}, {"intensity", Value(1.6)}, {"shadows", Value(true)}});
    sun.components["Transform"] = Value(core::json::Object{{"position", vec({0.0, 3.0, 0.0})}, {"rotation", vec({-0.30224451, 0.50161242, 0.192551, 0.78737372})}, {"scale", vec({1.0, 1.0, 1.0})}});
    if (!project.save_document(boot->name, doc, issues, error, false)) return false;
    return true;
}

// The render palette: the models and images copied under assets/streaming/, a Lit material per image copy, seeded manifest ids.
bool write_render_palette(const Project& project, const WorldSpec& spec, WorldReport& report, std::string& error) {
    const platform::ResolvedRoot& root = *project.resolved_root();
    using core::json::Value;
    std::vector<std::string> models, images;
    for (const std::string& f : spec.render) {
        const std::string_view ext = platform::extension(f);
        if (!platform::exists(f)) { error = "render palette file " + f + " does not exist"; return false; }
        if (ext == ".glb") models.push_back(f);
        else if (ext == ".png") images.push_back(f);
        else { error = "render palette file " + f + " is no .glb model and no .png image"; return false; }
    }
    if (models.empty() || images.empty()) { error = "the render palette needs at least one .glb model and one .png image"; return false; }
    if (spec.render_copies == 0 || spec.render_copies > 4096) { error = "--render-copies is 1 to 4096"; return false; }
    std::string dir;
    if (!root.inside("assets/streaming", dir, error)) return false;
    if (!platform::create_directories(dir)) { error = "cannot create " + dir; return false; }
    const auto put = [&](const std::string& name, std::span<const std::uint8_t> data) { std::string file; return root.write_file("assets/streaming/" + name, data, file, error); };
    const auto text_of = [](const std::string& text) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()); };
    core::json::Array entries;
    const auto id_of = [&](std::uint64_t kind, std::uint64_t i) { const std::uint64_t v = (kind << 32) | i; return core::xxh64(&v, sizeof v, spec.seed + 3) | (std::uint64_t{1} << 63); };
    const auto entry = [&](std::uint64_t id, const std::string& path) {
        entries.emplace_back(core::json::Object{{"id", Value(hex16(id))}, {"path", Value(path)}, {"licence", Value(std::string("proprietary"))}, {"settings", Value(core::json::Object{})}});
    };
    std::vector<std::uint8_t> bytes;
    for (std::uint32_t c = 0; c < spec.render_copies; ++c) {
        for (std::size_t m = 0; m < models.size(); ++m) {
            const std::uint64_t i = report.meshes.size();
            const std::string name = "mesh_" + std::to_string(i) + ".glb";
            if (!platform::read_file(models[m], bytes)) { error = "cannot copy " + models[m]; return false; }
            if (!put(name, bytes)) return false;
            report.meshes.push_back(id_of(1, i));
            entry(report.meshes.back(), "streaming/" + name);
        }
        for (std::size_t m = 0; m < images.size(); ++m) {
            const std::uint64_t i = report.materials.size();
            const std::string texture = "texture_" + std::to_string(i) + ".png", material = "material_" + std::to_string(i) + ".material.json";
            if (!platform::read_file(images[m], bytes)) { error = "cannot copy " + images[m]; return false; }
            if (!put(texture, bytes)) return false;
            entry(id_of(2, i), "streaming/" + texture);
            const double tint = 0.55 + 0.45 * static_cast<double>(i % 7) / 6.0;
            const Value mat(core::json::Object{{"format", Value(std::string("jage-material"))}, {"version", Value(1.0)}, {"name", Value("material_" + std::to_string(i))}, {"shader", Value(std::string("Lit"))},
                                               {"properties", Value(core::json::Object{{"_BaseColor", Value(core::json::Array{Value(tint), Value(1.0), Value(1.0 - tint * 0.5), Value(1.0)})}})},
                                               {"textures", Value(core::json::Object{{"_BaseMap", Value("streaming/" + texture)}})}});
            if (!put(material, text_of(core::json::write(mat)))) return false;
            report.materials.push_back(id_of(3, i));
            entry(report.materials.back(), "streaming/" + material);
        }
    }
    const Value manifest(core::json::Object{{"version", Value(1.0)}, {"default_licence", Value(std::string("proprietary"))}, {"entries", Value(std::move(entries))}});
    std::string file;
    if (!root.write_file("assets.manifest.json", text_of(core::json::write(manifest)), file, error)) return false;
    return true;
}

}  // namespace

std::uint32_t render_pairs(std::uint32_t entities, std::uint32_t palette) noexcept { return std::min(palette, 1 + entities / 160); }

bool generate_synthetic_world(std::string_view folder, const WorldSpec& spec, WorldReport& report, std::string& error) {
    link_builtin_components();
    if (spec.count_x == 0 || spec.count_z == 0 || spec.count_x > 4096 || spec.count_z > 4096) { error = "a world is 1 to 4096 cells per axis"; return false; }
    if (spec.cell < 32 || spec.cell > 65'536) { error = "the cell is 32 to 65536 metres"; return false; }
    const std::uint32_t n = spec.count_x * spec.count_z;
    if (static_cast<std::uint64_t>(spec.far_reaching) + spec.outliers > n) { error = "more far-reaching and outlier chunks than chunks"; return false; }
    if (spec.terrain != 0 && (spec.terrain < kMinHeightSamples || spec.terrain > kMaxHeightSamples)) { error = "the terrain is " + std::to_string(kMinHeightSamples) + " to " + std::to_string(kMaxHeightSamples) + " samples per axis"; return false; }
    if ((spec.paint != 0 || spec.holes != 0) && spec.terrain == 0) { error = "paint and holes need a terrain"; return false; }
    if (spec.paint > kMaxTerrainLayers) { error = "the paint is 1 to " + std::to_string(kMaxTerrainLayers) + " layers"; return false; }
    if (spec.holes > n || (spec.holes != 0 && spec.terrain < 7)) { error = "holes need a terrain of 7 samples or more and at most one per chunk"; return false; }
    std::vector<std::uint32_t> entities, colliders;
    if (!distribution_counts(spec.entities, n, entities, error)) { error = "entities: " + error; return false; }
    if (!distribution_counts(spec.colliders, n, colliders, error)) { error = "colliders: " + error; return false; }
    for (std::uint32_t r = 0; r < n; ++r)
        if (colliders[r] > entities[r]) { error = "the collider counts exceed the entity counts at rank " + std::to_string(r); return false; }
    const schema::Type* transform_type = schema::find_type("Transform");
    const schema::Type* collider_type = schema::find_type("Collider");
    if (transform_type == nullptr) { error = "the built-in components are not registered"; return false; }
    if (collider_type == nullptr) { error = "the Collider component is not registered (the physics components are not linked)"; return false; }
    const std::vector<std::uint32_t> ranked = permutation(n, spec.seed ^ 0x9e3779b97f4a7c15ull);
    report = WorldReport{};
    report.entities.assign(n, 0);
    report.colliders.assign(n, 0);
    for (std::uint32_t r = 0; r < n; ++r) { report.entities[ranked[r]] = entities[r]; report.colliders[ranked[r]] = colliders[r]; }
    const std::vector<std::uint32_t> picked = permutation(n, spec.seed ^ 0xc2b2ae3d27d4eb4full);
    report.far_reaching.assign(picked.begin(), picked.begin() + static_cast<std::ptrdiff_t>(spec.far_reaching));
    report.outliers.assign(picked.begin() + static_cast<std::ptrdiff_t>(spec.far_reaching), picked.begin() + static_cast<std::ptrdiff_t>(spec.far_reaching) + static_cast<std::ptrdiff_t>(spec.outliers));
    std::sort(report.far_reaching.begin(), report.far_reaching.end());
    std::sort(report.outliers.begin(), report.outliers.end());
    const bool start = !spec.start_region.empty();
    const bool as_world = spec.layout == WorldLayout::World;
    if (!as_world && (spec.interiors != 0 || start)) { error = "interiors and a start region are graph chunks of a world; the scene layouts write none"; return false; }
    if (spec.layout == WorldLayout::Scene && spec.terrain != 0 && spec.count_x != spec.count_z) { error = "a scene's terrain is square: the scene layout with terrain needs as many cells along x as along z"; return false; }
    if (spec.layout == WorldLayout::Scene && spec.terrain != 0 && static_cast<std::uint64_t>(spec.count_x) * (spec.terrain - 1) + 1 > kMaxHeightSamples) { error = "the scene's terrain would exceed " + std::to_string(kMaxHeightSamples) + " samples per axis; the cells layout writes one tile per cell"; return false; }
    const std::uint32_t teleporters = start ? spec.teleporters : 0;
    if (static_cast<std::uint64_t>(spec.interiors) + teleporters + (start ? 1 : 0) > n) { error = "more interiors and teleporter cells than chunks"; return false; }
    std::uint32_t kx = 0, kz = 0;
    WorldGrid keys;
    keys.count_x = spec.count_x;
    keys.count_z = spec.count_z;
    if (start && (keys.parse_key(spec.start_region, kx, kz) || spec.start_region.find('/') != std::string::npos || spec.start_region.find('@') != std::string::npos || spec.start_region.starts_with("interior-") || spec.start_region[0] == '.')) {
        error = "the start region's name is no directory name of its own: " + spec.start_region;
        return false;
    }

    if (!Project::create(folder, "synthetic-world", error)) return false;
    Project project;
    if (!project.open(folder, error)) return false;
    if (!spec.render.empty() && !write_render_palette(project, spec, report, error)) return false;
    if (project.document(spec.name) != nullptr || spec.name.empty() || spec.name.find('/') != std::string::npos) { error = "the world name is taken or not a directory name: " + spec.name; return false; }
    if (as_world && !project.add_document(spec.name, "world", false, false, &error)) return false;
    if (!as_world && spec.layout == WorldLayout::Scene && !project.add_document(spec.name, "scene", false, false, &error)) return false;
    if (!spec.render.empty() && !write_flight_scene(project, spec, error)) return false;
    WorldGrid grid;
    grid.cell = spec.cell;
    grid.count_x = spec.count_x;
    grid.count_z = spec.count_z;
    grid.origin_x = spec.origin_x;
    grid.origin_z = spec.origin_z;
    const float ox = static_cast<float>(spec.origin_x), oz = static_cast<float>(spec.origin_z);
    std::vector<Issue> issues;
    // a file beside a document, checked below the project when it is written
    const auto write_child = [&](const std::string& doc, std::string_view file, const std::vector<std::uint8_t>& bytes) {
        std::string full;
        return project.scene_path(doc, file, full, error) && platform::write_file(full, bytes);
    };
    // the scene layout: every cell's objects in one scene, its terrain one tile over the whole grid
    Document flat;
    flat.set_name(spec.name);
    std::vector<float> flat_heights;
    std::vector<std::uint8_t> flat_paint, flat_cut;
    const std::uint32_t flat_side = spec.terrain == 0 ? 0 : spec.count_x * (spec.terrain - 1) + 1;
    if (spec.layout == WorldLayout::Scene && spec.terrain != 0) {
        flat_heights.resize(static_cast<std::size_t>(flat_side) * flat_side);
        if (spec.paint != 0) flat_paint.resize(static_cast<std::size_t>(flat_side - 1) * (flat_side - 1));
        flat_cut.assign(static_cast<std::size_t>(flat_side - 1) * (flat_side - 1), 0);
    }
    const auto save_scene = [&](Document& d, const std::string& name) {
        d.set_name(name);
        if (project.document(name) == nullptr && !project.add_document(name, "scene", false, false, &error)) return false;
        return project.save_document(name, d, issues, error, false);
    };
    if (!as_world) {
        const std::uint64_t index = ~std::uint64_t{0};
        Document root_scene;
        Document& host = spec.layout == WorldLayout::Scene ? flat : root_scene;
        Entity& root = host.create("world-root", {}, {}, core::xxh64(&index, sizeof index, spec.seed + 1) | (std::uint64_t{1} << 62));
        Transform t;
        t.position = schema::Vec3{static_cast<float>(spec.origin_x) + static_cast<float>(spec.count_x) * static_cast<float>(spec.cell) * 0.5f, 0.0f, static_cast<float>(spec.origin_z) + static_cast<float>(spec.count_z) * static_cast<float>(spec.cell) * 0.5f};
        root.components["Transform"] = schema::to_json(*transform_type, &t, scene_ref_codec());
        if (spec.layout == WorldLayout::Cells && !save_scene(root_scene, spec.name + "-root")) return false;
    }
    if (as_world) {
        Document w;
        w.set_kind(DocumentKind::World);
        w.set_name(spec.name);
        w.set_grid(grid);
        if (spec.vegetation != 0) w.set_layers({"base", "vegetation"});
        else w.set_layers({"base"});
        if (spec.terrain != 0) {
            // heights of 0 to 64 m on a grid of 1/1024 m
            WorldTerrain t;
            t.set = true;
            t.samples = spec.terrain;
            t.quantum = 1.0 / 1024.0;
            for (std::uint32_t i = 0; i < spec.paint; ++i) { char name[16]; std::snprintf(name, sizeof name, "layer-%03u", i); t.layers.emplace_back(name); }
            w.set_terrain(std::move(t));
        }
        const std::uint64_t index = ~std::uint64_t{0};
        Entity& root = w.create("world-root", {}, {}, core::xxh64(&index, sizeof index, spec.seed + 1) | (std::uint64_t{1} << 62));
        Transform t;
        t.position = schema::Vec3{ox + static_cast<float>(spec.count_x) * static_cast<float>(spec.cell) * 0.5f, 0.0f, oz + static_cast<float>(spec.count_z) * static_cast<float>(spec.cell) * 0.5f};
        root.components["Transform"] = schema::to_json(*transform_type, &t, scene_ref_codec());
        if (!project.save_document(spec.name, w, issues, error, false)) return false;
    }
    const core::json::Value collider_defaults = schema::to_json(*collider_type, collider_type->defaults, scene_ref_codec());
    const auto collider = [&](double sx, double sy, double sz, bool trigger) {
        core::json::Value c = collider_defaults;
        if (core::json::Value* size = c.find("size")) *size = core::json::Value(core::json::Array{core::json::Value(sx), core::json::Value(sy), core::json::Value(sz)});
        if (core::json::Value* tr = c.find("trigger")) *tr = core::json::Value(trigger);
        return c;
    };
    const float cell = static_cast<float>(spec.cell);
    // the graph chunks' places and the portals each grid chunk declares
    std::vector<std::vector<ChunkPortal>> cell_portals(n);
    struct Interior { std::string name; double min[3], max[3]; std::vector<ChunkPortal> portals; };
    std::vector<Interior> graph;
    {
        const std::vector<std::uint32_t> places = permutation(n, spec.seed ^ 0x165667b19e3779f9ull);
        const double half = std::min(static_cast<double>(spec.cell) / 8.0, 64.0);
        const auto centre = [&](std::uint32_t k, double* c) {
            c[0] = spec.origin_x + (static_cast<double>(k % spec.count_x) + 0.5) * spec.cell;
            c[1] = 0.0;
            c[2] = spec.origin_z + (static_cast<double>(k / spec.count_x) + 0.5) * spec.cell;
        };
        const auto square = [](double h, double v) { return std::vector<std::pair<double, double>>{{-h, -v}, {h, -v}, {h, v}, {-h, v}}; };
        for (std::uint32_t i = 0; i < spec.interiors; ++i) {
            const std::uint32_t host = places[i];
            const std::uint32_t hx = host % spec.count_x;
            std::uint32_t door = host;
            if (i % 2 == 1 && hx + 2 < spec.count_x) door = host + 2;
            else if (i % 2 == 1 && hx >= 2) door = host - 2;
            double c[3];
            centre(host, c);
            Interior in{interior_name(i), {c[0] - half, -96.0, c[2] - half}, {c[0] + half, -32.0, c[2] + half}, {}};
            ChunkPortal p;
            p.kind = PortalKind::Door;
            if (door == host) {
                // a hatch in the interior's ceiling, under its own cell
                p.position[0] = c[0]; p.position[1] = -32.0; p.position[2] = c[2];
                p.rotation[0] = std::sqrt(0.5); p.rotation[3] = std::sqrt(0.5);
            } else {
                // a tunnel door in its side wall, entered from a cell two away
                p.position[0] = door > host ? c[0] + half : c[0] - half; p.position[1] = -64.0; p.position[2] = c[2];
                p.rotation[1] = std::sqrt(0.5); p.rotation[3] = std::sqrt(0.5);
            }
            p.aperture = square(2.0, 2.0);
            ChunkPortal back = p;
            p.to = grid.key_of(door % spec.count_x, door / spec.count_x);
            back.to = in.name;
            in.portals.push_back(p);
            cell_portals[door].push_back(back);
            report.interiors.push_back(in.name);
            report.interior_cells.push_back(host);
            report.interior_doors.push_back(door);
            graph.push_back(std::move(in));
        }
        if (start) {
            double c[3];
            centre(spec.count_z / 2 * spec.count_x + spec.count_x / 2, c);
            const double rh = std::min(static_cast<double>(spec.cell) / 4.0, 128.0);
            Interior region{spec.start_region, {c[0] - rh, -400.0, c[2] - rh}, {c[0] + rh, -200.0, c[2] + rh}, {}};
            const double arrive[3] = {c[0], -300.0, c[2]};
            report.teleporter_cells.assign(places.begin() + static_cast<std::ptrdiff_t>(spec.interiors), places.begin() + static_cast<std::ptrdiff_t>(spec.interiors) + static_cast<std::ptrdiff_t>(teleporters));
            std::sort(report.teleporter_cells.begin(), report.teleporter_cells.end());
            for (const std::uint32_t t : report.teleporter_cells) {
                ChunkPortal p;
                p.to = spec.start_region;
                p.kind = PortalKind::Teleporter;
                centre(t, p.position);
                p.aperture = {{-1.0, 0.0}, {1.0, 0.0}, {1.0, 3.0}, {-1.0, 3.0}};
                for (int a = 0; a < 3; ++a) p.destination[a] = arrive[a];
                cell_portals[t].push_back(std::move(p));
            }
            report.start_exit = places[spec.interiors + teleporters];
            ChunkPortal out;
            out.to = grid.key_of(report.start_exit % spec.count_x, report.start_exit / spec.count_x);
            out.kind = PortalKind::Teleporter;
            out.position[0] = c[0] + rh * 0.75; out.position[1] = -300.0; out.position[2] = c[2];
            out.aperture = {{-1.0, 0.0}, {1.0, 0.0}, {1.0, 3.0}, {-1.0, 3.0}};
            centre(report.start_exit, out.destination);
            region.portals.push_back(std::move(out));
            graph.push_back(std::move(region));
        }
    }
    if (spec.holes != 0) {
        const std::vector<std::uint32_t> cut = permutation(n, spec.seed ^ 0x27d4eb2f165667c5ull);
        report.holes.assign(cut.begin(), cut.begin() + static_cast<std::ptrdiff_t>(spec.holes));
        std::sort(report.holes.begin(), report.holes.end());
    }
    const std::uint32_t palette = static_cast<std::uint32_t>(std::min(report.meshes.size(), report.materials.size()));
    if (palette != 0) report.pairs.assign(n, 0);
    std::uint64_t global = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t cx = k % spec.count_x, cz = k / spec.count_x;
        const std::string key = grid.key_of(cx, cz);
        const bool far = std::binary_search(report.far_reaching.begin(), report.far_reaching.end(), k);
        const bool outlier = std::binary_search(report.outliers.begin(), report.outliers.end(), k);
        Document own;
        Document& doc = spec.layout == WorldLayout::Scene ? flat : own;
        if (as_world) {
            doc.set_kind(DocumentKind::Chunk);
            doc.set_name(spec.name + "/" + key);
            if (!cell_portals[k].empty()) doc.set_portals(std::move(cell_portals[k]));
        }
        const std::uint32_t count = report.entities[k], with_collider = report.colliders[k];
        std::uint32_t made = 0;
        // the chunk's share of the palette: a run of meshes and of materials from seeded offsets
        const std::uint32_t pairs = palette == 0 ? 0 : render_pairs(count, palette);
        const std::uint64_t k64 = k;
        const std::uint64_t mesh_at = palette == 0 ? 0 : core::xxh64(&k64, sizeof k64, spec.seed + 4) % report.meshes.size();
        const std::uint64_t material_at = palette == 0 ? 0 : core::xxh64(&k64, sizeof k64, spec.seed + 5) % report.materials.size();
        if (palette != 0) report.pairs[k] = pairs;
        const auto add = [&](std::string_view prefix, LocalId parent, bool root, bool first_root) {
            const std::uint64_t index = global + made;
            const std::uint64_t bits = core::xxh64(&index, sizeof index, spec.seed);
            Entity& e = doc.create(std::string(prefix) + std::to_string(index), parent, {}, core::xxh64(&index, sizeof index, spec.seed + 1) | (std::uint64_t{1} << 62));
            Transform t;
            if (!root) t.position = schema::Vec3{quarter(bits, 64) - 8.0f, quarter(bits >> 20, 64), quarter(bits >> 40, 64) - 8.0f};
            else if (outlier && first_root) t.position = schema::Vec3{ox - 2.0f * cell * static_cast<float>(spec.count_x), 0.0f, oz + (static_cast<float>(cz) + 0.5f) * cell};
            // roots keep 8 m from the cell's edges, so their parts stay inside it
            else t.position = schema::Vec3{ox + static_cast<float>(cx) * cell + 8.0f + quarter(bits, (spec.cell - 16) * 4), quarter(bits >> 20, 256), oz + static_cast<float>(cz) * cell + 8.0f + quarter(bits >> 40, (spec.cell - 16) * 4)};
            e.components["Transform"] = schema::to_json(*transform_type, &t, scene_ref_codec());
            if (pairs != 0) {
                // a prop's mesh comes with its material: a chunk holds `pairs` render batches
                const std::uint64_t pick = (bits >> 24) % pairs;
                const std::uint64_t mesh = report.meshes[(mesh_at + pick) % report.meshes.size()];
                const std::uint64_t material = report.materials[(material_at + pick) % report.materials.size()];
                // static scenery, so `jage hlod bake` merges it into its cells' far-field proxies
                e.components["MeshRenderer"] = core::json::Value(core::json::Object{{"mesh", core::json::Value(hex16(mesh))}, {"material", core::json::Value(hex16(material))}, {"is_static", core::json::Value(true)}});
            }
            if (made < with_collider) {
                // the far-reaching volume: 3200 m wide, past 1024 m beyond the footprint wherever its centre lies in the cell
                if (far && made == 0) e.components["Collider"] = collider(3200.0, 64.0, 3200.0, true);
                else e.components["Collider"] = collider(1.0 + static_cast<double>(bits % 8), 1.0 + static_cast<double>((bits >> 8) % 8), 1.0 + static_cast<double>((bits >> 16) % 8), false);
            }
            ++made;
            return e.id;
        };
        std::uint32_t roots = 0;
        while (made < count) {
            const LocalId root = add("object-", {}, true, roots == 0);
            if (roots++ % 5 != 0) continue;
            if (made < count) (void)add("part-", root, false, false);
            if (made < count) (void)add("part-", root, false, false);
        }
        global += count;
        const std::string chunk_name = spec.layout == WorldLayout::Cells ? spec.name + "-" + key : spec.name + "/" + key;
        if (as_world && !project.save_document(chunk_name, doc, issues, error, false)) return false;
        if (spec.layout == WorldLayout::Cells && !save_scene(doc, spec.name + "-" + key)) return false;
        if (spec.terrain != 0 && spec.layout == WorldLayout::Scene) {
            // the cell's samples and quads into the whole grid's tile; a shared sample is written twice with the same value
            const std::uint32_t m = spec.terrain, q = m - 1;
            const std::int64_t step = static_cast<std::int64_t>(m) - 1;
            for (std::uint32_t z = 0; z < m; ++z)
                for (std::uint32_t x = 0; x < m; ++x)
                    flat_heights[(static_cast<std::size_t>(cz) * q + z) * flat_side + static_cast<std::size_t>(cx) * q + x] = terrain_height(static_cast<std::int64_t>(cx) * step + x, static_cast<std::int64_t>(cz) * step + z, spec.seed + 2);
            const std::size_t fq = flat_side - 1;
            for (std::uint32_t z = 0; z < q; ++z)
                for (std::uint32_t x = 0; x < q; ++x) {
                    const std::size_t d = (static_cast<std::size_t>(cz) * q + z) * fq + static_cast<std::size_t>(cx) * q + x;
                    if (spec.paint != 0) {
                        const std::int64_t patch[2] = {(static_cast<std::int64_t>(cx) * q + x) / 16, (static_cast<std::int64_t>(cz) * q + z) / 16};
                        flat_paint[d] = static_cast<std::uint8_t>(core::xxh64(patch, sizeof patch, spec.seed + 7) % spec.paint);
                    }
                    if (std::binary_search(report.holes.begin(), report.holes.end(), k) && z >= q / 2 - 2 && z < q / 2 + 2 && x >= q / 2 - 3 && x < q / 2 + 3) flat_cut[d] = 1;
                }
        } else if (spec.terrain != 0) {
            const std::uint32_t m = spec.terrain;
            std::vector<float> heights(static_cast<std::size_t>(m) * m);
            const std::int64_t step = static_cast<std::int64_t>(m) - 1;
            for (std::uint32_t z = 0; z < m; ++z)
                for (std::uint32_t x = 0; x < m; ++x) heights[static_cast<std::size_t>(z) * m + x] = terrain_height(static_cast<std::int64_t>(cx) * step + x, static_cast<std::int64_t>(cz) * step + z, spec.seed + 2);
            HeightsHead head;
            head.samples = m;
            head.spacing = static_cast<float>(spec.cell) / static_cast<float>(step);
            head.corner[0] = spec.origin_x + static_cast<double>(cx) * spec.cell;
            head.corner[2] = spec.origin_z + static_cast<double>(cz) * spec.cell;
            // a seeded stable id from 2^62 up, apart from the objects' indices
            const std::uint64_t index = (std::uint64_t{1} << 48) + k;
            head.stable = core::xxh64(&index, sizeof index, spec.seed + 1) | (std::uint64_t{1} << 62);
            const std::vector<std::uint8_t> bytes = heights_bytes(head, heights);
            if (!write_child(chunk_name, kTerrainFile, bytes)) { error = "cannot write the terrain of chunk " + key + ": " + error; return false; }
            const std::uint32_t q = m - 1;
            if (spec.paint != 0) {
                // 16 x 16 quad patches of a seeded layer over the world's quads
                std::vector<std::uint8_t> paint(static_cast<std::size_t>(q) * q);
                for (std::uint32_t z = 0; z < q; ++z)
                    for (std::uint32_t x = 0; x < q; ++x) paint[static_cast<std::size_t>(z) * q + x] = synthetic_terrain_paint(static_cast<std::int64_t>(cx) * q + x, static_cast<std::int64_t>(cz) * q + z, spec.seed, spec.paint);
                if (!write_child(chunk_name, kPaintFile, paint_bytes(q, paint))) { error = "cannot write the paint of chunk " + key + ": " + error; return false; }
            }
            if (std::binary_search(report.holes.begin(), report.holes.end(), k)) {
                std::vector<std::uint8_t> cut(static_cast<std::size_t>(q) * q, 0);
                for (std::uint32_t z = q / 2 - 2; z < q / 2 + 2; ++z)
                    for (std::uint32_t x = q / 2 - 3; x < q / 2 + 3; ++x) cut[static_cast<std::size_t>(z) * q + x] = 1;
                if (!write_child(chunk_name, kHolesFile, holes_bytes(q, cut))) { error = "cannot write the holes of chunk " + key + ": " + error; return false; }
            }
        }
    }
    for (Interior& in : graph) {
        Document doc;
        doc.set_kind(DocumentKind::Chunk);
        doc.set_name(spec.name + "/" + in.name);
        ChunkBounds b;
        b.set = true;
        for (int a = 0; a < 3; ++a) { b.min[a] = in.min[a]; b.max[a] = in.max[a]; }
        doc.set_bounds(b);
        doc.set_portals(std::move(in.portals));
        for (std::uint32_t i = 0; i < spec.interior_entities; ++i) {
            const std::uint64_t index = global + i;
            const std::uint64_t bits = core::xxh64(&index, sizeof index, spec.seed);
            Entity& e = doc.create("object-" + std::to_string(index), {}, {}, core::xxh64(&index, sizeof index, spec.seed + 1) | (std::uint64_t{1} << 62));
            Transform t;
            const auto inside = [&](int a, std::uint64_t r) { return in.min[a] + 4.0 + static_cast<double>(r % 4096) / 4096.0 * (in.max[a] - in.min[a] - 8.0); };
            t.position = schema::Vec3{static_cast<float>(inside(0, bits)), static_cast<float>(inside(1, bits >> 16)), static_cast<float>(inside(2, bits >> 32))};
            e.components["Transform"] = schema::to_json(*transform_type, &t, scene_ref_codec());
            e.components["Collider"] = collider(1.0 + static_cast<double>((bits >> 48) % 4), 1.0 + static_cast<double>((bits >> 52) % 4), 1.0 + static_cast<double>((bits >> 56) % 4), false);
        }
        global += spec.interior_entities;
        if (!project.save_document(spec.name + "/" + in.name, doc, issues, error, false)) return false;
    }
    Document flat_vegetation;
    for (std::uint32_t k = 0; spec.vegetation != 0 && k < spec.count_x * spec.count_z; ++k) {
        const std::uint32_t cx = k % spec.count_x, cz = k / spec.count_x;
        const std::string key = grid.key_of(cx, cz) + "@vegetation";
        Document own;
        Document& doc = spec.layout == WorldLayout::Scene ? flat_vegetation : own;
        if (as_world) {
            doc.set_kind(DocumentKind::Chunk);
            doc.set_name(spec.name + "/" + key);
            doc.set_layer("vegetation");
        }
        for (std::uint32_t i = 0; i < spec.vegetation; ++i) {
            const std::uint64_t index = global + i;
            const std::uint64_t bits = core::xxh64(&index, sizeof index, spec.seed);
            Entity& e = doc.create("tree-" + std::to_string(index), {}, {}, core::xxh64(&index, sizeof index, spec.seed + 1) | (std::uint64_t{1} << 62));
            Transform t;
            const auto inside = [&](double corner, std::uint64_t r) { return corner + 2.0 + static_cast<double>(r % 4096) / 4096.0 * (static_cast<double>(spec.cell) - 4.0); };
            t.position = schema::Vec3{static_cast<float>(inside(spec.origin_x + static_cast<double>(cx) * spec.cell, bits)), 4.0f, static_cast<float>(inside(spec.origin_z + static_cast<double>(cz) * spec.cell, bits >> 16))};
            e.components["Transform"] = schema::to_json(*transform_type, &t, scene_ref_codec());
            e.components["Collider"] = collider(1.0, 8.0, 1.0, false);
        }
        global += spec.vegetation;
        report.vegetation += spec.vegetation;
        if (as_world && !project.save_document(spec.name + "/" + key, doc, issues, error, false)) return false;
        if (spec.layout == WorldLayout::Cells && !save_scene(doc, spec.name + "-vegetation-" + grid.key_of(cx, cz))) return false;
    }
    if (spec.layout == WorldLayout::Scene) {
        if (!save_scene(flat, spec.name)) return false;
        if (spec.vegetation != 0 && !save_scene(flat_vegetation, spec.name + "-vegetation")) return false;
        if (spec.terrain != 0) {
            HeightsHead head;
            head.samples = flat_side;
            head.spacing = static_cast<float>(spec.cell) / static_cast<float>(spec.terrain - 1);
            head.corner[0] = spec.origin_x;
            head.corner[2] = spec.origin_z;
            const std::uint64_t index = std::uint64_t{1} << 48;
            head.stable = core::xxh64(&index, sizeof index, spec.seed + 1) | (std::uint64_t{1} << 62);
            if (!write_child(spec.name, kTerrainFile, heights_bytes(head, flat_heights))) { error = "cannot write the scene's terrain: " + error; return false; }
            if (spec.paint != 0 && !write_child(spec.name, kPaintFile, paint_bytes(flat_side - 1, flat_paint))) { error = "cannot write the scene's paint: " + error; return false; }
            if (spec.holes != 0 && !write_child(spec.name, kHolesFile, holes_bytes(flat_side - 1, flat_cut))) { error = "cannot write the scene's holes: " + error; return false; }
        }
    }
    return project.save(error);
}

}  // namespace jage::scene
