// Edit-mode tile layer streaming (1,024x256 cells, byte-identical save, Play parity), 2D component handles and view.overlays kinds.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/plane.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "gizmo_batches.hpp"
#include "scene_2d_overlay.hpp"
#include "tile_palette.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace ph = jage::physics;
namespace r = jage::renderer;
namespace sc = jage::scene;

namespace {

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

std::vector<std::uint8_t> solid_png(std::uint32_t w, std::uint32_t h, std::uint8_t red, std::uint8_t grn, std::uint8_t blu) {
    a::Image img;
    img.width = w;
    img.height = h;
    img.pixels.resize(std::size_t{w} * h * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i] = red;
        img.pixels[i + 1] = grn;
        img.pixels[i + 2] = blu;
        img.pixels[i + 3] = 255;
    }
    return a::encode_png(img);
}

bool make_sprite_asset(ed::Session& s, const std::string& root, const std::string& rel, std::uint32_t w, std::uint32_t h, std::uint8_t red, std::uint8_t grn, std::uint8_t blu, double ppu, std::string& out_id) {
    if (!p::create_directories(p::join(root, "assets/sprites"))) return false;
    if (!p::write_file(p::join(root, "assets/" + rel), solid_png(w, h, red, grn, blu))) return false;
    if (!s.run("asset.scan").ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("sprite_mode")}, {"value", j::Value("single")}})).ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(ppu)}})).ok) return false;
    if (!s.run("asset.settings.set", obj({{"path", j::Value(rel)}, {"field", j::Value("filter_mode")}, {"value", j::Value("point")}})).ok) return false;
    if (!s.run("asset.scan").ok) return false;
    const a::AssetId sid = a::find_sprite(*s.assets(), rel);
    out_id = sid.str();
    return sid.valid();
}

std::string chunk_cells_row_band(char sym, int row_lo, int row_hi, char extra_sym = '.', int extra_u = -1, int extra_v = -1) {
    std::string s(256, '.');
    for (int v = row_lo; v <= row_hi && v < 16; ++v) {
        if (v < 0) continue;
        for (int u = 0; u < 16; ++u) s[static_cast<std::size_t>(v * 16 + u)] = sym;
    }
    if (extra_u >= 0 && extra_u < 16 && extra_v >= 0 && extra_v < 16)
        s[static_cast<std::size_t>(extra_v * 16 + extra_u)] = extra_sym;
    return s;
}

struct SpriteRecord {
    int x_mm = 0, y_mm = 0, z_mm = 0;
    std::uint64_t sprite = 0;
    std::uint32_t sorting_layer = 0;
    std::int32_t order = 0;
    auto operator<=>(const SpriteRecord&) const = default;
};

std::vector<SpriteRecord> collect_tile_sprites(jage::ecs::World& world) {
    std::vector<SpriteRecord> out;
    jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<r::SpriteRenderer>(), jage::ecs::type_id<sc::Transform>()}, {}, {}, {}, false});
    for (const jage::ecs::ChunkView& chunk : q.chunks()) {
        const auto srs = chunk.get_read<r::SpriteRenderer>();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const jage::ecs::Entity e = chunk.entities()[i];
            const jage::ecs::Entity parent = jage::ecs::parent_of(world, e);
            if (!parent.valid() || !world.has<ph::TileResident2D>(parent)) continue;
            const sc::Mat4 wm = sc::world_matrix(world, e);
            SpriteRecord rec;
            rec.x_mm = static_cast<int>(std::llround(static_cast<double>(wm.m[12]) * 1000.0));
            rec.y_mm = static_cast<int>(std::llround(static_cast<double>(wm.m[13]) * 1000.0));
            rec.z_mm = static_cast<int>(std::llround(static_cast<double>(wm.m[14]) * 1000.0));
            rec.sprite = srs[i].sprite.id;
            rec.sorting_layer = srs[i].sorting_layer;
            rec.order = srs[i].order_in_layer;
            out.push_back(rec);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::map<std::string, std::vector<std::uint8_t>> snapshot_dir_files(const std::string& dir) {
    std::map<std::string, std::vector<std::uint8_t>> out;
    std::vector<std::string> stack{""};
    while (!stack.empty()) {
        const std::string rel = stack.back();
        stack.pop_back();
        const std::string full = rel.empty() ? dir : p::join(dir, rel);
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(full, entries)) continue;
        for (const p::FileInfo& e : entries) {
            const std::string child = rel.empty() ? e.name : (rel + "/" + e.name);
            if (e.directory) {
                stack.push_back(child);
            } else {
                std::vector<std::uint8_t> bytes;
                if (p::read_file(p::join(dir, child), bytes)) out[child] = std::move(bytes);
            }
        }
    }
    return out;
}

const j::Value* read_comp_field(const sc::Document& doc, sc::LocalId id, std::string_view type, std::string_view field) {
    const sc::Entity* e = doc.find(id);
    if (e == nullptr) return nullptr;
    const auto it = e->components.find(std::string(type));
    return it != e->components.end() ? it->second.find(field) : nullptr;
}

}  // namespace

// Acceptance 1: a 1,024 by 256 cell tile layer pans and zooms in the flat view with no LoadWait on the frame thread,
// no bodies/scripts/prefab instances created, prefab rules showing their picture, and measured frame time & memory.
JAGE_TEST(scene_2d, large_tile_layer_1024x256_pans_and_zooms_with_no_load_wait) {
    if (!jage::test::require_native_backend("2D edit-mode tile streaming")) return;
    const jage::test::TempDir dir("editor-2d-tiles-large", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "LargeTiles2D", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    app.set_size(1280, 720);
    app.set_dpi(1.0f);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("huge")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);

    std::string tile_sp, prefab_sp;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/tile.png", 16, 16, 70, 160, 90, 16.0, tile_sp));
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/prop.png", 16, 16, 220, 150, 50, 16.0, prefab_sp));

    // Build a 1,024 x 256 cell layer (64 x 16 = 1,024 chunks) plus a sprite rule and a prefab-only rule in one scene batch.
    std::vector<sc::Command> batch;
    const sc::LocalId layer_id = s.active()->doc->next_id();
    const sc::LocalId rule_id{layer_id.value + 1};
    const sc::LocalId prefab_root{layer_id.value + 2};
    const sc::LocalId prefab_child{layer_id.value + 3};
    const sc::LocalId prefab_rule{layer_id.value + 4};
    batch.push_back(sc::cmd_create("BigLayer", {}, 0xFFFFFFFFu, layer_id));
    batch.push_back(sc::cmd_set_component(layer_id, "Transform", obj({{"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}, {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)})}, {"scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)})}})));
    batch.push_back(sc::cmd_set_component(layer_id, "TileLayer2D", obj({{"origin", j::Value(j::Array{j::Value(0.0), j::Value(0.0)})}, {"cell_size", j::Value(1.0)}, {"depth", j::Value(0.0)}, {"radius", j::Value(2)}, {"sorting_layer", j::Value(0)}, {"order", j::Value(0)}})));

    batch.push_back(sc::cmd_create("GroundRule", layer_id, 0xFFFFFFFFu, rule_id));
    batch.push_back(sc::cmd_set_component(rule_id, "TileRule2D", obj({{"symbol", j::Value("#")}, {"mask", j::Value(256)}, {"sprite", j::Value(tile_sp)}, {"solid", j::Value(true)}})));

    // Prefab template entity with child sprite + Body2D (Edit Mode must show its sprite picture without spawning Body2D or prefab copies).
    batch.push_back(sc::cmd_create("CratePrefab", {}, 0xFFFFFFFFu, prefab_root));
    batch.push_back(sc::cmd_set_component(prefab_root, "PrefabTemplate", obj({})));
    batch.push_back(sc::cmd_set_component(prefab_root, "Transform", obj({{"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}, {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)})}, {"scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)})}})));
    batch.push_back(sc::cmd_set_component(prefab_root, "Body2D", obj({})));
    batch.push_back(sc::cmd_create("CrateVisual", prefab_root, 0xFFFFFFFFu, prefab_child));
    batch.push_back(sc::cmd_set_component(prefab_child, "PrefabTemplate", obj({})));
    batch.push_back(sc::cmd_set_component(prefab_child, "Transform", obj({{"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}, {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)})}, {"scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)})}})));
    batch.push_back(sc::cmd_set_component(prefab_child, "SpriteRenderer", obj({{"sprite", j::Value(prefab_sp)}})));

    batch.push_back(sc::cmd_create("PrefabRule", layer_id, 0xFFFFFFFFu, prefab_rule));
    batch.push_back(sc::cmd_set_component(prefab_rule, "TileRule2D", obj({{"symbol", j::Value("P")}, {"mask", j::Value(256)}, {"prefab", j::Value(prefab_root.str())}, {"solid", j::Value(false)}})));

    const std::string ground_cells = chunk_cells_row_band('#', 0, 1, 'P', 4, 3);
    const std::string mid_cells = chunk_cells_row_band('#', 4, 4);
    std::uint32_t next_val = prefab_rule.value + 1;
    for (int cy = 0; cy < 16; ++cy) {
        for (int cx = 0; cx < 64; ++cx) {
            const sc::LocalId cid{next_val++};
            batch.push_back(sc::cmd_create("C_" + std::to_string(cx) + "_" + std::to_string(cy), layer_id, 0xFFFFFFFFu, cid));
            batch.push_back(sc::cmd_set_component(cid, "TileChunk2D", obj({
                {"x", j::Value(cx)},
                {"y", j::Value(cy)},
                {"cells", j::Value(cy == 0 ? ground_cells : mid_cells)},
            })));
        }
    }
    JAGE_CHECK(s.apply(sc::cmd_batch(std::move(batch))).ok);

    // Warm up initial scene open and shader/texture binding before measuring the pan/zoom frames.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(24.0)}, {"y", j::Value(12.0)}, {"ortho_size", j::Value(14.0)}})).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(ed::scene_view(s).render_now(error));

    // Verify Edit Mode dressed tiles around the view: sprite records include both '#' and prefab 'P', with ZERO Body2D/Collider spawned on residents.
    jage::ecs::World* edit_world = ed::edit_mirror(s).world();
    JAGE_CHECK(edit_world != nullptr);
    const std::uint64_t tile_sp_id = a::AssetId::parse(tile_sp).value;
    const std::uint64_t prefab_sp_id = a::AssetId::parse(prefab_sp).value;
    std::size_t ground_count = 0, prefab_pic_count = 0, resident_bodies = 0;
    if (edit_world != nullptr) {
        for (const SpriteRecord& sr : collect_tile_sprites(*edit_world)) {
            if (sr.sprite == tile_sp_id) ++ground_count;
            if (sr.sprite == prefab_sp_id) ++prefab_pic_count;
        }
        jage::ecs::Query rq(*edit_world, jage::ecs::QueryDesc{{jage::ecs::type_id<ph::TileResident2D>()}, {}, {}, {}, false});
        for (const jage::ecs::ChunkView& ch : rq.chunks()) {
            for (std::uint32_t i = 0; i < ch.count; ++i) {
                const jage::ecs::Entity re = ch.entities()[i];
                if (edit_world->has<ph::Body2D>(re) || edit_world->has<ph::RigidBody>(re) || edit_world->has<ph::Collider>(re)) ++resident_bodies;
            }
        }
    }
    JAGE_CHECK(ground_count > 0 && prefab_pic_count > 0 && resident_bodies == 0);

    // Pan and zoom across all 1,024 x 256 cells (including a full-layer overview pose covering all 1,024 blocks)
    // with Scene view actually drawn on a real FrameThread; demand bounded per-frame spawns and zero core::LoadWait.
    const std::uint64_t rss_before = p::resident_bytes();
    jage::core::reset_frame_load_waits();
    double sum_ms = 0.0, max_ms = 0.0, overview_max_ms = 0.0;
    std::uint32_t max_loaded_per_frame = 0, total_loaded = 0, overview_first_pending = 0, min_pose_residents = ~0u;
    int steps = 0;
    {
        const jage::core::FrameThread frame_guard("editor.scene_2d");
        struct Pose { double x, y, ortho; bool full_layer; };
        const Pose poses[] = {
            {64.0, 16.0, 16.0, false},    {180.0, 48.0, 20.0, false},   {320.0, 96.0, 24.0, false},
            {480.0, 128.0, 32.0, false},  {640.0, 160.0, 24.0, false},  {800.0, 200.0, 18.0, false},
            {960.0, 224.0, 14.0, false},  {512.0, 128.0, 64.0, false},  {512.0, 128.0, 300.0, true},
            {512.0, 128.0, 12.0, false},  {24.0, 12.0, 14.0, false},
        };
        for (const Pose& po : poses) {
            JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(po.x)}, {"y", j::Value(po.y)}, {"ortho_size", j::Value(po.ortho)}})).ok);
            std::uint32_t pose_max_res = 0;
            for (int f = 0; f < 4; ++f) {
                const std::int64_t t0 = p::monotonic_ns();
                JAGE_CHECK(app.frame(0.016f));
                JAGE_CHECK(ed::scene_view(s).render_now(error, false));
                const double ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
                const ph::TileStats& st = ed::scene_view(s).edit_tile_stats();
                sum_ms += ms;
                max_ms = std::max(max_ms, ms);
                if (po.full_layer) {
                    overview_max_ms = std::max(overview_max_ms, ms);
                    if (f == 0) overview_first_pending = st.pending;
                }
                max_loaded_per_frame = std::max(max_loaded_per_frame, st.loaded);
                total_loaded += st.loaded;
                pose_max_res = std::max(pose_max_res, st.resident);
                ++steps;
            }
            min_pose_residents = std::min(min_pose_residents, pose_max_res);
        }
    }
    const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
    const std::uint64_t rss_after = p::resident_bytes();
    const double mean_ms = steps > 0 ? sum_ms / static_cast<double>(steps) : 0.0;
    const double rss_after_mb = static_cast<double>(rss_after) / (1024.0 * 1024.0);
    const double rss_delta_mb = rss_after > rss_before ? static_cast<double>(rss_after - rss_before) / (1024.0 * 1024.0) : 0.0;
    std::printf("    1024x256 edit tiles DRAWN (%d rendered frames, 11 poses incl. full-layer): mean=%.2f ms max=%.2f ms overview_max=%.2f ms max_loaded/frame=%u total_loaded=%u overview_first_pending=%u min_pose_res=%u rss=%.1f MiB (+%.1f MiB) load_waits=%llu\n",
                steps, mean_ms, max_ms, overview_max_ms, max_loaded_per_frame, total_loaded, overview_first_pending, min_pose_residents, rss_after_mb, rss_delta_mb, static_cast<unsigned long long>(waits.count));
    for (const std::string& cause : waits.causes) std::printf("    LoadWait cause: %s\n", cause.c_str());
    JAGE_CHECK(waits.count == 0);
    JAGE_CHECK(total_loaded > 0);
    JAGE_CHECK(max_loaded_per_frame <= 8);
    JAGE_CHECK(overview_first_pending > 0);
    JAGE_CHECK(min_pose_residents > 0);
    s.shutdown();
}

// Acceptance 2: opening, viewing (with Edit Mode tiles, lights, occluders, camera, colliders) and saving leaves scene files byte-for-byte identical.
JAGE_TEST(scene_2d, opening_viewing_and_saving_scene_keeps_files_byte_for_byte_identical) {
    if (!jage::test::require_native_backend("2D byte-identical scene save")) return;
    const jage::test::TempDir dir("editor-2d-byte-save", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "ByteSave2D", error));

    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("level")}, {"camera_and_light", j::Value(false)}})).ok);
        std::string sp_id;
        JAGE_CHECK(make_sprite_asset(s, root, "sprites/block.png", 16, 16, 100, 180, 120, 16.0, sp_id));

        const ed::CommandResult tl = s.run("object.create", obj({{"kind", j::Value("tile-layer")}, {"name", j::Value("Tiles")}}));
        JAGE_CHECK(tl.ok);
        const std::string tl_id = tl.value.find("created")->as_string();
        const ed::CommandResult r1 = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("Rule")}, {"parent", j::Value(tl_id)}}));
        JAGE_CHECK(r1.ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(r1.value.find("created")->as_string())}, {"type", j::Value("TileRule2D")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(r1.value.find("created")->as_string())}, {"type", j::Value("TileRule2D")}, {"field", j::Value("symbol")}, {"value", j::Value("#")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(r1.value.find("created")->as_string())}, {"type", j::Value("TileRule2D")}, {"field", j::Value("mask")}, {"value", j::Value(256)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(r1.value.find("created")->as_string())}, {"type", j::Value("TileRule2D")}, {"field", j::Value("sprite")}, {"value", j::Value(sp_id)}})).ok);
        const ed::CommandResult c1 = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("Chunk00")}, {"parent", j::Value(tl_id)}}));
        JAGE_CHECK(c1.ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(c1.value.find("created")->as_string())}, {"type", j::Value("TileChunk2D")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(c1.value.find("created")->as_string())}, {"type", j::Value("TileChunk2D")}, {"field", j::Value("cells")}, {"value", j::Value(chunk_cells_row_band('#', 0, 2))}})).ok);

        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}})).ok);
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("point-light-2d")}, {"name", j::Value("Lamp")}})).ok);
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("shadow-outline")}, {"name", j::Value("Wall")}})).ok);
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("box-body-2d")}, {"name", j::Value("Platform")}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }

    const std::string scene_dir = p::join(root, "scenes/level");
    const auto before = snapshot_dir_files(scene_dir);
    JAGE_CHECK(!before.empty());

    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(s.open_scene("level", error) != nullptr);
        JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(8.0)}, {"y", j::Value(8.0)}, {"ortho_size", j::Value(10.0)}})).ok);
        JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(200)}})).ok);
        JAGE_CHECK(ed::edit_mirror(s).world() != nullptr && !collect_tile_sprites(*ed::edit_mirror(s).world()).empty());
        // Pan away and back, toggle overlays, then save without modifying any authored entity.
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(200.0)}, {"y", j::Value(200.0)}})).ok);
        JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(200)}})).ok);
        JAGE_CHECK(s.run("view.overlays", obj({{"kind", j::Value("tiles")}, {"on", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(200)}})).ok);
        JAGE_CHECK(s.run("view.overlays", obj({{"kind", j::Value("tiles")}, {"on", j::Value(true)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }

    const auto after = snapshot_dir_files(scene_dir);
    JAGE_CHECK(before.size() == after.size());
    bool identical = before.size() == after.size();
    for (const auto& [name, bytes] : before) {
        const auto it = after.find(name);
        if (it == after.end() || it->second != bytes) {
            std::printf("    scene file changed: %s\n", name.c_str());
            identical = false;
        }
    }
    JAGE_CHECK(identical);
}

// Acceptance 3: Play Mode shows the exact same tiles at the exact same places as the edited view (sprite record comparison).
JAGE_TEST(scene_2d, play_mode_shows_same_tiles_at_same_places_as_edit_mode) {
    if (!jage::test::require_native_backend("2D edit vs play tile parity")) return;
    const jage::test::TempDir dir("editor-2d-edit-play-tiles", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "TileParity2D", error));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("parity")}, {"camera_and_light", j::Value(false)}})).ok);

    std::string edge_sp, fill_sp, accent_sp;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/edge.png", 16, 16, 60, 170, 80, 16.0, edge_sp));
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/fill.png", 16, 16, 110, 85, 60, 16.0, fill_sp));
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/accent.png", 16, 16, 220, 180, 50, 16.0, accent_sp));

    // Create a 2x2 chunk tile layer with default + auto-tile mask rules and a Camera2D.
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("MainCam2D")}, {"position", j::Value(j::Array{j::Value(16.0), j::Value(16.0), j::Value(5.0)})}})).ok);
    const ed::CommandResult tl = s.run("object.create", obj({{"kind", j::Value("tile-layer")}, {"name", j::Value("Terrain")}}));
    JAGE_CHECK(tl.ok);
    const std::string tl_id = tl.value.find("created")->as_string();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("origin")}, {"value", j::Value(j::Array{j::Value(-2.0), j::Value(1.5)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("center")}, {"value", j::Value(j::Array{j::Value(14.0), j::Value(17.5)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("cell_size")}, {"value", j::Value(1.0)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("radius")}, {"value", j::Value(2)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("sorting_layer")}, {"value", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(tl_id)}, {"type", j::Value("TileLayer2D")}, {"field", j::Value("order")}, {"value", j::Value(4)}})).ok);

    const auto add_rule = [&](const char* name, const char* sym, int mask, const std::string& sp, bool solid) {
        const ed::CommandResult rr = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value(name)}, {"parent", j::Value(tl_id)}}));
        JAGE_CHECK(rr.ok);
        const std::string rid = rr.value.find("created")->as_string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}, {"field", j::Value("symbol")}, {"value", j::Value(sym)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}, {"field", j::Value("mask")}, {"value", j::Value(mask)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}, {"field", j::Value("sprite")}, {"value", j::Value(sp)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(rid)}, {"type", j::Value("TileRule2D")}, {"field", j::Value("solid")}, {"value", j::Value(solid)}})).ok);
    };
    add_rule("EdgeRule", "#", 256, edge_sp, true);
    add_rule("FillRule", "#", 255, fill_sp, true);
    add_rule("AccentRule", "X", 256, accent_sp, false);

    const std::string cells_a = chunk_cells_row_band('#', 0, 3, 'X', 7, 5);
    const std::string cells_b = chunk_cells_row_band('#', 0, 3, 'X', 2, 6);
    for (int cy = 0; cy < 2; ++cy) {
        for (int cx = 0; cx < 2; ++cx) {
            const ed::CommandResult cr = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("Chunk_" + std::to_string(cx) + "_" + std::to_string(cy))}, {"parent", j::Value(tl_id)}}));
            JAGE_CHECK(cr.ok);
            const std::string cid = cr.value.find("created")->as_string();
            JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(cid)}, {"type", j::Value("TileChunk2D")}})).ok);
            JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cid)}, {"type", j::Value("TileChunk2D")}, {"field", j::Value("x")}, {"value", j::Value(cx)}})).ok);
            JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cid)}, {"type", j::Value("TileChunk2D")}, {"field", j::Value("y")}, {"value", j::Value(cy)}})).ok);
            JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cid)}, {"type", j::Value("TileChunk2D")}, {"field", j::Value("cells")}, {"value", j::Value(((cx + cy) & 1) == 0 ? cells_a : cells_b)}})).ok);
        }
    }

    // Render in Edit Mode covering all 4 chunks [(-2, 1.5) .. (30, 33.5)].
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(14.0)}, {"y", j::Value(17.5)}, {"ortho_size", j::Value(24.0)}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(640)}, {"height", j::Value(480)}})).ok);
    JAGE_CHECK(ed::edit_mirror(s).world() != nullptr);
    const std::vector<SpriteRecord> edit_records = ed::edit_mirror(s).world() != nullptr ? collect_tile_sprites(*ed::edit_mirror(s).world()) : std::vector<SpriteRecord>{};

    // Start Play Mode, step so TileStreamer dresses the exact same 4 chunks, and collect Play sprite records.
    JAGE_CHECK(s.run("play.start").ok && s.playing());
    JAGE_CHECK(s.run("play.step").ok);
    JAGE_CHECK(s.world() != nullptr);
    const std::vector<SpriteRecord> play_records = s.world() != nullptr ? collect_tile_sprites(*s.world()) : std::vector<SpriteRecord>{};
    JAGE_CHECK(s.run("play.stop").ok);

    std::printf("    edit vs play tile sprite records: edit=%zu play=%zu\n", edit_records.size(), play_records.size());
    JAGE_CHECK(edit_records.size() == 260);  // 4 chunks * (4*16 ground + 1 accent) = 260
    JAGE_CHECK(edit_records == play_records);
    s.shutdown();
}

// Acceptance 4: every 2D component handle (Light2D range/direction/cone, Occluder2D a/b, Camera2D frame/offset/margins)
// works by pointer events, Inspector field write, 1-step Undo, CLI and MCP gizmo.drag, and every overlay kind toggles via view.overlays.
JAGE_TEST(scene_2d, all_2d_component_handles_drag_by_events_cli_and_mcp_with_undo_and_overlay_toggles) {
    const jage::test::TempDir dir("editor-2d-handles", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "Handles2D", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    app.set_size(1280, 720);
    app.set_dpi(1.0f);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("handles")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.snap", obj({{"pixel", j::Value(false)}, {"cell", j::Value(false)}, {"neighbour", j::Value(false)}})).ok);

    // 1. Create Spot Light2D, Point Light2D, Directional Light2D, rotated-parent Occluder2D, Camera2D, and XY colliders.
    const ed::CommandResult spot_r = s.run("object.create", obj({{"kind", j::Value("spot-light-2d")}, {"name", j::Value("Spot2D")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(spot_r.ok);
    const sc::LocalId spot_id = sc::LocalId::parse(spot_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(spot_id.str())}, {"type", j::Value("Light2D")}, {"field", j::Value("range")}, {"value", j::Value(4.0)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(spot_id.str())}, {"type", j::Value("Light2D")}, {"field", j::Value("direction")}, {"value", j::Value(j::Array{j::Value(0.0), j::Value(-1.0)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(spot_id.str())}, {"type", j::Value("Light2D")}, {"field", j::Value("cone")}, {"value", j::Value(60.0)}})).ok);

    const ed::CommandResult pt_r = s.run("object.create", obj({{"kind", j::Value("point-light-2d")}, {"name", j::Value("Point2D")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(pt_r.ok);
    const sc::LocalId pt_id = sc::LocalId::parse(pt_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(pt_id.str())}, {"type", j::Value("Light2D")}, {"field", j::Value("range")}, {"value", j::Value(3.0)}})).ok);

    const ed::CommandResult dir_r = s.run("object.create", obj({{"kind", j::Value("directional-light-2d")}, {"name", j::Value("Dir2D")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(dir_r.ok);
    const sc::LocalId dir_id = sc::LocalId::parse(dir_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(dir_id.str())}, {"type", j::Value("Light2D")}, {"field", j::Value("range")}, {"value", j::Value(4.0)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(dir_id.str())}, {"type", j::Value("Light2D")}, {"field", j::Value("direction")}, {"value", j::Value(j::Array{j::Value(0.0), j::Value(-1.0)})}})).ok);

    // Rotated parent (90 deg Z) + Occluder2D to verify local inverse transform on endpoints a and b.
    const ed::CommandResult op_r = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("OccParent")}, {"position", j::Value(j::Array{j::Value(1.0), j::Value(0.5), j::Value(0.0)})}}));
    JAGE_CHECK(op_r.ok);
    const sc::LocalId op_id = sc::LocalId::parse(op_r.value.find("created")->as_string());
    const double s45 = std::sqrt(0.5);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(op_id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")}, {"value", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(s45), j::Value(s45)})}})).ok);
    const ed::CommandResult occ_r = s.run("object.create", obj({{"kind", j::Value("shadow-outline")}, {"name", j::Value("Occ2D")}, {"parent", j::Value(op_id.str())}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(occ_r.ok);
    if (!occ_r.ok) { s.shutdown(); return; }
    const sc::LocalId occ_id = sc::LocalId::parse(occ_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(occ_id.str())}, {"type", j::Value("Occluder2D")}, {"field", j::Value("a")}, {"value", j::Value(j::Array{j::Value(-1.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(occ_id.str())}, {"type", j::Value("Occluder2D")}, {"field", j::Value("b")}, {"value", j::Value(j::Array{j::Value(1.0), j::Value(0.0)})}})).ok);

    // Camera2D with known 160x90 @ 16 PPU (10x5.625 m, hw=5, hh=2.8125), non-zero offset and margins.
    const ed::CommandResult cam_r = s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("Cam2D")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(cam_r.ok);
    const sc::LocalId cam_id = sc::LocalId::parse(cam_r.value.find("created")->as_string());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id.str())}, {"type", j::Value("Camera2D")}, {"field", j::Value("reference_width")}, {"value", j::Value(160)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id.str())}, {"type", j::Value("Camera2D")}, {"field", j::Value("reference_height")}, {"value", j::Value(90)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id.str())}, {"type", j::Value("Camera2D")}, {"field", j::Value("pixels_per_unit")}, {"value", j::Value(16.0)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id.str())}, {"type", j::Value("Camera2D")}, {"field", j::Value("offset")}, {"value", j::Value(j::Array{j::Value(0.5), j::Value(-0.5)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(cam_id.str())}, {"type", j::Value("Camera2D")}, {"field", j::Value("margins")}, {"value", j::Value(j::Array{j::Value(1.5), j::Value(1.5), j::Value(1.0), j::Value(1.0)})}})).ok);

    // XY collider entities (Box with one_way, Circle, Capsule, CharacterMotor) for overlay toggle verification.
    const ed::CommandResult col_r = s.run("object.create", obj({{"kind", j::Value("box-body-2d")}, {"name", j::Value("OneWayPlat")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(-2.0), j::Value(0.0)})}}));
    JAGE_CHECK(col_r.ok);
    if (col_r.ok) JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(col_r.value.find("created")->as_string())}, {"type", j::Value("Body2D")}, {"field", j::Value("one_way")}, {"value", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("circle-body-2d")}, {"name", j::Value("Ball")}, {"position", j::Value(j::Array{j::Value(2.0), j::Value(-1.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("capsule-body-2d")}, {"name", j::Value("Pill")}, {"position", j::Value(j::Array{j::Value(3.0), j::Value(-1.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("character-2d")}, {"name", j::Value("Runner")}, {"position", j::Value(j::Array{j::Value(-2.0), j::Value(-1.0), j::Value(0.0)})}})).ok);

    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"ortho_size", j::Value(8.0)}})).ok);
    JAGE_CHECK(s.run("scene.save").ok);
    JAGE_CHECK(app.frame(0.016f));

    const auto find_canvas = [&]() -> jage::ui::Element* {
        return app.main_window().doc ? app.main_window().doc->root().find("viewport-canvas") : nullptr;
    };
    jage::ui::Element* init_canvas = find_canvas();
    JAGE_CHECK(init_canvas != nullptr && init_canvas->on_pointer);
    const jage::ui::Rect init_cr = init_canvas != nullptr ? init_canvas->box().world : jage::ui::Rect{0, 0, 800, 600};
    JAGE_CHECK(init_cr.width > 100.0f && init_cr.height > 100.0f);

    ed::McpServer mcp(s);

    const auto world_to_canvas = [&](const jage::ui::Rect& cr, float wx, float wy, float& sx, float& sy) {
        const float pt[3] = {wx, wy, 0.0f};
        float depth = 0.0f;
        const bool ok = ed::world_to_view(ed::effective_scene_camera(s, cr.width, cr.height), cr.width, cr.height, pt, sx, sy, depth);
        JAGE_CHECK(ok);
    };

    const auto pointer_drag = [&](const jage::ui::Rect& cr, float x0, float y0, float x1, float y1) {
        const float xm = (x0 + x1) * 0.5f, ym = (y0 + y1) * 0.5f;
        const jage::ui::PointerEventRef evs[4] = {
            {"down", cr.x + x0, cr.y + y0, 1},
            {"move", cr.x + xm, cr.y + ym, 1},
            {"move", cr.x + x1, cr.y + y1, 1},
            {"up", cr.x + x1, cr.y + y1, 1},
        };
        for (const jage::ui::PointerEventRef& ev : evs) {
            jage::ui::Element* c = find_canvas();
            JAGE_CHECK(c != nullptr && c->on_pointer);
            if (c != nullptr && c->on_pointer) c->on_pointer(*c, ev);
        }
    };

    // Exercises one handle via (a) pointer down/move/move/up + 1-step Undo, and (b) MCP gizmo.drag + 1-step Undo.
    const auto exercise_handle = [&](sc::LocalId ent_id, const char* comp, const char* field, const char* handle_str,
                                     float start_wx, float start_wy, float end_wx, float end_wy,
                                     auto verify_changed) {
        JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(ent_id.str())})}})).ok);
        JAGE_CHECK(app.frame(0.016f));
        jage::ui::Element* canvas = find_canvas();
        JAGE_CHECK(canvas != nullptr && canvas->on_pointer);
        const jage::ui::Rect cr = canvas != nullptr ? canvas->box().world : jage::ui::Rect{0, 0, 800, 600};
        const j::Value* orig_v = read_comp_field(*s.active()->doc, ent_id, comp, field);
        JAGE_CHECK(orig_v != nullptr);
        const std::string orig_text = orig_v != nullptr ? j::write_line(*orig_v) : std::string();

        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
        world_to_canvas(cr, start_wx, start_wy, x0, y0);
        world_to_canvas(cr, end_wx, end_wy, x1, y1);

        // Verify gizmo.pick finds the exact handle at its screen position.
        const ed::CommandResult pk = s.run("gizmo.pick", obj({{"x", j::Value(static_cast<double>(x0))}, {"y", j::Value(static_cast<double>(y0))}, {"width", j::Value(static_cast<double>(cr.width))}, {"height", j::Value(static_cast<double>(cr.height))}}));
        const std::string picked = pk.ok && pk.value.find("handle") != nullptr ? pk.value.find("handle")->as_string() : std::string();
        if (picked != handle_str) std::printf("    pick mismatch for %s: got '%s'\n", handle_str, picked.c_str());
        JAGE_CHECK(picked == handle_str);

        // (a) Pointer drag events + verify field + 1-step Undo.
        const std::size_t undo_before = s.active()->undo->undo_count();
        pointer_drag(cr, x0, y0, x1, y1);
        const j::Value* after_ptr = read_comp_field(*s.active()->doc, ent_id, comp, field);
        JAGE_CHECK(after_ptr != nullptr && verify_changed(*after_ptr));
        JAGE_CHECK(s.active()->undo->undo_count() == undo_before + 1);
        JAGE_CHECK(s.run("edit.undo").ok);
        const j::Value* after_undo = read_comp_field(*s.active()->doc, ent_id, comp, field);
        JAGE_CHECK(after_undo != nullptr && j::write_line(*after_undo) == orig_text);

        // (b) MCP gizmo.drag + verify field + 1-step Undo.
        char req[512];
        std::snprintf(req, sizeof req,
                      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"gizmo.drag","arguments":{"x0":%.3f,"y0":%.3f,"x":%.3f,"y":%.3f,"handle":"%s","width":%.3f,"height":%.3f}}})",
                      static_cast<double>(x0), static_cast<double>(y0), static_cast<double>(x1), static_cast<double>(y1),
                      handle_str, static_cast<double>(cr.width), static_cast<double>(cr.height));
        const std::string mcp_res = mcp.handle(req);
        JAGE_CHECK(mcp_res.find("\"isError\":true") == std::string::npos);
        const j::Value* after_mcp = read_comp_field(*s.active()->doc, ent_id, comp, field);
        JAGE_CHECK(after_mcp != nullptr && verify_changed(*after_mcp));
        JAGE_CHECK(s.run("edit.undo").ok);
        const j::Value* after_mcp_undo = read_comp_field(*s.active()->doc, ent_id, comp, field);
        JAGE_CHECK(after_mcp_undo != nullptr && j::write_line(*after_mcp_undo) == orig_text);
    };

    // Light2D: Point range, Spot range / direction / cone+ / cone-, Directional range / direction.
    exercise_handle(pt_id, "Light2D", "range", "light2d-range", 3.0f, 0.0f, 5.5f, 0.0f,
                    [](const j::Value& v) { return v.is_number() && std::fabs(v.as_double() - 5.5) < 0.1; });
    exercise_handle(spot_id, "Light2D", "range", "light2d-range", 0.0f, -4.0f, 0.0f, -6.5f,
                    [](const j::Value& v) { return v.is_number() && std::fabs(v.as_double() - 6.5) < 0.1; });
    exercise_handle(spot_id, "Light2D", "direction", "light2d-direction", 0.0f, -2.2f, 2.2f, 0.0f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 2 && std::fabs(v.as_array()[0].as_double() - 1.0) < 0.05 && std::fabs(v.as_array()[1].as_double()) < 0.05; });
    // Spot cone 60 deg -> half = 30 deg -> +/- handle at (+/- 4*sin(30), -4*cos(30)) = (+/- 2.0, -3.464); drag to (+/- 4*sin(45), -4*cos(45)) -> 90 deg.
    exercise_handle(spot_id, "Light2D", "cone", "light2d-cone+", 2.0f, -3.4641f, 2.8284f, -2.8284f,
                    [](const j::Value& v) { return v.is_number() && std::fabs(v.as_double() - 90.0) < 1.5; });
    exercise_handle(spot_id, "Light2D", "cone", "light2d-cone-", -2.0f, -3.4641f, -2.8284f, -2.8284f,
                    [](const j::Value& v) { return v.is_number() && std::fabs(v.as_double() - 90.0) < 1.5; });
    exercise_handle(dir_id, "Light2D", "range", "light2d-range", 0.0f, -4.0f, 0.0f, -6.0f,
                    [](const j::Value& v) { return v.is_number() && std::fabs(v.as_double() - 6.0) < 0.1; });
    exercise_handle(dir_id, "Light2D", "direction", "light2d-direction", 0.0f, -2.2f, 2.2f, 0.0f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 2 && std::fabs(v.as_array()[0].as_double() - 1.0) < 0.05; });

    // Occluder2D under 90-deg Z-rotated parent at (1.0, 0.5): local a=(-1,0) -> world (1.0, -0.5), local b=(1,0) -> world (1.0, 1.5).
    // Dragging world A to (2.0, -1.5) -> local (-2.0, -1.0); dragging world B to (0.0, 2.5) -> local (2.0, 1.0).
    exercise_handle(occ_id, "Occluder2D", "a", "occluder2d-a", 1.0f, -0.5f, 2.0f, -1.5f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 2 && std::fabs(v.as_array()[0].as_double() + 2.0) < 0.1 && std::fabs(v.as_array()[1].as_double() + 1.0) < 0.1; });
    exercise_handle(occ_id, "Occluder2D", "b", "occluder2d-b", 1.0f, 1.5f, 0.0f, 2.5f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 2 && std::fabs(v.as_array()[0].as_double() - 2.0) < 0.1 && std::fabs(v.as_array()[1].as_double() - 1.0) < 0.1; });

    // Camera2D: frame left/right/bottom/top, offset, margins left/right/bottom/top.
    exercise_handle(cam_id, "Camera2D", "reference_width", "camera2d-frame-left", -5.0f, 0.0f, -6.0f, 0.0f,
                    [](const j::Value& v) { return v.is_number() && std::abs(std::llround(v.as_double()) - 192) <= 2; });
    exercise_handle(cam_id, "Camera2D", "reference_width", "camera2d-frame-right", 5.0f, 0.0f, 6.0f, 0.0f,
                    [](const j::Value& v) { return v.is_number() && std::abs(std::llround(v.as_double()) - 192) <= 2; });
    exercise_handle(cam_id, "Camera2D", "reference_height", "camera2d-frame-bottom", 0.0f, -2.8125f, 0.0f, -3.8125f,
                    [](const j::Value& v) { return v.is_number() && std::abs(std::llround(v.as_double()) - 122) <= 2; });
    exercise_handle(cam_id, "Camera2D", "reference_height", "camera2d-frame-top", 0.0f, 2.8125f, 0.0f, 3.8125f,
                    [](const j::Value& v) { return v.is_number() && std::abs(std::llround(v.as_double()) - 122) <= 2; });
    exercise_handle(cam_id, "Camera2D", "offset", "camera2d-offset", 0.5f, -0.5f, 1.5f, 0.5f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 2 && std::fabs(v.as_array()[0].as_double() - 1.5) < 0.1 && std::fabs(v.as_array()[1].as_double() - 0.5) < 0.1; });
    exercise_handle(cam_id, "Camera2D", "margins", "camera2d-margin-left", -1.5f, 0.0f, -2.5f, 0.0f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 4 && std::fabs(v.as_array()[0].as_double() - 2.5) < 0.1; });
    exercise_handle(cam_id, "Camera2D", "margins", "camera2d-margin-right", 1.5f, 0.0f, 2.5f, 0.0f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 4 && std::fabs(v.as_array()[1].as_double() - 2.5) < 0.1; });
    exercise_handle(cam_id, "Camera2D", "margins", "camera2d-margin-bottom", 0.0f, -1.0f, 0.0f, -2.0f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 4 && std::fabs(v.as_array()[2].as_double() - 2.0) < 0.1; });
    exercise_handle(cam_id, "Camera2D", "margins", "camera2d-margin-top", 0.0f, 1.0f, 0.0f, 2.0f,
                    [](const j::Value& v) { return v.type() == j::Type::Array && v.as_array().size() == 4 && std::fabs(v.as_array()[3].as_double() - 2.0) < 0.1; });

    // Every overlay kind toggles cleanly via view.overlays (session, MCP, CLI) and flows through gizmo_batches.
    JAGE_CHECK(s.run("selection.clear").ok);
    const jage::ui::Rect vrect{0.0f, 0.0f, 800.0f, 600.0f};
    const auto count_2d_lines = [&]() {
        const ed::GizmoBatches& gb = ed::collect_gizmos(s, vrect.width, vrect.height);
        std::size_t n = 0;
        for (const ed::GizmoBatch* b : gb.drawn) {
            for (const ed::GizmoPrimitive& p : b->primitives) {
                const std::string_view ty = b->instances[p.row].type;
                if (ty == "Light2D" || ty == "Occluder2D" || ty == "Camera2D" || ty == "Collider" || ty == "CharacterMotor") ++n;
            }
        }
        return n;
    };
    jage::ui::DrawList dl_all;
    std::vector<ed::PlacedLabel> labels_all;
    ed::paint_gizmo_batches(s, dl_all, vrect, false, labels_all);
    JAGE_CHECK(dl_all.draw_count() > 0 && count_2d_lines() > 0);
    for (const char* kind : {"lights_2d", "occluders_2d", "camera_2d", "colliders_2d", "tiles"}) {
        const std::string off_mcp = mcp.handle(std::string(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"view.overlays","arguments":{"kind":")") + kind + R"(","on":false}}})");
        JAGE_CHECK(off_mcp.find("\"isError\":true") == std::string::npos);
    }
    JAGE_CHECK(count_2d_lines() == 0);
    for (const char* kind : {"lights_2d", "occluders_2d", "camera_2d", "colliders_2d", "tiles"}) {
        JAGE_CHECK(s.run("view.overlays", obj({{"kind", j::Value(kind)}, {"on", j::Value(true)}})).ok);
    }

    // CLI twin check for gizmo.drag on 2D component handles (Light2D, Occluder2D, Camera2D) and view.overlays kind toggle.
    JAGE_CHECK(s.save_preferences(error));
    p::ProcessResult cli;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "view.overlays", "--project", root, "--scene", "handles", "kind=lights_2d", "on=false"}, cli, 0));
    JAGE_CHECK(cli.stdout_text.find("\"lights_2d\": false") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "view.overlays", "--project", root, "--scene", "handles", "kind=lights_2d", "on=true"}, cli, 0));

    const auto cli_drag = [&](sc::LocalId id, const char* handle_str, float swx, float swy, float ewx, float ewy, std::string_view expect) {
        float px0 = 0.0f, py0 = 0.0f, px1 = 0.0f, py1 = 0.0f, dep = 0.0f;
        const float p0w[3] = {swx, swy, 0.0f}, p1w[3] = {ewx, ewy, 0.0f};
        JAGE_CHECK(ed::world_to_view(s.camera, 800.0f, 600.0f, p0w, px0, py0, dep) && ed::world_to_view(s.camera, 800.0f, 600.0f, p1w, px1, py1, dep));
        const std::string a_ent = "entity=" + id.str();
        const std::string a_h = std::string("handle=") + handle_str;
        const std::string a_px = "x=" + std::to_string(px0), a_py = "y=" + std::to_string(py0);
        const std::string a_x0 = "x0=" + std::to_string(px0), a_y0 = "y0=" + std::to_string(py0);
        const std::string a_x1 = "x=" + std::to_string(px1), a_y1 = "y=" + std::to_string(py1);
        p::ProcessResult pk_res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{
            "edit", "gizmo.pick", "--project", root, "--scene", "handles",
            a_ent, a_px, a_py, "width=800", "height=600"}, pk_res, 0));
        JAGE_CHECK(pk_res.stdout_text.find(handle_str) != std::string::npos);
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{
            "edit", "gizmo.drag", "--project", root, "--scene", "handles",
            a_ent, a_h, a_x0, a_y0, a_x1, a_y1, "width=800", "height=600"}, res, 0));
        JAGE_CHECK(res.stdout_text.find(expect) != std::string::npos);
    };
    cli_drag(pt_id, "light2d-range", 3.0f, 0.0f, 5.0f, 0.0f, "\"range\": 5");
    cli_drag(occ_id, "occluder2d-a", 1.0f, -0.5f, 2.0f, -1.5f, "\"a\":");
    cli_drag(cam_id, "camera2d-frame-right", 5.0f, 0.0f, 6.0f, 0.0f, "\"reference_width\": 192");
    s.shutdown();
}

// Steady rendered frames leave tile SpriteRenderer column change versions untouched (0 unnecessary writes).
JAGE_TEST(scene_2d, steady_rendered_frame_does_not_write_tile_sprite_columns) {
    if (!jage::test::require_native_backend("2D steady tile sprite columns")) return;
    const jage::test::TempDir dir("editor-2d-steady-cols", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "SteadyCols", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    app.set_size(800, 600);
    app.set_dpi(1.0f);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("steady")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    std::string sp_id;
    JAGE_CHECK(make_sprite_asset(s, root, "sprites/tile.png", 16, 16, 90, 170, 110, 16.0, sp_id));
    const ed::CommandResult tl = s.run("object.create", obj({{"kind", j::Value("tile-layer")}, {"name", j::Value("Ground")}}));
    JAGE_CHECK(tl.ok);
    const std::string tl_id = tl.value.find("created")->as_string();
    const ed::CommandResult r1 = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("R")}, {"parent", j::Value(tl_id)}}));
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(r1.value.find("created")->as_string())}, {"type", j::Value("TileRule2D")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(r1.value.find("created")->as_string())}, {"type", j::Value("TileRule2D")}, {"field", j::Value("symbol")}, {"value", j::Value("#")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(r1.value.find("created")->as_string())}, {"type", j::Value("TileRule2D")}, {"field", j::Value("sprite")}, {"value", j::Value(sp_id)}})).ok);
    const ed::CommandResult c1 = s.run("object.create", obj({{"kind", j::Value("empty")}, {"name", j::Value("C")}, {"parent", j::Value(tl_id)}}));
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(c1.value.find("created")->as_string())}, {"type", j::Value("TileChunk2D")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(c1.value.find("created")->as_string())}, {"type", j::Value("TileChunk2D")}, {"field", j::Value("cells")}, {"value", j::Value(chunk_cells_row_band('#', 0, 2))}})).ok);

    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(8.0)}, {"y", j::Value(4.0)}, {"ortho_size", j::Value(8.0)}})).ok);
    JAGE_CHECK(ed::scene_view(s).render_now(error));

    jage::ecs::World* world = ed::edit_mirror(s).world();
    JAGE_CHECK(world != nullptr);
    auto sprite_versions = [&]() {
        std::vector<std::uint32_t> vers;
        jage::ecs::Query q(*world, jage::ecs::QueryDesc{{jage::ecs::type_id<r::SpriteRenderer>()}, {}, {}, {}, false});
        for (const jage::ecs::ChunkView& ch : q.chunks()) vers.push_back(ch.change_version(jage::ecs::type_id<r::SpriteRenderer>()));
        return vers;
    };
    const auto before = sprite_versions();
    JAGE_CHECK(!before.empty());

    // Advance world tick and render two steady frames (camera pan inside same block): SpriteRenderer column versions must not move.
    world->advance_tick();
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(8.5)}, {"y", j::Value(4.0)}, {"ortho_size", j::Value(8.0)}})).ok);
    JAGE_CHECK(ed::scene_view(s).render_now(error, false));
    world->advance_tick();
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(9.0)}, {"y", j::Value(4.0)}, {"ortho_size", j::Value(8.0)}})).ok);
    JAGE_CHECK(ed::scene_view(s).render_now(error, false));
    const auto after = sprite_versions();
    JAGE_CHECK(before == after);
    s.shutdown();
}

// 2D overlay caches entity lists per document revision: second paint scans 0 entities in both 3D and 2D scenes.
JAGE_TEST(scene_2d, scene_2d_overlay_caches_entities_and_walks_zero_in_3d_scene) {
    const jage::test::TempDir dir("editor-2d-overlay-cache", false);
    const std::string root = dir.child("proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "OverlayCache", error));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("plain3d")}, {"camera_and_light", j::Value(false)}})).ok);
    std::vector<sc::Command> batch;
    for (int i = 0; i < 200; ++i) batch.push_back(sc::cmd_create("Cube_" + std::to_string(i), {}));
    JAGE_CHECK(s.apply(sc::cmd_batch(std::move(batch))).ok);

    // 3D mode (mode_2d == false): first collect populates empty cache, subsequent calls scan 0 entities and emit 0 2D primitives.
    const jage::ui::Rect vrect{0.0f, 0.0f, 800.0f, 600.0f};
    const auto count_2d_prims = [&]() {
        const ed::GizmoBatches& gb = ed::collect_gizmos(s, vrect.width, vrect.height);
        std::size_t n = 0;
        for (const ed::GizmoBatch* b : gb.drawn) {
            for (const ed::GizmoPrimitive& p : b->primitives) {
                const std::string_view ty = b->instances[p.row].type;
                if (ty == "Light2D" || ty == "Occluder2D" || ty == "Camera2D" || ty == "Collider" || ty == "CharacterMotor") ++n;
            }
        }
        return n;
    };
    JAGE_CHECK(count_2d_prims() == 0);
    JAGE_CHECK(ed::scene_2d_overlay_last_scanned_entities(s) == 200);
    JAGE_CHECK(count_2d_prims() == 0);
    JAGE_CHECK(ed::scene_2d_overlay_last_scanned_entities(s) == 0);
    jage::ui::DrawList dl2;
    ed::paint_scene_2d_overlay(s, dl2, vrect);
    JAGE_CHECK(dl2.draw_count() == 0);

    // 2D mode with 2D components: first collect scans once, second scans 0 and keeps identical draw output.
    JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("point-light-2d")}, {"name", j::Value("L")}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("shadow-outline")}, {"name", j::Value("O")}})).ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"name", j::Value("C")}})).ok);
    jage::ui::DrawList dl3, dl4;
    std::vector<ed::PlacedLabel> l3, l4;
    ed::paint_gizmo_batches(s, dl3, vrect, false, l3);
    JAGE_CHECK(ed::scene_2d_overlay_last_scanned_entities(s) > 0 && dl3.draw_count() > 0);
    ed::paint_gizmo_batches(s, dl4, vrect, false, l4);
    JAGE_CHECK(ed::scene_2d_overlay_last_scanned_entities(s) == 0 && dl4.draw_count() == dl3.draw_count());
    s.shutdown();
}
