#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#include "jage/animation/components.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/system.hpp"
#include "jage/scripting/host.hpp"
#include "jage/editor/edit_systems.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/geo.hpp"
#include "jage/geo/geo.hpp"
#include "jage/scene/origin.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/work.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/reflection_probe_captures.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/annotate.hpp"
#include "jage/platform/profile_recording.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/weather/weather.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/impostors_beside.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/physics/physics.hpp"
#include "jage/player/chunk_stand_ins.hpp"
#include "jage/player/player.hpp"
#include "jage/player/world_start.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/index.hpp"
#include "../../rhi/tests/pausable_device.hpp"
#include "corridor_live.hpp"
#include "scene_tool.hpp"
#include "script_compile.hpp"
#include "streamed_world.hpp"
#include "terrain_panel.hpp"
#include "jage/terrain/region.hpp"
#include "jage/weather/weather.hpp"
#include "spline_tool.hpp"
#include "terrain_tool.hpp"
#include "terrain_unsaved.hpp"
#include "view_waits.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/paths.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/streamed_world.hpp"
#include "jage/terrain/render.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "device_loss.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/vegetation/vegetation.hpp"
#include "thread_reads.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace a = jage::assets;
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;

namespace {
constexpr std::uint32_t kW = 320, kH = 180;
constexpr float kWf = 320, kHf = 180;

// The longest of the steps it times, by name, with the time its thread had a cpu and the zones the time went to.
struct LongestStep {
    double ms = 0;
    std::vector<std::string> lines;

    template <class F> auto timed(std::string_view what, F&& f) {
        const std::int64_t cpu = p::thread_cpu_ns();
        const jage::core::Nanoseconds began = jage::core::now();
        auto out = f();
        const jage::core::Nanoseconds ended = jage::core::now();
        const std::int64_t busy = p::thread_cpu_ns() - cpu;
        if (const double took = static_cast<double>(ended - began) / 1e6; took > ms) {
            ms = took;
            char line[256];
            std::snprintf(line, sizeof line, "the longest was %.*s: %.1f ms, on a cpu for %.1f of them", static_cast<int>(what.size()), what.data(), took, static_cast<double>(busy) / 1e6);
            lines.assign(1, line);
            for (std::string& zone : zones_between(began, ended)) lines.push_back(std::move(zone));
        }
        return out;
    }
    void print() const { for (const std::string& line : lines) std::printf("    %s\n", line.c_str()); }

private:
    // The twelve zones of this thread with the most time of their own between two moments, that time without their children's.
    static std::vector<std::string> zones_between(jage::core::Nanoseconds began, jage::core::Nanoseconds ended) {
        { const jage::core::ScopedZone mark("the-test-asks", "editor"); }
        const std::span<const jage::core::Zone> all = jage::core::capture().zones;
        std::uint32_t here = ~std::uint32_t{0};
        for (const jage::core::Zone& z : all) if (z.start >= ended && z.name == "the-test-asks") here = z.thread;
        std::vector<jage::core::Zone> mine;
        for (const jage::core::Zone& z : all) if (z.thread == here && z.start >= began && z.end <= ended) mine.push_back(z);
        std::ranges::sort(mine, [](const auto& x, const auto& y) { return std::pair(x.start, x.depth) < std::pair(y.start, y.depth); });
        struct Own { std::int64_t ns = 0; int calls = 0; };
        std::map<std::string, Own> own;
        std::vector<std::pair<std::uint32_t, std::string>> around;  // the zones around the next one, by depth and path
        std::int64_t outside = ended - began;
        for (const jage::core::Zone& z : mine) {
            while (!around.empty() && around.back().first >= z.depth) around.pop_back();
            const std::int64_t took = z.end - z.start;
            (around.empty() ? outside : own[around.back().second].ns) -= took;
            const std::string path = (around.empty() ? std::string() : around.back().second + " > ") + std::string(z.subsystem) + "/" + std::string(z.name);
            own[path].ns += took;
            ++own[path].calls;
            around.emplace_back(z.depth, path);
        }
        std::vector<std::pair<std::string, Own>> sorted(own.begin(), own.end());
        std::ranges::sort(sorted, [](const auto& x, const auto& y) { return x.second.ns > y.second.ns; });
        std::vector<std::string> lines;
        const auto add = [&](std::int64_t ns, int calls, const std::string& name) {
            char figures[64];
            std::snprintf(figures, sizeof figures, "%8.2f ms %5d x ", static_cast<double>(ns) / 1e6, calls);
            lines.push_back(figures + name);
        };
        add(outside, 1, "outside every zone");
        for (const auto& [path, o] : sorted | std::views::take(12)) add(o.ns, o.calls, path);
        if (mine.size() + 1 >= jage::core::kZonesPerThread) lines.push_back("the ring was full: the first zones are missing and count to the ones around them");
        return lines;
    }
};

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value json(const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }

a::MeshData box() {
    a::MeshPrimitive q;
    q.name = "Box";
    const float n[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const auto& f : n) {
        const a::Vec3 nn{f[0], f[1], f[2]};
        const a::Vec3 u = std::fabs(f[1]) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{0, 1, 0};
        const a::Vec3 v{nn.y * u.z - nn.z * u.y, nn.z * u.x - nn.x * u.z, nn.x * u.y - nn.y * u.x};
        const auto base = static_cast<std::uint32_t>(q.positions.size());
        for (const float s : {-1.0f, 1.0f}) for (const float t : {-1.0f, 1.0f}) {
            q.positions.push_back({0.5f * (nn.x + s * u.x + t * v.x), 0.5f * (nn.y + s * u.y + t * v.y), 0.5f * (nn.z + s * u.z + t * v.z)});
            q.normals.push_back(nn);
            q.uv0.push_back({(s + 1) / 2, (t + 1) / 2});
        }
        q.indices.insert(q.indices.end(), {base, base + 3, base + 1, base, base + 2, base + 3});
    }
    q.material = 0;
    q.bounds_min = {-0.5f, -0.5f, -0.5f};
    q.bounds_max = {0.5f, 0.5f, 0.5f};
    a::generate_tangents(q);
    return a::MeshData{"Box", {q}};
}

std::string sub_id(const a::Database& db, const std::string& name) {
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& s : r.subassets) if (s.name == name) return s.id.str();
    return {};
}

// The editing, picking and persistence fixtures turn scene_clipmap off; the teleport acceptance test runs with the product default.
void clipmap_off(const std::string& dir) {
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(dir, error));
    j::Value& settings = project.settings();
    if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
    j::Object renderer;
    renderer.emplace_back("scene_clipmap", j::Value("off"));
    settings.as_object().emplace_back("renderer", j::Value(std::move(renderer)));
    JAGE_CHECK(project.save(error));
}

sc::LocalId id_of(const sc::Document& doc, std::uint64_t stable) {
    for (const sc::LocalId id : doc.all()) if (doc.find(id)->stable == stable) return id;
    return {};
}

// Six cells of 64 m along x, two 4 m boxes in each but the last, converted from the scene "main" into the world "w".
struct WorldFixture {
    std::optional<jage::test::TempDir> dir_owner;
    std::string dir;
    std::vector<std::uint64_t> stables;  // the boxes, two per cell in cell order
};
WorldFixture make_world(const std::string& tag, const std::function<void(sc::Document&, WorldFixture&)>& extra = {}, bool disable_clipmap = true,
                        const std::function<void(sc::Document&, WorldFixture&)>& water = {}) {  // water: the roots of a second layer of that name
    WorldFixture f;
    f.dir_owner.emplace(tag, false);
    f.dir = f.dir_owner->path();
    std::string error;
    JAGE_CHECK(sc::Project::create(f.dir, "World", error));
    if (disable_clipmap) clipmap_off(f.dir);
    a::Model model;
    model.meshes = {box()};
    a::MaterialData m;
    m.name = "Grey";
    m.base_color = {0.6f, 0.6f, 0.6f, 1};
    model.materials = {m};
    JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/models")) && p::write_file(p::join(f.dir, "assets/models/box.glb"), a::save_glb(model)));
    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string mesh = sub_id(db, "mesh:Box"), mat = sub_id(db, "material:Grey");
    JAGE_CHECK(db.save() && !mesh.empty() && !mat.empty());
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    for (int cell = 0; cell < 5; ++cell)
        for (int k = 0; k < 2; ++k) {
            sc::Entity& e = doc.create("Box " + std::to_string(cell) + "." + std::to_string(k), {});
            char buf[200];
            std::snprintf(buf, sizeof buf, R"({"position": [%d.0, 2.0, %d.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})", 64 * cell + 24 + 16 * k, 32);
            e.components["Transform"] = json(buf);
            e.components["MeshRenderer"] = json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + mat + "\"}");
            f.stables.push_back(e.stable);
        }
    if (extra) extra(doc, f);
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    sc::Project project;
    JAGE_CHECK(project.open(f.dir, error));
    jage::streaming::ConvertOptions o;
    if (water) {
        sc::Document sea;
        sea.set_name("sea");
        sea.create("Nest", {}).components = doc.find(id_of(doc, f.stables[2]))->components;
        water(sea, f);
        JAGE_CHECK(project.add_document("sea", "scene") && project.save(error) && sea.save(p::join(f.dir, "scenes/sea"), issues));
        o.layer_scenes = {{"water", "sea"}};
    }
    o.scenes = {"main"};
    o.world = "w";
    o.cell = 64;
    o.grid_set = true;
    o.count_x = 6;
    o.count_z = 1;
    jage::streaming::ConvertResult r;
    JAGE_CHECK(jage::streaming::convert_to_world(project, o, r, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    return f;
}

void add_camera(const std::string& dir, const std::string& rotation, const std::string& world = "world") {
    sc::Document w;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.load(p::join(dir, "scenes/" + world), issues));
    sc::Entity& cam = w.create("Camera", {});
    cam.components["Transform"] = json(R"({"position": [96.0, 60.0, 64.0], "rotation": )" + rotation + R"(, "scale": [1.0, 1.0, 1.0]})");
    cam.components["Camera"] = json("{}");
    JAGE_CHECK(w.save(p::join(dir, "scenes/" + world), issues));
}

// Every file of the world with its SHA-256.
std::map<std::string, std::string> world_files(const std::string& dir) {
    std::map<std::string, std::string> out;
    std::vector<std::string> pending{p::join(dir, "scenes/w")};
    while (!pending.empty()) {
        const std::string at = pending.back();
        pending.pop_back();
        std::vector<p::FileInfo> files;
        (void)p::list_directory(at, files);
        for (const p::FileInfo& fi : files) {
            const std::string path = p::join(at, fi.name);
            if (fi.directory) { pending.push_back(path); continue; }
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(path, bytes));
            out[path.substr(dir.size())] = jage::core::sha256(bytes).hex();
        }
    }
    return out;
}

void look(ed::Session& s, double x, double pitch = -0.7) {
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(x)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(pitch)}, {"fov", j::Value(60.0)}})).ok);
}

// Renders until the view shows the world's state; the deadline is a limit only a hang reaches.
void settle(ed::Session& s, double deadline_seconds = 120.0) {
    ed::SceneView& v = ed::scene_view(s);
    std::string error;
    const jage::test::HangDeadline deadline(deadline_seconds);
    // a window's view that prepares its shaders is not stale and shows nothing, and the frame takes in what ended beside it
    while ((!v.shaders_ready() || v.stale()) && deadline.open()) {
        if (s.in_window()) s.finish_ended_background();
        JAGE_CHECK(v.render_now(error));
        if (v.stale()) { (void)v.hold_world(10.0); std::this_thread::yield(); }
    }
    if (v.stale()) std::printf("    still: %s\n", view_waits(s).c_str());
    JAGE_CHECK(!v.stale());
}

// Renders frames until `done` holds, also when the view has nothing new to show; false when only the deadline ended it.
template <typename Done>
bool frames_until(ed::Session& s, Done&& done, double deadline_seconds = 120.0) {
    ed::SceneView& v = ed::scene_view(s);
    std::string error;
    const jage::test::HangDeadline deadline(deadline_seconds);
    while (!done() && deadline.open()) {
        s.touch("view");
        JAGE_CHECK(v.render_now(error));
        (void)v.hold_world(10.0);
        std::this_thread::yield();
    }
    return done();
}

bool resident(ed::Session& s, const std::string& unit) {
    const ed::CommandResult r = s.run("world.status");
    const j::Value* names = r.value.find("resident");  // absent while a world opens beside the frames
    if (names != nullptr) for (const j::Value& v : names->as_array()) if (v.as_string() == unit) return true;
    return false;
}

ed::CommandResult pick_at(ed::Session& s, float x, float y, float z, const char* mode = "replace") {
    const float w[3] = {x, y, z};
    float sx = 0, sy = 0, depth = 0;
    JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, w, sx, sy, depth));
    return s.run("viewport.pick", obj({{"x", j::Value(std::floor(static_cast<double>(sx)))}, {"y", j::Value(std::floor(static_cast<double>(sy)))}, {"mode", j::Value(mode)},
                                       {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
}

std::uint64_t selected_stable(ed::Session& s) {
    if (s.active() == nullptr || s.selection().size() != 1) return 0;
    const sc::Entity* e = s.active()->doc->find(s.selection().front());
    return e != nullptr ? e->stable : 0;
}

// The box of `stable` selected in its chunk document, which becomes the active one.
void select_stable(ed::Session& s, const std::string& document, std::uint64_t stable) {
    std::string error;
    ed::OpenDocument* d = s.load_scene(document, false, error);
    JAGE_CHECK(d != nullptr);
    if (d == nullptr) return;
    s.set_active(document);
    for (const sc::LocalId id : d->doc->all()) if (d->doc->find(id)->stable == stable) { s.select({id}, id); return; }
    JAGE_CHECK(false);
}

// How many saved chunk documents of the world hold the entity.
int saved_copies(const WorldFixture& f, std::uint64_t stable) {
    int n = 0;
    std::vector<p::FileInfo> chunks;
    (void)p::list_directory(p::join(f.dir, "scenes/w/chunks"), chunks);
    for (const p::FileInfo& c : chunks) {
        sc::Document d;
        std::vector<sc::Issue> issues;
        if (c.directory && d.load(p::join(f.dir, "scenes/w/chunks/" + c.name), issues) && id_of(d, stable).valid()) ++n;
    }
    return n;
}

bool saved_in(const WorldFixture& f, const std::string& key, std::uint64_t stable) {
    sc::Document d;
    std::vector<sc::Issue> issues;
    return d.load(p::join(f.dir, "scenes/w/chunks/" + key), issues) && id_of(d, stable).valid();
}

double x_of(ed::Session& s, const std::string& document, std::uint64_t stable) {
    const ed::OpenDocument* d = s.document(document);
    const sc::LocalId id = d != nullptr ? id_of(*d->doc, stable) : sc::LocalId{};
    if (!id.valid()) return -1e9;
    const j::Value* pos = d->doc->find(id)->components.at("Transform").find("position");
    return pos != nullptr ? pos->as_array()[0].as_double() : -1e9;
}

std::int64_t status_int(ed::Session& s, const char* key) {
    const ed::CommandResult r = s.run("world.status");
    const j::Value* v = r.value.find(key);
    return v != nullptr ? v->as_int() : -1;
}

ed::CommandResult open_at(ed::Session& s, double x, double activate = 1, double load = 1, int kept = 16) {
    return s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(x)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(activate)}, {"load", j::Value(load)}, {"kept", j::Value(static_cast<double>(kept))}}));
}

// Opens the world, or fails with the reason: what a test checks after a world that did not open says nothing about its subject.
bool world_stands(ed::Session& s, const std::string& dir, double x) {
    std::string error;
    if (s.open_project(dir, error)) error = open_at(s, x).error;
    const bool open = error.empty() && s.world_editing() != nullptr && s.in_edited_world("w") && s.document("w") != nullptr;
    if (!open) std::printf("    THE WORLD DID NOT OPEN: %s\n", error.empty() ? "no reason given" : error.c_str());
    JAGE_CHECK(open);
    return open;
}

// What the LodMember of an object names, in the open document; the message when it is not open.
std::string named_by(ed::Session& s, const std::string& document, std::uint64_t stable) {
    const ed::OpenDocument* d = s.document(document);
    const sc::LocalId id = d != nullptr ? id_of(*d->doc, stable) : sc::LocalId{};
    if (!id.valid()) return document + " is not open or lacks the object";
    const auto member = d->doc->find(id)->components.find("LodMember");
    return member != d->doc->find(id)->components.end() ? member->second.find("group")->as_string() : std::string("no LodMember");
}

// The saved world as a fresh open checks it.
bool opens_clean(const std::string& dir) {
    sc::Project project;
    std::string error;
    jage::streaming::BuildResult r;
    const bool ok = project.open(dir, error) && jage::streaming::build_world_index(project, "w", {}, r, error);
    for (const jage::streaming::BuildIssue& i : r.issues) if (i.error) std::printf("    %s\n", i.text().c_str());
    return ok && r.errors() == 0;
}

bool holds(ed::Session& s, const std::string& document, std::uint64_t stable) {
    const ed::OpenDocument* d = s.document(document);
    if (d == nullptr) return false;
    for (const sc::LocalId id : d->doc->all()) if (d->doc->find(id)->stable == stable) return true;
    return false;
}
}  // namespace

// The world streams around the camera through the client residency; a pick lands in the chunk document of what it drew.
JAGE_TEST(world, a_streamed_world_streams_around_the_camera_and_picks_into_chunk_documents) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-open");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    const ed::CommandResult open = s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(32.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(0.0)}, {"load", j::Value(1.0)}}));
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok && open.value.find("settled")->as_bool() && open.value.find("units")->as_int() == 6);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 32);
    settle(s);
    JAGE_CHECK(resident(s, "000_000") && !resident(s, "001_000") && !resident(s, "003_000"));
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[0]);
    // the camera over the last cell: it comes, and the first chunk stays while the selection is in it
    look(s, 224);
    settle(s);
    JAGE_CHECK(resident(s, "003_000") && resident(s, "000_000"));
    JAGE_CHECK(pick_at(s, 216, 2, 34).ok && s.active()->name == "w/003_000" && selected_stable(s) == f.stables[6]);
    look(s, 224);
    settle(s);
    JAGE_CHECK(!resident(s, "000_000"));
    JAGE_CHECK(s.camera.x == 224.0f);  // a chunk document taking over keeps the world's camera
    JAGE_CHECK(s.run("world.overlay", obj({{"show", j::Value(false)}})).ok && !ed::helper_kind_on(s, ed::HelperKind::Chunks));
    JAGE_CHECK(s.run("world.close").ok && s.world_editing() == nullptr && s.document("w/000_000") == nullptr);
    (void)p::remove_directory(f.dir);
}

// Bug: every chunk a pick opened stayed open as a whole document until the world closed.
JAGE_TEST(world, a_chunk_document_a_pick_opened_closes_when_its_chunk_left_and_nothing_holds_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-pick-close");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0).ok);
    ed::scene_view(s).set_size(kW, kH);
    const auto documents = [&] { return s.run("world.status").value.find("documents")->as_array().size(); };
    std::size_t most = 0;
    for (int round = 0; round < 6; ++round)
        for (int cell = 0; cell < 5; ++cell) {
            look(s, 64.0 * cell + 32);
            settle(s);
            JAGE_CHECK(pick_at(s, 64.0f * static_cast<float>(cell) + 24, 2, 34).ok && s.active()->name == "w/00" + std::to_string(cell) + "_000");
            JAGE_CHECK(selected_stable(s) == f.stables[static_cast<std::size_t>(2 * cell)]);
            if (round != 0) most = std::max(most, documents());
        }
    std::printf("    open documents at most %zu of 6, closed %lld, undo steps %lld\n", most, static_cast<long long>(status_int(s, "documents_closed")), static_cast<long long>(status_int(s, "undo_steps")));
    // the world document, the chunk picked now and the one picked before it
    JAGE_CHECK(most <= 4 && status_int(s, "documents_closed") >= 20 && status_int(s, "undo_steps") <= 4);
    // the newest pick undoes into the document it left; the one before left a document that closed, so it selects nothing
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->name == "w/003_000" && selected_stable(s) == f.stables[6]);
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->name == "w/003_000" && s.selection().empty());
    // an edited chunk keeps its document: its steps are more than selections
    look(s, 32);
    settle(s);
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && s.run("transform.move", obj({{"z", j::Value(-4.0)}})).ok && s.run("world.save").ok);
    look(s, 224);
    settle(s);
    JAGE_CHECK(pick_at(s, 216, 2, 34).ok);
    look(s, 288);
    settle(s);
    JAGE_CHECK(s.document("w/000_000") != nullptr && !s.document("w/000_000")->dirty);
    JAGE_CHECK(s.run("world.close").ok);
    (void)p::remove_directory(f.dir);
}

// A chunk document that closed and is opened again counts its revisions from 0: what the view kept of the closed one is gone,
// so an edit that brings the new one to the old one's number is drawn.
JAGE_TEST(world, a_reopened_chunk_document_draws_the_edit_that_reaches_the_revision_the_closed_one_had) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-reopen");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 32);
    settle(s);
    // an edit and its undo move the revision; the next selection ends the redo, so the steps are selections alone
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && s.run("transform.move", obj({{"z", j::Value(-4.0)}})).ok);
    settle(s);
    JAGE_CHECK(s.run("edit.undo").ok);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && selected_stable(s) == f.stables[1] && s.run("world.save").ok);
    const std::uint64_t was = s.document("w/000_000") != nullptr ? s.document("w/000_000")->revision : 0;
    JAGE_CHECK(was >= 2);
    look(s, 224);
    settle(s);
    // the chunk of the last edit stays open for the edit's answers: the next edit is in another chunk
    JAGE_CHECK(pick_at(s, 216, 2, 34).ok && s.active()->name == "w/003_000" && s.run("transform.move", obj({{"z", j::Value(-4.0)}})).ok);
    look(s, 288);
    settle(s);
    // the close waits for the bakes of the saved edit, which end beside the frames
    JAGE_CHECK(frames_until(s, [&] { return s.document("w/000_000") == nullptr; }));
    look(s, 32);
    settle(s);
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && s.active()->name == "w/000_000" && s.active()->revision == 0);
    // no frame between the edits: the view sees the document first at the closed one's revision
    float z = 34;
    for (int i = 0; i < 16 && s.active()->revision < was; ++i, z -= 1) JAGE_CHECK(s.run("transform.move", obj({{"z", j::Value(-1.0)}})).ok);
    JAGE_CHECK(s.active()->revision == was);
    settle(s);
    JAGE_CHECK(pick_at(s, 24, 2, z).ok && selected_stable(s) == f.stables[0]);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// The Inspector's lock holds its chunk document open after the chunk left; unlocked, the document closes.
JAGE_TEST(world, a_chunk_document_the_inspector_is_locked_on_stays_open_until_the_lock_ends) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-lock-holds");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 32);
    settle(s);
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && s.active()->name == "w/000_000");
    JAGE_CHECK(s.lock_inspector(error) && s.inspector_lock() != nullptr && s.inspector_lock()->document == "w/000_000");
    look(s, 224);
    settle(s);
    JAGE_CHECK(pick_at(s, 216, 2, 34).ok && s.active()->name == "w/003_000");
    look(s, 288);
    settle(s);
    JAGE_CHECK(s.document("w/000_000") != nullptr && s.inspector_lock() != nullptr && !resident(s, "000_000"));
    s.unlock_inspector();
    look(s, 290);
    settle(s);
    JAGE_CHECK(s.document("w/000_000") == nullptr);
    JAGE_CHECK(s.run("world.close").ok);
    (void)p::remove_directory(f.dir);
}

// Bug: the re-baked package and the statics of every edited chunk stayed in memory after its save and after it left.
JAGE_TEST(world, the_rebake_of_a_saved_chunk_that_left_goes_to_a_file_and_shows_its_edit_when_it_comes_back) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-spill");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::StreamedWorld* w = ed::scene_view(s).streamed();
    JAGE_CHECK(w != nullptr);
    if (w == nullptr) return;
    const auto held = [&] { const std::lock_guard lock(w->mutex); return w->rebaked.size(); };
    std::uint64_t bytes[3] = {};
    std::size_t entries[3] = {};
    for (int round = 0; round < 3; ++round) {
        const float z = 34.0f - 4.0f * static_cast<float>(round);
        for (int cell = 0; cell < 5; ++cell) {
            look(s, 64.0 * cell + 32);
            settle(s);
            JAGE_CHECK(pick_at(s, 64.0f * static_cast<float>(cell) + 24, 2, z).ok && selected_stable(s) == f.stables[static_cast<std::size_t>(2 * cell)]);
            JAGE_CHECK(s.run("transform.move", obj({{"z", j::Value(-4.0)}})).ok);
            settle(s);
            JAGE_CHECK(s.run("world.save").ok);
        }
        look(s, 352);
        settle(s);
        bytes[round] = w->rebaked_bytes();
        entries[round] = held();
        std::printf("    round %d: %zu re-bakes of %llu bytes in memory, %llu spilled, %lld re-bakes\n", round, entries[round], static_cast<unsigned long long>(bytes[round]),
                    static_cast<unsigned long long>(w->spills), static_cast<long long>(status_int(s, "rebakes")));
    }
    // the chunk beside the camera's may still be in; the four behind it left
    JAGE_CHECK(entries[0] <= 1 && entries[2] <= entries[0] && bytes[2] <= bytes[0] && w->spills >= 12);
    JAGE_CHECK(status_int(s, "rebaked_bytes") == static_cast<std::int64_t>(bytes[2]));
    // a chunk that comes back is read from its file: the box stands where the last edit left it
    look(s, 32);
    settle(s);
    JAGE_CHECK(resident(s, "000_000") && pick_at(s, 24, 2, 22).ok && selected_stable(s) == f.stables[0]);
    JAGE_CHECK(s.run("world.close").ok);
    (void)p::remove_directory(f.dir);
}

// Bug: a spill whose write failed was tried again at every frame.
JAGE_TEST(world, a_spill_that_cannot_be_written_keeps_the_bytes_and_is_tried_again_only_after_a_wait) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-spill-fails");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0, 0).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::StreamedWorld* w = ed::scene_view(s).streamed();
    JAGE_CHECK(w != nullptr);
    if (w == nullptr) return;
    // a folder below a file: no write into it succeeds
    const std::uint8_t one[1] = {0};
    JAGE_CHECK(p::write_file(p::join(f.dir, "blocker"), one));
    w->spill.dir = p::join(f.dir, "blocker/in");
    look(s, 32);
    settle(s);
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && s.run("transform.move", obj({{"z", j::Value(-4.0)}})).ok);
    settle(s);
    JAGE_CHECK(s.run("world.save").ok);
    // a frame that settles takes more ticks on a busy machine, so the wait between two tries is counted in ticks
    std::vector<std::uint64_t> tries;
    const auto frames = [&](int count) {
        for (int i = 0; i < count; ++i) {
            s.touch("view");
            look(s, 352.0 + (i & 1));
            settle(s);
            if (!w->spill_failed.empty() && (tries.empty() || tries.back() != w->spill_failed.begin()->second)) tries.push_back(w->spill_failed.begin()->second);
        }
    };
    const std::uint64_t from = w->tick;
    frames(40);
    const std::uint64_t failures = w->spill_failures, at = tries.empty() ? 0 : tries.back();
    std::printf("    %llu failed writes in 40 frames of %llu ticks, %llu spilled\n", static_cast<unsigned long long>(failures), static_cast<unsigned long long>(w->tick - from), static_cast<unsigned long long>(w->spills));
    JAGE_CHECK(failures >= 1 && failures <= 1 + (w->tick - from) / 120 && w->spills == 0 && w->rebaked_bytes() != 0);
    for (std::size_t i = 1; i < tries.size(); ++i) JAGE_CHECK(tries[i] - tries[i - 1] >= 120);
    // the folder can be made again: the next try, 120 ticks after the failure, writes it
    w->spill.dir.clear();
    for (int i = 0; i < 200 && w->spills == 0; ++i) frames(2);
    JAGE_CHECK(w->spills == 1 && w->spill_failures == failures && at != 0 && w->tick - at >= 120);
    look(s, 32);
    settle(s);
    JAGE_CHECK(resident(s, "000_000") && pick_at(s, 24, 2, 30).ok && selected_stable(s) == f.stables[0]);
    JAGE_CHECK(s.run("world.close").ok);
    (void)p::remove_directory(f.dir);
}

// Two chunks and a terrain file of a newer engine: the world opens without them, says so once, and nothing of it is edited or saved.
JAGE_TEST(world, a_world_with_chunks_of_a_newer_engine_opens_read_only_with_one_message) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-newer");
    const auto rewrite = [&](const std::string& relative, const std::string& from, const std::string& to) {
        const std::string file = p::join(f.dir, relative);
        std::string text;
        JAGE_CHECK(p::read_text(file, text) && text.find(from) != std::string::npos);
        if (const std::size_t at = text.find(from); at != std::string::npos) text.replace(at, from.size(), to);
        JAGE_CHECK(p::remove_file(file) && p::write_text(file, text));
    };
    const std::string own = "\"version\": " + std::to_string(sc::kSceneFormatVersion);
    rewrite("scenes/w/chunks/001_000/chunk.json", own, "\"version\": 99");
    rewrite("scenes/w/chunks/002_000/chunk.json", own, "\"version\": 99");
    std::string heights("JAGEHGHT");
    heights.resize(80, '\0');
    heights[8] = 9;
    JAGE_CHECK(p::write_text(p::join(f.dir, "scenes/w/chunks/003_000/terrain.heights"), heights));
    const std::map<std::string, std::string> files = world_files(f.dir);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    const ed::CommandResult open = open_at(s, 32, 3, 3);
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok);
    if (!open.ok) return;
    ed::scene_view(s).set_size(kW, kH);
    look(s, 32);
    settle(s);
    std::size_t told = 0;
    for (const ed::ConsoleEntry& e : s.console()) if (e.message.find("newer engine") != std::string::npos) { ++told; std::printf("    %s\n", e.message.c_str()); }
    JAGE_CHECK(told == 1);
    const std::string why = s.run("world.status").value.find("read_only")->as_string();
    JAGE_CHECK(why.find("3 chunks") != std::string::npos && why.find("001_000") != std::string::npos && open.value.find("read_only")->as_string() == why);
    JAGE_CHECK(resident(s, "000_000") && !resident(s, "001_000") && !resident(s, "002_000") && !resident(s, "003_000"));
    select_stable(s, "w/000_000", f.stables[0]);
    const double x = x_of(s, "w/000_000", f.stables[0]);
    const ed::CommandResult moved = s.run("transform.move", obj({{"x", j::Value(1.0)}}));
    JAGE_CHECK(!moved.ok && moved.error.find("read only") != std::string::npos && std::abs(x_of(s, "w/000_000", f.stables[0]) - x) < 1e-9);
    const ed::CommandResult saved = s.run("world.save", obj({{"overwrite", j::Value(true)}}));
    JAGE_CHECK(!saved.ok && saved.error.find("newer engine") != std::string::npos && world_files(f.dir) == files);
    JAGE_CHECK(s.run("world.close").ok);
    // everybody else gets the one message and no packages
    sc::Project project;
    jage::streaming::PackResult pack;
    JAGE_CHECK(project.open(f.dir, error));
    for (const jage::streaming::PackageTarget target : {jage::streaming::PackageTarget::Client, jage::streaming::PackageTarget::Server}) {
        error.clear();
        JAGE_CHECK(!jage::streaming::pack_world(project, "w", target, 0, pack, error) && error.find("3 chunks hold files of a newer engine") != std::string::npos);
    }
    // an interrupted save that moved an entity into such a chunk keeps its journal and both files
    std::string journal;
    JAGE_CHECK(jage::streaming::streaming_cache_path(project, "w", "save.journal", journal, error));
    const std::string moves = "{\"moves\": [{\"stable\": \"" + sc::stable_ref_text(f.stables[0]) + "\", \"from\": \"w/000_000\", \"to\": \"w/001_000\"}]}";
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(journal))) && p::write_text(journal, moves));
    std::vector<std::string> notes;
    JAGE_CHECK(s.repair_world_save("w", notes, error) && notes.size() == 1 && p::exists(journal) && world_files(f.dir) == files);
}

// Bug: a closed world's meshes stayed in the Scene view, so each place a world was opened at added its own.
JAGE_TEST(world, a_closed_world_leaves_none_of_its_meshes_in_the_scene_view) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-closed");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    std::size_t open[2]{};
    for (std::size_t& meshes : open) {
        JAGE_CHECK(open_at(s, 32).ok);
        ed::scene_view(s).set_size(kW, kH);
        look(s, 32);
        settle(s);
        const jage::renderer::Renderer* r = ed::scene_view(s).renderer();
        if (r == nullptr) { JAGE_CHECK(false); return; }
        meshes = r->asset_counts().meshes;
        JAGE_CHECK(s.run("world.close").ok);
        std::printf("    %zu meshes open, %zu closed\n", meshes, r->asset_counts().meshes);
        JAGE_CHECK(meshes != 0 && r->asset_counts().meshes == 0 && r->streamed_hlod().sets == 0);
    }
    JAGE_CHECK(open[0] == open[1]);
    s.shutdown();
    (void)p::remove_directory(f.dir);
}

// M3 of the review: files that refuse an undo after another document of the step went ahead bring that one back, and the step
// is still the next one, with the files step first or last.
JAGE_TEST(world, a_refused_file_step_keeps_a_joined_world_step_whole) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-files");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 32);
    settle(s);
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && s.active()->name == "w/000_000");
    const std::string file = p::join(f.dir, "data/made.json");
    for (const bool files_first : {true, false}) {
        const std::size_t before = s.active()->doc->entity_count(), mark = s.undo_mark();
        const auto files = [&] { ed::FilePlan plan("Import"); plan.write("data/made.json", "made"); ed::FileResult r; return s.apply_files(plan, r).ok; };
        const auto entity = [&] { return s.run("entity.create", obj({{"name", j::Value("Made")}})).ok; };
        JAGE_CHECK(files_first ? files() && entity() : entity() && files());
        s.join_undo(mark);
        JAGE_CHECK(s.undo_mark() == mark + 1 && p::write_text(file, "saved once more"));
        const std::size_t made = s.active()->doc->entity_count();
        const ed::CommandResult refused = s.run("edit.undo");
        JAGE_CHECK(!refused.ok && refused.error.find("data/made.json") != std::string::npos && s.active()->doc->entity_count() == made && s.undo_mark() == mark + 1);
        JAGE_CHECK(s.run("edit.undo", obj({{"files", j::Value("replace")}})).ok && s.active()->doc->entity_count() == before && !p::exists(file) && s.undo_mark() == mark);
        JAGE_CHECK(s.run("edit.redo").ok && s.active()->doc->entity_count() == made && p::exists(file) && s.run("edit.undo").ok && s.active()->doc->entity_count() == before && !p::exists(file));
    }
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

namespace {
// Every entity of the view's world by its stable id: its components as text, references by stable id, its enabled flag and its render key.
std::map<std::uint64_t, std::string> view_state(const jage::ecs::World& w) {
    thread_local const jage::ecs::World* world = nullptr;
    world = &w;
    const jage::schema::RefCodec codec{[](std::uint64_t id) { const auto* st = world->get_read<jage::ecs::StableId>(jage::ecs::Entity::from_id(id)); return st != nullptr ? std::to_string(st->value) : std::string(); }, nullptr,
                                       [](std::uint64_t id, std::uint64_t) { return std::to_string(id); }, nullptr};
    std::map<std::uint64_t, std::string> out;
    for (const auto& a : w.archetypes()) {
        for (std::uint32_t ch = 0; ch < a->chunk_count(); ++ch) for (std::uint32_t r = 0; r < a->chunk_rows(ch); ++r) {
            const jage::ecs::Entity e = a->entity_at(ch, r);
            const auto* st = w.get_read<jage::ecs::StableId>(e);
            if (st == nullptr || st->value == 0) continue;
            std::string text = std::to_string(w.shared_value(e, jage::streaming::kRenderBatchKey)) + (w.enabled(e) ? " on" : " off");
            for (const auto& c : a->columns()) if (c.schema != nullptr) text += "\n" + std::string(c.schema->name) + " " + j::write(jage::schema::to_json(*c.schema, w.get_read(e, c.type), codec));
            out[st->value] = std::move(text);
        }
    }
    return out;
}
// The component of `a` that `b` has otherwise, on one line.
std::string first_other(const std::string& a, const std::string& b) {
    std::size_t at = 0;
    while (at < a.size() && at < b.size() && a[at] == b[at]) ++at;
    std::string text = a.substr(at < 160 ? 0 : at - 160, 240);
    std::replace(text.begin(), text.end(), '\n', ' ');
    return text;
}
std::map<std::uint64_t, std::uint64_t> view_entities(const jage::ecs::World& w, const std::vector<std::uint64_t>& stables) {
    std::map<std::uint64_t, std::uint64_t> out;
    for (const std::uint64_t st : stables) out[st] = jage::ecs::find_stable(w, st).id();
    return out;
}
}  // namespace

JAGE_TEST(world, environment_edits_update_one_streamed_singleton_without_rebaking_chunks) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    using Env = jage::renderer::Environment;
    const WorldFixture f = make_world("editor-world-environment", [](sc::Document& doc, WorldFixture&) {
        doc.singletons()["Environment"] = json(R"({"fog":false})");
    });
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 96);
    settle(s);
    s.set_active("w");
    JAGE_CHECK(v.streamed() != nullptr && v.shown_world() != nullptr);
    if (!v.streamed() || !v.shown_world()) return;
    const auto check = [&](bool fog) {
        settle(s);
        std::vector<Env> rows;
        jage::ecs::Query q(*v.shown_world(), jage::ecs::QueryDesc{{jage::ecs::type_id<Env>()}, {}, {}, {}, false});
        q.each_chunk([&](jage::ecs::ChunkView& c) { for (const Env& e : c.get_read<Env>()) rows.push_back(e); });
        JAGE_CHECK(rows.size() == 1 && rows.front().fog == fog);
    };
    check(false);
    const auto before = v.streamed()->value_edits;
    const auto bakes = v.streamed()->rebakes;
    JAGE_CHECK(s.run("environment.set", obj({{"field", j::Value("fog")}, {"value", j::Value(true)}})).ok);
    check(true);
    JAGE_CHECK(v.streamed()->value_edits > before && v.streamed()->rebakes == bakes);
    JAGE_CHECK(s.run("edit.undo").ok);
    check(false);
    JAGE_CHECK(s.run("edit.redo").ok);
    check(true);
    (void)p::remove_directory(f.dir);
}

// Edits of values reach the view's entities in place, for a chunk's objects, a prefab's instance and the world document's; after every one the
// view holds what making all of it again from the documents gives.
JAGE_TEST(world, value_edits_keep_the_entities_and_give_what_a_full_rebuild_gives) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-values", [](sc::Document& doc, WorldFixture& fx) {
        // the second cell: a house of two boxes whose parent places them, and a light of the world's
        sc::Entity& house = doc.create("House", {});
        const sc::LocalId parent = house.id;
        house.components["Transform"] = json(R"({"position": [80.0, 0.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        fx.stables.push_back(house.stable);
        for (int k = 0; k < 2; ++k) {
            sc::Entity& wall = doc.create("Wall " + std::to_string(k), parent);
            wall.components = doc.find(id_of(doc, fx.stables[2]))->components;
            wall.components["Transform"] = json("{\"position\": [" + std::to_string(3 * k) + ".0, 1.0, 0.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [1.0, 1.0, 1.0]}");
            fx.stables.push_back(wall.stable);
        }
    });
    std::string error;
    {
        // a prefab: a post with a lamp on it
        sc::Document post;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(post.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
        const auto renderer = post.find(id_of(post, f.stables[2]))->components.at("MeshRenderer");
        sc::Document prefab;
        prefab.set_name("post");
        prefab.set_prefab(true);
        sc::Entity& root = prefab.create("Post", {});
        const sc::LocalId top = root.id;
        root.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 3.0, 1.0]})");
        root.components["MeshRenderer"] = renderer;
        sc::Entity& lamp = prefab.create("Lamp", top);
        lamp.components["Transform"] = json(R"({"position": [0.0, 1.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        lamp.components["Light"] = json(R"({"kind": "Point", "intensity": 600.0, "range": 5.0})");
        sc::Project project;
        JAGE_CHECK(project.open(f.dir, error) && project.add_document("post", "prefab") && project.save(error) && prefab.save(p::join(f.dir, "prefabs/post"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 96);
    settle(s);
    JAGE_CHECK(resident(s, "001_000") && s.load_scene("w/001_000", false, error) != nullptr);
    s.set_active("w/001_000");
    JAGE_CHECK(s.run("prefab.instantiate", obj({{"name", j::Value("Post")}, {"path", j::Value("prefabs/post")}})).ok);
    JAGE_CHECK(s.apply(sc::cmd_set_component(s.primary(), "Transform", json(R"({"position": [90.0, 0.0, 40.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 3.0, 1.0]})"))).ok && s.active()->name == "w/001_000");
    const sc::LocalId post = s.primary();
    JAGE_CHECK(s.active()->doc->find(post) != nullptr);
    if (s.active()->doc->find(post) == nullptr) return;
    s.set_active("w");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Moon")}})).ok && s.run("component.add", obj({{"type", j::Value("Transform")}})).ok && s.run("component.add", obj({{"type", j::Value("Light")}})).ok);
    const sc::LocalId moon = s.primary();
    settle(s);
    ed::StreamedWorld& w = *v.streamed();
    std::vector<std::uint64_t> kept{f.stables[2], f.stables[3]};
    kept.insert(kept.end(), f.stables.end() - 3, f.stables.end());
    const ed::OpenDocument* chunk = s.document("w/001_000");
    kept.push_back(chunk->doc->find(post)->stable);
    kept.push_back(s.document("w")->doc->find(moon)->stable);
    auto before = view_entities(*v.shown_world(), kept);
    std::uint64_t rebakes = w.rebakes;

    // sixty edits by a fixed seed: moves of one and of all, fields, undo and redo, in the chunk and in the world document
    jage::core::Rng dice = jage::core::Rng::stream(2842, "editor.world.values");
    const auto roll = [&](int n) { return static_cast<int>(dice.next_u64() % static_cast<std::uint64_t>(n)); };
    const auto field = [&](sc::LocalId id, const char* type, const char* name, j::Value value) { return s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"field", j::Value(name)}, {"value", std::move(value)}})).ok; };
    std::vector<sc::LocalId> ids;
    for (const std::uint64_t st : kept) if (const sc::LocalId id = id_of(*chunk->doc, st); id.valid()) ids.push_back(id);
    JAGE_CHECK(ids.size() == 6);
    int differ = 0, done = 0, undone = 0;
    for (int i = 0; i < 60; ++i) {
        const double to = 0.25 * (roll(17) - 8);
        s.set_active(roll(4) == 0 ? "w" : "w/001_000");
        const bool in_chunk = s.active()->name != "w";
        const sc::LocalId one = in_chunk ? ids[static_cast<std::size_t>(roll(6))] : moon;
        bool made = false;
        switch (roll(6)) {
            case 0: s.select(in_chunk ? ids : std::vector<sc::LocalId>{moon}, one); made = s.run("transform.move", obj({{"x", j::Value(to)}, {"z", j::Value(-to)}})).ok; break;
            case 1: s.select({one}, one); made = s.run("transform.rotate", obj({{"y", j::Value(15.0 * (1 + roll(9)))}})).ok; break;
            case 2: made = in_chunk ? field(ids[0], "MeshRenderer", "layers", j::Value(static_cast<std::int64_t>(1 + roll(3)))) : field(moon, "Light", "intensity", j::Value(1.0 + roll(9))); break;
            case 3: made = field(one, "Transform", "scale", json("[" + std::to_string(1 + roll(3)) + ".0, 1.0, 1.0]")); break;
            // no further back than this test's own edits: the steps before them change structure
            case 4: if (done > 0) { JAGE_CHECK(s.run("edit.undo", obj({{"any", j::Value(true)}})).ok); --done; ++undone; } break;
            default: if (undone > 0) { JAGE_CHECK(s.run("edit.redo", obj({{"any", j::Value(true)}})).ok); ++done; --undone; } break;
        }
        if (made) { ++done; undone = 0; }
        JAGE_CHECK(v.render_now(error));
        if (i % 6 != 5) continue;
        const auto in_place = view_state(*v.shown_world());
        JAGE_CHECK(view_entities(*v.shown_world(), kept) == before && w.rebakes == rebakes);
        // the whole view made again
        w.shown["w"] = w.shown["w/001_000"] = ~std::uint64_t{0};
        v.redraw();
        JAGE_CHECK(v.render_now(error));
        settle(s);
        JAGE_CHECK(w.rebakes > rebakes);
        const auto again = view_state(*v.shown_world());
        for (const auto& [st, text] : again) if (const auto at = in_place.find(st); at == in_place.end() || at->second != text) { if (differ++ < 5) std::printf("    edit %d, entity %llu: in place %s, made again %s\n", i, static_cast<unsigned long long>(st), at == in_place.end() ? "absent" : first_other(at->second, text).c_str(), first_other(text, at == in_place.end() ? "" : at->second).c_str()); }
        JAGE_CHECK(again.size() == in_place.size());
        before = view_entities(*v.shown_world(), kept);
        rebakes = w.rebakes;
    }
    for (const ed::ConsoleEntry& c : s.console()) JAGE_CHECK(c.message.find("does not bake") == std::string::npos);
    std::printf("    %llu edits in place, %llu bakes\n", static_cast<unsigned long long>(w.value_edits), static_cast<unsigned long long>(w.rebakes));
    JAGE_CHECK(differ == 0 && w.value_edits > 40);
}

// Bug: a chunk's bake dropped Enabled, so an object switched off in the Inspector stayed drawn in a streamed world, in the Scene view and in play.
JAGE_TEST(world, an_object_switched_off_leaves_a_streamed_world_with_its_children_and_comes_back) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::uint64_t house = 0, wall = 0, nest = 0;
    const WorldFixture f = make_world("editor-world-enabled", [&](sc::Document& doc, WorldFixture& fx) {
        sc::Entity& top = doc.create("House", {});
        const sc::LocalId parent = top.id;
        house = top.stable;
        top.components["Transform"] = json(R"({"position": [96.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        sc::Entity& child = doc.create("Wall", parent);
        wall = child.stable;
        child.components = doc.find(id_of(doc, fx.stables[2]))->components;
        child.components["Transform"] = json(R"({"position": [0.0, 1.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})");
    }, true, [&](sc::Document& sea, WorldFixture&) {
        sc::Entity& e = *sea.find(sea.roots().front());
        nest = e.stable;
        e.components["Transform"] = json(R"({"position": [96.0, 2.0, 44.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})");
    });
    std::string error;
    {
        // a prefab: a post with a lamp on it
        sc::Document prefab;
        std::vector<sc::Issue> issues;
        prefab.set_name("post");
        prefab.set_prefab(true);
        sc::Entity& root = prefab.create("Post", {});
        const sc::LocalId top = root.id;
        root.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        sc::Entity& lamp = prefab.create("Lamp", top);
        lamp.components["Transform"] = json(R"({"position": [0.0, 1.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        lamp.components["Light"] = json(R"({"kind": "Point", "intensity": 600.0, "range": 5.0})");
        sc::Project project;
        JAGE_CHECK(project.open(f.dir, error) && project.add_document("post", "prefab") && project.save(error) && prefab.save(p::join(f.dir, "prefabs/post"), issues));
    }
    const auto lights = [](const jage::ecs::World& w) {
        int n = 0;
        for (const auto& a : w.archetypes()) if (a->has(jage::ecs::type_id<jage::renderer::Light>()))
            for (std::uint32_t ch = 0; ch < a->chunk_count(); ++ch) for (std::uint32_t r = 0; r < a->chunk_rows(ch); ++r) n += w.enabled(a->entity_at(ch, r)) ? 1 : 0;
        return n;
    };
    const auto on_in = [](const jage::ecs::World& w, std::uint64_t stable) { const jage::ecs::Entity e = jage::ecs::find_stable(w, stable); JAGE_CHECK(e.valid()); return e.valid() && w.enabled(e); };
    add_camera(f.dir, "[0.0, 0.0, 0.0, 1.0]", "w");  // play streams around it
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 96);
    settle(s);
    JAGE_CHECK(resident(s, "001_000") && resident(s, "001_000@water"));
    const auto on = [&](std::uint64_t stable) { return on_in(*v.shown_world(), stable); };
    const auto base_lights = lights(*v.shown_world());

    // off, undo, redo, on: what the command switches and `below`, an object under it
    const auto round = [&](const std::string& document, std::uint64_t stable, std::uint64_t below) {
        select_stable(s, document, stable);
        const sc::LocalId id = s.primary();
        const auto expect = [&](bool shown) {
            settle(s);
            const bool same = on(stable) == shown && on(below) == shown;
            if (!same) std::printf("    %s: object %d, below %d, expected %d\n", document.c_str(), on(stable), on(below), shown);
            JAGE_CHECK(same);
        };
        expect(true);
        ed::set_entity_enabled(s, id, false);
        expect(false);
        JAGE_CHECK(s.run("edit.undo").ok);
        expect(true);
        JAGE_CHECK(s.run("edit.redo").ok);
        expect(false);
        ed::set_entity_enabled(s, id, true);
        expect(true);
    };
    round("w/001_000", f.stables[2], f.stables[2]);
    round("w/001_000", house, wall);
    round("w/001_000@water", nest, nest);

    // always loaded: a light of the world document with one below it
    s.set_active("w");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Moon")}})).ok && s.run("component.add", obj({{"type", j::Value("Transform")}})).ok && s.run("component.add", obj({{"type", j::Value("Light")}})).ok);
    const std::uint64_t moon = selected_stable(s);
    round("w", moon, moon);
    settle(s);
    JAGE_CHECK(lights(*v.shown_world()) == base_lights + 1);

    // a prefab's instance in the chunk, and the lamp inside the prefab
    s.set_active("w/001_000");
    JAGE_CHECK(s.run("prefab.instantiate", obj({{"name", j::Value("Post")}, {"path", j::Value("prefabs/post")}})).ok);
    JAGE_CHECK(s.apply(sc::cmd_set_component(s.primary(), "Transform", json(R"({"position": [90.0, 0.0, 40.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})"))).ok);
    const std::uint64_t post = selected_stable(s);
    settle(s);
    JAGE_CHECK(lights(*v.shown_world()) == base_lights + 2);
    round("w/001_000", post, post);
    ed::set_entity_enabled(s, s.primary(), false);
    settle(s);
    JAGE_CHECK(lights(*v.shown_world()) == base_lights + 1);
    ed::set_entity_enabled(s, s.primary(), true);
    settle(s);
    JAGE_CHECK(lights(*v.shown_world()) == base_lights + 2);
    JAGE_CHECK(s.run("world.save").ok);

    // picking goes through what is off; several objects at once
    JAGE_CHECK(pick_at(s, 88, 2, 34).ok && selected_stable(s) == f.stables[2]);
    const sc::LocalId first = s.primary(), second = id_of(*s.active()->doc, f.stables[3]);
    JAGE_CHECK(s.run("component.add", obj({{"ids", j::Value(j::Array{j::Value(first.str()), j::Value(second.str())})}, {"type", j::Value("Enabled")}, {"value", obj({{"value", j::Value(false)}})}})).ok);
    settle(s);
    JAGE_CHECK(!on(f.stables[2]) && !on(f.stables[3]) && on(wall));
    (void)pick_at(s, 88, 2, 34);
    JAGE_CHECK(selected_stable(s) != f.stables[2]);

    // a value edit of an object that is off leaves it off
    select_stable(s, "w/001_000", f.stables[2]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(0.5)}, {"z", j::Value(0.0)}})).ok);
    settle(s);
    JAGE_CHECK(!on(f.stables[2]));

    // saved, the layer's chunk too: the world opened again and play show the same
    select_stable(s, "w/001_000@water", nest);
    ed::set_entity_enabled(s, s.primary(), false);
    JAGE_CHECK(s.run("world.save").ok);
    {
        sc::Document d;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.load(p::join(f.dir, "scenes/w/chunks/001_000@water"), issues) && id_of(d, nest).valid() && !ed::entity_enabled(d, id_of(d, nest)));
    }
    // a chunk's folder opens from the Hierarchy though no project entry names it
    JAGE_CHECK(ed::document_folder(s, "w/001_000@water", error).ends_with("scenes/w/chunks/001_000@water") && ed::document_folder(s, "w/009_000", error).empty() && !error.empty());
    error.clear();
    JAGE_CHECK(s.run("world.close").ok && open_at(s, 96).ok);
    look(s, 96);
    settle(s);
    JAGE_CHECK(!on(nest) && !on(f.stables[2]) && !on(f.stables[3]) && on(wall) && on(post) && on(moon));
    {
        // what a game switches on is there in the next frame: the chunk brought its assets while it was off
        const auto sea = std::ranges::find_if(v.streamed()->wanted, [&](const auto& w) { return v.streamed()->unit_document(w.first) == "w/001_000@water"; });
        JAGE_CHECK(sea != v.streamed()->wanted.end() && !sea->second.empty());
        jage::ecs::World& live = *const_cast<jage::ecs::World*>(v.shown_world());
        live.set_enabled(jage::ecs::find_stable(live, nest), true);
        v.redraw();
        JAGE_CHECK(v.render_now(error) && v.streamed()->residency.pending_assets() == 0);
        JAGE_CHECK(pick_at(s, 96, 2, 46).ok && selected_stable(s) == nest);
        live.set_enabled(jage::ecs::find_stable(live, nest), false);
    }
    JAGE_CHECK(s.run("prefab.open", obj({{"path", j::Value("prefabs/post")}})).ok);
    ed::set_entity_enabled(s, s.active()->doc->find_name("Lamp")->id, false);
    JAGE_CHECK(s.run("scene.save").ok && s.run("prefab.back").ok);
    settle(s);
    JAGE_CHECK(on(post) && lights(*v.shown_world()) == base_lights + 1);

    ed::game_view(s).set_visible(true);
    JAGE_CHECK(s.play(error));
    const jage::test::HangDeadline deadline(60.0);
    const auto there = [&](std::uint64_t id) { return jage::ecs::find_stable(*s.world(), id).valid(); };
    while (s.playing() && !(there(nest) && there(wall)) && deadline.open()) { s.tick(1.0f / 60.0f); (void)ed::game_view(s).render_now(error); }
    JAGE_CHECK(s.playing() && !on_in(*s.world(), nest) && !on_in(*s.world(), f.stables[2]) && on_in(*s.world(), wall));
    s.stop();
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// An edit shows through its chunk's re-baked package; a move across a border re-homes in one undo step, also undone while its
// chunks are not resident; world.save writes only the edited chunks.
JAGE_TEST(world, edits_rehome_across_borders_in_one_step_and_save_writes_only_dirty_chunks) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-edit");
    const std::map<std::string, std::string> before = world_files(f.dir);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}, {"kept", j::Value(0.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(resident(s, "000_000") && resident(s, "001_000"));
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    // within its cell: the view shows the edit, the pick finds the box where it went
    JAGE_CHECK(s.run("transform.move", obj({{"z", j::Value(-8.0)}})).ok && s.active()->name == "w/000_000");
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 26).ok && selected_stable(s) == f.stables[1]);
    const std::int64_t steps = s.run("world.status").value.find("undo_steps")->as_int();
    // across the border: the box leaves the first chunk's document for the second's in one step, selected there
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok);
    JAGE_CHECK(s.active()->name == "w/001_000" && selected_stable(s) == f.stables[1]);
    JAGE_CHECK(!holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(s.run("world.status").value.find("undo_steps")->as_int() == steps + 1 && s.run("world.status").value.find("rehomes")->as_int() == 1);
    settle(s);
    JAGE_CHECK(pick_at(s, 72, 2, 26).ok && s.active()->name == "w/001_000" && selected_stable(s) == f.stables[1]);
    JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(s.run("edit.redo").ok && holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]));
    // undo while neither chunk is resident: the documents take it, the chunk shows it when it comes back
    look(s, 352);
    settle(s);
    JAGE_CHECK(!resident(s, "000_000") && !resident(s, "001_000"));
    JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]));
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 26).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    // a property edit marks only its chunk dirty; save writes the dirty chunks and nothing else
    const ed::CommandResult prop = s.run("property.set", obj({{"type", j::Value("Transform")}, {"field", j::Value("scale")}, {"value", json("[2.0, 2.0, 2.0]")}}));
    if (!prop.ok) std::printf("    %s\n", prop.error.c_str());
    JAGE_CHECK(prop.ok);
    JAGE_CHECK(!s.run("world.close").ok);
    const ed::CommandResult saved = s.run("world.save");
    JAGE_CHECK(saved.ok);
    {
        std::string idx_w, idx_err;
        JAGE_CHECK(jage::streaming::default_index_path(*s.project(), "w", idx_w, idx_err) && !p::exists(idx_w));
        const std::string idx_c = jage::streaming::packed_index_path(*s.project(), "w", jage::streaming::PackageTarget::Client);
        JAGE_CHECK(!idx_c.empty() && !p::exists(idx_c));
    }
    std::vector<std::string> names;
    for (const j::Value& v : saved.value.find("saved")->as_array()) names.push_back(v.as_string());
    std::sort(names.begin(), names.end());
    JAGE_CHECK((names == std::vector<std::string>{"w/000_000", "w/001_000"}));
    const std::map<std::string, std::string> after = world_files(f.dir);
    std::size_t changed = 0;
    for (const auto& [file, hash] : after) {
        const bool edited = file.find("/chunks/000_000/") != std::string::npos || file.find("/chunks/001_000/") != std::string::npos;
        const auto was = before.find(file);
        if (!edited) { JAGE_CHECK(was != before.end() && was->second == hash); if (was == before.end() || was->second != hash) std::printf("    %s changed\n", file.c_str()); }
        else if (was == before.end() || was->second != hash) ++changed;
    }
    JAGE_CHECK(changed >= 1);
    // reopened from disk: the saved edit is there
    JAGE_CHECK(s.run("world.close").ok);
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}})).ok);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 26).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    // into the cell without a chunk: its document starts empty, the residency streams it from the edit
    look(s, 288);
    settle(s);
    JAGE_CHECK(pick_at(s, 280, 2, 34).ok && s.active()->name == "w/004_000" && selected_stable(s) == f.stables[8]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(64.0)}})).ok && s.active()->name == "w/005_000" && s.active()->dirty);
    settle(s);
    JAGE_CHECK(resident(s, "005_000"));
    look(s, 344);
    settle(s);
    JAGE_CHECK(pick_at(s, 344, 2, 34).ok && s.active()->name == "w/005_000" && selected_stable(s) == f.stables[8]);
    JAGE_CHECK(!s.run("scene.close", obj({{"name", j::Value("w/005_000")}})).ok);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// Bug: a world save removed the object files of a chunk that could not be read; an object of the same id that moves in takes another
// A world's documents have one history: over the limit its oldest steps go, and the hundred that stay undo in both chunks to where they began.
JAGE_TEST(world, the_undo_limit_takes_a_worlds_oldest_steps_in_their_order) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-undo-limit");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && s.open_scene("w/001_000", error) != nullptr);
    const auto name = [](int i) { return std::to_string(i) + std::string(16384, 'x'); };
    const auto box = [&](int i) { const ed::OpenDocument* d = s.document(i % 2 == 0 ? "w/000_000" : "w/001_000"); return d->doc->find(id_of(*d->doc, f.stables[i % 2 == 0 ? 1 : 2])); };
    for (int i = 0; i < 130; ++i) { s.set_active(i % 2 == 0 ? "w/000_000" : "w/001_000"); JAGE_CHECK(s.apply(sc::cmd_rename(box(i)->id, name(i))).ok); }
    s.undo_megabytes = 1;  // the steps hold 4 MiB
    const std::size_t place = s.undo_mark();
    JAGE_CHECK(place >= 130 && s.run("edit.undo_limit").ok && s.undo_mark() == place && s.world_editing()->undo.size() == 100);
    for (int i = 0; i < 100; ++i) JAGE_CHECK(s.undo().ok);
    JAGE_CHECK(!s.undo().ok && box(0)->name == name(28) && box(1)->name == name(29));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: past 10,000 steps a chunk's stack dropped its oldest by itself and the world's list kept it: the move across was then undone by half.
JAGE_TEST(world, a_step_over_two_chunks_leaves_whole_past_the_most_steps) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-most-steps");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && s.active()->name == "w/001_000");
    JAGE_CHECK(!holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]));
    ed::OpenDocument* first = s.document("w/000_000");
    const sc::LocalId other = id_of(*first->doc, f.stables[0]);
    JAGE_CHECK(other.valid());
    s.set_active("w/000_000");
    const int most = static_cast<int>(sc::UndoStack::kMostSteps);
    for (int i = 0; i < most; ++i) JAGE_CHECK(s.apply(sc::cmd_rename(other, "box" + std::to_string(i))).ok);
    const std::size_t place = s.undo_mark();
    JAGE_CHECK(s.world_editing()->undo.size() > sc::UndoStack::kMostSteps && s.run("edit.undo_limit").ok);
    JAGE_CHECK(s.world_editing()->undo.size() == sc::UndoStack::kMostSteps && s.undo_mark() == place && first->undo->undo_count() == sc::UndoStack::kMostSteps);
    // the renames go back, the move left the history in both chunks: no undo takes the box out of one alone
    for (int i = 0; i < most; ++i) JAGE_CHECK(s.undo().ok);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(!s.undo().ok);
    JAGE_CHECK(!holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A step whose part one chunk's stack no longer holds is turned by no half: the world's undo ends there with one console line, in every chunk.
JAGE_TEST(world, a_step_whose_part_left_one_chunks_stack_ends_the_worlds_undo_there) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-part-gone");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && s.active()->name == "w/001_000");
    JAGE_CHECK(!holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]));
    ed::OpenDocument* first = s.document("w/000_000");
    ed::OpenDocument* second = s.document("w/001_000");
    while (first->undo->undo_count() != 0) first->undo->drop_oldest();
    const std::size_t steps = s.world_editing()->undo.size(), place = s.undo_mark();
    sc::Result r;
    std::size_t back = 0;
    for (; back < steps && (r = s.undo()).ok; ++back) {}
    const auto said = [&] { return std::count_if(s.console().begin(), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.starts_with("Undo ends here: w/000_000 no longer holds its part of the step"); }); };
    JAGE_CHECK(!r.ok && r.reason.starts_with("Undo ends here: w/000_000 no longer holds its part of the step") && said() == 1);
    JAGE_CHECK(!holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(s.world_editing()->undo.empty() && second->undo->undo_count() == 0 && s.undo_mark() == place - back && s.world_editing()->redo.size() == back);
    // the history goes on from here: a new edit is undone, and then there is nothing
    const sc::LocalId other = id_of(*first->doc, f.stables[0]);
    s.set_active("w/000_000");
    const std::string was = first->doc->find(other)->name;
    JAGE_CHECK(s.apply(sc::cmd_rename(other, "New")).ok && s.undo().ok && first->doc->find(other)->name == was);
    r = s.undo();
    JAGE_CHECK(!r.ok && r.reason.find("nothing to undo") != std::string::npos && said() == 1);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: after an edit in one chunk the undone steps of the other chunks stayed in their stacks, uncounted and never to be redone.
JAGE_TEST(world, an_edit_takes_the_undone_steps_out_of_every_chunks_stack) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-redo-gone");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && s.open_scene("w/001_000", error) != nullptr);
    ed::OpenDocument* first = s.document("w/000_000");
    ed::OpenDocument* second = s.document("w/001_000");
    const sc::LocalId a = id_of(*first->doc, f.stables[1]), b = id_of(*second->doc, f.stables[2]);
    JAGE_CHECK(a.valid() && b.valid());
    s.set_active("w/000_000");
    JAGE_CHECK(s.apply(sc::cmd_rename(a, "A")).ok);
    s.set_active("w/001_000");
    JAGE_CHECK(s.apply(sc::cmd_rename(b, std::string(4096, 'b'))).ok && s.undo().ok && s.undo().ok);
    JAGE_CHECK(second->undo->redo_count() == 1 && second->undo->redo_bytes() >= 4096 && s.world_editing()->redo.size() == 2);
    s.set_active("w/000_000");
    JAGE_CHECK(s.apply(sc::cmd_rename(a, "C")).ok && s.world_editing()->redo.empty());
    JAGE_CHECK(first->undo->redo_count() == 0 && second->undo->redo_count() == 0 && second->undo->redo_bytes() == 0 && !s.redo().ok);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A move across two chunks is one step of the world in both: undone and redone the object is in exactly one, and neither chunk closes meanwhile.
JAGE_TEST(world, a_move_across_two_chunks_turns_whole_and_keeps_both_chunks_open) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-move-step");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    const auto in_first = [&] { return holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]); };
    const auto in_second = [&] { return !holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]); };
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && s.active()->name == "w/001_000" && in_second());
    ed::OpenDocument* first = s.document("w/000_000");
    ed::OpenDocument* second = s.document("w/001_000");
    const std::vector<std::string>& step = s.world_editing()->undo.back();
    JAGE_CHECK(std::count(step.begin(), step.end(), "w/000_000") >= 1 && std::count(step.begin(), step.end(), "w/001_000") >= 1);
    JAGE_CHECK(!s.close_idle_chunk("w/000_000") && s.document("w/000_000") == first);
    JAGE_CHECK(s.undo().ok && in_first() && first->undo->redo_count() >= 1 && second->undo->redo_count() >= 1 && s.world_editing()->redo_parts.size() >= 2);
    s.set_active("w/000_000");
    JAGE_CHECK(!s.close_idle_chunk("w/001_000") && s.document("w/001_000") == second);
    JAGE_CHECK(s.redo().ok && in_second() && first->undo->redo_count() == 0 && second->undo->redo_count() == 0 && s.world_editing()->redo_parts.empty());
    // undone again, an edit in the first chunk ends the redo in the second too
    JAGE_CHECK(s.undo().ok && in_first());
    s.set_active("w/000_000");
    JAGE_CHECK(s.apply(sc::cmd_rename(id_of(*first->doc, f.stables[0]), "Other")).ok && second->undo->redo_count() == 0 && second->undo->redo_bytes() == 0 && !s.redo().ok && in_first());
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// The undo limit takes a move across two chunks out of both chunks' stacks at once.
JAGE_TEST(world, the_undo_limit_takes_a_move_across_two_chunks_in_both) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-move-limit");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    const auto in_second = [&] { return !holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]); };
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && s.active()->name == "w/001_000" && in_second());
    ed::OpenDocument* first = s.document("w/000_000");
    ed::OpenDocument* second = s.document("w/001_000");
    const auto name = [](int i) { return std::to_string(i) + std::string(16384, 'x'); };
    const sc::LocalId box = id_of(*second->doc, f.stables[2]);
    s.set_active("w/001_000");
    for (int i = 0; i < 130; ++i) JAGE_CHECK(s.apply(sc::cmd_rename(box, name(i))).ok);
    s.undo_megabytes = 1;  // the steps hold 4 MiB
    JAGE_CHECK(s.run("edit.undo_limit").ok && s.world_editing()->undo.size() == 100 && first->undo->undo_count() == 0 && second->undo->undo_count() == 100);
    for (int i = 0; i < 100; ++i) JAGE_CHECK(s.undo().ok);
    JAGE_CHECK(!s.undo().ok && in_second() && second->doc->find(box)->name == name(29));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: the reload of one chunk cleared the world's list and left the other chunks their steps, which nobody could undo and which kept them open.
JAGE_TEST(world, the_reload_of_one_chunk_leaves_no_steps_in_the_other_chunks) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-reload-steps");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && s.open_scene("w/001_000", error) != nullptr);
    const ed::OpenDocument* second = s.document("w/001_000");
    const sc::LocalId b = id_of(*second->doc, f.stables[2]);
    s.set_active("w/001_000");
    JAGE_CHECK(s.apply(sc::cmd_rename(b, "One")).ok && s.apply(sc::cmd_rename(b, "Two")).ok && s.undo().ok);
    JAGE_CHECK(second->undo->undo_count() >= 1 && second->undo->redo_count() == 1);
    const std::size_t place = s.undo_mark();
    const bool reloaded = s.reload_scene("w/000_000", error);
    if (!reloaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(reloaded && s.world_editing()->undo.empty() && s.world_editing()->redo.empty() && s.world_editing()->redo_parts.empty());
    JAGE_CHECK(std::count_if(s.console().begin(), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.starts_with("Undo: the reload of w/000_000 ended the history of the world w, its "); }) == 1);
    JAGE_CHECK(second->undo->undo_count() == 0 && second->undo->redo_count() == 0 && second->undo->undo_bytes() == 0 && second->undo->redo_bytes() == 0);
    s.set_active("w/001_000");
    JAGE_CHECK(s.undo_mark() == place && !s.undo().ok && !s.redo().ok && second->doc->find(b)->name == "One");
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: a re-home that waited when another chunk was reloaded lost its step and was dropped, the object left in the chunk it had moved out of.
JAGE_TEST(world, a_move_across_the_border_that_waits_is_homed_before_another_chunk_reloads) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-reload-rehome");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(64.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}})).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    const bool third = s.open_scene("w/002_000", error) != nullptr;
    if (!third) std::printf("    %s\n", error.c_str());
    select_stable(s, "w/000_000", f.stables[1]);
    s.set_defer_world_rehome(true);
    JAGE_CHECK(third && s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]));
    s.set_defer_world_rehome(false);
    const bool reloaded = s.reload_scene("w/002_000", error);
    if (!reloaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(reloaded && !holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(s.run("edit.undo_limit").ok && !holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// Two objects of chunk 000_000, the second one's FollowCamera names the first; an edit moves both over the border into 001_000.
struct PairOverTheBorder {
    std::uint64_t leader = 0, follower = 0;
    WorldFixture f;
    ed::Session s;
    std::string error;
    bool open = false;
    explicit PairOverTheBorder(const std::string& tag) : f(make_world(tag, [this](sc::Document& doc, WorldFixture&) {
        const j::Value mr = doc.find_name("Box 0.0")->components.at("MeshRenderer");
        const auto make = [&](const char* name, const char* transform) -> sc::Entity& {
            sc::Entity& e = doc.create(name, {});
            e.components["Transform"] = json(transform);
            e.components["MeshRenderer"] = mr;
            return e;
        };
        sc::Entity& first = make("Leader", R"({"position": [44.0, 2.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})");
        leader = first.stable;
        const sc::LocalId named = first.id;
        sc::Entity& second = make("Follower", R"({"position": [48.0, 2.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})");
        second.components["FollowCamera"] = json("{\"target\": \"" + named.str() + "\"}");
        follower = second.stable;
    })) {
        s.autosave_enabled = false;
        open = s.open_project(f.dir, error) && open_at(s, 64).ok;
        ed::scene_view(s).set_size(kW, kH);
        look(s, 64);
        settle(s);
    }
    bool move(double x, const char* from, bool waits = false) {
        select_stable(s, from, leader);
        const sc::Document& d = *s.document(from)->doc;
        s.select({id_of(d, leader), id_of(d, follower)});
        s.set_defer_world_rehome(waits);
        const bool ok = s.run("transform.move", obj({{"x", j::Value(x)}})).ok;
        s.set_defer_world_rehome(false);
        return ok;
    }
    int copies(std::uint64_t stable) { int n = 0; for (const auto& d : s.documents()) n += holds(s, d->name, stable) ? 1 : 0; return n; }
    // both are open once, in `chunk`, and the reference names the leader there
    bool whole_in(const std::string& chunk) {
        const ed::OpenDocument* d = s.document(chunk);
        if (d == nullptr || copies(leader) != 1 || copies(follower) != 1 || !holds(s, chunk, leader) || !holds(s, chunk, follower)) return false;
        return d->doc->find(id_of(*d->doc, follower))->components.at("FollowCamera").find("target")->as_string() == id_of(*d->doc, leader).str();
    }
    bool saved_whole_in(const std::string& key) { return saved_copies(f, leader) == 1 && saved_copies(f, follower) == 1 && saved_in(f, key, leader) && saved_in(f, key, follower); }
    bool reload(const std::string& chunk) {
        const bool ok = s.reload_scene(chunk, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        return ok;
    }
    bool dirty(const char* chunk) { return s.document(chunk) != nullptr && s.document(chunk)->dirty; }
};
}  // namespace

// Bug: a chunk read again while it was one end of an unsaved move left the object in both chunks, or in none
JAGE_TEST(world, a_reload_of_either_end_keeps_an_unsaved_move_whole) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    for (const std::string end : {"w/000_000", "w/001_000"})
        for (const bool waits : {false, true}) {
            PairOverTheBorder t("editor-world-reload-end");
            ed::Session& s = t.s;
            JAGE_CHECK(t.open);
            const sc::LocalId was_leader = id_of(*s.load_scene("w/000_000", false, t.error)->doc, t.leader);
            // an unsaved edit of its own in each of the two
            for (const auto& [chunk, box] : {std::pair{"w/000_000", 0}, std::pair{"w/001_000", 2}}) {
                select_stable(s, chunk, t.f.stables[static_cast<std::size_t>(box)]);
                JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok);
            }
            const double near_x = x_of(s, "w/000_000", t.f.stables[0]), far_x = x_of(s, "w/001_000", t.f.stables[2]);
            JAGE_CHECK(t.move(32, "w/000_000", waits) && (waits ? t.whole_in("w/000_000") : t.whole_in("w/001_000")));
            JAGE_CHECK(t.reload(end) && t.whole_in("w/001_000") && t.dirty("w/000_000") && t.dirty("w/001_000"));
            JAGE_CHECK(x_of(s, "w/001_000", t.leader) == 76 && id_of(*s.document("w/001_000")->doc, t.leader) == was_leader);
            // the edits of the chunk that was read again are gone, those of the other one are not
            const bool source = end == "w/000_000";
            JAGE_CHECK(x_of(s, "w/000_000", t.f.stables[0]) == near_x - (source ? 1 : 0) && x_of(s, "w/001_000", t.f.stables[2]) == far_x - (source ? 0 : 1));
            (void)s.run("edit.undo");
            JAGE_CHECK(t.whole_in("w/001_000"));
            (void)s.run("edit.redo");
            JAGE_CHECK(t.whole_in("w/001_000"));
            // the other end next, and the same one once more
            JAGE_CHECK(t.reload(source ? "w/001_000" : "w/000_000") && t.whole_in("w/001_000") && t.reload(end) && t.whole_in("w/001_000"));
            JAGE_CHECK(t.saved_whole_in("000_000") && s.run("world.save").ok && t.saved_whole_in("001_000") && !t.dirty("w/000_000") && !t.dirty("w/001_000"));
            JAGE_CHECK(t.reload("w/000_000") && t.reload("w/001_000") && t.whole_in("w/001_000") && !t.dirty("w/001_000"));
            // back over the border: the ends are the other way round
            JAGE_CHECK(t.move(-32, "w/001_000", waits) && t.reload(end) && t.whole_in("w/000_000") && s.run("world.save").ok && t.saved_whole_in("000_000"));
            JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
        }
}

// An object of another program with the id of what moved here: what moved gets another one, and its reference follows
JAGE_TEST(world, a_reload_keeps_what_moved_there_beside_a_new_object_with_its_id) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    PairOverTheBorder t("editor-world-reload-id");
    ed::Session& s = t.s;
    JAGE_CHECK(t.open && t.move(32, "w/000_000") && t.whole_in("w/001_000"));
    const sc::LocalId id = id_of(*s.document("w/001_000")->doc, t.leader);
    std::uint64_t theirs = 0;
    {
        const std::string folder = p::join(t.f.dir, "scenes/w/chunks/001_000");
        sc::Document disk;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(disk.load(folder, issues) && disk.find(id) == nullptr);
        sc::Entity& e = disk.create("Theirs", {}, id);
        e.components["Transform"] = json(R"({"position": [100.0, 2.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        theirs = e.stable;
        JAGE_CHECK(disk.save(folder, issues));
    }
    JAGE_CHECK(t.reload("w/001_000") && t.whole_in("w/001_000") && t.copies(theirs) == 1 && id_of(*s.document("w/001_000")->doc, theirs) == id && id_of(*s.document("w/001_000")->doc, t.leader) != id);
    JAGE_CHECK(s.run("world.save").ok && t.saved_whole_in("001_000") && saved_in(t.f, "001_000", theirs));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Where another unsaved edit hangs on the move, one end alone is refused and names the other; both together are the files again
JAGE_TEST(world, a_move_another_unsaved_edit_hangs_on_is_reloaded_at_both_ends_or_not_at_all) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    PairOverTheBorder t("editor-world-reload-both");
    ed::Session& s = t.s;
    const std::uint64_t box = t.f.stables[2];
    const auto tangle = [&] {
        JAGE_CHECK(t.move(32, "w/000_000") && t.whole_in("w/001_000"));
        const sc::Document& d = *s.document("w/001_000")->doc;
        JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(id_of(d, box).str())}, {"parent", j::Value(id_of(d, t.leader).str())}})).ok);
        JAGE_CHECK(s.document("w/001_000")->doc->is_ancestor(id_of(d, t.leader), id_of(d, box)));
    };
    JAGE_CHECK(t.open);
    tangle();
    const std::uint64_t before = s.document("w/001_000")->doc->content_hash();
    const ed::CommandResult alone = s.run("scene.reload", obj({{"name", j::Value("w/001_000")}, {"discard", j::Value(true)}}));
    std::printf("    %s\n", alone.error.c_str());
    JAGE_CHECK(!alone.ok && alone.error.find("w/000_000") != std::string::npos && s.document("w/001_000")->doc->content_hash() == before && t.whole_in("w/001_000") && t.dirty("w/000_000"));
    const ed::CommandResult both = s.run("scene.reload", obj({{"name", j::Value("w/001_000")}, {"discard", j::Value(true)}, {"also", j::Value(j::Array{j::Value("w/000_000")})}}));
    JAGE_CHECK(both.ok && t.whole_in("w/000_000") && t.copies(box) == 1 && holds(s, "w/001_000", box) && !t.dirty("w/000_000") && !t.dirty("w/001_000"));

    // the question after another program's change names the other end as well before it goes along
    tangle();
    {
        const std::string folder = p::join(t.f.dir, "scenes/w/chunks/001_000");
        sc::Document disk;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(disk.load(folder, issues));
        disk.find(id_of(disk, t.f.stables[3]))->name = "Renamed outside";
        JAGE_CHECK(disk.save(folder, issues));
    }
    std::vector<std::string> asked;
    ed::ReloadAnswer second = ed::ReloadAnswer::Later;
    s.ask_reload = [&](const std::string& what, bool) { asked.push_back(what); return asked.size() % 2 == 1 ? ed::ReloadAnswer::Reload : second; };
    s.check_disk();
    JAGE_CHECK(asked.size() == 2 && asked[0].find("w/001_000") != std::string::npos && asked[1].find("w/000_000") != std::string::npos && t.whole_in("w/001_000") && t.dirty("w/001_000"));
    second = ed::ReloadAnswer::Reload;
    s.check_disk();
    JAGE_CHECK(asked.size() == 4 && t.whole_in("w/000_000") && t.copies(box) == 1 && !t.dirty("w/000_000") && !t.dirty("w/001_000") && s.document("w/001_000")->doc->find_name("Renamed outside") != nullptr);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
std::string kept_of(const ed::Session& s, const std::string& chunk) { for (const ed::KeptEntry& k : s.kept_versions()) if (k.document == chunk) return k.id; return {}; }
ed::CommandResult open_kept(ed::Session& s, const std::string& id, const std::string& also = {}) {
    j::Object args{{"from", j::Value(id)}};
    if (!also.empty()) args.emplace_back("also", j::Value(j::Array{j::Value(also)}));
    ed::CommandResult r = s.run("project.recover", j::Value(std::move(args)));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    return r;
}
std::size_t listed(const ed::CommandResult& r, const char* key) { const j::Value* v = r.value.find(key); return v != nullptr ? v->as_array().size() : 999; }
}  // namespace

// Bug: a kept version of one end of a move left the object in both chunks or in none, and the save wrote that
JAGE_TEST(world, a_kept_version_of_a_chunk_leaves_a_moved_object_where_it_stands) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    PairOverTheBorder t("editor-world-kept-end");
    ed::Session& s = t.s;
    std::vector<std::string> tied;
    const std::string west = "w/000_000", east = "w/001_000";
    JAGE_CHECK(t.open && t.move(32, "w/000_000") && t.whole_in(east));
    JAGE_CHECK(s.reload_scenes({west, east}, tied, t.error) && t.whole_in(west));
    const std::string without = kept_of(s, west), with = kept_of(s, east);
    JAGE_CHECK(!without.empty() && !with.empty());
    // the version that knew them gone, and the one that has them too
    ed::CommandResult r = open_kept(s, without);
    JAGE_CHECK(r.ok && t.whole_in(west) && listed(r, "stay") == 2 && listed(r, "stand_elsewhere") == 0);
    r = open_kept(s, with);
    JAGE_CHECK(r.ok && t.whole_in(west) && listed(r, "stand_elsewhere") == 2 && s.run("world.save").ok && t.saved_whole_in("000_000"));
    // both ends in one step are the move again
    r = open_kept(s, with, without);
    JAGE_CHECK(r.ok && t.whole_in(east) && listed(r, "opened") == 2 && listed(r, "stand_elsewhere") == 0 && listed(r, "stay") == 0);
    (void)s.run("edit.undo");
    JAGE_CHECK(t.whole_in(east));
    (void)s.run("edit.redo");
    JAGE_CHECK(t.whole_in(east) && s.run("world.save").ok && t.saved_whole_in("001_000"));
    r = open_kept(s, without);
    JAGE_CHECK(r.ok && t.whole_in(east) && listed(r, "stay") == 0 && s.run("world.save").ok && t.saved_whole_in("001_000"));

    // a version from before the move, with the chunk that has them now closed: its files say where they are
    JAGE_CHECK(t.move(-32, "w/001_000") && s.run("world.save").ok && t.saved_whole_in("000_000"));
    select_stable(s, west, t.f.stables[0]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok && s.reload_scene(west, t.error));
    const std::string before = kept_of(s, west);
    JAGE_CHECK(before != without && t.move(32, "w/000_000") && s.run("world.save").ok);
    JAGE_CHECK(s.run("world.close").ok && open_at(s, 64).ok && s.document(east) == nullptr);
    r = open_kept(s, before);
    JAGE_CHECK(r.ok && listed(r, "stand_elsewhere") == 2 && t.copies(t.leader) == 0 && t.copies(t.follower) == 0);
    JAGE_CHECK(s.run("world.save", obj({{"overwrite", j::Value(true)}})).ok && t.saved_whole_in("001_000"));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// What a version had deleted or made is so again when it opens, and as before when the one it replaced opens
JAGE_TEST(world, a_kept_version_of_a_chunk_brings_its_own_deletions_and_new_objects_back) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    PairOverTheBorder t("editor-world-kept-own");
    ed::Session& s = t.s;
    const std::string west = "w/000_000";
    const std::uint64_t box = t.f.stables[0];
    JAGE_CHECK(t.open);
    select_stable(s, west, box);
    JAGE_CHECK(s.run("entity.delete").ok && s.run("entity.create", obj({{"name", j::Value("Made here")}, {"parent", j::Value(id_of(*s.document(west)->doc, t.f.stables[1]).str())}})).ok);
    const sc::Entity* const e = s.document(west)->doc->find_name("Made here");
    const std::uint64_t made = e != nullptr ? e->stable : 0;
    JAGE_CHECK(made != 0 && t.copies(box) == 0);
    JAGE_CHECK(s.reload_scene(west, t.error) && t.copies(box) == 1 && t.copies(made) == 0);
    const std::string own = kept_of(s, west);
    ed::CommandResult r = open_kept(s, own);
    JAGE_CHECK(r.ok && t.copies(box) == 0 && t.copies(made) == 1 && listed(r, "stay") == 0 && listed(r, "stand_elsewhere") == 0);
    // one more edit, so that the next one is kept in turn
    select_stable(s, west, t.f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok && s.reload_scene(west, t.error) && t.copies(box) == 1);
    const std::string later = kept_of(s, west);
    JAGE_CHECK(later != own && open_kept(s, later).ok && t.copies(box) == 0 && t.copies(made) == 1 && s.run("world.save").ok && saved_copies(t.f, box) == 0 && saved_copies(t.f, made) == 1);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Where an object of this chunk hangs below the one that moved, one version alone is refused and names the other document and version
JAGE_TEST(world, a_kept_version_another_object_hangs_on_opens_with_the_other_end_or_not_at_all) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    PairOverTheBorder t("editor-world-kept-both");
    ed::Session& s = t.s;
    std::vector<std::string> tied;
    const std::string west = "w/000_000", east = "w/001_000";
    const std::uint64_t box = t.f.stables[2];
    JAGE_CHECK(t.open && t.move(32, "w/000_000") && t.whole_in(east));
    const auto hangs = [&] { const sc::Document& d = *s.document(east)->doc; return d.is_ancestor(id_of(d, t.leader), id_of(d, box)); };
    const sc::Document& there = *s.document(east)->doc;
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(id_of(there, box).str())}, {"parent", j::Value(id_of(there, t.leader).str())}})).ok && hangs());
    JAGE_CHECK(s.reload_scenes({west, east}, tied, t.error) && t.whole_in(west));
    const std::string without = kept_of(s, west), with = kept_of(s, east);
    const std::uint64_t as_it_was = s.document(east)->doc->content_hash();
    const ed::CommandResult alone = open_kept(s, with);
    JAGE_CHECK(!alone.ok && alone.error.find(west) != std::string::npos && alone.error.find(without) != std::string::npos);
    JAGE_CHECK(s.document(east)->doc->content_hash() == as_it_was && t.whole_in(west) && !t.dirty("w/000_000") && !t.dirty("w/001_000") && t.copies(box) == 1);
    JAGE_CHECK(open_kept(s, with, without).ok && t.whole_in(east) && t.copies(box) == 1 && hangs() && s.run("world.save").ok && t.saved_whole_in("001_000") && saved_copies(t.f, box) == 1);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// Two editors that end with unsaved work, one after the other, each edit with an answer of Later in between: the copies of both lie there, as after two crashes
struct TwoCrashes : PairOverTheBorder {
    static constexpr const char* kWest = "w/000_000";
    static constexpr const char* kEast = "w/001_000";
    using PairOverTheBorder::PairOverTheBorder;
    bool nudge(ed::Session& in, const std::string& chunk, double x) {
        select_stable(in, chunk, own(chunk));
        return in.run("transform.move", obj({{"x", j::Value(x)}})).ok;
    }
    std::uint64_t own(const std::string& chunk) const { return f.stables[chunk == kWest ? 0 : 2]; }
    // the first one moves the pair from west to east, beside an edit of its own in each
    bool first() { return open && nudge(s, kWest, 1) && nudge(s, kEast, 1) && move(32, kWest) && whole_in(kEast); }
    bool ends(ed::Session& in) {
        const bool ok = in.write_recovery_copy(error);
        in.close_project();
        return ok;
    }
    // the second one sees the files and changes `chunk` alone
    bool second(const std::string& chunk) {
        ed::Session two;
        two.autosave_enabled = false;
        return two.open_project(f.dir, error) && open_at(two, 64).ok && nudge(two, chunk, 5) && ends(two);
    }
    ed::CommandResult answer(const char* choice) {
        JAGE_CHECK(s.open_project(f.dir, error));
        ed::CommandResult r = s.run("project.recover", obj({{"choice", j::Value(choice)}}));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        return r;
    }
    bool saved() { return open_at(s, 64).ok && s.run("world.save").ok; }
    // a version of a chunk that was closed: the first save names the files of today, the second replaces them
    bool replaced() { return !s.run("world.save").ok && s.run("world.save", obj({{"overwrite", j::Value(true)}})).ok; }
};
}  // namespace

// Bug: after two crashes with Later between them the copies of both opened, and an object the first had moved stood in both chunks or in none
JAGE_TEST(world, the_copies_of_two_crashes_bring_a_moved_object_back_once) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    for (const std::string chunk : {TwoCrashes::kWest, TwoCrashes::kEast}) {
        TwoCrashes t("editor-world-two-crashes");
        ed::Session& s = t.s;
        const std::string other = chunk == t.kWest ? t.kEast : t.kWest;
        JAGE_CHECK(t.first());
        const double newest = x_of(s, chunk, t.own(chunk)) - 1 + 5, older = x_of(s, other, t.own(other));
        JAGE_CHECK(t.ends(s) && t.second(chunk));
        // the newer editor had the pair where the files have it, and the older one's own edits come back beside it
        JAGE_CHECK(t.answer("keep").ok && t.whole_in(t.kWest) && x_of(s, chunk, t.own(chunk)) == newest && x_of(s, other, t.own(other)) == older && s.recoverable().empty());
        JAGE_CHECK(t.saved() && t.saved_whole_in("000_000"));
        // what did not open is a kept version, and with its other end it is the move
        const std::string with = kept_of(s, t.kEast), without = kept_of(s, t.kWest);
        JAGE_CHECK(!(chunk == t.kWest ? without : with).empty());
        JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    }
}

// Where something hangs on the move, the older end is kept as a version that names the other one
JAGE_TEST(world, a_copy_of_an_older_crash_that_another_object_hangs_on_is_kept_and_named) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    TwoCrashes t("editor-world-two-crashes-tied");
    ed::Session& s = t.s;
    const std::uint64_t box = t.own(t.kEast);
    JAGE_CHECK(t.first());
    const auto hangs = [&] { const sc::Document& d = *s.document(t.kEast)->doc; return d.is_ancestor(id_of(d, t.leader), id_of(d, box)); };
    const sc::Document& there = *s.document(t.kEast)->doc;
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(id_of(there, box).str())}, {"parent", j::Value(id_of(there, t.leader).str())}})).ok && hangs());
    JAGE_CHECK(t.ends(s) && t.second(t.kWest));
    const ed::CommandResult r = t.answer("keep");
    const std::string with = kept_of(s, t.kEast), without = kept_of(s, t.kWest);
    JAGE_CHECK(!r.ok && !with.empty() && !without.empty() && r.error.find(t.kWest) != std::string::npos && r.error.find(with) != std::string::npos && r.error.find(without) != std::string::npos);
    JAGE_CHECK(t.whole_in(t.kWest) && s.recoverable().empty() && t.saved() && t.saved_whole_in("000_000") && saved_copies(t.f, box) == 1);
    JAGE_CHECK(open_kept(s, with, without).ok && t.whole_in(t.kEast) && hangs() && t.replaced() && t.saved_whole_in("001_000") && saved_copies(t.f, box) == 1);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// One end whose copies are damaged, and one that is opened later out of the copies given up: the object stays where the files have it
JAGE_TEST(world, one_end_of_a_move_without_the_other_leaves_the_object_in_the_files_chunk) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    for (const bool damaged : {true, false}) {
        TwoCrashes t("editor-world-one-end");
        ed::Session& s = t.s;
        JAGE_CHECK(t.first() && t.ends(s));
        const std::string root = p::join(t.f.dir, "cache/recovery/documents");
        std::vector<p::FileInfo> left, copies;
        JAGE_CHECK(p::list_directory(root, left) && left.size() == 1);
        const std::string at = left.empty() ? root : p::join(root, left.front().name);
        JAGE_CHECK(p::list_directory(at, copies));
        if (damaged)
            for (const p::FileInfo& c : copies)
                for (const char* part : {"0", "1"}) {
                    const std::string scene = p::join(p::join(at, c.name), part);
                    sc::Document d;
                    std::vector<sc::Issue> issues;
                    if (c.directory && d.load(scene, issues) && id_of(d, t.own(t.kWest)).valid()) JAGE_CHECK(p::write_text(p::join(scene, "chunk.json"), "<<<<<<< HEAD\n{}\n"));
                }
        const ed::CommandResult r = t.answer(damaged ? "keep" : "restore");
        JAGE_CHECK(r.ok != damaged);
        if (damaged) JAGE_CHECK(t.saved() && t.saved_whole_in("000_000"));
        else {
            JAGE_CHECK(open_kept(s, kept_of(s, t.kWest)).ok && t.whole_in(t.kWest) && t.replaced() && t.saved_whole_in("000_000"));
            JAGE_CHECK(open_kept(s, kept_of(s, t.kEast)).ok && t.whole_in(t.kWest) && t.replaced() && t.saved_whole_in("000_000"));
        }
        JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    }
}

namespace {
// Two chunks open without a view, and a box that goes from the first to the second as a move over their border leaves it: both ends unsaved
struct MoveWithoutView {
    static constexpr const char *kWest = "w/000_000", *kEast = "w/001_000";
    WorldFixture f;
    ed::Session s;
    std::string error;
    explicit MoveWithoutView(const std::string& tag) : f(make_world(tag)) {}
    std::uint64_t box() const { return f.stables[0]; }
    std::string files(const char* key) const { return p::join(f.dir, std::string("scenes/w/chunks/") + key); }
    static void edited(ed::OpenDocument& d) { d.dirty = true; ++d.marks; ++d.revision; }
    bool opens(ed::Session& in) {
        in.autosave_enabled = false;
        if (!in.open_project(f.dir, error)) return false;
        (void)in.begin_world_editing("w");
        return in.load_scene(kWest, false, error) != nullptr && in.load_scene(kEast, false, error) != nullptr;
    }
    bool move() {
        ed::OpenDocument &from = *s.document(kWest), &to = *s.document(kEast);
        const sc::LocalId id = id_of(*from.doc, box());
        std::vector<sc::Issue> issues;
        const j::Value moved = from.doc->entity_json(id);
        if (!to.doc->entity_from_json(moved, {}, kEast, issues) || !from.doc->destroy(id)) return false;
        edited(from);
        edited(to);
        return stands_in(s, kEast);
    }
    bool stands_in(ed::Session& in, const std::string& chunk) const { return holds(in, chunk, box()) && !holds(in, chunk == kWest ? kEast : kWest, box()); }
    bool saved_in_one(const char* key) const { return saved_copies(f, box()) == 1 && saved_in(f, key, box()); }
    // the kept version of a chunk with this text in one of its files
    std::string kept_with(const ed::Session& in, const std::string& chunk, const std::string& text) const {
        for (const ed::KeptEntry& k : in.kept_versions()) {
            const std::string at = p::join(f.dir, "cache/recovery/kept/" + k.id + "/document");
            if (k.document != chunk) continue;
            for (const sc::DocumentFile& file : sc::document_files(at)) if (std::string is; p::read_text(p::join(at, file.name), is) && is.find(text) != std::string::npos) return k.id;
        }
        return {};
    }
    static bool warns(const ed::Session& in, const std::string& one, const std::string& other) {
        for (const ed::ConsoleEntry& e : in.console())
            if (e.severity == jage::core::Severity::Warning && e.message.find(one) != std::string::npos && e.message.find(other) != std::string::npos) return true;
        return false;
    }
};
}  // namespace

// Bug: a reload took a moved object out of files that another program had changed since, and the next save deleted that change unsaid
JAGE_TEST(unsaved, a_reload_that_keeps_a_move_keeps_what_another_program_changed_on_the_moved_object) {
    for (const bool child : {false, true}) {
        MoveWithoutView t("editor-unsaved-move-outside");
        ed::Session& s = t.s;
        JAGE_CHECK(t.opens(s) && t.move());
        const std::string text = child ? "Lamp of another program" : "2.71875";
        {
            sc::Document d;
            std::vector<sc::Issue> issues;
            JAGE_CHECK(d.load(t.files("000_000"), issues));
            const sc::LocalId box = id_of(d, t.box());
            if (child) (void)d.create(text, box);
            else d.find(box)->components["Transform"] = json(R"({"position": [24.0, 2.71875, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})");
            JAGE_CHECK(d.save(t.files("000_000"), issues));
        }
        JAGE_CHECK(s.reload_scene(t.kWest, t.error) && t.stands_in(s, t.kEast));
        const std::string kept = t.kept_with(s, t.kWest, text);
        JAGE_CHECK(!kept.empty() && t.warns(s, "Box 0.0", kept) && (!child || t.warns(s, text, kept)));
        JAGE_CHECK(s.run("world.save").ok && t.saved_in_one("001_000") && t.kept_with(s, t.kWest, text) == kept);
        s.close_project();
    }
}

// Bug: with the newest copy of the chunk it had moved to damaged, an object opened nowhere after a crash, and the next save took it from the files too
JAGE_TEST(unsaved, a_damaged_copy_of_the_chunk_an_object_moved_to_leaves_it_in_the_files_chunk) {
    for (const bool older : {false, true}) {
        MoveWithoutView t("editor-unsaved-move-damaged");
        JAGE_CHECK(t.opens(t.s));
        ed::OpenDocument& east = *t.s.document(t.kEast);
        east.doc->find(id_of(*east.doc, t.f.stables[2]))->name = "Edited before the move";
        t.edited(east);
        if (older) JAGE_CHECK(t.s.write_recovery_copy(t.error));
        JAGE_CHECK(t.move() && t.s.write_recovery_copy(t.error));
        t.s.close_project();
        // the copies that have the box, which had moved there
        const std::string root = p::join(t.f.dir, "cache/recovery/documents");
        std::vector<p::FileInfo> left, copies;
        JAGE_CHECK(p::list_directory(root, left) && left.size() == 1);
        const std::string at = left.empty() ? root : p::join(root, left.front().name);
        JAGE_CHECK(p::list_directory(at, copies));
        int damaged = 0;
        for (const p::FileInfo& c : copies)
            for (const char* part : {"0", "1"}) {
                const std::string scene = p::join(p::join(at, c.name), part);
                sc::Document d;
                std::vector<sc::Issue> issues;
                if (!c.directory || !d.load(scene, issues) || !id_of(d, t.box()).valid()) continue;
                JAGE_CHECK(p::write_text(p::join(scene, "chunk.json"), "<<<<<<< HEAD\n{}\n"));
                ++damaged;
            }
        JAGE_CHECK(damaged == 1);
        ed::Session next;
        JAGE_CHECK(t.opens(next));
        const ed::CommandResult r = next.run("project.recover", obj({{"choice", j::Value("keep")}}));
        JAGE_CHECK(r.ok == older && t.stands_in(next, t.kWest));
        const std::string kept = t.kept_with(next, t.kEast, "<<<<<<< HEAD");
        JAGE_CHECK(!kept.empty() && (older ? t.warns(next, t.kEast, kept) : r.error.find(kept) != std::string::npos));
        const ed::OpenDocument& now = *next.document(t.kEast);
        JAGE_CHECK((now.doc->find(id_of(*now.doc, t.f.stables[2]))->name == "Edited before the move") == older);
        JAGE_CHECK(next.run("world.save").ok && t.saved_in_one("000_000"));
        next.close_project();
    }
}

JAGE_TEST(world, a_save_keeps_an_unreadable_object_file_of_a_chunk_an_object_of_its_id_moves_into) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-unread");
    sc::Document from;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(from.load(p::join(f.dir, "scenes/w/chunks/000_000"), issues));
    const std::string file = p::join(f.dir, "scenes/w/chunks/001_000/objects/" + id_of(from, f.stables[1]).str() + ".json"), conflict = "<<<<<<< HEAD\n{}\n";
    JAGE_CHECK(!p::exists(file) && p::write_text(file, conflict));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error, now;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && holds(s, "w/001_000", f.stables[1]));
    const ed::CommandResult saved = s.run("world.save", obj({{"overwrite", j::Value(true)}}));
    if (!saved.ok) std::printf("    %s\n", saved.error.c_str());
    JAGE_CHECK(saved.ok && saved_copies(f, f.stables[1]) == 1 && saved_in(f, "001_000", f.stables[1]));
    JAGE_CHECK(p::read_text(file, now) && now == conflict);
}

// Bug: what stood of a joined edit whose roll-back was refused was a step of its document alone, so no undo of the world reached it
JAGE_TEST(world, what_stands_of_a_refused_joined_edit_is_a_step_of_the_worlds_history) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-joined");
    const std::string chunk = p::join(f.dir, "scenes/w/chunks/000_000");
    sc::LocalId parent, child;
    std::string file, stale;
    {
        sc::Document d;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.load(chunk, issues));
        parent = id_of(d, f.stables[0]);
        child = id_of(d, f.stables[1]);
        file = p::join(chunk, "objects/" + child.str() + ".json");
        JAGE_CHECK(p::read_text(file, stale) && d.reparent(child, parent, 0) && d.save(chunk, issues) && !p::exists(file));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::OpenDocument* d = s.load_scene("w/000_000", false, error);
    s.set_active("w/000_000");
    JAGE_CHECK(d != nullptr && s.world_editing() != nullptr);
    if (d == nullptr || s.world_editing() == nullptr) return;
    // the file comes back behind the open chunk, which streams only as long as its files are whole
    sc::Document disk;
    std::vector<sc::Issue> left;
    JAGE_CHECK(p::write_text(file, stale));
    (void)disk.load(chunk, left);
    d->doc->leave_unread(disk);
    // code past the commands puts the child where its stale file is: the batch cannot give it back there
    JAGE_CHECK(d->doc->unread_object(child, true) && d->doc->reparent(child, {}, 0));
    const sc::Result half = s.apply_joined(*d, sc::cmd_batch({sc::cmd_rename(parent, "Half"), sc::cmd_destroy(child), sc::cmd_destroy(sc::LocalId{9999})}));
    std::printf("    %s; %zu steps of the scene, %zu of the world\n", half.reason.c_str(), d->undo->undo_count(), s.world_editing()->undo.size());
    JAGE_CHECK(!half.ok && half.partial && d->dirty && d->undo->undo_count() == 1 && d->doc->find(parent)->name == "Half" && d->doc->find(child) == nullptr);
    JAGE_CHECK(s.world_editing()->undo == std::vector<std::vector<std::string>>{{"w/000_000"}});
    // the stale file is no obstacle any more: the world's undo takes the rest back
    sc::Document written;
    written.create("Child", {}, child);
    d->doc->own_root_files(written);
    const ed::CommandResult back = s.run("edit.undo");
    if (!back.ok) std::printf("    %s\n", back.error.c_str());
    JAGE_CHECK(back.ok && d->doc->find(parent)->name != "Half" && d->doc->find(child) != nullptr && s.world_editing()->undo.empty() && d->undo->undo_count() == 0);
}

// A document that may not be written, here one whose object has the id of a file that was not loaded, keeps no other document from being saved
JAGE_TEST(world, a_chunk_whose_object_has_the_id_of_a_file_that_was_not_loaded_is_refused_and_the_rest_is_saved) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-refused");
    const std::string chunk = p::join(f.dir, "scenes/w/chunks/001_000");
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.load(chunk, issues));
    // the object is read from a copy while its own file is away, and the file comes back
    const std::string id = id_of(d, f.stables[2]).str(), file = p::join(chunk, "objects/" + id + ".json"), copy = p::join(chunk, "objects/copied.json");
    std::string object, listing, now;
    j::Value listed;
    j::ParseError parse;
    JAGE_CHECK(p::read_text(file, object) && p::write_text(copy, object) && p::read_text(p::join(chunk, "chunk.json"), listing) && j::parse(listing, listed, parse));
    j::Array& order = listed.find("objects")->as_array();
    order.insert(order.begin(), j::Value("copied"));
    listing = j::write(listed) + "\n";
    JAGE_CHECK(p::write_text(p::join(chunk, "chunk.json"), listing) && p::remove_file(file));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    const auto rename = [&](const char* document, std::uint64_t stable, const char* name) { select_stable(s, document, stable); return s.run("entity.rename", obj({{"id", j::Value(s.primary().str())}, {"name", j::Value(name)}})).ok; };
    const auto name_on_disk = [&](const char* key, std::uint64_t stable) { sc::Document x; std::vector<sc::Issue> i; JAGE_CHECK(x.load(p::join(f.dir, std::string("scenes/w/chunks/") + key), i)); const sc::Entity* e = x.find(id_of(x, stable)); return e != nullptr ? e->name : std::string(); };
    JAGE_CHECK(rename("w/000_000", f.stables[0], "Free") && rename("w/001_000", f.stables[2], "Held") && p::write_text(file, object));
    const ed::CommandResult refused = s.run("world.save", obj({{"overwrite", j::Value(true)}}));
    std::printf("    %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("objects/" + id + ".json") != std::string::npos && refused.error.find("without=w/001_000") != std::string::npos);
    JAGE_CHECK(name_on_disk("000_000", f.stables[0]) != "Free");
    const ed::CommandResult rest = s.run("world.save", obj({{"without", j::Value("w/001_000")}}));
    if (!rest.ok) std::printf("    %s\n", rest.error.c_str());
    JAGE_CHECK(rest.ok && name_on_disk("000_000", f.stables[0]) == "Free" && s.document("w/001_000")->dirty);
    JAGE_CHECK(p::read_text(file, now) && now == object && p::read_text(copy, now) && now == object && p::read_text(p::join(chunk, "chunk.json"), now) && now == listing);
}

// An engine before the file step wrote world/save.journal, then one document after another: here its save ends after none, one and both.
JAGE_TEST(world, the_journal_of_an_older_engines_killed_save_is_mended_when_the_world_opens) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-older-journal");
    using Files = std::map<std::string, std::string>;
    const std::array<std::string, 2> keys{"000_000", "001_000"};
    const auto read = [&](const std::string& key) {
        Files out;
        const std::string folder = p::join(f.dir, "scenes/w/chunks/" + key);
        (void)p::read_text(p::join(folder, "chunk.json"), out["chunk.json"]);
        std::vector<p::FileInfo> all;
        (void)p::list_directory(p::join(folder, "objects"), all);
        for (const p::FileInfo& o : all) (void)p::read_text(p::join(folder, "objects/" + o.name), out["objects/" + o.name]);
        return out;
    };
    const auto put = [&](const std::string& key, const Files& files) {
        const std::string folder = p::join(f.dir, "scenes/w/chunks/" + key);
        for (const auto& [name, text] : read(key)) if (!files.contains(name)) JAGE_CHECK(p::remove_file(p::join(folder, name)));
        for (const auto& [name, text] : files) JAGE_CHECK(p::write_text(p::join(folder, name), text));
    };
    const auto entity = [&](const std::string& key, std::uint64_t stable) {
        sc::Document d;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.load(p::join(f.dir, "scenes/w/chunks/" + key), issues) && id_of(d, stable).valid());
        return d.entity_json(id_of(d, stable));
    };
    std::array<Files, 2> before, after;
    for (std::size_t i = 0; i < 2; ++i) before[i] = read(keys[i]);
    std::string error, journal;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        ed::scene_view(s).set_size(kW, kH);
        select_stable(s, "w/000_000", f.stables[1]);
        JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && holds(s, "w/001_000", f.stables[1]));
        select_stable(s, "w/001_000", f.stables[2]);
        JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(-32.0)}})).ok && holds(s, "w/000_000", f.stables[2]));
        JAGE_CHECK(s.run("world.save").ok && jage::streaming::streaming_cache_path(*s.project(), "w", "save.journal", journal, error));
    }
    for (std::size_t i = 0; i < 2; ++i) after[i] = read(keys[i]);
    const auto move = [&](std::uint64_t stable, const char* from, const char* to) {
        return j::Value(j::Object{{"stable", j::Value(sc::stable_ref_text(stable))}, {"from", j::Value(std::string("w/") + from)}, {"to", j::Value(std::string("w/") + to)}, {"payload", entity(to, stable)}});
    };
    const std::string moves = j::write(j::Value(j::Object{{"moves", j::Value(j::Array{move(f.stables[2], "001_000", "000_000"), move(f.stables[1], "000_000", "001_000")})}})) + "\n";
    const std::string moved = j::write_line(*entity("001_000", f.stables[1]).find("components"));
    for (std::size_t written = 0; written <= 2; ++written) {
        for (std::size_t i = 0; i < 2; ++i) put(keys[i], i < written ? after[i] : before[i]);
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(journal))) && p::write_text(journal, moves));
        if (written == 1) JAGE_CHECK(saved_copies(f, f.stables[1]) == 0 && saved_copies(f, f.stables[2]) == 2);  // lost and doubled until the open
        ed::Session s;
        s.autosave_enabled = false;
        const bool opened = s.open_project(f.dir, error);
        const ed::CommandResult open = opened ? open_at(s, 64) : ed::CommandResult::fail(error);
        JAGE_CHECK(open.ok);
        if (!open.ok) { std::printf("    %zu written: %s\n", written, open.error.c_str()); return; }
        JAGE_CHECK(!p::exists(journal));
        JAGE_CHECK(saved_copies(f, f.stables[1]) == 1 && saved_in(f, written == 0 ? "000_000" : "001_000", f.stables[1]));
        JAGE_CHECK(saved_copies(f, f.stables[2]) == 1 && saved_in(f, written == 0 ? "001_000" : "000_000", f.stables[2]));
        if (written != 0) JAGE_CHECK(j::write_line(*entity("001_000", f.stables[1]).find("components")) == moved);
    }
}

// Bug: a chunk the journal names that was there and did not load passed for an empty one, and the save of the journal's object removed every other object of it.
JAGE_TEST(world, the_journal_of_an_older_engine_waits_for_a_chunk_that_does_not_load) {
    const WorldFixture f = make_world("editor-world-journal-unread");
    const std::string from = p::join(f.dir, "scenes/w/chunks/000_000"), to = p::join(f.dir, "scenes/w/chunks/001_000");
    std::vector<sc::Issue> issues;
    j::Value payload;
    {
        // killed between the two documents: the object is in neither
        sc::Document left;
        JAGE_CHECK(left.load(from, issues) && id_of(left, f.stables[1]).valid());
        payload = left.entity_json(id_of(left, f.stables[1]));
        JAGE_CHECK(left.destroy(id_of(left, f.stables[1])) && left.save(from, issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error, journal;
    JAGE_CHECK(s.open_project(f.dir, error) && jage::streaming::streaming_cache_path(*s.project(), "w", "save.journal", journal, error));
    const j::Value move(j::Object{{"stable", j::Value(sc::stable_ref_text(f.stables[1]))}, {"from", j::Value("w/000_000")}, {"to", j::Value("w/001_000")}, {"payload", payload}});
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(journal))) && p::write_text(journal, j::write(j::Value(j::Object{{"moves", j::Value(j::Array{move})}})) + "\n"));
    std::vector<std::string> notes;
    using Fault = bool (*)(std::string_view);
    const auto waits = [&](const std::string& folder, Fault fault = nullptr) {
        const std::map<std::string, std::string> files = world_files(f.dir);
        notes.clear();
        error.clear();
        p::detail::set_listing_fault(fault);
        const bool mended = s.repair_world_save("w", notes, error);
        p::detail::set_listing_fault(nullptr);
        std::printf("    %s\n", error.c_str());
        return !mended && error.find(folder) != std::string::npos && notes.empty() && p::exists(journal) && world_files(f.dir) == files;
    };
    for (const std::string& side : {to, from}) {
        const std::string file = p::join(side, "chunk.json");
        std::string good;
        JAGE_CHECK(p::read_text(file, good) && p::write_text(file, "{"));
        JAGE_CHECK(waits(side));
        JAGE_CHECK(p::write_text(file, good));
    }
    static int looks = 0;
    looks = 0;
    JAGE_CHECK(waits(to, [](std::string_view folder) { return folder.ends_with("/chunks/001_000/objects") && ++looks == 1; }) && looks == 1);
    // the chunk loads again: the same journal is finished, and what it had is still there
    JAGE_CHECK(s.repair_world_save("w", notes, error) && notes.size() == 1 && !p::exists(journal));
    sc::Document arrived;
    JAGE_CHECK(arrived.load(to, issues) && id_of(arrived, f.stables[1]).valid() && id_of(arrived, f.stables[2]).valid() && id_of(arrived, f.stables[3]).valid());
}

// Repairing an interrupted world save writes and removes chunk files through FileTransaction so replaced content is kept in cache/recovery/kept.
JAGE_TEST(world, repair_world_save_keeps_replaced_files_in_kept_store_via_file_transaction) {
    const WorldFixture f = make_world("editor-world-repair-kept");
    const std::string from_dir = p::join(f.dir, "scenes/w/chunks/000_000");
    const std::string to_dir = p::join(f.dir, "scenes/w/chunks/001_000");
    std::vector<sc::Issue> issues;
    sc::Document from_doc, to_doc;
    JAGE_CHECK(from_doc.load(from_dir, issues) && to_doc.load(to_dir, issues));
    const sc::LocalId moved_id = id_of(from_doc, f.stables[0]);
    JAGE_CHECK(moved_id.valid());
    // Put the moved entity in both chunks, with a distinct external edit in the source chunk's object file.
    j::Value payload = from_doc.entity_json(moved_id);
    sc::Command add;
    add.type = sc::CommandType::CreateEntity;
    add.payload = payload;
    add.payload.set("id", j::Value(to_doc.next_id().str()));
    add.index = 0xFFFFFFFFu;
    JAGE_CHECK(sc::apply(to_doc, add).ok && to_doc.save(to_dir, issues));
    const std::string from_obj = p::join(from_dir, "objects/" + moved_id.str() + ".json");
    std::string obj_text;
    JAGE_CHECK(p::read_text(from_obj, obj_text));
    const std::string orig_name = from_doc.find(moved_id)->name;
    const std::size_t at = obj_text.find(orig_name);
    JAGE_CHECK(at != std::string::npos);
    obj_text.replace(at, orig_name.size(), "ForeignFromVersion");
    JAGE_CHECK(p::write_text(from_obj, obj_text));
    // Also add a missing moved entity so the restore branch runs through FileTransaction too.
    j::Value missing_payload = payload;
    const std::uint64_t missing_stable = sc::kFirstStableRef + 999111;
    missing_payload.set("stable", j::Value(sc::stable_ref_text(missing_stable)));
    missing_payload.set("name", j::Value("RestoredFromJournal"));

    ed::Session s;
    s.autosave_enabled = false;
    std::string error, journal;
    JAGE_CHECK(s.open_project(f.dir, error) && jage::streaming::streaming_cache_path(*s.project(), "w", "save.journal", journal, error));
    const j::Value moves(j::Object{{"moves", j::Value(j::Array{
        j::Value(j::Object{{"stable", j::Value(sc::stable_ref_text(f.stables[0]))}, {"from", j::Value("w/000_000")}, {"to", j::Value("w/001_000")}, {"payload", payload}}),
        j::Value(j::Object{{"stable", j::Value(sc::stable_ref_text(missing_stable))}, {"from", j::Value("w/000_000")}, {"to", j::Value("w/001_000")}, {"payload", missing_payload}}),
    })}});
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(journal))) && p::write_text(journal, j::write(moves) + "\n"));
    std::vector<std::string> notes;
    JAGE_CHECK(s.repair_world_save("w", notes, error) && !p::exists(journal));
    JAGE_CHECK(saved_copies(f, f.stables[0]) == 1 && saved_in(f, "001_000", f.stables[0]));
    JAGE_CHECK(saved_copies(f, missing_stable) == 1 && saved_in(f, "001_000", missing_stable));
    bool kept_from_edit = false, kept_to_before = false;
    for (const ed::KeptEntry& k : s.kept_versions()) {
        if (k.document != "files") continue;
        const std::string files_dir = p::join(f.dir, "cache/recovery/kept/" + k.id + "/files");
        if (k.what.find("w/000_000") != std::string::npos) {
            std::string kept_obj;
            const std::string at_kept = p::join(files_dir, "scenes/w/chunks/000_000/objects/" + moved_id.str() + ".json");
            if (p::read_text(at_kept, kept_obj) && kept_obj.find("ForeignFromVersion") != std::string::npos) kept_from_edit = true;
        }
        if (k.what.find("w/001_000") != std::string::npos) {
            if (p::exists(p::join(files_dir, "scenes/w/chunks/001_000/chunk.json"))) kept_to_before = true;
        }
    }
    JAGE_CHECK(kept_from_edit && kept_to_before);
}

// Reloading a chunk with an externally edited moved object keeps distinct kept steps and reports the new kept id directly.
JAGE_TEST(world, multi_doc_reload_keeps_one_kept_step_and_reports_the_new_kept_id) {
    MoveWithoutView t("editor-world-reload-kept-step");
    ed::Session& s = t.s;
    JAGE_CHECK(t.opens(s) && t.move());

    // Seed an earlier kept entry with the same (document, what) and a future wall timestamp.
    constexpr std::string_view kFiles = "the files on disk when a reload kept an unsaved move";
    const std::string stale_id = "9999999999999-1-1";
    const std::string stale_dir = p::join(t.f.dir, "cache/recovery/kept/" + stale_id);
    JAGE_CHECK(p::create_directories(stale_dir) && p::write_text(p::join(stale_dir, "state.json"),
        j::write(j::Value(j::Object{{"document", j::Value(MoveWithoutView::kWest)}, {"what", j::Value(std::string(kFiles))},
                                    {"kept_wall_ns", j::Value(p::wall_ns() + std::int64_t{60'000'000'000})}, {"bytes", j::Value(0)}}))));

    // Externally edit the moved entity's file in the source chunk on disk.
    const std::string west_dir = t.files("000_000");
    sc::Document disk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(disk.load(west_dir, issues) && id_of(disk, t.box()).valid());
    disk.find(id_of(disk, t.box()))->name = "EditedOutsideMove";
    JAGE_CHECK(disk.save(west_dir, issues));

    std::string error;
    JAGE_CHECK(s.reload_scene(MoveWithoutView::kWest, error) && t.stands_in(s, MoveWithoutView::kEast));

    std::string replaced_id, disk_id;
    for (const ed::KeptEntry& k : s.kept_versions()) {
        if (k.document != MoveWithoutView::kWest || k.id == stale_id) continue;
        if (k.what == "open when the scene was reloaded") replaced_id = k.id;
        if (k.what == kFiles) disk_id = k.id;
    }
    JAGE_CHECK(!replaced_id.empty() && !disk_id.empty());

    auto read_step = [&](const std::string& id) -> std::uint64_t {
        std::string txt;
        j::Value v;
        j::ParseError pe;
        if (!p::read_text(p::join(t.f.dir, "cache/recovery/kept/" + id + "/state.json"), txt) || !j::parse(txt, v, pe)) return 0;
        const j::Value* st = v.find("step");
        return st != nullptr && st->type() == j::Type::Int ? static_cast<std::uint64_t>(st->as_int()) : 0;
    };
    const std::uint64_t step_replaced = read_step(replaced_id), step_disk = read_step(disk_id);
    JAGE_CHECK(step_replaced != 0 && step_disk != 0 && step_disk != step_replaced);

    bool warned_new = false, warned_stale = false;
    for (const ed::ConsoleEntry& e : s.console()) {
        if (e.message.find(disk_id) != std::string::npos) warned_new = true;
        if (e.message.find(stale_id) != std::string::npos) warned_stale = true;
    }
    JAGE_CHECK(warned_new && !warned_stale);
}

// Bug: an object created at a point of another chunk got a new id there, and the object that had its first id was selected, so the next Delete took that
JAGE_TEST(world, what_a_command_creates_in_another_chunk_is_selected_there_and_nothing_else) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-created");
    const auto chunk = [&](const char* key) { return p::join(f.dir, std::string("scenes/w/chunks/") + key); };
    std::vector<sc::Issue> issues;
    std::set<std::uint64_t> old;
    {
        // chunk 000_000 has the ids that chunk 001_000 gives next
        sc::Document first, second;
        JAGE_CHECK(first.load(chunk("000_000"), issues) && second.load(chunk("001_000"), issues));
        for (std::uint32_t i = 0; i < 8; ++i) {
            const sc::LocalId id{second.next_id().value + i};
            if (first.find(id) != nullptr) continue;
            first.create("Decoy", {}, id).components["Transform"] = json(R"({"position": [10.0, 2.0, 10.0]})");
        }
        JAGE_CHECK(first.save(chunk("000_000"), issues));
        for (const sc::LocalId id : first.all()) old.insert(first.find(id)->stable);
        sc::Document prefab;
        prefab.set_name("post");
        prefab.set_prefab(true);
        prefab.create("Post", {}).components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0]})");
        sc::Project project;
        std::string error;
        JAGE_CHECK(project.open(f.dir, error) && project.add_document("post", "prefab") && project.save(error) && prefab.save(p::join(f.dir, "prefabs/post"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/000_000", f.stables[0]);
    const auto now = [&] { std::set<std::uint64_t> out; const sc::Document& d = *s.document("w/000_000")->doc; for (const sc::LocalId id : d.all()) out.insert(d.find(id)->stable); return out; };
    const auto selected = [&] { std::set<std::uint64_t> out; for (const sc::LocalId id : s.selection()) if (const sc::Entity* e = s.active()->doc->find(id); e != nullptr && !e->parent.valid()) out.insert(e->stable); return out; };
    const auto added = [&] { std::set<std::uint64_t> out; const std::set<std::uint64_t> all = now(); std::set_difference(all.begin(), all.end(), old.begin(), old.end(), std::inserter(out, out.end())); return out; };
    const auto at = [](const char* key, const char* value) { return std::pair<const char*, j::Value>{key, json(value)}; };
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id_of(*s.active()->doc, f.stables[0]).str()), j::Value(id_of(*s.active()->doc, f.stables[1]).str())})}})).ok && s.run("entity.copy").ok);
    struct Case { const char* command; j::Value args; std::size_t roots; bool selection_steps = true; };
    const Case cases[] = {
        {"object.create", obj({at("kind", "\"point-light\""), at("position", "[24, 5, 32]")}), 1},
        {"object.create", obj({at("kind", "\"cube\""), at("position", "[24, 5, 32]")}), 1},
        {"entity.paste", obj({}), 2},
        {"entity.paste", obj({at("position", "[24, 5, 32]")}), 2},
        {"csg.combine.create", obj({at("position", "[24, 5, 32]")}), 1, false},
        {"prefab.instantiate", obj({at("name", "\"Placed\""), at("path", "\"prefabs/post\""), at("position", "[24, 5, 32]")}), 1, false},
    };
    for (const Case& c : cases) {
        std::printf("    %s\n", c.command);
        select_stable(s, "w/001_000", f.stables[2]);
        const ed::CommandResult r = s.run(c.command, c.args);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        const std::set<std::uint64_t> made = added();
        JAGE_CHECK(r.ok && s.active()->name == "w/000_000" && selected().size() == c.roots && std::ranges::includes(made, selected()));
        if (const j::Value* id = r.value.find("created"); id != nullptr) JAGE_CHECK(id->as_string() == s.primary().str());
        // undo takes back these alone, redo selects them again
        JAGE_CHECK(s.undo().ok && now() == old && s.active()->name == "w/001_000" && selected_stable(s) == (c.selection_steps ? f.stables[2] : 0));
        JAGE_CHECK(s.redo().ok && added() == made && std::ranges::includes(made, selected()));
        if (!c.selection_steps) { JAGE_CHECK(s.undo().ok); continue; }
        JAGE_CHECK(s.active()->name == "w/000_000" && selected().size() == c.roots);
        // the next Delete takes them and no other
        JAGE_CHECK(s.run("entity.delete").ok && now() == old);
        JAGE_CHECK(s.undo().ok && s.undo().ok && now() == old);
    }
    // two copies pasted on the border: each goes to its own chunk, the answer names both, the first one's chunk is selected in
    select_stable(s, "w/001_000", f.stables[2]);
    const sc::Document& second = *s.document("w/001_000")->doc;
    const std::size_t before = second.entity_count();
    const ed::CommandResult r = s.run("entity.paste", obj({at("position", "[64, 5, 32]")}));
    const j::Value* copies = r.value.find("copies");
    JAGE_CHECK(r.ok && copies != nullptr && copies->as_array().size() == 2 && added().size() == 1 && second.entity_count() == before + 1);
    if (copies == nullptr || copies->as_array().size() != 2) return;
    const sc::Entity* here = s.document("w/000_000")->doc->find(sc::LocalId::parse(copies->as_array()[0].as_string()));
    const sc::Entity* there = second.find(sc::LocalId::parse(copies->as_array()[1].as_string()));
    JAGE_CHECK(here != nullptr && there != nullptr && here->name == "Box 0.0" && there->name == "Box 0.1" && added().contains(here->stable));
    JAGE_CHECK(s.active()->name == "w/000_000" && selected() == added());
    JAGE_CHECK(s.undo().ok && now() == old && second.entity_count() == before && selected_stable(s) == f.stables[2]);
    JAGE_CHECK(s.redo().ok && selected() == added() && second.entity_count() == before + 1);
}

// Bug: Escape in a drag of a streamed world took back a large move of files that ended meanwhile, and ended the editor with it
JAGE_TEST(world, a_drag_taken_back_leaves_a_large_file_step_that_ended_during_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-escape-files");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/000_000", f.stables[1]);
    const auto shown = [&] { const sc::Document& d = *s.document("w/000_000")->doc; const sc::LocalId id = id_of(d, f.stables[1]); return id.valid() ? d.entity_json(id) : j::Value(); };
    const std::string before = j::write_line(shown()), last = p::join(f.dir, "data/f99");
    const ed::Session::EditMark press = s.edit_mark();
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok && j::write_line(shown()) != before);
    s.frame_loop = true;
    ed::FilePlan plan("Make 100 files");
    for (int i = 0; i < 100; ++i) plan.write("data/f" + std::to_string(i), "content");
    bool made = false;
    s.run_files(std::move(plan), std::nullopt, [&](ed::Session&, const sc::Result& r, const ed::FileResult&) { made = r.ok; });
    JAGE_CHECK(!s.files_running().empty());
    s.finish_background();
    JAGE_CHECK(made && p::exists(last) && s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok);
    s.take_back(press);
    JAGE_CHECK(j::write_line(shown()) == before && s.files_running().empty() && p::exists(last));
    JAGE_CHECK(s.world_editing()->undo.size() == 1 && s.world_editing()->redo.empty());
    JAGE_CHECK(s.run("edit.undo").ok);
    s.finish_background();
    JAGE_CHECK(!p::exists(last) && j::write_line(shown()) == before && s.world_editing()->undo.empty());
}

// Chunk 000_000 gets the ids that chunk 001_000 gives next, chunk 001_000 two objects that stand in the other one's cell, and the project the prefab "post".
std::set<std::uint64_t> take_the_neighbours_ids(const WorldFixture& f, std::uint64_t (&stray)[2]) {
    const auto chunk = [&](const char* key) { return p::join(f.dir, std::string("scenes/w/chunks/") + key); };
    std::vector<sc::Issue> issues;
    std::set<std::uint64_t> old;
    sc::Document first, second, prefab;
    JAGE_CHECK(first.load(chunk("000_000"), issues) && second.load(chunk("001_000"), issues));
    for (std::uint64_t& stable : stray) {
        sc::Entity& e = second.create("Stray", {});
        e.components["Transform"] = json(R"({"position": [24.0, 2.0, 40.0]})");
        stable = e.stable;
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
        const sc::LocalId id{second.next_id().value + i};
        if (first.find(id) == nullptr) first.create("Decoy", {}, id).components["Transform"] = json(R"({"position": [10.0, 2.0, 10.0]})");
    }
    JAGE_CHECK(first.save(chunk("000_000"), issues) && second.save(chunk("001_000"), issues));
    for (const sc::LocalId id : first.all()) old.insert(first.find(id)->stable);
    prefab.set_name("post");
    prefab.set_prefab(true);
    prefab.create("Post", {}).components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0]})");
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(f.dir, error) && project.add_document("post", "prefab") && project.save(error) && prefab.save(p::join(f.dir, "prefabs/post"), issues));
    return old;
}

// Bug: the log kept the id an object got in its chunk, and a replay stopped at it when the chunk it is made in had given that id to another object
JAGE_TEST(world, a_logged_create_that_went_to_another_chunk_replays_when_its_id_there_is_taken_here) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-replay");
    std::uint64_t stray[2] = {};
    const std::set<std::uint64_t> old = take_the_neighbours_ids(f, stray);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    const auto now = [&] { std::set<std::uint64_t> out; const sc::Document& d = *s.document("w/000_000")->doc; for (const sc::LocalId id : d.all()) out.insert(d.find(id)->stable); return out; };
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("entity.copy").ok);
    const auto at = [](const char* key, const char* value) { return std::pair<const char*, j::Value>{key, json(value)}; };
    struct Case { const char* command; j::Value args; };
    const Case cases[] = {
        {"entity.create", obj({at("name", "\"Made\""), at("transform", "true")})},
        {"object.create", obj({at("kind", "\"cube\""), at("position", "[24, 5, 32]")})},
        {"entity.paste", obj({at("position", "[24, 5, 32]")})},
        {"entity.group", obj({at("position", "[24, 5, 32]")})},
        {"prefab.instantiate", obj({at("name", "\"Placed\""), at("path", "\"prefabs/post\""), at("position", "[24, 5, 32]")})},
        {"model.place", obj({at("path", "\"models/box.glb\""), at("position", "[24, 5, 32]")})},
        {"nav.volume.add", obj({at("position", "[24, 5, 32]")})},
    };
    for (const Case& c : cases) {
        std::printf("    %s\n", c.command);
        // ids used once are not used again: the neighbour's go on far above those the log holds
        s.set_active("w/000_000");
        JAGE_CHECK(s.apply(sc::cmd_create("Gap", {}, 0xFFFFFFFFu, sc::LocalId{s.active()->doc->next_id().value + 32})).ok && s.undo().ok && now() == old);
        select_stable(s, "w/001_000", f.stables[2]);
        const ed::CommandResult r = s.run(c.command, c.args);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && s.active()->name == "w/000_000" && s.primary().valid());
        if (!r.ok || s.active()->name != "w/000_000") continue;
        const sc::LocalId landed = s.primary();
        const std::uint64_t selected = selected_stable(s);
        const std::set<std::uint64_t> made = now();
        JAGE_CHECK(selected != 0 && made.size() > old.size() && s.undo().ok && now() == old);
        // the chunk it is made in gives that id to another object before the log runs again
        select_stable(s, "w/001_000", f.stables[2]);
        JAGE_CHECK(s.apply(sc::cmd_batch({sc::cmd_create("Taken", {}, 0xFFFFFFFFu, landed), sc::cmd_set_component(landed, "Transform", json(R"({"position": [88.0, 2.0, 32.0]})"))})).ok);
        const ed::CommandResult again = s.run(c.command, r.resolved);
        if (!again.ok) std::printf("    replay: %s\n", again.error.c_str());
        JAGE_CHECK(again.ok && now() == made && s.active()->name == "w/000_000" && selected_stable(s) == selected);
        if (again.ok) JAGE_CHECK(s.undo().ok);
        const sc::Entity* taken = s.document("w/001_000")->doc->find(landed);
        JAGE_CHECK(now() == old && taken != nullptr && taken->name == "Taken" && s.undo().ok);
    }
}

// Bug: these selected and answered with the id from before the move into the other chunk, where another object has it, and Delete then removed that one
JAGE_TEST(world, what_groups_prefabs_volumes_and_effects_make_in_another_chunk_is_selected_there_and_delete_takes_only_that) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-creators");
    std::uint64_t stray[2] = {};
    const std::set<std::uint64_t> old = take_the_neighbours_ids(f, stray);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    const auto now = [&] { std::set<std::uint64_t> out; const sc::Document& d = *s.document("w/000_000")->doc; for (const sc::LocalId id : d.all()) out.insert(d.find(id)->stable); return out; };
    const auto at = [](const char* key, const char* value) { return std::pair<const char*, j::Value>{key, json(value)}; };
    select_stable(s, "w/001_000", stray[0]);
    const sc::LocalId stray_id = s.primary(), other_id = id_of(*s.active()->doc, stray[1]);
    const std::vector<sc::LocalId> both{stray_id, other_id}, one_of_them{stray_id}, none;
    struct Case { const char* command; j::Value args; std::vector<sc::LocalId> select; const char* answer; const char* name; };
    const Case cases[] = {
        {"entity.group", obj({}), one_of_them, "created", "Group"},
        {"prefab.create", obj({at("name", "\"strayed\"")}), both, "created", ""},
        {"nav.volume.add", obj({at("position", "[24, 5, 32]")}), one_of_them, "created", "NavModifierVolume"},
        {"vfx.add", obj({at("effect", "\"smoke\"")}), none, "id", ""},
    };
    for (const Case& c : cases) {
        std::printf("    %s\n", c.command);
        s.set_active("w/001_000");
        s.select(c.select, c.select.empty() ? sc::LocalId{} : c.select.front());
        const std::size_t before = s.document("w/001_000")->doc->entity_count();
        const ed::CommandResult r = s.run(c.command, c.args);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && s.active()->name == "w/000_000");
        if (!r.ok || s.active()->name != "w/000_000") continue;
        const sc::Entity* made = s.active()->doc->find(s.primary());
        const j::Value* answer = r.value.find(c.answer);
        JAGE_CHECK(s.selection().size() == 1 && made != nullptr && !old.contains(made->stable) && (*c.name == 0 || made->name == c.name));
        JAGE_CHECK(answer != nullptr && answer->as_string() == s.primary().str());
        // what was there before the group keeps its id
        if (std::string_view(c.command) == "entity.group") JAGE_CHECK(s.active()->doc->find(stray_id) != nullptr && s.active()->doc->find(stray_id)->stable == stray[0]);
        const std::set<std::uint64_t> with = now();
        JAGE_CHECK(s.run("entity.delete").ok && now() == old);
        JAGE_CHECK(s.undo().ok && s.undo().ok && now() == old && s.document("w/001_000")->doc->entity_count() == before);
        JAGE_CHECK(s.redo().ok && now() == with && s.undo().ok && now() == old);
    }
    // undone, the prefab's files are gone too, also when its instance had gone to another chunk
    JAGE_CHECK(!p::exists(p::join(f.dir, "prefabs/strayed")));
    // several at once: each is named by its id there, those in the first one's chunk are selected
    select_stable(s, "w/001_000", f.stables[2]);
    const sc::LocalId one = s.active()->doc->next_id(), two = s.active()->doc->free_id(one), three = s.active()->doc->free_id(two);
    std::vector<sc::Command> steps;
    for (const auto& [id, place] : {std::pair{one, R"({"position": [24.0, 5.0, 32.0]})"}, std::pair{two, R"({"position": [88.0, 5.0, 32.0]})"}, std::pair{three, R"({"position": [28.0, 5.0, 32.0]})"}}) {
        steps.push_back(sc::cmd_create("Part", {}, 0xFFFFFFFFu, id));
        steps.push_back(sc::cmd_set_component(id, "Transform", json(place)));
    }
    JAGE_CHECK(s.apply(sc::cmd_batch(std::move(steps))).ok);
    const std::vector<sc::LocalId> there = s.select_created(std::vector<sc::LocalId>{one, two, three});
    JAGE_CHECK(there.size() == 3 && there[1] == two && s.active()->name == "w/000_000" && s.selection() == std::vector<sc::LocalId>({there[0], there[2]}) && s.primary() == there[0]);
    for (const sc::LocalId id : s.selection()) JAGE_CHECK(s.active()->doc->find(id) != nullptr && s.active()->doc->find(id)->name == "Part");
}

// Bug: models dropped over the border of two chunks were selected by their ids in one of them, so Delete took a stranger, and with a place in the list the drop failed
JAGE_TEST(world, models_dropped_over_a_border_are_selected_in_the_first_ones_chunk_and_no_stranger_with_them) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-drop-border");
    std::uint64_t stray[2] = {};
    const std::set<std::uint64_t> old = take_the_neighbours_ids(f, stray);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    const auto now = [&] { std::set<std::uint64_t> out; const sc::Document& d = *s.document("w/000_000")->doc; for (const sc::LocalId id : d.all()) out.insert(d.find(id)->stable); return out; };
    // the id the first model gets in its chunk is another object's in the next one
    JAGE_CHECK(s.load_scene("w/000_000", false, error) != nullptr);
    select_stable(s, "w/001_000", f.stables[2]);
    const sc::LocalId taken = s.document("w/000_000")->doc->next_id();
    JAGE_CHECK(s.apply(sc::cmd_batch({sc::cmd_create("Stranger", {}, 0xFFFFFFFFu, taken), sc::cmd_set_component(taken, "Transform", json(R"({"position": [88.0, 2.0, 32.0]})"))})).ok);
    const sc::Document& next = *s.document("w/001_000")->doc;
    const std::size_t before = next.entity_count();
    const std::uint64_t first = next.find(next.roots().front())->stable;
    const j::Value models = json(R"(["models/box.glb", "models/box.glb", "models/box.glb"])"), place = json("[62, 5, 32]");
    const ed::CommandResult r = s.run("asset.place", obj({{"paths", models}, {"position", place}}));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && s.active()->name == "w/000_000" && r.value.find("created")->as_array().size() == 3);
    std::vector<sc::LocalId> added;
    const sc::Document& here = *s.document("w/000_000")->doc;
    for (const sc::LocalId id : here.roots()) if (!old.contains(here.find(id)->stable)) added.push_back(id);
    JAGE_CHECK(!added.empty() && added.size() < 3 && s.selection() == added && s.primary() == added.back() && next.entity_count() > before);
    // the answer names the chunk each id counts in
    const j::Value* scenes = r.value.find("scenes");
    JAGE_CHECK(scenes != nullptr && scenes->as_array().size() == 3);
    for (std::size_t i = 0; scenes != nullptr && i < scenes->as_array().size(); ++i) {
        const ed::OpenDocument* in = s.document(scenes->as_array()[i].as_string());
        const sc::Entity* e = in != nullptr ? in->doc->find(sc::LocalId::parse(r.value.find("created")->as_array()[i].as_string())) : nullptr;
        JAGE_CHECK(e != nullptr && !old.contains(e->stable) && e->name != "Stranger" && (in->name == "w/000_000") == (i < added.size()));
    }
    const std::size_t placed = next.entity_count();
    JAGE_CHECK(s.run("entity.delete").ok && now() == old && next.entity_count() == placed && next.find(taken) != nullptr);
    JAGE_CHECK(s.undo().ok && s.undo().ok && now() == old && next.entity_count() == before);
    // dropped in front of the next chunk's first row: those that stay there stand in front of it
    select_stable(s, "w/001_000", f.stables[2]);
    const ed::CommandResult in_front = s.run("asset.place", obj({{"paths", models}, {"position", place}, {"index", j::Value(0.0)}}));
    if (!in_front.ok) std::printf("    %s\n", in_front.error.c_str());
    JAGE_CHECK(in_front.ok && next.entity_count() == placed && next.find(next.roots().front())->stable != first);
    JAGE_CHECK(s.undo().ok && now() == old && next.entity_count() == before && next.find(next.roots().front())->stable == first);
}

// Bug: a client's drop ended the re-home of the person's drag over a chunk border and took it into its own step, so Escape took the drop back
JAGE_TEST(world, a_clients_drop_during_a_drag_over_a_border_stays_when_the_drag_is_taken_back) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-escape-client");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/000_000", f.stables[1]);
    const double start = x_of(s, "w/000_000", f.stables[1]);
    const auto objects = [&] { return s.document("w/000_000")->doc->entity_count(); };
    ed::Seat client;
    client.name = "mcp-2";
    ed::Session::EditMark press;
    std::size_t added = 0;  // objects of the two models, their nodes with them
    // the person holds the object over the next chunk while the client's two models are placed
    const auto drag_and_drop = [&] {
        press = s.edit_mark();
        s.set_pointer_drag_active(true);
        {
            const ed::DeferWorldRehomeScope held(s, true);
            JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(40.0)}})).ok);
        }
        JAGE_CHECK(s.has_deferred_world_rehome() && x_of(s, "w/000_000", f.stables[1]) == start + 40);
        const std::size_t before = objects();
        {
            ed::SeatScope scope(s, &client);
            select_stable(s, "w/000_000", f.stables[0]);
            const ed::CommandResult r = s.run("asset.place", obj({{"paths", json(R"(["models/box.glb", "models/box.glb"])")}, {"position", json("[20, 5, 32]")}}));
            if (!r.ok) std::printf("    %s\n", r.error.c_str());
            JAGE_CHECK(r.ok);
        }
        std::printf("    %zu objects before the drop, %zu after it; the dragged one %s its chunk\n", before, objects(), holds(s, "w/000_000", f.stables[1]) ? "is in" : "left");
        JAGE_CHECK(objects() >= before + 2 && (added == 0 || objects() == before + added) && s.has_deferred_world_rehome() && holds(s, "w/000_000", f.stables[1]) && s.active()->name == "w/000_000");
        added = objects() - before;
    };
    drag_and_drop();
    const std::size_t placed = objects();
    s.set_pointer_drag_active(false);
    s.take_back(press);
    JAGE_CHECK(objects() == placed && x_of(s, "w/000_000", f.stables[1]) == start && !holds(s, "w/001_000", f.stables[1]) && !s.has_deferred_world_rehome());
    // let go instead: the object goes to its chunk, and its undo leaves the client's models
    select_stable(s, "w/000_000", f.stables[1]);
    drag_and_drop();
    s.set_pointer_drag_active(false);
    s.flush_world_rehome(true);
    JAGE_CHECK(holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]) && objects() == placed + added - 1);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok && x_of(s, "w/000_000", f.stables[1]) == start && objects() == placed + added);
}

// Bug: a material dropped on an object of another chunk coloured the object of the active chunk that has the same id
JAGE_TEST(world, a_material_dropped_on_another_chunks_object_colours_that_one_and_no_other_with_its_id) {
    if (!jage::test::require_native_backend("a drop in a streamed world")) return;
    const WorldFixture f = make_world("editor-world-material");
    const auto chunk = [&](const char* key) { return p::join(f.dir, std::string("scenes/w/chunks/") + key); };
    std::vector<sc::Issue> issues;
    sc::LocalId id;
    {
        // the active chunk gets an object with the id of the box aimed at, under the old way the one that was coloured
        sc::Document first, second;
        JAGE_CHECK(first.load(chunk("000_000"), issues) && second.load(chunk("001_000"), issues));
        id = id_of(second, f.stables[2]);
        JAGE_CHECK(id.valid() && first.find(id) == nullptr);
        first.create("Twin", {}, id).components = first.find(id_of(first, f.stables[0]))->components;
        JAGE_CHECK(first.save(chunk("000_000"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.run("material.new", obj({{"name", j::Value("Paint")}})).ok && s.run("asset.scan").ok && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    const auto material = [&](const char* document) {
        const ed::OpenDocument* d = s.load_scene(document, false, error);
        const sc::Entity* e = d != nullptr ? d->doc->find(id) : nullptr;
        return e != nullptr ? j::write_line(*e->components.at("MeshRenderer").find("material")) : std::string();
    };
    select_stable(s, "w/000_000", f.stables[0]);
    const std::string twin = material("w/000_000"), box = material("w/001_000");
    const float at[3] = {88, 4, 32};
    float x = 0, y = 0, depth = 0;
    JAGE_CHECK(!twin.empty() && !box.empty() && ed::world_to_view(s.camera, kWf, kHf, at, x, y, depth));
    const jage::ui::Rect view{0, 0, kWf, kHf};
    ed::SceneDrop drop;
    jage::ui::DragData held;
    held.type = "assets";
    held.items = {"materials/Paint.material.json"};
    jage::ui::DragEvent e{held, x, y, false, false, false, 0, false, jage::ui::DropPlace::Into, 0, {}, false};
    drop.over(s, view, e);
    std::printf("    over it: %s\n", e.verb.c_str());
    JAGE_CHECK(e.accepted && e.verb == "Set the material of Box 1.0" && s.active()->name == "w/000_000");
    drop.drop(s, view, e);
    std::printf("    twin %s, box %s\n", material("w/000_000") == twin ? "as before" : "coloured", material("w/001_000") == box ? "as before" : "coloured");
    JAGE_CHECK(material("w/000_000") == twin && material("w/001_000") != box && s.active()->name == "w/001_000");
    JAGE_CHECK(s.undo().ok && material("w/000_000") == twin && material("w/001_000") == box);
}

// Bug: a paste into another chunk kept the ids of the document it was made in, lifted that chunk's next id to theirs, and undo left it there
JAGE_TEST(world, a_paste_into_another_chunk_takes_its_ids_there_and_undo_leaves_both_files_as_they_were) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-paste-ids");
    const auto chunk = [&](const char* key) { return p::join(f.dir, std::string("scenes/w/chunks/") + key); };
    std::vector<sc::Issue> issues;
    std::string error;
    {
        // the chunk edited has ids far above those of its neighbour, as a converted scene does
        sc::Document first;
        JAGE_CHECK(first.load(chunk("000_000"), issues));
        first.create("Far", {}, sc::LocalId{229248399}).components["Transform"] = json(R"({"position": [10.0, 2.0, 10.0]})");
        JAGE_CHECK(first.save(chunk("000_000"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    const std::map<std::string, std::string> before = world_files(f.dir);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("entity.copy").ok);
    const std::uint32_t next = s.document("w/001_000") != nullptr ? s.document("w/001_000")->doc->next_id().value : [&] { sc::Document d; JAGE_CHECK(d.load(chunk("001_000"), issues)); return d.next_id().value; }();
    JAGE_CHECK(s.run("entity.paste", obj({{"position", json("[90, 5, 32]")}})).ok && s.active()->name == "w/001_000");
    const sc::Document& there = *s.document("w/001_000")->doc;
    std::printf("    next id %u, highest there now %u\n", next, there.saved_next_id() - 1);
    JAGE_CHECK(there.find(sc::LocalId{next}) != nullptr && there.saved_next_id() == next + 1);
    JAGE_CHECK(s.run("entity.delete", obj({{"ids", j::Value(j::Array{j::Value(sc::LocalId{next}.str())})}})).ok && s.undo().ok && s.undo().ok && s.run("world.save").ok);
    for (const auto& [file, hash] : world_files(f.dir)) {
        const auto was = before.find(file);
        if (was != before.end() && was->second == hash) continue;
        std::printf("    %s changed\n", file.c_str());
        JAGE_CHECK(false);
    }
    // a box that is moved there keeps its id, and undone it leaves nothing either
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(sc::LocalId{229248399}.str())})}})).ok && s.run("transform.move", obj({{"x", j::Value(80.0)}})).ok);
    JAGE_CHECK(s.active()->name == "w/001_000" && s.primary().value == 229248399 && s.undo().ok && s.run("world.save").ok && world_files(f.dir) == before);
}

// Two boxes swap chunks and the save is killed after one file: the next open finds each once, where it was; Cmd+S saves the world; an
// emptied new cell writes no chunk; a save drops the stale index and the next open packs the new chunk.
JAGE_TEST(world, an_interrupted_save_keeps_every_moved_box_once_and_a_save_drops_the_stale_index) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-save");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && holds(s, "w/001_000", f.stables[1]));
    select_stable(s, "w/001_000", f.stables[2]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(-32.0)}})).ok && holds(s, "w/000_000", f.stables[2]));
    // a conversion of the world holds its lock: the save waits for nothing and refuses
    {
        sc::Project held;
        JAGE_CHECK(held.open(f.dir, error));
        jage::platform::FileLock lock;
        JAGE_CHECK(lock.acquire(jage::streaming::world_lock_path(held, "w")));
        const ed::CommandResult refused = s.run("world.save");
        JAGE_CHECK(!refused.ok && s.document("w/000_000")->dirty);
    }
    // killed after the first file it writes: both boxes are where they were
    int writes = 0;
    ed::set_file_fault([&writes](std::string_view at) { return at.starts_with("write ") && ++writes > 1 ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(!s.run("world.save").ok && writes > 1);
    ed::set_file_fault({});
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    const ed::CommandResult reopened = open_at(s, 64);
    JAGE_CHECK(reopened.ok);
    if (!reopened.ok) { std::printf("    %s\n", reopened.error.c_str()); return; }
    JAGE_CHECK(saved_copies(f, f.stables[1]) == 1 && saved_in(f, "000_000", f.stables[1]));
    JAGE_CHECK(saved_copies(f, f.stables[2]) == 1 && saved_in(f, "001_000", f.stables[2]));
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok);
    select_stable(s, "w/001_000", f.stables[2]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(-32.0)}})).ok && s.run("world.save").ok);
    JAGE_CHECK(saved_copies(f, f.stables[1]) == 1 && saved_in(f, "001_000", f.stables[1]));
    JAGE_CHECK(saved_copies(f, f.stables[2]) == 1 && saved_in(f, "000_000", f.stables[2]));
    // Cmd+S in a chunk document saves every edited document of the world
    select_stable(s, "w/001_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(-32.0)}})).ok && s.active()->name == "w/000_000");
    JAGE_CHECK(s.run("scene.save").ok && !s.document("w/000_000")->dirty && !s.document("w/001_000")->dirty);
    JAGE_CHECK(saved_copies(f, f.stables[1]) == 1 && saved_in(f, "000_000", f.stables[1]));
    // a chunk another program wrote since: the save refuses and leaves it, overwrite=true replaces it
    const std::string outside_file = p::join(f.dir, "scenes/w/chunks/000_000/chunk.json");
    std::string outside_text;
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok && p::read_text(outside_file, outside_text) && p::write_text(outside_file, outside_text + " "));
    const ed::CommandResult outside = s.run("world.save");
    JAGE_CHECK(!outside.ok && outside.error.find("w/000_000 changed on disk") != std::string::npos && s.document("w/000_000")->dirty);
    JAGE_CHECK(s.run("world.save", obj({{"overwrite", j::Value(true)}})).ok && !s.document("w/000_000")->dirty);
    // into the cell without a chunk and back by undo: nothing is written for it
    look(s, 288);
    settle(s);
    select_stable(s, "w/004_000", f.stables[8]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(64.0)}})).ok && s.active()->name == "w/005_000");
    JAGE_CHECK(s.run("edit.undo").ok && s.run("world.save").ok && !p::exists(p::join(f.dir, "scenes/w/chunks/005_000")));
    // saved there: the stale index is gone, the next open packs the new chunk
    select_stable(s, "w/004_000", f.stables[8]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(64.0)}})).ok && s.run("world.save").ok && saved_in(f, "005_000", f.stables[8]));
    sc::Project project;
    JAGE_CHECK(project.open(f.dir, error) && !p::exists(jage::streaming::default_index_path(project, "w")));
    JAGE_CHECK(s.run("world.close").ok && open_at(s, 288).ok);
    jage::streaming::WorldIndex packed;
    JAGE_CHECK(jage::streaming::WorldIndex::read(jage::streaming::packed_index_path(project, "w", jage::streaming::PackageTarget::Client), packed, error));
    const std::uint32_t chunk = packed.find("005_000");
    const jage::streaming::PackageEntry* pe = chunk != jage::streaming::kNoChunk ? packed.package(jage::streaming::PackageTarget::Client, chunk) : nullptr;
    JAGE_CHECK(pe != nullptr && pe->present());
    JAGE_CHECK(s.run("world.close").ok);
    (void)p::remove_directory(f.dir);
}

// A gizmo drag across a border onto a local id the next chunk holds: the box lands under a fresh id, the drag goes on from where it
// stands, and the whole drag is one undo step.
JAGE_TEST(world, a_gizmo_drag_onto_a_taken_local_id_continues_in_one_step) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    WorldFixture f = make_world("editor-world-drag");
    // the second chunk takes the dragged box's local id for an entity of its own
    std::vector<sc::Issue> issues;
    sc::Document first, second;
    JAGE_CHECK(first.load(p::join(f.dir, "scenes/w/chunks/000_000"), issues) && second.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
    const sc::LocalId taken = id_of(first, f.stables[1]);
    JAGE_CHECK(taken.valid() && second.find(taken) == nullptr);
    second.create("Squatter", {}, taken).components["Transform"] = json(R"({"position": [120.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    JAGE_CHECK(second.save(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    s.tool = "move";
    select_stable(s, "w/000_000", f.stables[1]);
    const ed::CommandResult g = s.run("gizmo.pick", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    JAGE_CHECK(g.ok && g.value.find("origin") != nullptr);
    if (!g.ok || g.value.find("origin") == nullptr) return;
    const double ox = g.value.find("origin")->as_array()[0].as_double(), oy = g.value.find("origin")->as_array()[1].as_double();
    const auto drag = [&](double to) {
        return s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(ox)}, {"y0", j::Value(oy)}, {"x", j::Value(to)}, {"y", j::Value(oy)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    };
    // metres per pixel along x, measured by a drag of its own and undone
    JAGE_CHECK(drag(ox + 10).ok);
    const double per_pixel = (x_of(s, "w/000_000", f.stables[1]) - 40.0) / 10.0;
    JAGE_CHECK(per_pixel > 0 && s.run("edit.undo").ok && x_of(s, "w/000_000", f.stables[1]) == 40.0);
    const std::int64_t steps = status_int(s, "undo_steps");
    const double p1 = std::ceil(30.0 / per_pixel), p2 = std::ceil(45.0 / per_pixel);
    JAGE_CHECK(s.run("gizmo.pick", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}})).ok);
    JAGE_CHECK(drag(ox + p1).ok && s.active()->name == "w/001_000" && holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(id_of(*s.document("w/001_000")->doc, f.stables[1]) != taken);
    JAGE_CHECK(drag(ox + p2).ok);
    const double landed = x_of(s, "w/001_000", f.stables[1]);
    if (std::fabs(landed - (40.0 + p2 * per_pixel)) > 0.5) std::printf("    landed at %.3f, the drag put it at %.3f\n", landed, 40.0 + p2 * per_pixel);
    JAGE_CHECK(std::fabs(landed - (40.0 + p2 * per_pixel)) <= 0.5);
    JAGE_CHECK(status_int(s, "undo_steps") == steps + 1);
    JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]) && x_of(s, "w/000_000", f.stables[1]) == 40.0);
    JAGE_CHECK(s.document("w/001_000")->doc->find(taken) != nullptr && s.document("w/001_000")->doc->find(taken)->name == "Squatter");
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// A box on the Earth dragged over a border is in the next chunk with its new WorldPosition, in the frame of the world's origin.
JAGE_TEST(world, a_box_on_the_earth_moves_to_the_chunk_it_was_put_in) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::core::Vec3d home = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const auto ecef = [](const jage::core::Vec3d& v) { j::Array a; a.emplace_back(v.x); a.emplace_back(v.y); a.emplace_back(v.z); return j::Value(std::move(a)); };
    const WorldFixture f = make_world("editor-world-earth", [&](sc::Document& doc, WorldFixture& w) {
        doc.create("Earth", {}).components["WorldOrigin"] = obj({{"ecef", ecef(home)}, {"frame_ecef", ecef(home)}});
        sc::Entity* e = doc.find(id_of(doc, w.stables[1]));
        const j::Array& p = e->components["Transform"].find("position")->as_array();
        const jage::core::Vec3d at = jage::core::geo::from_local(jage::core::geo::enu_frame_at(home), {p[0].as_double(), p[1].as_double(), p[2].as_double()});
        e->components["WorldPosition"] = obj({{"ecef", ecef(at)}, {"rotation", json("[0, 0, 0, 1]")}});
    });
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(40.0)}})).ok);
    JAGE_CHECK(holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]) && x_of(s, "w/001_000", f.stables[1]) == 80.0);
    const auto place = [&](const sc::Document& doc) {
        const sc::Entity* e = doc.find(id_of(doc, f.stables[1]));
        if (e == nullptr || !e->components.contains("WorldPosition")) return -1e9;
        const j::Array& v = e->components.at("WorldPosition").find("ecef")->as_array();
        return jage::core::geo::to_local(jage::core::geo::enu_frame_at(home), {v[0].as_double(), v[1].as_double(), v[2].as_double()}).x;
    };
    JAGE_CHECK(std::fabs(place(*s.document("w/001_000")->doc) - 80.0) < 1e-3);
    JAGE_CHECK(s.run("world.save").ok);
    std::vector<sc::Issue> issues;
    sc::Document saved;
    JAGE_CHECK(saved.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues) && std::fabs(place(saved) - 80.0) < 1e-3);
    JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]) && std::fabs(place(*s.document("w/000_000")->doc) - 40.0) < 1e-3);
    // a drag in merged edits over the border keeps the object in its chunk until the button goes up, and is one step
    select_stable(s, "w/000_000", f.stables[1]);
    const sc::LocalId dragged = s.primary();
    const j::Array from = s.active()->doc->find(dragged)->components.at("Transform").find("position")->as_array();
    s.set_pointer_drag_active(true);
    {
        const ed::DeferWorldRehomeScope held(s, true);
        for (int i = 1; i <= 4; ++i) {
            j::Array to = from;
            to[0] = j::Value(40.0 + 10.0 * i);
            const sc::Result moved = s.apply(sc::cmd_set_property(dragged, "Transform", "position", j::Value(std::move(to))), i > 1);
            if (!moved.ok) std::printf("    move %d of the drag: %s\n", i, moved.reason.c_str());
            JAGE_CHECK(moved.ok && s.has_deferred_world_rehome() && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]));
        }
    }
    s.set_pointer_drag_active(false);
    s.flush_world_rehome(true);
    JAGE_CHECK(holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]) && std::fabs(place(*s.document("w/001_000")->doc) - 80.0) < 1e-3);
    JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]) && std::fabs(place(*s.document("w/000_000")->doc) - 40.0) < 1e-3);
    // a pair that stands apart, its place on the Earth 500 m east of its Transform: the move adds its 40 m and no more, and the box goes to
    // the cell nearest to its place, as a conversion puts it, not to the one of its Transform
    {
        sc::Document& doc = *s.document("w/000_000")->doc;
        sc::Entity* e = doc.find(id_of(doc, f.stables[1]));
        const j::Array& v = e->components.at("WorldPosition").find("ecef")->as_array();
        const auto frame = jage::core::geo::enu_frame_at(home);
        jage::core::Vec3d local = jage::core::geo::to_local(frame, {v[0].as_double(), v[1].as_double(), v[2].as_double()});
        local.x += 500.0;
        e->components["WorldPosition"] = obj({{"ecef", ecef(jage::core::geo::from_local(frame, local))}, {"rotation", json("[0, 0, 0, 1]")}});
    }
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(40.0)}})).ok);
    JAGE_CHECK(!holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(holds(s, "w/005_000", f.stables[1]) && x_of(s, "w/005_000", f.stables[1]) == 80.0 && std::fabs(place(*s.document("w/005_000")->doc) - 580.0) < 1e-3);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A box another entity of its chunk names by stable id or through a prefab override stays; a prefab instance placed in a chunk goes
// to the cell its prefab puts it in.
JAGE_TEST(world, references_by_stable_id_or_override_tie_a_box_and_a_prefab_instance_lands_where_it_expands) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-ties", [](sc::Document& doc, WorldFixture& fx) {
        sc::Project project;
        std::string error;
        JAGE_CHECK(project.open(fx.dir, error));
        (void)project.add_document("marker", "prefab");
        JAGE_CHECK(project.save(error));
        sc::Document marker;
        marker.set_prefab(true);
        marker.create("Marker", {}).components["Transform"] = json(R"({"position": [100.0, 0.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        std::vector<sc::Issue> issues;
        JAGE_CHECK(marker.save(scene_dir(project, "marker"), issues));
        sc::Entity& holder = doc.create("Holder", {});
        holder.components["Transform"] = json(R"({"position": [10.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        holder.components["FollowCamera"] = json("{\"target\": \"" + sc::stable_ref_text(fx.stables[0]) + "\"}");
        const sc::LocalId box1 = id_of(doc, fx.stables[1]);
        sc::Entity& pointer = doc.create("Pointer", {});
        pointer.components["Transform"] = json(R"({"position": [12.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        pointer.prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/marker", {sc::Override{"FollowCamera/target", j::Value(box1.str())}}});
        // an instance whose override names its own child, placed in the first cell by an override
        sc::Entity& mover = doc.create("Mover", {});
        const sc::LocalId mover_id = mover.id;
        sc::Entity& kid = doc.create("Kid", mover_id);
        kid.components["Transform"] = json(R"({"position": [0.0, 1.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        const sc::LocalId kid_id = kid.id;
        doc.find(mover_id)->prefab = std::make_unique<sc::PrefabInstance>(
            sc::PrefabInstance{"prefabs/marker", {sc::Override{"Transform/position", json("[20.0, 0.0, 20.0]")}, sc::Override{"FollowCamera/target", j::Value(kid_id.str())}}});
    });
    // the second chunk holds an entity under the kid's local id
    sc::LocalId kid_was;
    {
        std::vector<sc::Issue> issues;
        sc::Document first, second;
        JAGE_CHECK(first.load(p::join(f.dir, "scenes/w/chunks/000_000"), issues) && second.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
        const sc::Entity* kid = first.find_name("Kid");
        JAGE_CHECK(kid != nullptr && second.find(kid->id) == nullptr);
        if (kid == nullptr) return;
        kid_was = kid->id;
        second.create("Squatter", {}, kid_was).components["Transform"] = json(R"({"position": [120.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        JAGE_CHECK(second.save(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(64.0)}})).ok && holds(s, "w/000_000", f.stables[0]) && !holds(s, "w/001_000", f.stables[0]));
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(64.0)}})).ok && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]));
    JAGE_CHECK(status_int(s, "rehomes") == 0);
    s.set_active("w/000_000");
    const ed::CommandResult placed = s.run("prefab.instantiate", obj({{"name", j::Value("Placed")}, {"path", j::Value("prefabs/marker")}}));
    if (!placed.ok) std::printf("    %s\n", placed.error.c_str());
    JAGE_CHECK(placed.ok && s.active()->name == "w/001_000" && s.active()->doc->find_name("Placed") != nullptr && s.document("w/000_000")->doc->find_name("Placed") == nullptr);
    // an override moves the instance across the border: its kid takes a free id there, and the override that names the kid follows
    s.set_active("w/000_000");
    const sc::Entity* mover = s.document("w/000_000")->doc->find_name("Mover");
    JAGE_CHECK(mover != nullptr);
    if (mover == nullptr) return;
    JAGE_CHECK(s.apply(sc::cmd_set_override(mover->id, "Transform/position", json("[84.0, 0.0, 20.0]"))).ok);
    const ed::OpenDocument* second = s.document("w/001_000");
    const sc::Entity* moved = second != nullptr ? second->doc->find_name("Mover") : nullptr;
    const sc::Entity* kid = second != nullptr ? second->doc->find_name("Kid") : nullptr;
    JAGE_CHECK(moved != nullptr && kid != nullptr && s.document("w/000_000")->doc->find_name("Mover") == nullptr);
    if (moved == nullptr || kid == nullptr || moved->prefab == nullptr) return;
    JAGE_CHECK(kid->id != kid_was && second->doc->find(kid_was)->name == "Squatter");
    std::string target;
    for (const sc::Override& ov : moved->prefab->overrides) if (ov.path == "FollowCamera/target") target = ov.value.as_string();
    JAGE_CHECK(target == kid->id.str());
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// Adding to or toggling a selection stays in the active chunk's document; a pick that moved to another document undoes back to it.
JAGE_TEST(world, an_adding_pick_stays_in_its_document_and_undo_returns_to_the_document_a_pick_left) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    // an empty of the first chunk whose marker sits on the second chunk's box
    const WorldFixture f = make_world("editor-world-pick", [](sc::Document& doc, WorldFixture&) {
        sc::Entity& root = doc.create("Rig", {});
        root.components["Transform"] = json(R"({"position": [60.0, 3.0, 34.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        const sc::LocalId rig = root.id;
        doc.create("Marker", rig).components["Transform"] = json(R"({"position": [28.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    });
    // the second chunk holds an entity under the marker's local id
    {
        std::vector<sc::Issue> issues;
        sc::Document first, second;
        JAGE_CHECK(first.load(p::join(f.dir, "scenes/w/chunks/000_000"), issues) && second.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
        const sc::Entity* m = first.find_name("Marker");
        JAGE_CHECK(m != nullptr && second.find(m->id) == nullptr);
        if (m == nullptr) return;
        second.create("Squatter", {}, m->id).components["Transform"] = json(R"({"position": [120.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        JAGE_CHECK(second.save(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(pick_at(s, 40, 2, 34).ok && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[1]);
    const auto click = [&](const char* mode, float at_x = 88, float at_y = 2) {
        const float w[3] = {at_x, at_y, 34};
        float sx = 0, sy = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, w, sx, sy, depth));
        return s.run("viewport.pick", obj({{"x", j::Value(std::floor(static_cast<double>(sx)))}, {"y", j::Value(std::floor(static_cast<double>(sy)))}, {"mode", j::Value(mode)},
                                           {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    };
    // adding: the active chunk's marker there joins the selection, the other chunk's box does not
    const sc::Entity* marker = s.document("w/000_000")->doc->find_name("Marker");
    JAGE_CHECK(marker != nullptr);
    if (marker == nullptr) return;
    const sc::LocalId marker_id = marker->id;
    JAGE_CHECK(click("add").ok && s.active()->name == "w/000_000" && s.selection().size() == 2);
    JAGE_CHECK(std::find(s.selection().begin(), s.selection().end(), marker_id) != s.selection().end());
    // replacing: the selected marker is drawn in front of the box, so a click on it takes the marker and stays
    JAGE_CHECK(click("replace").ok && s.active()->name == "w/000_000" && s.selection().size() == 1 && s.primary() == marker_id);
    JAGE_CHECK(s.run("edit.undo").ok && s.selection().size() == 2);
    // beside the marker the pick moves to the box's chunk, and the first chunk's marker id names nothing there
    JAGE_CHECK(click("replace", 86.5f, 3.5f).ok && s.active()->name == "w/001_000" && selected_stable(s) == f.stables[2]);
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->name == "w/000_000" && s.selection().size() == 2);
    JAGE_CHECK(s.run("edit.redo").ok && s.active()->name == "w/001_000" && selected_stable(s) == f.stables[2]);
    // a query names the other chunk's box and its document, and leaves the active one
    const float w1[3] = {40, 2, 34};
    float qx = 0, qy = 0, qd = 0;
    JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, w1, qx, qy, qd));
    const ed::CommandResult query = s.run("viewport.pick", obj({{"x", j::Value(std::floor(static_cast<double>(qx)))}, {"y", j::Value(std::floor(static_cast<double>(qy)))}, {"mode", j::Value("none")},
                                                                 {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    const j::Value* doc = query.value.find("document");
    JAGE_CHECK(query.ok && doc != nullptr && doc->as_string() == "w/000_000" && query.value.find("hits")->as_array().size() == 1 && s.active()->name == "w/001_000");
    // undoing a create in a chunk leaves no removed id selected
    const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("Station")}}));
    JAGE_CHECK(made.ok && s.run("edit.undo").ok);
    const sc::LocalId gone = made.ok ? sc::LocalId::parse(made.value.find("created")->as_string()) : sc::LocalId{};
    JAGE_CHECK(std::find(s.selection().begin(), s.selection().end(), gone) == s.selection().end());
    for (const sc::LocalId id : s.selection()) JAGE_CHECK(s.active()->doc->find(id) != nullptr);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// A chunk stays when the always-loaded object it references is deleted: its reference is empty until the deletion is undone.
JAGE_TEST(world, deleting_an_always_loaded_target_empties_the_reference_and_undoing_it_fills_it_again) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-anchor", [](sc::Document& doc, WorldFixture& fx) {
        sc::Entity& anchor = doc.create("Anchor", {});
        anchor.components["Transform"] = json(R"({"position": [10.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        const sc::LocalId a = anchor.id;
        doc.find(id_of(doc, fx.stables[2]))->components["LodMember"] = json("{\"group\": \"" + a.str() + "\", \"level\": 0}");
    });
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(resident(s, "001_000"));
    const ed::OpenDocument* world = s.document("w");
    JAGE_CHECK(world != nullptr && world->doc->find_name("Anchor") != nullptr);
    s.set_active("w");
    const sc::LocalId anchor = world->doc->find_name("Anchor")->id;
    const ed::CommandResult del = s.run("entity.delete", obj({{"id", j::Value(anchor.str())}}));
    JAGE_CHECK(del.ok);
    settle(s);
    const auto filled = [&] {
        const jage::ecs::World* shown = ed::scene_view(s).shown_world();
        const jage::ecs::Entity e = shown != nullptr ? jage::ecs::find_stable(*shown, f.stables[2]) : jage::ecs::Entity{};
        const auto* member = e.valid() ? shown->get_read<jage::renderer::LodMember>(e) : nullptr;
        JAGE_CHECK(member != nullptr);
        return member != nullptr && shown->alive(jage::ecs::Entity::from_id(member->group.id));
    };
    JAGE_CHECK(resident(s, "001_000") && status_int(s, "failed") == 0 && !filled());
    JAGE_CHECK(s.run("edit.undo").ok);
    settle(s);
    JAGE_CHECK(resident(s, "001_000") && status_int(s, "failed") == 0 && filled());
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// Deleting an object of the always-loaded set empties the fields that name it in every chunk, open or not, as one step of the world's history.
JAGE_TEST(world, deleting_an_always_loaded_object_empties_fields_in_chunks_that_are_not_open_and_undo_brings_them_back) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-anchors", [](sc::Document& doc, WorldFixture& fx) {
        sc::Entity& anchor = doc.create("Anchor", {});
        anchor.components["Transform"] = json(R"({"position": [10.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        const sc::LocalId a = anchor.id;
        for (const std::size_t box : {std::size_t{2}, std::size_t{8}}) doc.find(id_of(doc, fx.stables[box]))->components["LodMember"] = json("{\"group\": \"" + a.str() + "\", \"level\": 0}");
    });
    const std::map<std::string, std::string> before = world_files(f.dir);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(resident(s, "001_000"));
    const ed::OpenDocument* world = s.document("w");
    JAGE_CHECK(world != nullptr && world->doc->find_name("Anchor") != nullptr && s.document("w/004_000") == nullptr);
    const std::string stable = sc::stable_ref_text(world->doc->find_name("Anchor")->stable);
    s.set_active("w");
    const ed::CommandResult del = s.run("entity.delete", obj({{"id", j::Value(world->doc->find_name("Anchor")->id.str())}}));
    JAGE_CHECK(del.ok && del.value.find("emptied") != nullptr && del.value.find("emptied")->as_array().size() == 2);
    settle(s);
    JAGE_CHECK(resident(s, "001_000") && status_int(s, "failed") == 0);
    JAGE_CHECK(named_by(s, "w/001_000", f.stables[2]).empty() && named_by(s, "w/004_000", f.stables[8]).empty());
    JAGE_CHECK(s.run("world.save").ok && opens_clean(f.dir));
    JAGE_CHECK(s.run("edit.undo").ok && s.document("w")->doc->find_name("Anchor") != nullptr);
    JAGE_CHECK(named_by(s, "w/001_000", f.stables[2]) == stable && named_by(s, "w/004_000", f.stables[8]) == stable);
    settle(s);
    JAGE_CHECK(resident(s, "001_000") && status_int(s, "failed") == 0);
    JAGE_CHECK(s.run("world.save").ok && world_files(f.dir) == before);
    JAGE_CHECK(s.run("edit.redo").ok && named_by(s, "w/004_000", f.stables[8]).empty());
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    // Bug: with the world document alone, as before the window's check of the world has ended, a delete read every file of every closed chunk.
    // It opens none, says so in its answer and in one line, and scene.empty_dead_names does the rest.
    ed::Session plain;
    plain.autosave_enabled = false;
    JAGE_CHECK(plain.open_project(f.dir, error) && plain.load_scene("w", true, error) != nullptr);
    plain.set_active("w");
    const ed::CommandResult alone = plain.run("entity.delete", obj({{"id", j::Value(plain.document("w")->doc->find_name("Anchor")->id.str())}}));
    JAGE_CHECK(alone.ok && alone.value.find("not_searched") != nullptr && alone.value.find("not_searched")->as_string() == "w" && alone.value.find("emptied") == nullptr);
    JAGE_CHECK(alone.value.find("hint") != nullptr && alone.value.find("hint")->as_string().contains("scene.empty_dead_names"));
    JAGE_CHECK(plain.document("w/001_000") == nullptr && plain.document("w/004_000") == nullptr);
    JAGE_CHECK(std::ranges::count_if(plain.console(), [](const ed::ConsoleEntry& e) { return e.message.contains("scene.empty_dead_names"); }) == 1);
    const ed::CommandResult rest = plain.run("scene.empty_dead_names");
    JAGE_CHECK(rest.ok && rest.value.find("count") != nullptr && rest.value.find("count")->as_int() == 2);
    JAGE_CHECK(named_by(plain, "w/001_000", f.stables[2]).empty() && named_by(plain, "w/004_000", f.stables[8]).empty());
    JAGE_CHECK(plain.run("scene.save-all").ok && opens_clean(f.dir));
    JAGE_CHECK(plain.run("edit.undo").ok && plain.run("edit.undo").ok && plain.run("scene.save-all").ok && world_files(f.dir) == before);
    (void)p::remove_directory(f.dir);
}

// Bug: the fields that named a deleted object stayed, and the saved world did not open again. A component's field and an instance's override
// are emptied with the object; one undo step brings all of it back, byte for byte.
JAGE_TEST(world, deleting_an_object_others_name_empties_their_fields_and_one_undo_brings_every_file_back) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-named", [](sc::Document& doc, WorldFixture& fx) {
        sc::Project project;
        std::string error;
        JAGE_CHECK(project.open(fx.dir, error));
        (void)project.add_document("marker", "prefab");
        JAGE_CHECK(project.save(error));
        sc::Document marker;
        marker.set_prefab(true);
        marker.create("Marker", {}).components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        marker.create("Lamp", marker.find_name("Marker")->id, {}, 0x4444555566660001ull);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(marker.save(scene_dir(project, "marker"), issues));
        const sc::LocalId rock = id_of(doc, fx.stables[3]);
        doc.find(id_of(doc, fx.stables[2]))->components["LodMember"] = json("{\"group\": \"" + rock.str() + "\", \"level\": 0}");
        doc.find(id_of(doc, fx.stables[2]))->components["Joint"] = json("{\"body_b\": \"" + rock.str() + "\"}");
        sc::Entity& pointer = doc.create("Pointer", {});
        pointer.components["Transform"] = json(R"({"position": [90.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        pointer.prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/marker", {sc::Override{"FollowCamera/target", j::Value(rock.str())}}});
    });
    const std::map<std::string, std::string> before = world_files(f.dir);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/001_000", f.stables[3]);
    const std::string rock = s.primary().str();
    const auto target = [&] {
        const sc::Entity* pointer = s.document("w/001_000")->doc->find_name("Pointer");
        for (const sc::Override& ov : pointer->prefab->overrides) if (ov.path == "FollowCamera/target") return ov.value.as_string();
        return std::string("no override");
    };
    JAGE_CHECK(target() == rock && named_by(s, "w/001_000", f.stables[2]) == rock);
    const ed::CommandResult del = s.run("entity.delete");
    JAGE_CHECK(del.ok && del.value.find("emptied") != nullptr && del.value.find("emptied")->as_array().size() == 3);
    JAGE_CHECK(target().empty() && named_by(s, "w/001_000", f.stables[2]).empty());
    // an empty body means the world: the joint goes instead
    const auto joined = [&] { const sc::Document& doc = *s.document("w/001_000")->doc; return doc.find(id_of(doc, f.stables[2]))->components.contains("Joint"); };
    JAGE_CHECK(!joined());
    JAGE_CHECK(std::ranges::count_if(s.console(), [](const ed::ConsoleEntry& c) { return c.message.starts_with("3 fields named Box 1.1 and are empty now: "); }) == 1);
    JAGE_CHECK(s.run("world.save").ok && opens_clean(f.dir));
    JAGE_CHECK(s.undo().ok && target() == rock && named_by(s, "w/001_000", f.stables[2]) == rock && holds(s, "w/001_000", f.stables[3]) && joined());
    JAGE_CHECK(s.run("world.save").ok && world_files(f.dir) == before);
    JAGE_CHECK(s.redo().ok && target().empty() && !holds(s, "w/001_000", f.stables[3]));
    // an object inside a prefab instance goes with the instance
    const sc::Document& chunk = *s.document("w/001_000")->doc;
    const std::string lamp = sc::stable_ref_text(sc::instance_stable_id(chunk.find_name("Pointer")->stable, 0x4444555566660001ull));
    JAGE_CHECK(s.undo().ok && s.apply(sc::cmd_set_component(id_of(chunk, f.stables[2]), "LodMember", json("{\"group\": \"" + lamp + "\", \"level\": 0}"))).ok);
    JAGE_CHECK(s.run("entity.delete", obj({{"id", j::Value(chunk.find_name("Pointer")->id.str())}})).ok && named_by(s, "w/001_000", f.stables[2]).empty());
    JAGE_CHECK(s.undo().ok && named_by(s, "w/001_000", f.stables[2]) == lamp);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// A world maintenance package 9 saved after a rock and an always-loaded object were deleted: three parts name the rock, two chunks the other.
// The open changes none of it; the command lists the fields, asks, and empties them in one step.
JAGE_TEST(world, a_world_saved_with_names_of_deleted_objects_opens_as_it_is_and_one_command_empties_them) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-gone-names", false);
    const std::string from = std::string(JAGE_REPO_ROOT) + "/engine/editor/tests/fixtures/world-with-gone-names";
    std::vector<std::string> folders{""};
    while (!folders.empty()) {
        const std::string at = folders.back();
        folders.pop_back();
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(p::list_directory(from + at, entries) && p::create_directories(tmp.path() + at));
        for (const p::FileInfo& e : entries) {
            const std::string name = at + "/" + std::string(e.name);
            std::vector<std::uint8_t> bytes;
            if (e.directory) folders.push_back(name);
            else JAGE_CHECK(p::read_file(from + name, bytes) && p::write_file(tmp.path() + name, bytes));
        }
    }
    std::string asked;
    const std::map<std::string, std::string> before = world_files(tmp.path());
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.install_console_sink();
        if (!world_stands(s, tmp.path(), 24)) return;
        ed::scene_view(s).set_size(kW, kH);
        const auto lines = [&](std::string_view what) { return std::ranges::count_if(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.contains(what) && e.severity == jage::core::Severity::Warning; }); };
        JAGE_CHECK(lines("3 documents have fields whose object was not found: w/000_000, w/001_000, w/004_000.") == 1 && lines("aaaaab") >= 1);
        JAGE_CHECK(std::ranges::none_of(s.console(), [](const ed::ConsoleEntry& e) { return e.severity == jage::core::Severity::Error && e.message.contains("LodMember"); }));
        JAGE_CHECK(std::ranges::none_of(s.documents(), [](const auto& d) { return d->dirty; }) && s.run("world.save").ok && world_files(tmp.path()) == before);
        // the line's object
        const auto line = std::ranges::find_if(s.console(), [](const ed::ConsoleEntry& e) { return e.message.contains("object \"Rock LOD0\"") && e.message.contains("aaaaab"); });
        JAGE_CHECK(line != s.console().end());
        if (line != s.console().end()) JAGE_CHECK(s.run("console.select", obj({{"sequence", j::Value(static_cast<double>(line->sequence))}})).ok && s.active()->doc->find(s.primary())->name == "Rock LOD0");
        // looked at, then declined
        const ed::CommandResult dry = s.run("scene.empty_dead_names", obj({{"dry_run", j::Value(true)}}));
        JAGE_CHECK(dry.ok && dry.value.find("count")->as_int() == 5 && dry.value.find("fields")->as_array().size() == 5 && dry.value.find("kept")->as_int() == 0 && !dry.value.find("emptied")->as_bool());
        bool yes = false;
        s.ask_empty_names = [&](const std::string& text) { asked = text; return yes; };
        JAGE_CHECK(!s.run("scene.empty_dead_names").ok && asked.starts_with("5 fields name objects that are gone:\nw/000_000: Rock LOD0 LodMember.group"));
        JAGE_CHECK(s.run("world.save").ok && world_files(tmp.path()) == before);
        yes = true;
        const ed::CommandResult done = s.run("scene.empty_dead_names");
        JAGE_CHECK(done.ok && done.value.find("count")->as_int() == 5 && done.value.find("emptied")->as_bool());
        JAGE_CHECK(named_by(s, "w/000_000", 0x1111222233330002ull).empty() && named_by(s, "w/004_000", 0x1111222233330005ull).empty());
        JAGE_CHECK(s.run("edit.undo").ok && named_by(s, "w/000_000", 0x1111222233330002ull) == "aaaaab" && !named_by(s, "w/004_000", 0x1111222233330005ull).empty());
        // the fixture stays a version 4 world: a save writes today's version into the three chunks it touches and changes nothing else
        std::map<std::string, std::string> saved = before;
        for (const char* chunk : {"000_000", "001_000", "004_000"}) {
            const std::string file = std::string("/scenes/w/chunks/") + chunk + "/chunk.json", old = "\"version\": 4";
            std::string text;
            JAGE_CHECK(p::read_text(from + file, text) && text.find(old) != std::string::npos);
            if (const std::size_t at = text.find(old); at != std::string::npos) text.replace(at, old.size(), "\"version\": " + std::to_string(sc::kSceneFormatVersion));
            saved[file] = jage::core::sha256(std::vector<std::uint8_t>(text.begin(), text.end())).hex();
        }
        JAGE_CHECK(s.run("world.save").ok && world_files(tmp.path()) == saved);
        JAGE_CHECK(s.run("edit.redo").ok && s.run("world.save").ok && s.run("scene.empty_dead_names").value.find("count")->as_int() == 0);
        s.ask_empty_names = nullptr;
    }
    JAGE_CHECK(opens_clean(tmp.path()));
}

// Bug: a name of an object inside a prefab instance was emptied by the open and by the next save when the instance could not be read whole.
constexpr std::uint64_t kLamp = 0x4444555566660001ull;
void write_marker(const std::string& dir, bool lamp) {
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir, error));
    if (project.document("marker") == nullptr) JAGE_CHECK(project.add_document("marker", "prefab") && project.save(error));
    sc::Document marker;
    marker.set_prefab(true);
    marker.create("Marker", {}).components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    if (lamp) marker.create("Lamp", marker.find_name("Marker")->id, {}, kLamp);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(marker.save(scene_dir(project, "marker"), issues, false));
}
// A box of chunk 001_000 names the lamp inside an instance of prefabs/marker that stands at `x`; `broken` changes the files before the open,
// `then` the open session. Neither the open nor two saves write another name, and the command keeps it: `kept` with a reason, or as a living one.
void a_lamps_name_stays(const std::string& tag, double x, const std::function<void(const std::string&)>& broken, const std::function<void(ed::Session&)>& then, int kept, std::string_view reason) {
    const WorldFixture f = make_world(tag, [&](sc::Document& doc, WorldFixture& fx) {
        write_marker(fx.dir, true);
        sc::Entity& pointer = doc.create("Pointer", {});
        pointer.components["Transform"] = json("{\"position\": [" + std::to_string(x) + ", 0.0, 10.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [1.0, 1.0, 1.0]}");
        pointer.prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/marker", {}});
        fx.stables.push_back(pointer.stable);
    });
    const std::string lamp = sc::stable_ref_text(sc::instance_stable_id(f.stables.back(), kLamp)), chunk = p::join(f.dir, "scenes/w/chunks/001_000");
    std::vector<sc::Issue> issues;
    sc::Document doc;
    JAGE_CHECK(doc.load(chunk, issues));
    doc.find(id_of(doc, f.stables[2]))->components["LodMember"] = json("{\"group\": \"" + lamp + "\", \"level\": 0}");
    JAGE_CHECK(doc.save(chunk, issues, false));
    if (broken) broken(f.dir);
    const std::map<std::string, std::string> before = world_files(f.dir);
    ed::Session s;
    s.autosave_enabled = false;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    JAGE_CHECK(std::ranges::none_of(s.documents(), [](const auto& d) { return d->dirty; }));
    if (then) then(s);
    select_stable(s, "w/001_000", f.stables[2]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok && s.run("world.save").ok && named_by(s, "w/001_000", f.stables[2]) == lamp);
    JAGE_CHECK(s.undo().ok && s.run("world.save").ok && world_files(f.dir) == before);
    const ed::CommandResult asked = s.run("scene.empty_dead_names");
    JAGE_CHECK(asked.ok && asked.value.find("count")->as_int() == 0 && asked.value.find("kept")->as_int() == kept);
    if (kept != 0) JAGE_CHECK(std::ranges::any_of(asked.value.find("reasons")->as_array(), [&](const j::Value& r) { return r.as_string().contains(reason); }));
    JAGE_CHECK(named_by(s, "w/001_000", f.stables[2]) == lamp && s.run("world.save").ok && world_files(f.dir) == before);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}
JAGE_TEST(world, a_name_into_an_instance_whose_prefab_is_missing_stays_through_open_save_and_command) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    a_lamps_name_stays("editor-world-prefab-missing", 90, [](const std::string& dir) { JAGE_CHECK(p::remove_directory(p::join(dir, "prefabs/marker"))); }, {}, 1, "prefab prefabs/marker is missing or does not read");
}
JAGE_TEST(world, a_name_into_an_instance_whose_prefab_is_in_a_merge_conflict_stays_through_open_save_and_command) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    a_lamps_name_stays("editor-world-prefab-conflict", 90, [](const std::string& dir) {
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(p::join(dir, "prefabs/marker/objects"), files) && !files.empty());
        for (const p::FileInfo& file : files) JAGE_CHECK(p::write_text(p::join(dir, "prefabs/marker/objects/" + std::string(file.name)), "<<<<<<< HEAD\n{}\n"));
    }, {}, 1, "prefab prefabs/marker has an object file that does not read");
}
JAGE_TEST(world, a_name_into_an_instance_whose_prefab_is_open_with_unsaved_changes_stays_through_open_save_and_command) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const auto edit = [](ed::Session& s, const std::function<void(const sc::Document&)>& with) {
        std::string error;
        JAGE_CHECK(s.load_scene("marker", false, error) != nullptr);
        s.set_active("marker");
        with(*s.active()->doc);
    };
    // the files lack the lamp, the open prefab has it
    a_lamps_name_stays("editor-world-prefab-added", 90, [](const std::string& dir) { write_marker(dir, false); }, [&](ed::Session& s) {
        edit(s, [&](const sc::Document& marker) {
            sc::Command add = sc::cmd_create("Lamp", marker.find_name("Marker")->id);
            add.stable = kLamp;
            JAGE_CHECK(s.apply(add).ok && marker.find_name("Lamp") != nullptr && marker.find_name("Lamp")->stable == kLamp);
        });
    }, 0, {});
    // the files have the lamp, the open prefab lacks it
    a_lamps_name_stays("editor-world-prefab-taken", 90, {}, [&](ed::Session& s) {
        edit(s, [&](const sc::Document& marker) { JAGE_CHECK(s.apply(sc::cmd_destroy(marker.find_name("Lamp")->id)).ok); });
    }, 1, "prefab prefabs/marker is open with unsaved changes");
}
JAGE_TEST(world, a_name_into_an_instance_of_another_chunk_stays_through_open_save_and_command) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    a_lamps_name_stays("editor-world-instance-elsewhere", 286, {}, {}, 0, {});
}

// A command may set a field to a name of no object: the save writes it as it is, and the command empties it.
JAGE_TEST(world, a_name_of_no_object_is_saved_as_it_is_until_the_command_empties_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-save-check");
    ed::Session s;
    s.autosave_enabled = false;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/001_000", f.stables[2]);
    JAGE_CHECK(s.apply(sc::cmd_set_component(s.primary(), "LodMember", json(R"({"group": "zzzzzz", "level": 0})"))).ok);
    JAGE_CHECK(s.run("world.save").ok && named_by(s, "w/001_000", f.stables[2]) == "zzzzzz" && !opens_clean(f.dir));
    JAGE_CHECK(s.run("scene.empty_dead_names").value.find("count")->as_int() == 1 && s.run("world.save").ok && opens_clean(f.dir));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// What a delete does with closed chunks: one that does not open is named, and a name stays, in the edited document as well, while an object there holds the same id.
JAGE_TEST(world, a_delete_names_the_chunk_it_cannot_reach_and_leaves_names_a_closed_chunk_answers) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-unreached", [](sc::Document& doc, WorldFixture& fx) {
        for (const char* name : {"Anchor", "Keeper", "Twin"}) {
            sc::Entity& e = doc.create(name, {});
            e.components["Transform"] = json(R"({"position": [10.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
            fx.stables.push_back(e.stable);
        }
        for (const auto& [box, named] : {std::pair{2, "Anchor"}, {8, "Anchor"}, {9, "Keeper"}, {3, "Twin"}}) doc.find(id_of(doc, fx.stables[static_cast<std::size_t>(box)]))->components["LodMember"] = json("{\"group\": \"" + doc.find_name(named)->id.str() + "\", \"level\": 0}");
    });
    // a merge left the twin's id in a chunk nobody opens
    const std::string far = p::join(f.dir, "scenes/w/chunks/003_000");
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(chunk.load(far, issues));
    chunk.create("Other twin", {}, {}, f.stables.back()).components["Transform"] = json(R"({"position": [200.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    JAGE_CHECK(chunk.save(far, issues, false));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    s.set_active("w");
    const auto remove = [&](const char* name) { return s.run("entity.delete", obj({{"id", j::Value(s.document("w")->doc->find_name(name)->id.str())}})); };
    JAGE_CHECK(p::write_text(p::join(f.dir, "scenes/w/chunks/004_000/chunk.json"), "<<<<<<< HEAD\n"));
    const ed::CommandResult anchor = remove("Anchor");
    JAGE_CHECK(anchor.ok && anchor.value.find("emptied")->as_array().size() == 1 && anchor.value.find("not_reached") != nullptr && anchor.value.find("not_reached")->as_array().front().as_string() == "w/004_000");
    JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) { return e.message.contains("1 chunk names what was deleted and did not open") && e.message.contains("w/004_000"); }));
    const std::string twin_id = sc::stable_ref_text(f.stables.back());
    const std::uint64_t keeper = f.stables[f.stables.size() - 2];
    JAGE_CHECK(s.apply(sc::cmd_set_component(s.document("w")->doc->find_name("Keeper")->id, "LodMember", json("{\"group\": \"" + twin_id + "\", \"level\": 0}"))).ok);
    const ed::CommandResult twin = remove("Twin");
    JAGE_CHECK(named_by(s, "w", keeper) == twin_id);
    JAGE_CHECK(twin.ok && (twin.value.type() != j::Type::Object || twin.value.find("emptied") == nullptr));
    JAGE_CHECK(s.load_scene("w/001_000", false, error) != nullptr && named_by(s, "w/001_000", f.stables[3]) == sc::stable_ref_text(f.stables.back()));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: a prefab made of an object gives its children new ids, and the closed chunks that named one were emptied instead of taking the new id.
JAGE_TEST(world, a_prefab_made_of_an_object_hands_its_childs_new_id_to_a_chunk_that_is_not_open) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-renamed", [](sc::Document& doc, WorldFixture& fx) {
        sc::Entity& nest = doc.create("Nest", {});
        nest.components["Transform"] = json(R"({"position": [10.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        const sc::LocalId root = nest.id;
        const sc::LocalId egg = doc.create("Egg", root).id;
        doc.find(id_of(doc, fx.stables[8]))->components["LodMember"] = json("{\"group\": \"" + egg.str() + "\", \"level\": 0}");
    });
    {
        // Bug: without the stream the line advised to empty the names, which would have taken those of objects that live on under a new id.
        ed::Session plain;
        plain.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(plain.open_project(f.dir, error) && plain.load_scene("w", true, error) != nullptr);
        plain.set_active("w");
        const sc::LocalId nest = plain.document("w")->doc->find_name("Nest")->id;
        const std::string old = sc::stable_ref_text(plain.document("w")->doc->find_name("Egg")->stable);
        plain.select({nest}, nest);
        const ed::CommandResult made = plain.run("prefab.create", obj({{"name", j::Value("Nestling")}}));
        const j::Value* const warned = made.ok ? made.value.find("warnings") : nullptr;
        JAGE_CHECK(warned != nullptr && std::ranges::any_of(warned->as_array(), [&](const j::Value& w) { return w.as_string().contains(old + " is now ") && w.as_string().contains("world.open"); }));
        JAGE_CHECK(std::ranges::none_of(plain.console(), [](const ed::ConsoleEntry& e) { return e.message.contains("scene.empty_dead_names"); }));
        JAGE_CHECK(plain.document("w/004_000") == nullptr && plain.run("edit.undo").ok);
    }
    ed::Session s;
    s.autosave_enabled = false;
    if (!world_stands(s, f.dir, 64)) return;
    JAGE_CHECK(s.document("w")->doc->find_name("Nest") != nullptr && s.document("w/004_000") == nullptr);
    ed::scene_view(s).set_size(kW, kH);
    s.set_active("w");
    const std::string was = sc::stable_ref_text(s.document("w")->doc->find_name("Egg")->stable);
    s.select({s.document("w")->doc->find_name("Nest")->id}, s.document("w")->doc->find_name("Nest")->id);
    JAGE_CHECK(s.run("prefab.create", obj({{"name", j::Value("Nest")}})).ok);
    const std::string now = named_by(s, "w/004_000", f.stables[8]);
    JAGE_CHECK(now.size() == 16 && now != was);
    JAGE_CHECK(s.run("world.save").ok && opens_clean(f.dir));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// Objects of these names in the always loaded set, each named by the LodMember of its boxes; their ids follow those of the boxes.
WorldFixture make_named_world(const std::string& tag, const std::vector<std::pair<std::string, std::vector<std::size_t>>>& named, const std::function<void(sc::Document&, WorldFixture&)>& extra = {}) {
    return make_world(tag, [&](sc::Document& doc, WorldFixture& fx) {
        for (const auto& [name, boxes] : named) {
            sc::Entity& e = doc.create(name, {});
            e.components["Transform"] = json(R"({"position": [10.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
            fx.stables.push_back(e.stable);
            const std::string id = e.id.str();
            for (const std::size_t box : boxes) doc.find(id_of(doc, fx.stables[box]))->components["LodMember"] = json("{\"group\": \"" + id + "\", \"level\": 0}");
        }
        if (extra) extra(doc, fx);
    });
}
// Another program has the box of a chunk name `target`.
void name_in_files(const WorldFixture& f, const std::string& chunk, std::size_t box, const std::string& target) {
    const std::string dir = p::join(f.dir, "scenes/w/chunks/" + chunk);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    doc.find(id_of(doc, f.stables[box]))->components["LodMember"] = json("{\"group\": \"" + target + "\", \"level\": 0}");
    JAGE_CHECK(doc.save(dir, issues, false));
}
// Takes in what ended beside the frames until `done`.
bool ended_beside(ed::Session& s, const std::function<bool()>& done) {
    const jage::test::HangDeadline wait(60);
    while (wait.open() && !done()) { s.finish_ended_background(); p::sleep_ns(1'000'000); }
    return done();
}
// The answer of a command of the window, and the documents the window's thread read for it.
struct Beside {
    ed::CommandResult first, answer;
    std::vector<std::string> read;
};
Beside run_beside(ed::Session& s, const char* command, j::Value params) {
    Beside out;
    const jage::core::FrameThread here("the test's frame");
    jage::core::reset_frame_load_waits();
    out.first = s.run(command, std::move(params));
    out.answer = out.first;
    if (out.first.later) JAGE_CHECK(ended_beside(s, [&] { return out.first.later(s, out.answer); }));
    for (const std::string& cause : jage::core::frame_load_waits().causes) if (cause.starts_with("a scene's document") || cause.starts_with("a document looked through")) out.read.push_back(cause);
    for (const std::string& cause : out.read) std::printf("    read on the frame: %s\n", cause.c_str());
    return out;
}
std::size_t count_in(const ed::CommandResult& r, const char* key) { const j::Value* const v = r.value.type() == j::Type::Object ? r.value.find(key) : nullptr; return v != nullptr ? v->as_array().size() : 0; }
bool says_only(const ed::CommandResult& r, const char* key, std::string_view document) { return count_in(r, key) == 1 && r.value.find(key)->as_array().front().as_string() == document; }
const sc::Entity* in_world(ed::Session& s, const char* name) { return s.document("w")->doc->find_name(name); }
j::Value the_id(ed::Session& s, const char* name) { return obj({{"id", j::Value(in_world(s, name)->id.str())}}); }
}  // namespace

// Bug: a delete in a window read every closed chunk that named the object on the window's thread.
JAGE_TEST(world, a_windows_delete_reads_the_closed_chunks_beside_its_frames_and_the_next_command_runs_it_first) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_named_world("editor-world-names-first", {{"Anchor", {2, 8}}, {"Keeper", {6}}});
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    s.autosave_enabled = false;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    s.set_active("w");
    s.frame_loop = s.open_world_in_background = true;
    const std::string name = sc::stable_ref_text(in_world(s, "Anchor")->stable);
    const Beside gone = run_beside(s, "entity.delete", the_id(s, "Anchor"));
    JAGE_CHECK(gone.first.ok && gone.first.later && gone.answer.ok && gone.read.empty());
    JAGE_CHECK(in_world(s, "Anchor") == nullptr && count_in(gone.answer, "emptied") == 2 && named_by(s, "w/001_000", f.stables[2]).empty() && named_by(s, "w/004_000", f.stables[8]).empty());
    JAGE_CHECK(s.run("edit.undo").ok && in_world(s, "Anchor") != nullptr && named_by(s, "w/004_000", f.stables[8]) == name);
    // the undo right after a delete that still reads is the undo of that delete
    JAGE_CHECK(s.document("w/003_000") == nullptr);
    const ed::CommandResult keeper = s.run("entity.delete", the_id(s, "Keeper"));
    JAGE_CHECK(keeper.ok && keeper.later && in_world(s, "Keeper") != nullptr);
    JAGE_CHECK(s.run("edit.undo").ok && in_world(s, "Keeper") != nullptr && s.document("w/003_000") != nullptr);
    JAGE_CHECK(s.run("edit.redo").ok && in_world(s, "Keeper") == nullptr && named_by(s, "w/003_000", f.stables[6]).empty());
    s.frame_loop = s.open_world_in_background = false;
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: the look for names of deleted objects read every chunk of the world on the window's thread.
JAGE_TEST(world, a_window_looks_for_dead_names_without_reading_a_chunk_on_its_own_thread) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-dead-beside");
    name_in_files(f, "004_000", 8, "zzzzzz");
    name_in_files(f, "003_000", 6, sc::stable_ref_text(0x1234123412341234ull));
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    s.autosave_enabled = false;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    s.set_active("w");
    s.frame_loop = s.open_world_in_background = true;
    s.ask_empty_names = [](const std::string&) { return true; };
    const Beside asked = run_beside(s, "scene.empty_dead_names", j::Value(j::Object{}));
    JAGE_CHECK(asked.first.ok && asked.first.later && asked.answer.ok && asked.read.empty());
    JAGE_CHECK(asked.answer.ok && asked.answer.value.find("count")->as_int() == 2 && asked.answer.value.find("emptied")->as_bool());
    JAGE_CHECK(named_by(s, "w/004_000", f.stables[8]).empty() && named_by(s, "w/003_000", f.stables[6]).empty());
    s.frame_loop = s.open_world_in_background = false;
    JAGE_CHECK(s.run("world.save").ok && opens_clean(f.dir) && s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: only entity.delete answered which chunks it could not reach.
JAGE_TEST(world, cut_and_the_prefab_commands_name_the_chunk_they_cannot_reach) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    static constexpr std::uint64_t kPostMarker = 0x4444555566660002ull;
    const WorldFixture f = make_named_world("editor-world-commands-unreached", {{"Anchor", {8}}, {"Nest", {}}}, [](sc::Document& doc, WorldFixture& fx) {
        const sc::LocalId egg = doc.create("Egg", doc.find_name("Nest")->id).id;
        doc.find(id_of(doc, fx.stables[9]))->components["LodMember"] = json("{\"group\": \"" + egg.str() + "\", \"level\": 0}");
        write_marker(fx.dir, true);
        sc::Project project;
        std::string error;
        JAGE_CHECK(project.open(fx.dir, error) && project.add_document("post", "prefab") && project.save(error));
        sc::Document post;
        post.set_prefab(true);
        const sc::LocalId top = post.create("Post", {}).id;
        post.find(top)->components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        sc::Entity& inner = post.create("Marker", top, {}, kPostMarker);
        inner.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        inner.prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/marker", {}});
        std::vector<sc::Issue> issues;
        JAGE_CHECK(post.save(scene_dir(project, "post"), issues, false));
        sc::Entity& pointer = doc.create("Pointer", {});
        pointer.components["Transform"] = json(R"({"position": [90.0, 0.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        pointer.prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/post", {}});
        fx.stables.push_back(pointer.stable);
    });
    // a part two prefabs deep gets a new id when the outer one is unpacked
    name_in_files(f, "003_000", 6, sc::stable_ref_text(sc::instance_stable_id(f.stables.back(), sc::instance_stable_id(kPostMarker, kLamp))));
    ed::Session s;
    s.autosave_enabled = false;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    for (const char* chunk : {"003_000", "004_000"}) JAGE_CHECK(p::write_text(p::join(f.dir, std::string("scenes/w/chunks/") + chunk + "/chunk.json"), "<<<<<<< HEAD\n"));
    s.set_active("w");
    JAGE_CHECK(says_only(s.run("entity.cut", the_id(s, "Anchor")), "not_reached", "w/004_000") && in_world(s, "Anchor") == nullptr);
    const sc::LocalId nest = in_world(s, "Nest")->id;
    s.select({nest}, nest);
    JAGE_CHECK(says_only(s.run("prefab.create", obj({{"name", j::Value("Nest")}})), "not_reached", "w/004_000"));
    select_stable(s, "w/001_000", f.stables.back());
    JAGE_CHECK(says_only(s.run("prefab.unpack"), "not_reached", "w/003_000"));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: a prefab command an agent asks for came back with an empty held answer, which counted as one still to come.
JAGE_TEST(world, an_agents_prefab_commands_answer_once_the_closed_chunks_were_looked_through) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_named_world("editor-world-agents-prefab", {{"Nest", {2}}, {"Plain", {}}});
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    s.autosave_enabled = false;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    s.set_active("w");
    s.frame_loop = s.open_world_in_background = true;
    {
        const ed::Session::Unattended nobody(s);
        const jage::core::McpCallScope call;
        const j::Value nest = obj({{"ids", j::Value(j::Array{j::Value(in_world(s, "Nest")->id.str())})}, {"name", j::Value("Nest")}});
        const Beside made = run_beside(s, "prefab.create", nest);
        JAGE_CHECK(made.first.later && made.answer.ok && in_world(s, "Nest") != nullptr && in_world(s, "Nest")->prefab != nullptr);
        // an answer that refuses comes back as one, too
        const Beside twice = run_beside(s, "prefab.create", nest);
        JAGE_CHECK(!twice.answer.ok && !twice.answer.error.empty());
    }
    s.frame_loop = s.open_world_in_background = false;
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: a delete knew what the closed chunks named when the world opened, not what their files had come to name since.
JAGE_TEST(world, a_delete_knows_what_a_closed_chunk_names_since_its_files_changed) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_named_world("editor-world-names-renewed", {{"Anchor", {2}}, {"Keeper", {3}}, {"Twin", {4}}});
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    s.set_active("w");
    s.frame_loop = s.open_world_in_background = true;
    const auto ref = [&](const char* name) { return sc::stable_ref_text(in_world(s, name)->stable); };
    // an agent's delete looks itself
    name_in_files(f, "003_000", 6, ref("Anchor"));
    {
        const ed::Session::Unattended nobody(s);
        const jage::core::McpCallScope call;
        const Beside gone = run_beside(s, "entity.delete", the_id(s, "Anchor"));
        JAGE_CHECK(gone.answer.ok && gone.read.empty() && in_world(s, "Anchor") == nullptr && count_in(gone.answer, "emptied") == 2 && named_by(s, "w/003_000", f.stables[6]).empty());
    }
    // a window looks when it has the focus again
    name_in_files(f, "004_000", 8, ref("Keeper"));
    s.check_disk();
    JAGE_CHECK(ended_beside(s, [&] { return !s.background_running("chunk-names"); }) && s.document("w/004_000") == nullptr);
    const Beside keeper = run_beside(s, "entity.delete", the_id(s, "Keeper"));
    JAGE_CHECK(keeper.answer.ok && in_world(s, "Keeper") == nullptr && named_by(s, "w/004_000", f.stables[8]).empty());
    // a chunk that closes says what it holds by then
    JAGE_CHECK(s.load_scene("w/000_000", false, error) != nullptr);
    name_in_files(f, "000_000", 0, ref("Twin"));
    JAGE_CHECK(s.reload_scene("w/000_000", error) && named_by(s, "w/000_000", f.stables[0]) == ref("Twin"));
    s.set_active("w");
    JAGE_CHECK(s.close_idle_chunk("w/000_000") && s.document("w/000_000") == nullptr);
    const Beside twin = run_beside(s, "entity.delete", the_id(s, "Twin"));
    JAGE_CHECK(twin.answer.ok && in_world(s, "Twin") == nullptr && named_by(s, "w/000_000", f.stables[0]).empty());
    s.frame_loop = s.open_world_in_background = false;
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A merge conflict left in an object's file: the world opens without that object, and what names it keeps the name for when the file is mended.
JAGE_TEST(world, a_name_of_an_object_whose_file_does_not_read_stays_and_the_world_opens) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-conflict", [](sc::Document& doc, WorldFixture& fx) {
        doc.find(id_of(doc, fx.stables[2]))->components["LodMember"] = json("{\"group\": \"" + id_of(doc, fx.stables[3]).str() + "\", \"level\": 0}");
    });
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(chunk.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
    const std::string rock = id_of(chunk, f.stables[3]).str(), file = p::join(f.dir, "scenes/w/chunks/001_000/objects/" + rock + ".json"), conflict = "<<<<<<< HEAD\n{}\n";
    JAGE_CHECK(p::write_text(file, conflict));
    ed::Session s;
    s.autosave_enabled = false;
    s.install_console_sink();
    std::string now;
    if (!world_stands(s, f.dir, 64)) return;
    ed::scene_view(s).set_size(kW, kH);
    select_stable(s, "w/001_000", f.stables[2]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(1.0)}})).ok && s.run("world.save", obj({{"overwrite", j::Value(true)}})).ok);
    JAGE_CHECK(named_by(s, "w/001_000", f.stables[2]) == rock && p::read_text(file, now) && now == conflict);
    const ed::CommandResult asked = s.run("scene.empty_dead_names");
    JAGE_CHECK(asked.ok && asked.value.find("count")->as_int() == 0 && asked.value.find("kept")->as_int() == 1);
    // a delete says which documents nobody could look into whole
    select_stable(s, "w/000_000", f.stables[0]);
    const ed::CommandResult del = s.run("entity.delete");
    JAGE_CHECK(del.ok && del.value.find("not_whole") != nullptr && del.value.find("not_whole")->as_array().size() == 1 && del.value.find("not_whole")->as_array().front().as_string() == "w/001_000");
    JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) { return e.message.starts_with("1 document was not read whole, so ") && e.message.ends_with(": w/001_000"); }));
    // and so does a command that gives objects new ids
    select_stable(s, "w/002_000", f.stables[4]);
    const sc::Document& two = *s.document("w/002_000")->doc;
    s.select({id_of(two, f.stables[4]), id_of(two, f.stables[5])}, id_of(two, f.stables[4]));
    const ed::CommandResult pair = s.run("prefab.create", obj({{"name", j::Value("Pair")}}));
    const j::Value* const said = pair.ok ? pair.value.find("warnings") : nullptr;
    JAGE_CHECK(said != nullptr && std::ranges::any_of(said->as_array(), [](const j::Value& w) { return w.as_string().starts_with("w/001_000 could not be read whole") && w.as_string().contains(" is now "); }));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// The preferences of a project closed with a world open bring the world back through world.open, never as bare chunk documents.
JAGE_TEST(world, a_project_closed_with_its_world_open_reopens_the_world_streamed) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-prefs");
    std::string error, pref;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(70.0)}, {"yaw", j::Value(1.25)}, {"pitch", j::Value(-0.5)}, {"fov", j::Value(45.0)}})).ok);
        select_stable(s, "w/000_000", f.stables[0]);
        pref = s.preferences_file();
        s.close_project();
    }
    std::string text;
    if (!p::read_text(pref, text)) std::printf("    no preferences at %s\n", pref.c_str());
    else if (text.size() < 2000) std::printf("    %s\n", text.c_str());
    JAGE_CHECK(p::read_text(pref, text) && text.find("\"w/000_000\"") == std::string::npos && text.find("\"world\": \"w\"") != std::string::npos);
    ed::Session again;
    again.autosave_enabled = false;
    JAGE_CHECK(again.open_project(f.dir, error) && again.world_editing() != nullptr && ed::scene_view(again).streamed() != nullptr);
    JAGE_CHECK(again.camera.x == 70.0f && again.camera.yaw == 1.25f && again.camera.pitch == -0.5f && again.camera.fov == 45.0f);
    for (const auto& d : again.documents()) JAGE_CHECK(again.in_edited_world(d->name) || d->name.find("w/") != 0);
    again.close_project();
    // a jage edit session neither reopens the world nor forgets it
    ed::Session once;
    once.autosave_enabled = false;
    once.reopen_world = false;
    JAGE_CHECK(once.open_project(f.dir, error) && once.world_editing() == nullptr);
    once.close_project();
    JAGE_CHECK(p::read_text(pref, text) && text.find("\"world\": \"w\"") != std::string::npos);
    (void)p::remove_file(pref);
    (void)p::remove_directory(f.dir);
}

namespace {
// A streamed world whose floors change what is metered while they arrive, under an automatic camera.
WorldFixture metered_world(const char* name) {
    WorldFixture f = make_world(name, [](sc::Document& doc, WorldFixture& f) {
        sc::Entity& sun = doc.create("Sun", {});
        sun.components["Transform"] = json(R"({"position": [0.0, 10.0, 0.0], "rotation": [-0.4, 0.2, 0.0, 0.9], "scale": [1.0, 1.0, 1.0]})");
        sun.components["Light"] = json(R"({"$v": 1, "kind": "Directional", "intensity": 0.01})");
        // a floor in each cell, so what arrives changes what is metered
        const j::Value grey = doc.find(id_of(doc, f.stables[0]))->components.at("MeshRenderer");
        for (int cell = 0; cell < 5; ++cell) {
            sc::Entity& floor = doc.create("Floor " + std::to_string(cell), {});
            char buf[200];
            std::snprintf(buf, sizeof buf, R"({"position": [%d.0, -1.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [60.0, 1.0, 60.0]})", 64 * cell + 32);
            floor.components["Transform"] = json(buf);
            floor.components["MeshRenderer"] = grey;
        }
    });
    sc::Document w;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.load(p::join(f.dir, "scenes/w"), issues));
    w.create("MainCamera", {}).components["Camera"] = json(R"({"$v": 2, "main": true, "exposure_mode": "Auto", "ev100": 4.0, "post_processing": true})");
    JAGE_CHECK(w.save(p::join(f.dir, "scenes/w"), issues));
    return f;
}
}  // namespace

// Bug: a world opened again showed its first pictures at the camera's own ev100, and what arrived after them moved the exposure away and back.
JAGE_TEST(world, a_streamed_world_opens_again_at_the_exposure_it_was_left_at) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = metered_world("editor-world-exposure");
    std::string error, pref;
    double left = 0;
    for (const bool again : {false, true}) {
        ed::Session s;
        s.autosave_enabled = false;
        s.frame_loop = s.open_world_in_background = true;
        JAGE_CHECK(s.open_project(f.dir, error));
        s.view_look = {};  // a window starts at a brightness that is not metered
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(kW, kH);
        if (!again) {
            const ed::CommandResult open = open_at(s, 64);
            JAGE_CHECK(open.ok && s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
            JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(64.0)}, {"y", j::Value(12.0)}, {"z", j::Value(70.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.6)}})).ok);
        }
        const jage::test::HangDeadline deadline(240.0);
        std::vector<std::uint8_t> before;
        double behind = 0;  // the furthest a picture was from what its view had metered
        const std::int64_t began = p::monotonic_ns();
        std::vector<double> at;
        // the exposures of the pictures of the world the panel showed, one for each that differs from the one before it
        const auto shown = [&](int least) {
            std::vector<double> evs;
            for (int n = 0; (n < least || v.streamed() == nullptr || v.stale()) && deadline.open(); ++n) {
                s.tick(0.016f);
                s.finish_ended_background();
                JAGE_CHECK(v.render_now(error, false));
                std::vector<std::uint8_t> px;
                if (v.streamed() == nullptr || !v.display().valid() || !v.read_display(px, error, false) || px == before) continue;
                before = std::move(px);
                const auto& st = v.renderer()->stats();
                evs.push_back(static_cast<double>(st.exposure_ev100));
                at.push_back(static_cast<double>(p::monotonic_ns() - began) / 1e9);
                behind = std::max(behind, static_cast<double>(std::fabs(st.exposure_ev100 - st.exposure_target_ev100)));
            }
            return evs;
        };
        const std::vector<double> evs = shown(12);
        const double rest = v.renderer() != nullptr ? static_cast<double>(v.renderer()->stats().exposure_ev100) : 0;
        const auto [low, high] = std::ranges::minmax(evs.empty() ? std::vector<double>{0} : evs);
        std::size_t away = 0;
        double until = at.empty() ? 0 : at.front();
        for (std::size_t i = 0; i < evs.size(); ++i) if (std::fabs(evs[i] - rest) > 1) { ++away; until = i + 1 < at.size() ? at[i + 1] : at[i]; }
        std::printf("    %s: %zu pictures between EV100 %.3f and %.3f, at rest %.3f; %zu of them more than 1 EV from it, for %.2f s; the furthest from its metering %.3f\n", again ? "opened again" : "first open", evs.size(), low, high,
                    rest, away, at.empty() ? 0 : until - at.front(), behind);
        JAGE_CHECK(v.streamed() != nullptr && !evs.empty() && rest > 6 && low > 5 && behind < 1.05);
        if (again) JAGE_CHECK(std::fabs(rest - left) < 0.05 && rest - low < 0.1 && high - rest < 0.1);
        left = rest;
        pref = s.preferences_file();
        s.close_project();
        s.shutdown();
    }
    (void)p::remove_file(pref);
}

namespace {
struct MeteredFlight { int missing = 0, flown = 0; double low = 1e9, high = -1e9, beyond = 0; bool met = false; };

// To and fro above metered_world's floors while they arrive; `before` runs before each picture with how far the exposure still has to go.
MeteredFlight fly_while_chunks_arrive(const WorldFixture& f, const std::function<void(ed::SceneView&, double)>& before = {}) {
    MeteredFlight out;
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    s.view_look = {};  // a window starts at a brightness that is not metered
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    // the floors' meshes stay unread until the camera flies: the view meters the empty sky first, and the change falls into the flight
    struct Held { Held() { jage::renderer::StreamedAssets::hold_reads(true); } ~Held() { jage::renderer::StreamedAssets::hold_reads(false); } };
    std::optional<Held> held(std::in_place);
    JAGE_CHECK(open_at(s, 64).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(64.0)}, {"y", j::Value(12.0)}, {"z", j::Value(70.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.6)}})).ok);
    const jage::test::HangDeadline deadline(240.0);
    constexpr double kFrame = 1.0 / 60;
    double ev = 0, target = 0;
    bool metered = false, waits = true;  // no whole picture is metered yet
    auto& [missing, flown, low, high, beyond, met] = out;  // met: a metering that would count at once came in that time
    while ((flown < 240 || waits) && deadline.open()) {
        if (metered && before) before(v, std::fabs(target - ev));
        if (metered) JAGE_CHECK(s.run("view.fly", obj({{"right", j::Value(flown / 240 % 2 == 0 ? 0.25 : -0.25)}})).ok);  // to and fro above the floors, however long they take
        if (flown == 20) held.reset();
        v.advance_clock(static_cast<float>(kFrame));
        s.tick(static_cast<float>(kFrame));
        s.finish_ended_background();
        JAGE_CHECK(v.render_now(error, false));
        if (v.streamed() == nullptr) continue;
        const auto& st = v.renderer()->stats();
        const double was = std::exchange(ev, static_cast<double>(st.exposure_ev100));
        target = static_cast<double>(st.exposure_target_ev100);
        if (metered) {
            // what the default volume's adaptation allows in a frame, the last hundredth in one step
            beyond = std::max(beyond, std::fabs(ev - was) - std::fabs(target - was) * (1 - std::exp(-kFrame / (target > was ? 0.4 : 1.5))) - 0.0101);
            low = std::min(low, target);
            high = std::max(high, target);
            met = met || (waits && std::fabs(target - was) > 1);
            missing += st.exposure_waits ? 1 : 0;
            ++flown;
        }
        waits = st.exposure_waits;
        metered = metered || !st.exposure_unmetered;
    }
    std::printf("    a flight of %.0f m, %d of %d pictures before a whole one: metered between EV100 %.3f and %.3f, the widest step beyond the adaptation %.4f\n", 0.25 * flown, missing, flown, low, high, beyond);
    JAGE_CHECK(deadline.open());
    return out;
}
}  // namespace

// Who flies off while the world still arrives sees its light adapt, never jump.
JAGE_TEST(world, a_flight_while_chunks_arrive_has_no_step_of_its_brightness) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const MeteredFlight o = fly_while_chunks_arrive(metered_world("editor-world-exposure-flight"));
    JAGE_CHECK(o.high - o.low > 1 && o.met && o.beyond <= 0);
}

// Bug: work that ended beside the frames of a flight set the brightness to its end at once.
JAGE_TEST(world, what_ends_beside_the_frames_of_a_flight_makes_no_step_of_its_brightness) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    enum class Work { Mirrored, Stencil, Click };
    for (const Work work : {Work::Mirrored, Work::Stencil, Work::Click}) {
        const char* const name = work == Work::Mirrored ? "the scan for mirrored materials" : work == Work::Stencil ? "the search for stencil" : "a click whose chunk opens";
        const WorldFixture f = metered_world("editor-world-exposure-beside");
        // a scene nobody opens, which only the project's scans read
        std::string error;
        std::vector<sc::Issue> issues;
        sc::Project project;
        sc::Document converted, aside;
        JAGE_CHECK(project.open(f.dir, error) && converted.load(p::join(f.dir, "scenes/main"), issues));
        aside.set_name("aside");
        sc::Entity& mirrored = aside.create("Mirrored", {});
        mirrored.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [-1.0, 1.0, 1.0]})");
        mirrored.components["MeshRenderer"] = converted.find(id_of(converted, f.stables[0]))->components.at("MeshRenderer");
        aside.create("Mask", {}).components["SpriteMask"] = json("{}");
        JAGE_CHECK(project.add_document("aside", "scene") && project.save(error) && aside.save(p::join(f.dir, "scenes/aside"), issues));
        struct Held {
            const Work work;
            void hold(bool on) const { if (work == Work::Mirrored) jage::renderer::FlippedScan::hold_for_test(on); else if (work == Work::Stencil) jage::renderer::hold_stencil_jobs(on); }
            explicit Held(Work w) : work(w) { hold(true); }
            ~Held() { hold(false); }
        };
        std::optional<Held> held(std::in_place, work);
        const jage::test::HangDeadline deadline(240.0);
        bool clicked = false;
        const auto ended = [&](ed::SceneView& v) {
            jage::renderer::Renderer& r = *v.renderer();
            if (work == Work::Click) return clicked;
            if (work == Work::Stencil) return r.stencil_active() || r.stencil_turns();
            for (std::uint32_t m = 0; m < r.materials().count(); ++m) if (r.material_is_flipped_in_census(m)) return true;
            return false;
        };
        bool early = false, late = false;
        double left = 0;  // how far the exposure had to go when the work was let go
        const MeteredFlight o = fly_while_chunks_arrive(f, [&](ed::SceneView& v, double to_go) {
            if (held && to_go > 2) {
                left = to_go;
                early = ended(v);
                held.reset();
                if (work == Work::Click) v.pick_when_open([&](const std::vector<sc::LocalId>&, const std::string&) { clicked = true; });
            } else if (work == Work::Click) {
                v.finish_pick();
            }
            if (!held) while (jage::jobs::outstanding() != 0 && deadline.open()) p::sleep_ns(1'000'000);  // the next picture has what ended
            late = ended(v);
        });
        std::printf("    %s: let go with %.3f EV to go, seen by the view before %d, after %d\n", name, left, early ? 1 : 0, late ? 1 : 0);
        JAGE_CHECK(left > 2 && !early && late && o.beyond <= 0);
    }
}

// The border arithmetic of the index: a root moved exactly onto a border goes to the cell the index gives that position.
JAGE_TEST(world, a_root_moved_onto_a_border_rehomes_into_the_cell_the_index_gives_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const double cell = 0x1.8732ade304d49p+1, border = 161.98040771484375;
    const jage::test::TempDir dir_tmp_1("editor-world-border", false);
    const std::string& dir = dir_tmp_1.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "Border", error));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
    doc.create("Walker", {}).components["Transform"] = json(R"({"position": [160.0, 0.0, 1.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));
    {
        sc::Project project;
        jage::streaming::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = cell;
        o.grid_set = true;
        o.count_x = 54;
        o.count_z = 1;
        jage::streaming::ConvertResult r;
        JAGE_CHECK(project.open(dir, error) && jage::streaming::convert_to_world(project, o, r, error));
        JAGE_CHECK(r.grid.count_x == 54 && jage::streaming::grid_lookup(r.grid).cell_of(border, 1.0) == 53);
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir, error) && s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(160.0)}, {"y", j::Value(10.0)}, {"z", j::Value(1.0)}})).ok);
    std::string walker_doc;
    for (const auto& d : s.documents()) if (d->doc->find_name("Walker") != nullptr) walker_doc = d->name;
    if (walker_doc.empty()) { std::string e2; (void)s.load_scene("w/052_000", false, e2); walker_doc = "w/052_000"; }
    s.set_active(walker_doc);
    const sc::Entity* walker = s.active() != nullptr ? s.active()->doc->find_name("Walker") : nullptr;
    JAGE_CHECK(walker != nullptr);
    if (walker == nullptr) return;
    s.select({walker->id}, walker->id);
    char value[96];
    std::snprintf(value, sizeof value, "[%.17g, 0.0, 1.0]", border);
    JAGE_CHECK(s.run("property.set", obj({{"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json(value)}})).ok);
    JAGE_CHECK(s.active()->name == "w/053_000" && s.active()->doc->find_name("Walker") != nullptr);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(dir);
}

// Paced at 60 frames a second with Environment::dynamic_gi enabled (scene clipmap on), the chunks around the camera show within half a second of a teleport.
JAGE_TEST(world, a_teleport_shows_the_chunks_around_the_camera_within_half_a_second_at_60_hz) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world(
        "editor-world-teleport",
        [](sc::Document& doc, WorldFixture&) {
            sc::Entity& env = doc.create("Environment", {});
            env.components["Environment"] = json(R"({"dynamic_gi": true})");
        },
        false);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    int frames = 600;
    const auto measure = [&]() {
        look(s, 32);
        const std::int64_t s0 = p::monotonic_ns();
        settle(s, 120.0);
        const double settle_s = static_cast<double>(p::monotonic_ns() - s0) / 1e9;
        JAGE_CHECK(!resident(s, "003_000") && !resident(s, "004_000"));
        look(s, 288);
        const std::int64_t t0 = p::monotonic_ns();
        std::int64_t next = t0;
        frames = 0;
        for (; frames < 600; ++frames) {
            JAGE_CHECK(v.render_now(error));
            if (resident(s, "003_000") && resident(s, "004_000") && status_int(s, "pending_assets") == 0) break;
            next += 16'666'667LL;
            const std::int64_t now = p::monotonic_ns();
            if (now < next) p::sleep_ns(next - now);
            next = std::max(next, p::monotonic_ns());
        }
        const double seconds = static_cast<double>(p::monotonic_ns() - t0) / 1e9;
        std::printf("    teleport: settle %.3f s, %d frames, %.3f s at 60 Hz, %lld late\n",
                    settle_s, frames + 1, seconds, static_cast<long long>(status_int(s, "late")));
        JAGE_CHECK(resident(s, "003_000") && resident(s, "004_000") && status_int(s, "pending_assets") == 0);
        return seconds;
    };
    jage::test::timing_bound("editor.world teleport at 60 Hz", jage::test::Bound::Below, 0.5, "s", measure);
    // the client's lead alone would take 30 frames
    JAGE_CHECK(v.renderer() != nullptr && v.renderer()->scene_clipmap() != nullptr);
    JAGE_CHECK(resident(s, "003_000") && resident(s, "004_000") && status_int(s, "pending_assets") == 0 && frames + 1 < 30);
    JAGE_CHECK(s.run("world.close").ok);
    (void)p::remove_directory(f.dir);
}

// A model imported while the world is open binds in the chunk whose box takes its mesh.
JAGE_TEST(world, a_model_imported_while_the_world_is_open_binds_in_its_chunk) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-import");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 32);
    settle(s);
    const std::int64_t failures = status_int(s, "asset_failures");
    a::Model model;
    a::MeshData other = box();
    other.name = "Crate";
    other.primitives.front().name = "Crate";
    model.meshes = {other};
    a::MaterialData m;
    m.name = "Red";
    m.base_color = {0.8f, 0.1f, 0.1f, 1};
    model.materials = {m};
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/crate.glb"), a::save_glb(model)));
    std::string mesh;
    // the Assets panel's scan: the index changes without a watcher event
    {
        const auto lock = s.asset_lock();
        JAGE_CHECK(s.assets() != nullptr);
        if (s.assets() == nullptr) return;
        s.assets()->scan();
        mesh = sub_id(*s.assets(), "mesh:Crate");
    }
    s.touch("assets");
    JAGE_CHECK(!mesh.empty());
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("property.set", obj({{"type", j::Value("MeshRenderer")}, {"field", j::Value("mesh")}, {"value", j::Value(mesh)}})).ok);
    settle(s);
    std::printf("    resident %d, asset failures %lld (%lld before), failed %lld\n", resident(s, "000_000") ? 1 : 0, static_cast<long long>(status_int(s, "asset_failures")), static_cast<long long>(failures), static_cast<long long>(status_int(s, "failed")));
    JAGE_CHECK(resident(s, "000_000") && status_int(s, "asset_failures") == failures && status_int(s, "failed") == 0);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

namespace {
bool ran(ed::Session& s, const char* command, const j::Value& args = j::Value(j::Object{})) {
    const ed::CommandResult r = s.run(command, args);
    if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
    return r.ok;
}
}  // namespace

// A material, a picture and a model changed while the world is open show in its chunks as in a world opened afterwards: the renderer,
// the open world, the camera and the selection stay, and the earlier ones draw until the new ones are in.
JAGE_TEST(world, a_changed_material_texture_or_model_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const auto picture = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        a::Image img;
        img.width = img.height = 16;
        img.pixels.resize(16 * 16 * 4, 255);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; }
        return a::encode_png(img);
    };
    const WorldFixture f = make_world("editor-world-changed-assets", [&](sc::Document& doc, WorldFixture& w) {
        JAGE_CHECK(p::create_directories(p::join(w.dir, "assets/paint")) && p::write_file(p::join(w.dir, "assets/paint/paint.png"), picture(200, 200, 60)));
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto png = db.find_path("paint/paint.png");
        JAGE_CHECK(png != nullptr);
        if (png == nullptr) return;
        // two materials share the picture
        for (const char* name : {"one", "two"})
            JAGE_CHECK(p::write_text(p::join(w.dir, std::string("assets/paint/") + name + ".material.json"),
                                     R"({"format": "jage-material", "version": 2, "name": "paint", "shader": "Lit", "schema": "UrpSurfaceMaterial", "properties": {"_BaseColor": [1.0, 1.0, 1.0, 1.0]}, "textures": {"_BaseMap": ")" + png->id.str() + "\"}}"));
        db.scan();
        const auto one = db.find_path("paint/one.material.json"), two = db.find_path("paint/two.material.json");
        JAGE_CHECK(db.save() && one != nullptr && two != nullptr);
        if (one == nullptr || two == nullptr) return;
        doc.find(id_of(doc, w.stables[0]))->components["MeshRenderer"].set("material", j::Value(one->id.str()));
        doc.find(id_of(doc, w.stables[2]))->components["MeshRenderer"].set("material", j::Value(two->id.str()));
    });
    std::string error;
    const auto open = [&](ed::Session& s) {
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        ed::scene_view(s).set_size(kW, kH);
        look(s, 64);
        settle(s);
    };
    const auto frame = [&](ed::Session& s) {
        std::vector<std::uint8_t> out;
        settle(s);
        JAGE_CHECK(ed::scene_view(s).read_display(out, error));
        return out;
    };
    const auto differing = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
        std::size_t n = x.size() == y.size() ? 0 : x.size();
        for (std::size_t i = 0; i + 3 < std::min(x.size(), y.size()); i += 4) n += std::abs(x[i] - y[i]) + std::abs(x[i + 1] - y[i + 1]) + std::abs(x[i + 2] - y[i + 2]) > 12 ? 1 : 0;
        return n;
    };
    const auto imported = [](ed::Session& s) {
        for (const jage::test::HangDeadline deadline(10); deadline.open() && s.assets()->in_flight() == 0;) { s.poll_assets(); if (s.assets()->in_flight() == 0) p::sleep_ns(20'000'000); }
        for (const jage::test::HangDeadline deadline(60); deadline.open() && s.assets()->in_flight() > 0;) { p::sleep_ns(10'000'000); s.poll_assets(); }
        s.poll_assets();
    };
    ed::Session s;
    open(s);
    select_stable(s, "w/001_000", f.stables[3]);
    ed::SceneView& v = ed::scene_view(s);
    std::vector<std::uint8_t> before = frame(s);
    const jage::renderer::Renderer* const renderer = v.renderer();
    const std::int64_t rebakes = status_int(s, "rebakes");
    const auto material = [&](const char* path, double red) {
        JAGE_CHECK(ran(s, "material.set", obj({{"path", j::Value(path)}, {"field", j::Value("_BaseColor")}, {"value", json("[" + std::to_string(red) + ", 0.1, 0.1, 1.0]")}})));
        JAGE_CHECK(s.asset_poll_requested());  // the window's next frame walks the assets
        s.poll_assets();
    };
    const auto check = [&](const char* what) {
        const std::vector<std::uint8_t> after = frame(s);
        ed::Session reopened;
        open(reopened);
        select_stable(reopened, "w/001_000", f.stables[3]);
        const std::vector<std::uint8_t> fresh = frame(reopened);
        const std::size_t changed = differing(before, after), off = differing(after, fresh);
        std::printf("    %s: %zu pixels changed in the open world, %zu differ from a world opened afterwards, renderer %s\n", what, changed, off, v.renderer() == renderer ? "kept" : "replaced");
        JAGE_CHECK(changed > 50 && off == 0 && v.renderer() == renderer);
        JAGE_CHECK(s.camera.x == 64.0f && selected_stable(s) == f.stables[3] && status_int(s, "rebakes") == rebakes);
        before = after;
    };
    // while the reader is held the earlier material stays drawn
    jage::renderer::StreamedAssets::hold_reads(true);
    material("paint/one.material.json", 0.9);
    for (int i = 0; i < 4; ++i) { JAGE_CHECK(v.render_in_frame(error)); p::sleep_ns(5'000'000); }
    std::vector<std::uint8_t> during;
    JAGE_CHECK(v.read_display(during, error) && differing(before, during) == 0);
    jage::renderer::StreamedAssets::hold_reads(false);
    check("material");
    const std::string png = p::join(f.dir, "assets/paint/paint.png"), kept = p::join(f.dir, "kept.png");
    JAGE_CHECK(p::write_file(png, picture(40, 90, 255)));
    imported(s);
    check("picture of two materials");
    JAGE_CHECK(p::rename(png, kept));
    for (const jage::test::HangDeadline deadline(60); deadline.open() && s.assets()->find_path("paint/paint.png") != nullptr;) { s.poll_assets(); p::sleep_ns(10'000'000); }
    check("picture taken away");
    JAGE_CHECK(p::rename(kept, png));
    imported(s);
    check("picture back");
    // a change asked for while a pass runs is the next pass's, not the watcher's next second
    s.poll_assets_in_background();
    s.request_asset_poll();
    s.poll_assets_in_background();
    JAGE_CHECK(s.asset_poll_requested());
    for (const jage::test::HangDeadline deadline(60); deadline.open() && s.asset_poll_requested();) { s.poll_assets_in_background(); p::sleep_ns(1'000'000); }
    JAGE_CHECK(!s.asset_poll_requested());
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("paint/paint.png")}, {"field", j::Value("srgb")}, {"value", j::Value(false)}})).ok);
    check("import setting");
    a::Model model;
    model.meshes = {box()};
    for (a::Vec3& at : model.meshes.front().primitives.front().positions) at.y *= 1.8f;
    model.meshes.front().primitives.front().bounds_min.y = -0.9f;
    model.meshes.front().primitives.front().bounds_max.y = 0.9f;
    a::MaterialData m;
    m.name = "Grey";
    m.base_color = {0.1f, 0.7f, 0.2f, 1};
    model.materials = {m};
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/box.glb"), a::save_glb(model)));
    imported(s);
    check("model");
    JAGE_CHECK(ran(s, "edit.undo"));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// A box that hangs on one bone "Hip", which the take "Lift" raises; changed, a wider one of another colour on a second bone "Chest" below it.
std::vector<std::uint8_t> skinned_body(bool changed) {
    a::Model model;
    model.meshes = {box()};
    model.meshes.front().name = "Body";
    a::MeshPrimitive& part = model.meshes.front().primitives.front();
    for (a::Vec3& at : part.positions) {
        if (changed) at.x *= 1.8f;
        part.joints.insert(part.joints.end(), {static_cast<std::uint16_t>(changed ? 1 : 0), 0, 0, 0});
        part.weights.insert(part.weights.end(), {1, 0, 0, 0});
    }
    if (changed) { part.bounds_min.x = -0.9f; part.bounds_max.x = 0.9f; }
    model.materials.resize(1);
    model.materials[0].name = "Coat";
    model.materials[0].base_color = changed ? a::Vec4{0.1f, 0.8f, 0.2f, 1} : a::Vec4{0.8f, 0.1f, 0.1f, 1};
    model.nodes.resize(changed ? 3 : 2);
    model.nodes[0].name = "Body";
    model.nodes[0].mesh = model.nodes[0].skin = 0;
    model.nodes[1].name = "Hip";
    model.roots = {0, 1};
    model.skins.push_back(a::SkinData{"Rig", {1}, {a::Mat4{}}, 1});
    if (changed) {
        model.nodes[1].children = {2};
        model.nodes[2].name = "Chest";
        model.nodes[2].parent = 1;
        model.skins[0].joints.push_back(2);
        model.skins[0].inverse_bind.emplace_back();
    }
    a::AnimationChannel lift;
    lift.node = changed ? 2 : 1;
    lift.times = {0, 2};
    lift.values = {0, 0, 0, 0, changed ? 1.2f : 0.2f, 0};
    model.clips.resize(1);
    model.clips[0].name = "Lift";
    model.clips[0].duration = 2;
    model.clips[0].channels = {lift};
    return a::save_glb(model);
}

// That body and a graph that plays its take, written and imported: the components of a character of them.
std::map<std::string, j::Value> character_parts(const std::string& dir) {
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/body.glb"), skinned_body(false)));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string mesh = sub_id(db, "mesh:Body"), material = sub_id(db, "material:Coat"), clip = sub_id(db, "clip:Lift");
    JAGE_CHECK(!mesh.empty() && !material.empty() && !clip.empty());
    jage::animation::Graph graph;
    graph.name = "Lift";
    graph.layers.resize(1);
    graph.layers[0].name = "Base";
    graph.layers[0].machines.resize(1);
    graph.layers[0].machines[0].name = graph.layers[0].machines[0].path = "Base";
    graph.layers[0].machines[0].states = {0};
    graph.layers[0].machines[0].default_state = 0;
    graph.layers[0].states.resize(1);
    graph.layers[0].states[0].name = "Lift";
    graph.layers[0].states[0].path = "Base.Lift";
    graph.layers[0].states[0].motion = 0;
    graph.motions.resize(1);
    graph.motions[0].name = "Lift";
    graph.motions[0].clip = clip;
    JAGE_CHECK(p::write_text(p::join(dir, "assets/lift.animgraph.json"), j::write(jage::animation::graph_to_json(graph))));
    db.scan();
    const auto stored = db.find_path("lift.animgraph.json");
    JAGE_CHECK(db.save() && stored != nullptr);
    std::map<std::string, j::Value> parts;
    parts["MeshRenderer"] = obj({{"mesh", j::Value(mesh)}, {"material", j::Value(material)}});
    parts["SkinnedMesh"] = json("{}");
    if (stored != nullptr) parts["Animator"] = obj({{"graph", j::Value(stored->id.str())}});
    return parts;
}

// The world with that character in its second cell, its bone an object below it when `bones` is set.
WorldFixture character_world(const std::string& tag, bool bones = false) {
    return make_world(tag, [bones](sc::Document& doc, WorldFixture& w) {
        const sc::LocalId body = id_of(doc, w.stables[2]);
        std::map<std::string, j::Value> parts = character_parts(w.dir);
        if (bones) {
            sc::Entity& hip = doc.create("Hip", body);
            hip.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
            parts["SkinnedMesh"] = json("{\"bones\": [\"" + hip.id.str() + "\"]}");
        }
        for (const auto& [name, value] : parts) doc.find(body)->components[name] = value;
    });
}

// The change of a file on disk, imported by the session's walk.
void import_change(ed::Session& s, const std::string& file, const std::vector<std::uint8_t>& bytes) {
    const std::uint64_t before = s.assets_revision();
    JAGE_CHECK(p::write_file(file, bytes));
    for (const jage::test::HangDeadline deadline(60); deadline.open() && (s.assets_revision() == before || s.assets()->in_flight() != 0);) { s.poll_assets(); p::sleep_ns(5'000'000); }
    JAGE_CHECK(s.assets_revision() != before);
}

std::size_t pixels_apart(const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
    std::size_t n = x.size() == y.size() ? 0 : x.size();
    for (std::size_t i = 0; i + 3 < std::min(x.size(), y.size()); i += 4) n += std::abs(x[i] - y[i]) + std::abs(x[i + 1] - y[i + 1]) + std::abs(x[i + 2] - y[i + 2]) > 12 ? 1 : 0;
    return n;
}
}  // namespace

// Bug: a skinned model of a loaded chunk made the view drop its renderer and open the world again. Another shape, another material and another
// joint count show as in a world opened afterwards, at rest and under a clip preview, which keeps its clip and its time.
JAGE_TEST(world, a_changed_skinned_model_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    for (const bool preview : {false, true}) {
        const WorldFixture f = character_world(preview ? "editor-world-changed-skin-preview" : "editor-world-changed-skin");
        std::string error;
        const auto open = [&](ed::Session& s) {
            s.autosave_enabled = false;
            JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
            JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
            ed::scene_view(s).set_size(kW, kH);
            look(s, 88);
            settle(s);
            select_stable(s, "w/001_000", f.stables[2]);
            if (preview) JAGE_CHECK(ed::scene_view(s).start_preview(s.primary(), "Lift", error));
            if (preview) ed::scene_view(s).set_preview_time(1.0f);
            settle(s);
        };
        const auto frame = [&](ed::Session& s) {
            std::vector<std::uint8_t> out;
            settle(s);
            JAGE_CHECK(ed::scene_view(s).read_display(out, error));
            return out;
        };
        ed::Session s;
        open(s);
        ed::SceneView& v = ed::scene_view(s);
        const std::vector<std::uint8_t> before = frame(s);
        const jage::renderer::Renderer* const renderer = v.renderer();
        const std::int64_t rebakes = status_int(s, "rebakes");
        if (renderer != nullptr) std::printf("    %s: %u joints drawn\n", preview ? "under a clip preview" : "at rest", static_cast<unsigned>(renderer->skin_stats().joints));
        JAGE_CHECK(renderer != nullptr && (!preview || renderer->skin_stats().joints == 1));
        // while the reader is held the earlier body stays drawn in its pose, and a panel lists its clips without a read
        jage::renderer::StreamedAssets::hold_reads(true);
        import_change(s, p::join(f.dir, "assets/models/body.glb"), skinned_body(true));
        for (int i = 0; i < 4; ++i) { JAGE_CHECK(v.render_in_frame(error)); p::sleep_ns(5'000'000); }
        std::vector<std::uint8_t> during;
        std::string model;
        std::vector<std::pair<std::string, float>> clips;
        JAGE_CHECK(v.read_display(during, error) && pixels_apart(before, during) == 0);
        JAGE_CHECK(!preview || (v.model_clips(s.primary(), model, clips, error, nullptr, true) && clips.size() == 1));
        jage::renderer::StreamedAssets::hold_reads(false);
        const std::vector<std::uint8_t> after = frame(s);
        ed::Session reopened;
        open(reopened);
        const std::vector<std::uint8_t> fresh = frame(reopened);
        std::printf("    %s: %zu pixels changed in the open world, %zu differ from a world opened afterwards, renderer %s\n", preview ? "under a clip preview" : "at rest", pixels_apart(before, after), pixels_apart(after, fresh), v.renderer() == renderer ? "kept" : "replaced");
        JAGE_CHECK(pixels_apart(before, after) > 50 && pixels_apart(after, fresh) == 0 && v.renderer() == renderer);
        JAGE_CHECK(s.camera.x == 88.0f && selected_stable(s) == f.stables[2] && status_int(s, "rebakes") == rebakes);
        JAGE_CHECK(!preview || (v.renderer()->skin_stats().joints == 2 && v.preview().clip == "Lift" && v.preview().time == 1.0f));
        JAGE_CHECK(!preview || s.run("preview.stop").ok);
    }
}

// Bug: a clip preview found its character by the document's own entities, of which an open streamed world draws none, so nothing moved.
JAGE_TEST(world, a_clip_preview_moves_the_bone_objects_of_a_character_in_the_open_world) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = character_world("editor-world-bone-preview", true);
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 88);
    settle(s);
    select_stable(s, "w/001_000", f.stables[2]);
    const auto frame = [&] {
        std::vector<std::uint8_t> out;
        settle(s);
        JAGE_CHECK(v.read_display(out, error));
        return out;
    };
    const std::vector<std::uint8_t> rest = frame();
    JAGE_CHECK(v.start_preview(s.primary(), "Lift", error));
    v.set_preview_time(0.0f);
    const std::vector<std::uint8_t> low = frame();
    v.set_preview_time(1.9f);
    const std::vector<std::uint8_t> high = frame();
    JAGE_CHECK(s.run("preview.stop").ok);
    const std::vector<std::uint8_t> stopped = frame();
    std::printf("    the take moves %zu pixels at its start and %zu near its end, %zu after the preview; %s\n", pixels_apart(rest, low), pixels_apart(rest, high), pixels_apart(rest, stopped), error.c_str());
    JAGE_CHECK(pixels_apart(rest, low) == 0 && pixels_apart(rest, high) > 20 && pixels_apart(rest, stopped) == 0);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// The same in play, which is paused so that no step helps: both views take the new body with their renderers kept, no frame draws it without a
// pose, and the animator poses the new rig at the clock it had. The character is one of the always loaded objects.
JAGE_TEST(world, a_changed_skinned_model_shows_in_play_at_the_animators_clock) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-changed-skin-play");
    sc::LocalId character;
    {
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(f.dir, "scenes/w"), issues));
        sc::Entity& body = w.create("Body", {});
        character = body.id;
        body.components = character_parts(f.dir);
        body.components["Transform"] = json(R"({"position": [96.0, 2.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})");
        JAGE_CHECK(w.save(p::join(f.dir, "scenes/w"), issues));
    }
    add_camera(f.dir, "[-0.5, 0.0, 0.0, 0.8660254]", "w");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    look(s, 88);
    settle(s);
    JAGE_CHECK(s.play(error));
    const auto joints = [](const jage::renderer::Renderer* r) { return r != nullptr ? r->skin_stats().joints : 0u; };
    const auto game = [&]() -> const jage::renderer::Renderer* { return ed::game_view(s).host() != nullptr ? ed::game_view(s).host()->renderer() : nullptr; };
    const auto scene = [&]() -> const jage::renderer::Renderer* { return ed::scene_view(s).renderer(); };
    // how high the take holds the body's bone
    const auto height = [&](std::size_t count) {
        std::vector<jage::scene::Mat4> bones(count);
        const jage::ecs::Entity body = s.play_entity(character);
        const auto* mesh = s.world() != nullptr && body.valid() ? s.world()->get_read<jage::renderer::MeshRenderer>(body) : nullptr;
        return mesh != nullptr && jage::animation::model_bones(*s.world(), body, mesh->mesh.id, bones) ? bones.back().m[13] : -1.0f;
    };
    const auto frames = [&](const std::function<bool()>& done) {
        for (const jage::test::HangDeadline deadline(120.0); s.playing() && !done() && deadline.open();) {
            s.poll_assets();
            s.tick(1.0f / 60.0f);
            if (!ed::game_view(s).render_now(error) || !ed::scene_view(s).render_now(error)) return false;
        }
        return s.playing() && done();
    };
    const auto say = [&](const char* when) {
        const jage::ecs::Entity body = s.play_entity(character);
        const bool animated = s.world() != nullptr && body.valid() && s.world()->get_read<jage::animation::Animator>(body) != nullptr;
        std::printf("    %s: %u joints in the game view and %u in the scene view, the bone at %.4f m of one and %.4f m of two, the body %s, its animator %s; %s\n", when, static_cast<unsigned>(joints(game())),
                    static_cast<unsigned>(joints(scene())), static_cast<double>(height(1)), static_cast<double>(height(2)), body.valid() ? "there" : "missing", animated ? "there" : "missing", error.c_str());
    };
    const bool posed = frames([&] { return joints(game()) == 1 && joints(scene()) == 1 && height(1) > 0.02f; });
    say("in play");
    JAGE_CHECK(posed);
    if (!posed) { s.stop(); return; }
    s.pause(true);
    s.tick(1.0f / 60.0f);
    JAGE_CHECK(ed::game_view(s).render_now(error) && ed::scene_view(s).render_now(error));
    const float low = height(1);
    const jage::renderer::Renderer *const game_renderer = game(), *const scene_renderer = scene();
    import_change(s, p::join(f.dir, "assets/models/body.glb"), skinned_body(true));
    int drawn = 0, unposed = 0;
    const bool arrived = frames([&] {
        ++drawn;
        unposed += joints(game()) == 0 || joints(scene()) == 0 ? 1 : 0;
        return joints(game()) == 2 && joints(scene()) == 2;
    });
    const float high = height(2);
    say("after the import");
    std::printf("    the new body after %d frames of paused play, %d of them without a pose: its bone at %.4f m of %.4f before\n", drawn, unposed, static_cast<double>(high), static_cast<double>(low));
    JAGE_CHECK(arrived && unposed == 0 && s.paused() && std::fabs(high - 6 * low) < 0.01f);
    JAGE_CHECK(game() == game_renderer && scene() == scene_renderer);
    s.stop();
    JAGE_CHECK(s.run("world.close").ok);
}

namespace {
std::vector<std::uint8_t> plain_png(const std::array<std::uint8_t, 3>& colour, std::uint32_t width = 16, std::uint32_t height = 16) {
    a::Image img;
    img.width = width;
    img.height = height;
    for (std::uint32_t i = 0; i < width * height; ++i) img.pixels.insert(img.pixels.end(), {colour[0], colour[1], colour[2], std::uint8_t{255}});
    return a::encode_png(img);
}

std::vector<std::uint8_t> file_bytes(const std::string& text) { return {text.begin(), text.end()}; }

struct FileChange { const char* what; const char* file; std::vector<std::uint8_t> bytes; };

// Each changed file shows in the open world as in one opened afterwards. While its read is held the frames go on with what they drew; the
// renderer, the camera, the selection and the chunks stay.
void shows_in_place(const WorldFixture& f, const std::vector<FileChange>& changes, double pitch = -0.7, bool post = false) {
    std::string error;
    const auto open = [&](ed::Session& s) {
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        ed::scene_view(s).set_size(kW, kH);
        look(s, 64, pitch);
        JAGE_CHECK(!post || s.run("view.exposure", obj({{"post", j::Value("on")}})).ok);
        settle(s);
        select_stable(s, "w/001_000", f.stables[3]);
    };
    const auto frame = [&](ed::Session& s) {
        std::vector<std::uint8_t> out;
        settle(s);
        JAGE_CHECK(ed::scene_view(s).read_display(out, error));
        return out;
    };
    ed::Session s;
    open(s);
    ed::SceneView& v = ed::scene_view(s);
    std::vector<std::uint8_t> before = frame(s);
    const jage::renderer::Renderer* const renderer = v.renderer();
    const std::int64_t rebakes = status_int(s, "rebakes");
    for (const FileChange& change : changes) {
        jage::renderer::StreamedAssets::hold_reads(true);
        import_change(s, p::join(f.dir, change.file), change.bytes);
        for (int i = 0; i < 4; ++i) { JAGE_CHECK(v.render_in_frame(error)); p::sleep_ns(5'000'000); }
        std::vector<std::uint8_t> during;
        JAGE_CHECK(v.read_display(during, error) && v.renderer() == renderer && pixels_apart(before, during) == 0);
        jage::renderer::StreamedAssets::hold_reads(false);
        const std::vector<std::uint8_t> after = frame(s);
        ed::Session reopened;
        open(reopened);
        const std::vector<std::uint8_t> fresh = frame(reopened);
        std::printf("    %s: %zu pixels changed in the open world, %zu differ from a world opened afterwards, renderer %s, %u lights with a cookie\n", change.what, pixels_apart(before, after),
                    pixels_apart(after, fresh), v.renderer() == renderer ? "kept" : "replaced", v.renderer() != nullptr ? static_cast<unsigned>(v.renderer()->stats().light_functions) : 0u);
        JAGE_CHECK(pixels_apart(before, after) > 50 && pixels_apart(after, fresh) == 0 && v.renderer() == renderer);
        JAGE_CHECK(s.camera.x == 64.0f && selected_stable(s) == f.stables[3] && status_int(s, "rebakes") == rebakes);
        before = after;
    }
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// The id of a file below assets/, written and imported here.
std::string imported_id(a::Database& db, const WorldFixture& w, const char* path, const std::vector<std::uint8_t>& bytes, const char* settings = nullptr) {
    JAGE_CHECK(p::write_file(p::join(w.dir, std::string("assets/") + path), bytes));
    db.scan();
    const auto record = db.find_path(path);
    JAGE_CHECK(record != nullptr);
    if (record == nullptr) return {};
    if (settings != nullptr) {
        JAGE_CHECK(db.set_entry_settings(record->id, json(settings)));
        db.scan();
    }
    return record->id.str();
}

// A material as smooth as a mirror: what stands around the box shows on it.
std::string mirror(a::Database& db, const WorldFixture& w) {
    return imported_id(db, w, "mirror.material.json", file_bytes(R"({"format": "jage-material", "version": 2, "name": "mirror", "shader": "Lit", "schema": "UrpSurfaceMaterial",
        "properties": {"_BaseColor": [1.0, 1.0, 1.0, 1.0], "_Metallic": 1.0, "_Smoothness": 1.0}, "textures": {}})"));
}
}  // namespace

// Bugs: each of these dropped the view's renderer and opened the world again, or left the old content in the chunks. A sky's picture and
// its material:
JAGE_TEST(world, a_changed_sky_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const auto sky = [](const std::array<float, 4>& tint) {
        jage::renderer::SkyboxMaterial m;
        m.name = "day";
        m.shader = std::string(jage::renderer::kFaceSky);
        m.colors["tint"] = tint;
        for (const char* side : {"pos_x", "neg_x", "pos_y", "neg_y", "pos_z", "neg_z"}) m.textures[side] = "face.png";
        return file_bytes(j::write(m.to_json()));
    };
    const WorldFixture f = make_world("editor-world-changed-sky", [&](sc::Document& doc, WorldFixture& w) {
        a::Database db(w.dir);
        JAGE_CHECK(db.open() && !imported_id(db, w, "face.png", plain_png({200, 200, 60})).empty());
        doc.singletons()["Environment"] = obj({{"skybox", j::Value(imported_id(db, w, "day.skybox.json", sky({1, 1, 1, 1})))}});
        JAGE_CHECK(db.save());
    });
    // level enough for the sky above the boxes
    shows_in_place(f, {{"sky picture", "assets/face.png", plain_png({40, 90, 255})}, {"sky material", "assets/day.skybox.json", sky({1, 0.2f, 0.2f, 1})}}, -0.35);
}

JAGE_TEST(world, a_changed_sprite_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-changed-sprite", [&](sc::Document& doc, WorldFixture& w) {
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        const std::string sheet = imported_id(db, w, "sheet.png", plain_png({200, 200, 60}), R"({"sprite_mode": "multiple", "pixels_per_unit": 8, "sprites": [{"name": "tile", "rect": [0, 0, 16, 16]}]})");
        auto& parts = doc.find(id_of(doc, w.stables[2]))->components;
        parts.erase("MeshRenderer");
        parts["SpriteRenderer"] = obj({{"sprite", j::Value(a::AssetId::sub(a::AssetId::parse(sheet), a::sprite_subasset_name("tile")).str())}});
        JAGE_CHECK(db.save());
    });
    shows_in_place(f, {{"sprite", "assets/sheet.png", plain_png({40, 90, 255})}});
}

JAGE_TEST(world, a_changed_volume_profile_or_its_picture_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const auto grade = [](float contribution) {
        jage::renderer::VolumeProfile profile;
        profile.name = "grade";
        profile.settings.color_lookup.texture = {"lut.png", true};
        profile.settings.color_lookup.contribution = {contribution, true};
        return file_bytes(j::write(profile.to_json()));
    };
    const WorldFixture f = make_world("editor-world-changed-volume", [&](sc::Document& doc, WorldFixture& w) {
        a::Database db(w.dir);
        JAGE_CHECK(db.open() && !imported_id(db, w, "lut.png", plain_png({200, 200, 60}, 256, 16)).empty());
        doc.find(id_of(doc, w.stables[2]))->components["Volume"] = obj({{"profile", j::Value(imported_id(db, w, "grade.volume.json", grade(1)))}});
        JAGE_CHECK(db.save());
    });
    shows_in_place(f, {{"look-up picture", "assets/lut.png", plain_png({40, 90, 255}, 256, 16)}, {"profile", "assets/grade.volume.json", grade(0.4f)}}, -0.7, true);
}

JAGE_TEST(world, a_changed_probe_picture_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    // six faces beside each other
    const auto strip = [](const std::array<std::uint8_t, 3>& colour) { return plain_png(colour, 6 * 32, 32); };
    const WorldFixture f = make_world("editor-world-changed-probe", [&](sc::Document& doc, WorldFixture& w) {
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        const std::string material = mirror(db, w), baked = imported_id(db, w, "baked.png", strip({200, 200, 60})),
                          cube = imported_id(db, w, "cube.png", strip({60, 200, 60}), R"({"cube_mapping": "auto"})");
        auto& left = doc.find(id_of(doc, w.stables[1]))->components;
        auto& right = doc.find(id_of(doc, w.stables[2]))->components;
        for (auto* parts : {&left, &right}) (*parts)["MeshRenderer"].set("material", j::Value(material));
        left["ReflectionProbe"] = obj({{"type", j::Value("Custom")}, {"custom_cubemap", j::Value(cube)}});
        right["ReflectionProbe"] = obj({{"baked_texture", j::Value(baked)}});
        JAGE_CHECK(db.save());
    });
    shows_in_place(f, {{"baked faces", "assets/baked.png", strip({40, 90, 255})}, {"custom cube", "assets/cube.png", strip({255, 60, 40})}});
}

JAGE_TEST(world, a_changed_light_cookie_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-changed-cookie", [&](sc::Document& doc, WorldFixture& w) {
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        const std::string cookie = imported_id(db, w, "cookie.png", plain_png({255, 255, 255}));
        auto& lamp = doc.create("Lamp", {}).components;
        lamp["Transform"] = json(R"({"position": [88.0, 20.0, 32.0], "rotation": [-0.7071068, 0.0, 0.0, 0.7071068], "scale": [1.0, 1.0, 1.0]})");
        lamp["Light"] = json(R"({"$v": 2, "kind": "Spot", "unit": "Candela", "intensity": 20000000.0, "range": 60.0, "spot_angle": 60.0, "cookie": ")" + cookie + "\"}");
        JAGE_CHECK(db.save());
    });
    shows_in_place(f, {{"light cookie", "assets/cookie.png", plain_png({0, 0, 0})}});
}

// A picture that no material names: a shader global of the project, which the view binds itself.
JAGE_TEST(world, a_changed_picture_of_a_shader_global_shows_in_the_open_world_without_reopening_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-changed-global", [&](sc::Document& doc, WorldFixture& w) {
        namespace sg = jage::shadergraph;
        std::string error, property, node, sample, block;
        sg::Graph g = sg::new_graph("tint", sg::TargetMaterial::Unlit);
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") block = b;
        JAGE_CHECK(sg::add_property(g, "texture2d", "Tint", "_WorldMap", property, error) && sg::set_property(g, property, "declaration", j::Value("global"), error) &&
                   sg::add_node(g, "Property", 0, 0, obj({{"property", j::Value(property)}}), node, error) && sg::add_node(g, "SampleTexture2D", 0, 0, obj({}), sample, error) &&
                   sg::connect(g, node, 0, sample, 1, error) && sg::connect(g, sample, 0, block, 0, error) && sg::save_graph(p::join(w.dir, "assets/tint.shadergraph.json"), g, error));
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        const std::string map = imported_id(db, w, "map.png", plain_png({200, 200, 60}));
        const std::string material = imported_id(db, w, "tint.material.json", file_bytes(R"({"format": "jage-material", "version": 1, "name": "tint", "shader": "ShaderGraph", "graph": "tint.shadergraph.json"})"));
        JAGE_CHECK(p::write_text(p::join(w.dir, "shader-globals.json"), R"({"format": "jage-shader-globals", "version": 1, "globals": {"_WorldMap": {"texture": ")" + map + R"("}}})"));
        doc.find(id_of(doc, w.stables[2]))->components["MeshRenderer"].set("material", j::Value(material));
        JAGE_CHECK(db.save());
    });
    shows_in_place(f, {{"a global's picture", "assets/map.png", plain_png({40, 90, 255})}});
}

namespace {
// A panel over the open world draws `before` (a font or a drawing) and, once that file has the content of `like`, what a panel with `like` draws.
// With `early` it draws a first time while the database has not listed the folder.
void panel_follows(const WorldFixture& f, const char* file, const std::vector<std::uint8_t>& bytes, const std::string& before, const std::string& like, bool early) {
    namespace bindings = jage::scripting::bindings;
    const auto& api = jage::scripting::api();
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    select_stable(s, "w/001_000", f.stables[3]);
    jage::renderer::Renderer* const renderer = ed::scene_view(s).renderer();
    const std::int64_t rebakes = status_int(s, "rebakes");
    JAGE_CHECK(renderer != nullptr);
    if (renderer == nullptr) return;
    const auto list = [&s] {
        for (const jage::test::HangDeadline deadline(60); deadline.open() && (!s.assets()->listed() || s.assets()->in_flight() != 0);) { s.poll_assets(); p::sleep_ns(5'000'000); }
        JAGE_CHECK(s.assets()->listed());
    };
    if (!early) list();
    bindings::reset();
    bindings::bind_project(f.dir);
    bindings::bind_assets(s.assets());
    bindings::bind_window(0, 192, 48, 1);
    bindings::bind_renderer(renderer, &renderer->device());
    bindings::load_ui_fonts();
    const auto panel = [&](const std::string& markup) {
        const std::uint64_t id = api.ui_document_create(192, 48);
        JAGE_CHECK(api.ui_document_load(id, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
        return id;
    };
    const std::uint64_t shown = panel(before), wanted = panel(like);
    const auto draw = [&](std::uint64_t id) {
        bindings::frame(0.016f);
        (void)api.ui_document_update(id, 0.016f);
        std::vector<std::uint8_t> pixels(192 * 48 * 4);
        JAGE_CHECK(api.ui_document_render(id, pixels.data(), 192, 48) != 0);
        return pixels;
    };
    const bool unlisted = !s.assets()->listed();
    const std::vector<std::uint8_t> first = draw(shown);
    if (early) list();
    const std::vector<std::uint8_t> old = draw(shown), target = draw(wanted);
    std::printf("    %s: first drawn with the folder %s, %zu pixels to change\n", file, unlisted ? "not listed" : "listed", pixels_apart(old, target));
    JAGE_CHECK(unlisted == early && (!early || pixels_apart(first, old) == 0) && pixels_apart(old, target) > 50);
    import_change(s, p::join(f.dir, file), bytes);
    settle(s);
    std::vector<std::uint8_t> now = draw(shown);
    for (const jage::test::HangDeadline deadline(60); deadline.open() && pixels_apart(now, target) != 0;) { p::sleep_ns(10'000'000); now = draw(shown); }
    std::printf("    %s: %zu pixels changed in the open panel, %zu differ from a panel of the same content\n", file, pixels_apart(old, now), pixels_apart(now, target));
    JAGE_CHECK(pixels_apart(old, now) > 50 && pixels_apart(now, target) == 0);
    JAGE_CHECK(renderer == ed::scene_view(s).renderer() && s.camera.x == 64.0f && selected_stable(s) == f.stables[3] && status_int(s, "rebakes") == rebakes);
    for (const std::uint64_t id : {shown, wanted}) api.ui_document_destroy(id);
    bindings::bind_renderer(nullptr, nullptr);
    bindings::bind_assets(nullptr);
    bindings::bind_project({});
    bindings::reset();
}
}  // namespace

JAGE_TEST(world, a_changed_font_shows_in_a_panel_over_the_open_world) {
    if (!jage::test::require_native_backend("world panel")) return;
    std::vector<std::uint8_t> first, second;
    JAGE_CHECK(p::read_file(p::join(JAGE_FONT_FIXTURES, "Roboto-Regular.ttf"), first) && p::read_file(p::join(JAGE_FONT_FIXTURES, "STIXGeneral.otf"), second));
    const WorldFixture f = make_world("editor-world-changed-font", [&](sc::Document&, WorldFixture& w) {
        JAGE_CHECK(p::write_file(p::join(w.dir, "assets/WorldShown.ttf"), first) && p::write_file(p::join(w.dir, "assets/WorldWanted.ttf"), second));
    });
    const auto label = [](const std::string& family) { return R"(<UI><Label text="JAGE World" style="font-family: )" + family + R"(; font-size: 30px; color: #ffffff"/></UI>)"; };
    panel_follows(f, "assets/WorldShown.ttf", second, label("WorldShown"), label("WorldWanted"), false);
}

JAGE_TEST(world, a_changed_drawing_shows_in_a_panel_over_the_open_world) {
    if (!jage::test::require_native_backend("world panel")) return;
    const auto drawing = [](const char* colour) { return file_bytes(std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32"><rect width="32" height="32" fill=")") + colour + "\"/></svg>"); };
    const WorldFixture f = make_world("editor-world-changed-drawing", [&](sc::Document&, WorldFixture& w) {
        JAGE_CHECK(p::write_file(p::join(w.dir, "assets/shown.svg"), drawing("#00ff00")) && p::write_file(p::join(w.dir, "assets/wanted.svg"), drawing("#ff0000")));
    });
    const auto image = [](const std::string& name) { return R"(<UI><VisualElement style="align-items: flex-start"><Image src="asset:)" + name + R"(.svg"/></VisualElement></UI>)"; };
    panel_follows(f, "assets/shown.svg", drawing("#ff0000"), image("shown"), image("wanted"), true);
}

// A saved shader graph or sub-graph, and a material that takes another shader: the old one draws until the new pipelines are made.
JAGE_TEST(world, a_saved_shader_graph_shows_in_the_open_world_once_its_pipelines_are_made) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const auto sub = [](const char* value) {
        return std::string(R"({"format": "jage-shadergraph", "version": 1, "name": "Tone", "kind": "subgraph", "properties": [], "nodes": [{"id": "o", "kind": "SubGraphOutput", "position": [0.0, 0.0],
            "settings": {"outputs": [{"id": 1, "name": "Out", "type": "float"}]}, "inputs": {"1": {"value": [)") + value + "]}}}], \"edges\": []}";
    };
    const std::string graph = R"({"format": "jage-shadergraph", "version": 1, "name": "Paint", "kind": "shader", "target": {"material": "unlit", "surface": "opaque"}, "properties": [], "fragment_blocks": ["b_base"],
        "nodes": [{"id": "b_base", "kind": "Block", "position": [0.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}, "inputs": {"0": {"value": [0.0, 1.0, 0.0]}}},
                  {"id": "tone", "kind": "SubGraph", "position": [0.0, 0.0], "settings": {"subgraph": "tone.shadergraph.json", "interface": {"inputs": [], "outputs": [{"id": 1, "name": "Out", "type": "float"}]}}, "inputs": {}}], "edges": []})";
    const WorldFixture f = make_world("editor-world-changed-graph", [&](sc::Document& doc, WorldFixture& w) {
        const std::string dir = p::join(w.dir, "assets/paint");
        JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, "tone.shadergraph.json"), sub("0.2")) && p::write_text(p::join(dir, "paint.shadergraph.json"), graph));
        JAGE_CHECK(p::write_text(p::join(dir, "graph.material.json"), R"({"shader": "ShaderGraph", "graph": "paint/paint.shadergraph.json"})"));
        JAGE_CHECK(p::write_text(p::join(dir, "plain.material.json"), R"({"format": "jage-material", "version": 2, "name": "paint", "shader": "Lit", "schema": "UrpSurfaceMaterial", "properties": {"_BaseColor": [0.2, 0.3, 0.9, 1.0]}})"));
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto g = db.find_path("paint/graph.material.json"), plain = db.find_path("paint/plain.material.json");
        JAGE_CHECK(db.save() && g != nullptr && plain != nullptr);
        if (g == nullptr || plain == nullptr) return;
        doc.find(id_of(doc, w.stables[0]))->components["MeshRenderer"].set("material", j::Value(g->id.str()));
        doc.find(id_of(doc, w.stables[2]))->components["MeshRenderer"].set("material", j::Value(plain->id.str()));
    });
    std::string error;
    const auto open = [&](ed::Session& s) {
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        ed::scene_view(s).set_size(kW, kH);
        look(s, 64);
        settle(s);
    };
    const auto shown = [&](ed::Session& s) {
        std::vector<std::uint8_t> out;
        JAGE_CHECK(ed::scene_view(s).read_display(out, error));
        return out;
    };
    const auto differing = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
        std::size_t n = x.size() == y.size() ? 0 : x.size();
        for (std::size_t i = 0; i + 3 < std::min(x.size(), y.size()); i += 4) n += std::abs(x[i] - y[i]) + std::abs(x[i + 1] - y[i + 1]) + std::abs(x[i + 2] - y[i + 2]) > 12 ? 1 : 0;
        return n;
    };
    ed::Session s;
    open(s);
    ed::SceneView& v = ed::scene_view(s);
    std::vector<std::uint8_t> before = shown(s);
    // each pipeline takes the worker a while, and no frame waits for one
    v.renderer()->set_threaded_pipelines(true, 0, 100'000'000);
    const jage::renderer::Renderer* const renderer = v.renderer();
    const std::int64_t rebakes = status_int(s, "rebakes");
    const auto check = [&](const char* what) {
        std::vector<std::vector<std::uint8_t>> frames;
        std::size_t kept = 0;
        for (const jage::test::HangDeadline deadline(60); deadline.open();) {
            s.poll_assets();
            JAGE_CHECK(v.render_in_frame(error));
            std::vector<std::uint8_t> now = shown(s);
            if (differing(before, now) == 0) ++kept; else frames.push_back(std::move(now));
            if (!frames.empty() && !v.stale()) break;
            p::sleep_ns(5'000'000);
        }
        settle(s);
        const std::vector<std::uint8_t> after = shown(s);
        std::size_t between = 0;
        for (const std::vector<std::uint8_t>& now : frames) between += differing(after, now) != 0 ? 1 : 0;
        ed::Session reopened;
        open(reopened);
        const std::size_t changed = differing(before, after), off = differing(after, shown(reopened));
        std::printf("    %s: %zu frames with the old one, %zu with neither, %zu pixels changed, %zu differ from a world opened afterwards, renderer %s\n", what, kept, between, changed, off, v.renderer() == renderer ? "kept" : "replaced");
        JAGE_CHECK(kept >= 3 && between == 0 && changed > 50 && off == 0 && v.renderer() == renderer && status_int(s, "rebakes") == rebakes);
        before = after;
    };
    JAGE_CHECK(s.run("shadergraph.set_input", obj({{"path", j::Value("paint/paint.shadergraph.json")}, {"node", j::Value("b_base")}, {"port", j::Value(0)}, {"value", json("[0.9, 0.1, 0.1]")}})).ok);
    check("graph");
    JAGE_CHECK(s.run("shadergraph.connect", obj({{"path", j::Value("paint/paint.shadergraph.json")}, {"from", j::Value("tone")}, {"from_port", j::Value(1)}, {"to", j::Value("b_base")}, {"to_port", j::Value(0)}})).ok);
    check("sub-graph connected");
    JAGE_CHECK(p::write_text(p::join(f.dir, "assets/paint/tone.shadergraph.json"), sub("0.9")));
    check("sub-graph");
    JAGE_CHECK(ran(s, "material.set", obj({{"path", j::Value("paint/plain.material.json")}, {"field", j::Value("shader")}, {"value", j::Value("Unlit")}})));
    check("shader of a material");
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// world.open and world.flight hold an open world until it is whole and record no frame meanwhile: a changed material on screen waits for no pipeline then.
JAGE_TEST(world, a_changed_material_on_screen_arrives_while_the_world_is_held) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-held-material", [&](sc::Document& doc, WorldFixture& w) {
        JAGE_CHECK(p::create_directories(p::join(w.dir, "assets/paint")));
        JAGE_CHECK(p::write_text(p::join(w.dir, "assets/paint/one.material.json"), R"({"format": "jage-material", "version": 2, "name": "paint", "shader": "Lit", "schema": "UrpSurfaceMaterial", "properties": {"_BaseColor": [0.1, 0.8, 0.1, 1.0]}})"));
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto one = db.find_path("paint/one.material.json");
        JAGE_CHECK(db.save() && one != nullptr);
        if (one != nullptr) doc.find(id_of(doc, w.stables[0]))->components["MeshRenderer"].set("material", j::Value(one->id.str()));
    });
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 64);
    settle(s);
    std::vector<std::uint8_t> before, after;
    JAGE_CHECK(v.read_display(before, error));
    double red = 0.9;
    for (const bool worker : {false, true}) {  // a session without a window makes its pipelines in the frame, one with a window beside it
        v.renderer()->set_threaded_pipelines(worker, 0);
        JAGE_CHECK(ran(s, "material.set", obj({{"path", j::Value("paint/one.material.json")}, {"field", j::Value("_BaseColor")}, {"value", json("[" + std::to_string(red) + ", 0.1, 0.1, 1.0]")}})));
        s.poll_assets();
        const std::int64_t t0 = p::monotonic_ns();
        const bool held = v.hold_world(10.0);
        std::printf("    %s: whole %s after %.2f s\n", worker ? "pipelines beside the frame" : "pipelines in the frame", held ? "yes" : "no", static_cast<double>(p::monotonic_ns() - t0) / 1e9);
        JAGE_CHECK(held);
        settle(s);
        JAGE_CHECK(v.read_display(after, error) && after.size() == before.size());
        std::size_t changed = 0;
        for (std::size_t i = 0; i + 3 < std::min(before.size(), after.size()); i += 4) changed += std::abs(before[i] - after[i]) + std::abs(before[i + 1] - after[i + 1]) > 12 ? 1 : 0;
        JAGE_CHECK(changed > 50);
        before = after;
        red = 0.3;
    }
    v.renderer()->set_threaded_pipelines(false);
}

// The same in a scene without a world: an edited material shows on the renderer that is there.
JAGE_TEST(world, a_changed_material_shows_in_an_open_scene_without_a_new_renderer) {
    if (!jage::test::require_native_backend("editor scene rendering")) return;
    const jage::test::TempDir dir_owner("editor-scene-changed-material", false);
    const std::string& dir = dir_owner.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "Changed", error) && p::create_directories(p::join(dir, "assets")));
    a::Model model;
    model.meshes = {box()};
    model.materials = {a::MaterialData{}};
    JAGE_CHECK(p::write_file(p::join(dir, "assets/box.glb"), a::save_glb(model)));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/one.material.json"), R"({"format": "jage-material", "version": 2, "name": "paint", "shader": "Lit", "schema": "UrpSurfaceMaterial", "properties": {"_BaseColor": [0.1, 0.8, 0.1, 1.0]}})"));
    std::string mesh, material;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto m = db.find_path("box.glb"), one = db.find_path("one.material.json");
        JAGE_CHECK(db.save() && m != nullptr && one != nullptr);
        if (m == nullptr || one == nullptr) return;
        for (const a::SubAsset& sub : m->subassets) if (sub.name.starts_with("mesh:")) mesh = sub.id.str();
        material = one->id.str();
    }
    const auto open = [&](ed::Session& s) {
        JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
        JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        ed::scene_view(s).set_size(kW, kH);
        s.camera = {};
        s.camera.z = 4;
    };
    const auto frame = [&](ed::Session& s) {
        std::vector<std::uint8_t> out;
        ed::SceneView& v = ed::scene_view(s);
        for (const jage::test::HangDeadline deadline(60); deadline.open();) { s.finish_ended_background(); JAGE_CHECK(v.render_in_frame(error)); if (!v.stale()) break; p::sleep_ns(2'000'000); }
        JAGE_CHECK(!v.stale() && v.read_display(out, error));
        return out;
    };
    ed::Session s;
    open(s);
    const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("Box")}, {"transform", j::Value(true)}}));
    JAGE_CHECK(made.ok);
    const std::string id = made.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("MeshRenderer")}, {"value", json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + material + "\"}")}})).ok);
    JAGE_CHECK(s.run("scene.save").ok);
    const std::vector<std::uint8_t> before = frame(s);
    const jage::renderer::Renderer* const renderer = ed::scene_view(s).renderer();
    const auto hash = [&] { const auto r = s.assets()->find_path("one.material.json"); return r != nullptr ? r->content_hash.hex() : std::string(); };
    std::string known = hash();
    JAGE_CHECK(ran(s, "material.set", obj({{"path", j::Value("one.material.json")}, {"field", j::Value("_BaseColor")}, {"value", json("[0.9, 0.1, 0.1, 1.0]")}})));
    JAGE_CHECK(s.asset_poll_requested());
    s.poll_assets();
    for (const jage::test::HangDeadline deadline(60); (hash() == known || s.assets()->in_flight() > 0) && deadline.open(); s.poll_assets()) p::sleep_ns(1'000'000);
    JAGE_CHECK(hash() != known);
    const std::vector<std::uint8_t> after = frame(s);
    ed::Session reopened;
    open(reopened);
    const std::vector<std::uint8_t> fresh = frame(reopened);
    std::size_t changed = 0, off = 0;
    for (std::size_t i = 0; i < std::min({before.size(), after.size(), fresh.size()}); i += 4) {
        changed += std::abs(before[i] - after[i]) > 12 ? 1 : 0;
        off += std::abs(fresh[i] - after[i]) > 4 ? 1 : 0;
    }
    std::printf("    edited material: %zu pixels changed, %zu differ from a scene opened afterwards\n", changed, off);
    JAGE_CHECK(changed > 500 && off == 0 && ed::scene_view(s).renderer() == renderer);

    // in a window the index is written beside the frames: while the write is held they go on and draw the earlier material
    struct Held {
        std::thread::id frames = std::this_thread::get_id();
        std::atomic<bool> release{false};
        std::atomic<int> on_frame{0}, beside{0};
        Held() { a::detail::set_save_index_pause([](void* u) {
            Held& h = *static_cast<Held*>(u);
            if (std::this_thread::get_id() == h.frames) { ++h.on_frame; return; }
            ++h.beside;
            for (const jage::test::HangDeadline deadline(60); !h.release.load() && deadline.open();) p::sleep_ns(1'000'000);
        }, this); }
        ~Held() { release = true; a::detail::set_save_index_pause(nullptr, nullptr); }
    };
    s.open_world_in_background = s.frame_loop = true;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        Held held;
        JAGE_CHECK(ran(s, "material.set", obj({{"path", j::Value("one.material.json")}, {"field", j::Value("_BaseColor")}, {"value", json("[0.1, 0.1, 0.9, 1.0]")}})));
        known = hash();
        for (const jage::test::HangDeadline deadline(60); hash() == known && deadline.open();) { s.poll_assets_in_background(); p::sleep_ns(1'000'000); }
        JAGE_CHECK(hash() != known && ed::scene_view(s).render_in_frame(error));
        for (const jage::test::HangDeadline deadline(60); held.beside.load() == 0 && held.on_frame.load() == 0 && deadline.open();) p::sleep_ns(1'000'000);
        std::vector<std::uint8_t> meanwhile;
        for (int i = 0; i < 5; ++i) JAGE_CHECK(ed::scene_view(s).render_in_frame(error));
        JAGE_CHECK(held.on_frame.load() == 0 && held.beside.load() == 1 && ed::scene_view(s).stale());
        JAGE_CHECK(ed::scene_view(s).read_display(meanwhile, error) && meanwhile == after);
        held.release = true;
        JAGE_CHECK(frame(s) != after && held.on_frame.load() == 0);
    }
    s.finish_background();
    if (!started) jage::jobs::stop();
}

// Dragging a box bakes nothing, of a collider neither; the chunk's next bake makes its colliders again when one changed and keeps them else.
JAGE_TEST(world, a_drag_bakes_nothing_and_a_chunks_next_bake_its_changed_colliders) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-statics", [](sc::Document& doc, WorldFixture& fx) {
        doc.find(id_of(doc, fx.stables[0]))->components["Collider"] = json(R"({"size": [1.0, 1.0, 1.0]})");
    });
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    select_stable(s, "w/000_000", f.stables[1]);
    for (int i = 0; i < 3; ++i) {
        JAGE_CHECK(s.run("transform.move", obj({{"z", j::Value(-1.0)}})).ok);
        settle(s);
    }
    JAGE_CHECK(status_int(s, "value_edits") == 3 && status_int(s, "rebakes") == 0);
    const auto bake = [&] { JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Note")}})).ok); settle(s); };
    bake();
    bake();
    JAGE_CHECK(status_int(s, "statics_baked") == 1 && status_int(s, "statics_reused") == 1);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("transform.move", obj({{"z", j::Value(-1.0)}})).ok);
    settle(s);
    JAGE_CHECK(status_int(s, "statics_baked") == 1 && status_int(s, "value_edits") == 4);
    bake();
    std::printf("    statics baked %lld, reused %lld\n", static_cast<long long>(status_int(s, "statics_baked")), static_cast<long long>(status_int(s, "statics_reused")));
    JAGE_CHECK(status_int(s, "statics_baked") == 2 && resident(s, "000_000"));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// Bug: a chunk's document opened, edited and saved between two frames counted as shown, and a headless editor drew the old object for good
JAGE_TEST(world, an_edit_made_right_after_its_chunk_opened_is_drawn_also_once_it_is_saved) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-opened-edited");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 64);
    settle(s);
    const auto drawn = [&](std::uint64_t stable) { return v.shown_world() != nullptr && jage::ecs::find_stable(*v.shown_world(), stable).valid(); };
    for (const bool saved : {false, true}) {
        const std::size_t box = saved ? 2 : 0;
        JAGE_CHECK(drawn(f.stables[box]) && s.document(saved ? "w/001_000" : "w/000_000") == nullptr);
        select_stable(s, saved ? "w/001_000" : "w/000_000", f.stables[box]);
        JAGE_CHECK(s.run("entity.delete").ok && (!saved || s.run("world.save").ok));
        settle(s);
        JAGE_CHECK(!drawn(f.stables[box]) && drawn(f.stables[box + 1]));
    }
    JAGE_CHECK(status_int(s, "rebakes") == 2);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: a world prepared beside the window had read its files before an edit was saved, and took the saved document for what it shows
JAGE_TEST(world, an_edit_saved_while_its_world_was_prepared_is_drawn) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-prepared-edited");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 64);
    settle(s);
    const auto drawn = [&](std::uint64_t stable) { return v.shown_world() != nullptr && jage::ecs::find_stable(*v.shown_world(), stable).valid(); };
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(drawn(f.stables[0]) && v.streamed() != nullptr);
    const ed::StreamedWorldOptions options = v.streamed()->options;
    JAGE_CHECK(s.prepare_world_open("w", {}, error));
    const jage::test::HangDeadline wait(120);
    const auto read = [] { return std::ranges::any_of(jage::core::running_work(), [](const jage::core::WorkState& w) { return w.title == "Open w" && w.step == "Preparing the terrain"; }); };
    while (!read() && wait.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(read() && s.run("entity.delete").ok && s.run("world.save").ok);
    s.finish_background();
    JAGE_CHECK(v.open_world("w", options, error));
    settle(s);
    JAGE_CHECK(!drawn(f.stables[0]) && drawn(f.stables[1]));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// world.open repairs a swap a conversion left half done; an open it refuses closes the document it opened.
JAGE_TEST(world, world_open_repairs_an_interrupted_swap_and_a_refused_open_closes_what_it_opened) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-recover");
    JAGE_CHECK(p::rename(p::join(f.dir, "scenes/w"), p::join(f.dir, "scenes/w.replaced")));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    JAGE_CHECK(p::exists(p::join(f.dir, "scenes/w/scene.json")) && !p::exists(p::join(f.dir, "scenes/w.replaced")));
    JAGE_CHECK(s.run("world.close").ok);
    JAGE_CHECK(!s.run("world.open", obj({{"world", j::Value("main")}})).ok && s.document("main") == nullptr);
    (void)p::remove_directory(f.dir);
}

// A position on a border where fused and separately rounded forms differ has one cell here and in a fresh jage.
JAGE_TEST(world, a_border_position_has_one_cell_here_and_in_a_fresh_jage) {
    const jage::test::TempDir dir_tmp_2("editor-world-rounded-border", false);
    const std::string& dir = dir_tmp_2.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "Rounded", error));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
    doc.create("Walker", {}).components["Transform"] = json(R"({"position": [-990.0, 0.0, 1.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));
    sc::Project project;
    jage::streaming::ConvertOptions o;
    o.scenes = {"main"};
    o.world = "w";
    o.cell = 100.0 / 3.0;
    o.grid_set = true;
    o.origin_x = -1000;
    o.origin_z = 0;
    o.count_x = 64;
    o.count_z = 1;
    jage::streaming::ConvertResult r;
    JAGE_CHECK(project.open(dir, error) && jage::streaming::convert_to_world(project, o, r, error));
    const std::string path = jage::streaming::default_index_path(project, "w");
    jage::streaming::WorldIndex index;
    JAGE_CHECK(jage::streaming::WorldIndex::read(path, index, error));
    const jage::streaming::GridLookup& g = index.grid();
    std::int32_t border = 0;
    double unfused = 0, fused = 0;
    for (std::int32_t i = 1; i < g.nx && border == 0; ++i) {
        volatile double product = static_cast<double>(i) * g.cell;
        unfused = g.origin_x + product;
        fused = std::fma(static_cast<double>(i), g.cell, g.origin_x);
        if (unfused != fused) border = i;
    }
    JAGE_CHECK(border != 0);
    if (border == 0) return;
    const double at = std::min(unfused, fused);
    const auto expected = static_cast<std::uint32_t>(at < unfused ? border - 1 : border);
    const std::uint32_t here = index.cell_of(at, 1.0);
    char x[64];
    std::snprintf(x, sizeof x, "%a", at);
    const std::string_view args[] = {"streaming", "cell", path, x, "1"};
    jage::platform::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    unsigned there = jage::streaming::kNoChunk;
    const std::size_t open = res.stdout_text.find(" (");
    if (res.stdout_text.starts_with("chunk ") && open != std::string::npos) (void)std::sscanf(res.stdout_text.c_str() + open, " (%u)", &there);
    std::printf("    border %d: separately rounded %a, fused %a; at %a cell %u here, %u in jage, %u expected\n", border, unfused, fused, at, here, there, expected);
    JAGE_CHECK(here == expected && there == here);
    (void)p::remove_directory(dir);
}

namespace {
// The generator's world "world" with terrain: 6 x 2 cells of 64 m, 129 samples and four painted layers, whose table gives each one flat magenta.
// Its assets hold a box to place: the renderer component of one.
std::string make_terrain_world(const std::string& dir, std::string* cut = nullptr, std::uint32_t count_x = 6, std::uint32_t count_z = 2, std::uint32_t samples = 129) {
    std::string error;
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = count_x;
    spec.count_z = count_z;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, count_x * count_z * 80 / 12};
    spec.colliders = sc::Distribution{4, 4, 4, 4, count_x * count_z * 40 / 12};
    spec.terrain = samples;
    spec.paint = 4;
    sc::WorldReport made;
    JAGE_CHECK(sc::generate_synthetic_world(dir, spec, made, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    a::Image flat;
    flat.width = flat.height = 16;
    flat.format = a::PixelFormat::RGBA8;
    for (int i = 0; i < 16 * 16; ++i) flat.pixels.insert(flat.pixels.end(), {255, 0, 255, 255});
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/terrain_layers")) && p::write_file(p::join(dir, "assets/terrain_layers/flat.png"), a::encode_png(flat)));
    j::Array layers;
    for (int i = 0; i < 4; ++i) layers.emplace_back(obj({{"index", j::Value(i)}, {"albedo", j::Value("flat.png")}, {"tile_size", j::Value(8.0)}}));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/terrain_layers/layers.json"), j::write(obj({{"layers", j::Value(std::move(layers))}}))));
    sc::Project project;
    JAGE_CHECK(project.open(dir, error));
    j::Value& settings = project.settings();
    if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
    settings.as_object().emplace_back("streaming", obj({{"client", obj({{"world", j::Value("world")}, {"terrain_layers", j::Value("assets/terrain_layers/layers.json")}})}}));
    settings.as_object().emplace_back("renderer", obj({{"scene_clipmap", j::Value("off")}}));
    JAGE_CHECK(project.save(error));
    a::Model model;
    model.meshes = {box()};
    a::MaterialData m;
    m.name = "Grey";
    a::MaterialData gone;  // an alpha mask that cuts everything away
    gone.name = "Cut";
    gone.alpha = a::MaterialData::Alpha::Mask;
    gone.base_color.w = 0;
    model.materials = {m, gone};
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::write_file(p::join(dir, "assets/models/box.glb"), a::save_glb(model)));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    if (cut != nullptr) *cut = "{\"mesh\": \"" + sub_id(db, "mesh:Box") + "\", \"material\": \"" + sub_id(db, "material:Cut") + "\"}";
    return "{\"mesh\": \"" + sub_id(db, "mesh:Box") + "\", \"material\": \"" + sub_id(db, "material:Grey") + "\"}";
}

void make_warning_world(const std::string& dir, bool stream = false) {
    (void)make_terrain_world(dir, nullptr, 3, 2);
    add_camera(dir, "[0, 0, 0, 1]");
    if (stream) return;
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir, error));
    JAGE_CHECK(project.settings().find("streaming")->find("client")->erase("world") && project.save(error));
}

// A headless run streams no world, so its line names the run that does; no other line speaks of one.
bool world_warning(std::string_view line, bool headless = false) {
    return line.contains("scene world") && line.contains("6 chunks") && line.contains("--stream <world>") && line.contains("streaming.client.world") &&
           line.contains("--offscreen") == headless;
}

JAGE_TEST(world_warning, the_player_counts_one_warning_and_the_server_counts_none) {
    const jage::test::TempDir tmp("world-warning", false);
    make_warning_world(tmp.path());
    for (const bool server : {false, true}) {
        std::vector<std::string_view> args{server ? "serve" : "play", tmp.path(), "--scene", "world", "--fixed-hz", "60", "--frames", "8", "--json", "--fail-on", "warning"};
        if (!server) args.emplace_back("--headless");
        p::ProcessResult result;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result, server ? 0 : 6));
        const auto report = json(result.stdout_text);
        const auto* issues = report.find("issues");
        if (issues == nullptr) { JAGE_CHECK(false); continue; }
        std::printf("    %s exit %d, warnings %s, issues %s\n", server ? "serve" : "play", result.exit_code, j::write(*report.find("warnings")).c_str(), j::write(*issues).c_str());
        JAGE_CHECK(report.find("warnings")->as_int() == (server ? 0 : 1) && report.find("errors")->as_int() == 0);
        JAGE_CHECK(server ? issues->as_array().empty() : issues->as_array().size() == 1 && world_warning(issues->as_array().front().as_string(), true));
    }
}

JAGE_TEST(world_warning, play_of_the_document_warns_once_and_opening_the_world_streams_it) {
    if (!jage::test::require_native_backend("editor Play of a world")) return;
    const jage::test::TempDir tmp("world-play-warning", false);
    make_warning_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = s.reopen_world = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("world", error) != nullptr);
    s.set_active("world");
    const auto warnings = [&] {
        std::uint64_t total = 0;
        for (const auto& e : s.console()) if (e.severity == jage::core::Severity::Warning && world_warning(e.message)) total += e.count;
        return total;
    };
    JAGE_CHECK(warnings() == 0 && s.play(error) && s.play_streamed().empty());
    const auto started = warnings();
    s.stop();
    JAGE_CHECK(started == 1 && warnings() == 1);
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("world")}})).ok && s.play(error) && s.play_streamed() == "world");
    s.stop();
    std::printf("    editor warnings at Play %lld, after Stop and a streamed Play %lld\n", static_cast<long long>(started), static_cast<long long>(warnings()));
    JAGE_CHECK(warnings() == 1);
    s.shutdown();
}

JAGE_TEST(world_warning, a_project_stream_has_one_summary_with_the_tiles_it_asked_for) {
    if (!jage::test::require_native_backend("streamed terrain summary")) return;
    const jage::test::TempDir tmp("world-summary", false);
    make_warning_world(tmp.path(), true);
    const std::string_view args[]{"play", tmp.path(), "--scene", "world", "--offscreen", "--size", "160x90", "--fixed-hz", "60", "--frames", "8", "--frame-summary", "--fail-on", "warning"};
    p::ProcessResult result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result));
    const auto& out = result.stdout_text;
    const auto pos = out.find("streamed world world:");
    JAGE_CHECK(pos != std::string::npos && pos == out.rfind("streamed world world:"));
    if (pos == std::string::npos) return;
    const std::string line = out.substr(pos, out.find('\n', pos) - pos);
    std::printf("    %s\n", line.c_str());
    JAGE_CHECK(line.contains("6 chunks active, 6 loaded") && line.contains("terrain tiles 6 of 6 added, 0 failed, 0 assets failed"));
}

JAGE_TEST(world_warning, a_late_chunk_load_counts_even_after_the_game_unloads_it) {
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir tmp("world-script", false);
    make_warning_world(tmp.path());
    write_marker(tmp.path(), false);
    sc::Document world;
    std::vector<sc::Issue> problems;
    const auto folder = p::join(tmp.path(), "scenes/world");
    JAGE_CHECK(world.load(folder, problems));
    world.create("Marker", {}).prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/marker", {}});
    JAGE_CHECK(world.save(folder, problems));
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "source")) && p::write_text(p::join(tmp.path(), "source/Game.cs"), R"cs(
using Jage;
[assembly: Game(typeof(Visit))]
public sealed class Visit : IGame, ISystem {
    private int step;
    private SceneLoad? load;
    public void Setup(GameSetup game) => game.Add(this);
    public void Declare(SystemBuilder b) => b.Name("Visit").Group(SystemGroup.Simulation);
    public void OnUpdate(ref SystemContext ctx) {
        if (++step == 24) load = Scenes.LoadAsync(ctx.World, "world/000_000", SceneMode.Additive);
        if (load != null && load.Scene.IsLoaded && Scenes.Unload(load.Scene)) {
            load = null;
            Application.Quit();
        }
    }
}
)cs"));
    for (const bool visit : {false, true}) {
        const std::string_view args[]{"play", tmp.path(), "--scene", "world", "--headless", "--fixed-hz", "60", "--frames", visit ? "80" : "8", "--json", "--fail-on", "warning"};
        p::ProcessResult result;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result, visit ? 0 : 6));
        const auto report = json(result.stdout_text);
        const auto* issues = report.find("issues");
        if (issues == nullptr) { JAGE_CHECK(false); continue; }
        std::printf("    game steps %lld, game_quit %d, exit %d, issues %s\n", static_cast<long long>(report.find("steps")->as_int()),
                    report.find("game_quit")->as_bool() ? 1 : 0, result.exit_code, j::write(*issues).c_str());
        JAGE_CHECK(!report.find("units")->as_array().empty() && report.find("warnings")->as_int() == (visit ? 0 : 1));
        JAGE_CHECK(visit ? issues->as_array().empty() : issues->as_array().size() == 1 && world_warning(issues->as_array().front().as_string(), true));
        JAGE_CHECK(report.find("game_quit")->as_bool() == visit);
    }
}

// The share of a picture that is the layer table's magenta.
double magenta(const std::vector<std::uint8_t>& rgba) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) n += rgba[i] > 40 && rgba[i + 2] > 40 && 2 * rgba[i + 1] < rgba[i] && 2 * rgba[i + 1] < rgba[i + 2] ? 1 : 0;
    return rgba.empty() ? 0 : static_cast<double>(n) / static_cast<double>(rgba.size() / 4);
}

std::int64_t terrain_int(ed::Session& s, const char* key) {
    const ed::CommandResult r = s.run("world.status");
    const j::Value* t = r.value.find("terrain");
    const j::Value* v = t != nullptr ? t->find(key) : nullptr;
    return v != nullptr ? v->as_int() : -1;
}

// Every chunk the view holds, shown or loaded ahead, has its tile.
bool every_chunk_has_its_tile(ed::Session& s) {
    const std::int64_t chunks = status_int(s, "activated") + status_int(s, "loaded"), tiles = terrain_int(s, "tiles");
    std::printf("    %lld chunks, %lld terrain tiles\n", static_cast<long long>(chunks), static_cast<long long>(tiles));
    return chunks > 0 && tiles == chunks && terrain_int(s, "failed") == 0 && status_int(s, "failed") == 0;
}

void over_terrain(ed::Session& s, double x) {
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(x)}, {"y", j::Value(120.0)}, {"z", j::Value(64.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-1.3)}, {"fov", j::Value(60.0)}})).ok);
}

ed::CommandResult open_terrain(ed::Session& s, int kept = 16) {
    return s.run("world.open", obj({{"world", j::Value("world")}, {"x", j::Value(96.0)}, {"y", j::Value(120.0)}, {"z", j::Value(64.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}, {"kept", j::Value(static_cast<double>(kept))}}));
}
}  // namespace

JAGE_TEST(terrain_tool, the_last_dabs_reach_near_and_far_tiles_after_a_pause) {
    if (!jage::test::require_native_backend("editor terrain strokes")) return;
    auto native = jage::test::try_create_native_device("terrain-stroke", true);
    if (!jage::test::require_graphics_device(native, "editor terrain strokes")) return;
    const auto caps = native->capabilities();
    jage::rhi::testing::PausableDevice gpu(std::move(native), caps);
    const jage::test::TempDir tmp("terrain-stroke", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.path(), error));
    ed::SceneView& view = ed::scene_view(s);
    view.use_device(&gpu);
    JAGE_CHECK(open_terrain(s).ok && view.render_now(error));
    settle(s);
    auto* tool = view.terrain_editing();
    auto* stream = view.streamed();
    if (!tool || !stream || !stream->terrain.terrain) { JAGE_CHECK(false); return; }
    auto& near = stream->terrain.terrain->near_terrain();
    auto* far = stream->terrain.terrain->far_terrain();
    if (!far || !near.tile(1, 0) || !far->tile(0, 0)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(6.0)}, {"strength", j::Value(30.0)}})).ok);
    const auto old = near.tile(1, 0)->code(64, 64);
    JAGE_CHECK(tool->begin_drag({80, 0, 32, 1}, false, error));
    tool->aim({96, 0, 32, 1});
    gpu.wait_idle();
    const auto close_value = near.stats().upload_value, far_value = far->stats().upload_value;
    gpu.pause_for_checks(32);
    const auto stroke = tool->end_drag();
    const bool held = near.stats().upload_value == close_value && far->stats().upload_value == far_value;
    gpu.resume();
    tool->frame();
    tool->settle();
    const auto raised = near.tile(1, 0)->code(64, 64);
    const auto distant = far->tile(0, 0)->code(12, 4);
    std::printf("    stroke in a pause: %llu refused submits, height code %u to %u, far %u\n", static_cast<unsigned long long>(gpu.refused_submits()),
                static_cast<unsigned>(old), static_cast<unsigned>(raised), static_cast<unsigned>(distant));
    JAGE_CHECK(stroke.ok && held && gpu.refused_submits() == 0);
    JAGE_CHECK(near.stats().upload_value > close_value && far->stats().upload_value > far_value && raised > old && distant == raised);
    s.shutdown();
}

JAGE_TEST(terrain_tool, editing_the_layer_mask_and_undo_rebind_the_open_world) {
    if (!jage::test::require_native_backend("editor terrain material")) return;
    const jage::test::TempDir tmp("editor-world-mask", false);
    (void)make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::SceneView& view = ed::scene_view(s);
    const auto check = [&](bool masked) {
        JAGE_CHECK(view.render_now(error));
        settle(s);
        if (!view.renderer()) { JAGE_CHECK(false); return; }
        const auto info = view.renderer()->terrain_layer_mask(1);
        const bool active = masked && !view.renderer()->low_profile();
        JAGE_CHECK(info.valid && info.has_mask == active && info.height_blend == (active ? 0.25f : 0.0f));
    };
    check(false);
    JAGE_CHECK(s.run("terrain.layer.mask", obj({{"index", j::Value(1)}, {"mask", j::Value("flat.png")}, {"height_blend", j::Value(0.25)}})).ok);
    check(true);
    JAGE_CHECK(s.undo().ok);
    check(false);
    JAGE_CHECK(s.redo().ok);
    check(true);
    s.shutdown();
}

// Bug: a picture written in a window lacked the chunks still being read. It waits beside the frames, for the person and a client alike; one taken
// before all is in names what it lacks.
JAGE_TEST(world, a_picture_written_in_a_window_waits_beside_the_frames_for_the_chunks_the_camera_sees) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    using Reads = jage::streaming::Residency;
    using Fault = Reads::ReadFault;
    const jage::test::TempDir tmp("editor-world-picture", false), pictures("editor-world-pictures", false);
    (void)make_terrain_world(tmp.path());
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { Reads::fault_reads(Fault::None); p::set_batch_mode(batch); } } const windowed;
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string error;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    s.frame_loop = s.open_world_in_background = true;
    s.picture_options = {};
    s.picture_options.folder = pictures.path();
    ed::SceneView& v = ed::scene_view(s);
    v.set_in_window(true);
    v.set_size(kW, kH);
    const jage::test::HangDeadline deadline(240.0);
    const auto frame = [&] { s.tick(0.016f); JAGE_CHECK(v.render_now(error)); p::sleep_ns(1'000'000); };
    JAGE_CHECK(s.in_window() && open_terrain(s).ok);
    while (!(resident(s, "001_000") && v.lacks().names.empty()) && deadline.open()) frame();
    JAGE_CHECK(resident(s, "001_000"));
    const auto file = [&](const char* out) {
        std::vector<std::uint8_t> bytes;
        a::Image image;
        JAGE_CHECK(p::read_file(p::join(tmp.path(), out), bytes) && a::decode_image_rgba8(bytes, image, error));
        return image.pixels;
    };
    const auto lacks = [](const ed::CommandResult& r) { const j::Value* names = r.value.find("lacks"); return names != nullptr ? names->as_string() : std::string(); };
    struct Ask { const char* command; j::Value params; bool client; };
    const Ask asks[] = {{"viewport.render", obj({{"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"out", j::Value("cache/came.png")}}), false},
                        {"view.screenshot", obj({{"view", j::Value("scene")}}), false},
                        {"viewport.render", obj({{"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"out", j::Value("cache/client.png")}}), true},
                        {"view.screenshot", obj({{"view", j::Value("scene")}}), true}};
    for (const Ask& ask : asks) {
        Reads::fault_reads(Fault::None);
        over_terrain(s, 32);
        while ((resident(s, "005_000") || !v.lacks().names.empty()) && deadline.open()) frame();
        const auto as_asked = [&](auto&& call) {
            std::optional<ed::Session::Unattended> nobody;
            std::optional<jage::core::McpCallScope> client;
            if (ask.client) { nobody.emplace(s); client.emplace(); }
            return call();
        };
        Reads::fault_reads(Fault::Held);
        over_terrain(s, 352);
        const ed::CommandResult r = as_asked([&] { return s.run(ask.command, ask.params); });
        JAGE_CHECK(r.ok && r.later != nullptr);
        if (r.later == nullptr) continue;
        ed::CommandResult out;
        const auto answered = [&] { return as_asked([&] { return r.later(s, out); }); };
        for (int i = 0; i < 20; ++i) { frame(); JAGE_CHECK(!answered()); }  // the reads stand still, the frames do not
        JAGE_CHECK(!resident(s, "005_000"));
        Reads::fault_reads(Fault::None);
        bool done = false;
        while (!(done = answered()) && deadline.open()) frame();
        std::printf("    %s%s: %s\n", ask.command, ask.client ? " of a client" : "", lacks(out).empty() ? "whole" : lacks(out).c_str());
        JAGE_CHECK(done && out.ok && resident(s, "005_000") && lacks(out).empty());
        s.finish_background();
    }
    // what came later is the picture at rest
    while (v.stale() && deadline.open()) frame();
    const ed::CommandResult rest = s.run("viewport.render", obj({{"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"out", j::Value("cache/rest.png")}}));
    JAGE_CHECK(rest.ok && rest.later == nullptr && lacks(rest).empty());
    const std::vector<std::uint8_t> came = file("cache/came.png"), rested = file("cache/rest.png");
    std::size_t apart = came.size() == rested.size() && !came.empty() ? 0 : ~std::size_t{0};
    for (std::size_t i = 0; apart != ~std::size_t{0} && i < came.size(); ++i) apart += std::abs(int{came[i]} - int{rested[i]}) > 24 ? 1 : 0;
    std::printf("    %zu bytes of the picture that waited are off the one at rest\n", apart);
    JAGE_CHECK(apart < came.size() / 50);
    // a person who moves on ends the wait: the picture is taken and says what it lacks
    over_terrain(s, 32);
    while ((resident(s, "005_000") || !v.lacks().names.empty()) && deadline.open()) frame();
    Reads::fault_reads(Fault::Held);
    over_terrain(s, 352);
    const ed::CommandResult moved = s.run("view.screenshot", obj({{"view", j::Value("scene")}}));
    JAGE_CHECK(moved.ok && moved.later != nullptr);
    frame();
    over_terrain(s, 340);
    ed::CommandResult early;
    bool told = moved.later == nullptr;
    while (!told && deadline.open()) { frame(); told = moved.later(s, early); }
    std::printf("    taken early, without %s\n", lacks(early).c_str());
    JAGE_CHECK(early.ok && lacks(early).find("005_000") != std::string::npos && !resident(s, "005_000"));
    s.finish_background();
    Reads::fault_reads(Fault::None);
    s.shutdown();
}

// Bug: every open of a streamed world decoded each terrain layer image again, its derived arrays already in the project's cache
JAGE_TEST(world, a_second_open_of_a_terrain_world_decodes_no_layer_image) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-layers", false);
    (void)make_terrain_world(tmp.path());
    std::uint64_t decoded[2] = {};
    for (std::uint64_t& n : decoded) {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(tmp.path(), error));
        const std::uint64_t before = jage::terrain::layer_images_decoded();
        const ed::CommandResult open = open_terrain(s);
        if (!open.ok) std::printf("    %s\n", open.error.c_str());
        JAGE_CHECK(open.ok);
        n = jage::terrain::layer_images_decoded() - before;
        s.shutdown();
    }
    std::printf("    layer images decoded: %llu by the first open, %llu by the second\n", static_cast<unsigned long long>(decoded[0]), static_cast<unsigned long long>(decoded[1]));
    JAGE_CHECK(decoded[0] > 0 && decoded[1] == 0);
}

JAGE_TEST(world, a_loose_terrain_reports_failed_derivation_and_validation_without_publishing_a_bad_descriptor) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-layer-failure", false);
    (void)make_terrain_world(tmp.path());
    const auto open = [&](std::string_view expected) {
        void* user = nullptr;
        const auto previous = jage::core::diagnostic_sink(&user);
        {
            ed::Session session;
            session.autosave_enabled = false;
            session.install_console_sink();
            std::string error;
            JAGE_CHECK(session.open_project(tmp.path(), error));
            const auto result = open_terrain(session);
            if (!result.ok) std::printf("    %s\n", result.error.c_str());
            JAGE_CHECK(result.ok);
            int warnings = 0;
            for (const auto& entry : session.console()) {
                if (entry.severity != jage::core::Severity::Warning || entry.subsystem != "terrain" || entry.message.find("terrain.layers.json") == std::string::npos) continue;
                std::printf("    %s\n", entry.message.c_str());
                JAGE_CHECK(!expected.empty() && entry.message.find(expected) != std::string::npos && entry.count == 1);
                ++warnings;
            }
            JAGE_CHECK(warnings == (expected.empty() ? 0 : 1));
            session.shutdown();
        }
        jage::core::set_diagnostic_sink(previous, user);
    };
    open({});
    const auto descriptor = p::join(tmp.path(), "cache/streaming/world/terrain.layers.json");
    std::string text;
    j::Value doc;
    j::ParseError error;
    JAGE_CHECK(p::read_text(descriptor, text) && j::parse(text, doc, error));
    const auto* layers = doc.find("layers");
    const auto* key = layers != nullptr && !layers->as_array().empty() ? layers->as_array().front().find("albedo_key") : nullptr;
    JAGE_CHECK(key != nullptr && key->as_string().size() == 64);
    if (key == nullptr || key->as_string().size() != 64) return;
    const auto& hex = key->as_string();
    const auto blob = p::join(tmp.path(), "cache/derived/" + hex.substr(0, 2) + "/" + hex);
    JAGE_CHECK(p::remove_file(descriptor) && p::remove_file(blob) && p::create_directories(blob));
    open("cannot store derived terrain layer blob");
    JAGE_CHECK(!p::exists(descriptor));
    JAGE_CHECK(p::remove_directory(blob) && p::write_text(blob, "broken"));
    open("missing or corrupt derived albedo blob");
    JAGE_CHECK(!p::exists(descriptor));
    JAGE_CHECK(p::remove_file(blob));
    open({});
    JAGE_CHECK(p::exists(descriptor));
}

// Bug: the first open after a change of the heights decoded every layer image again, on the window's thread
JAGE_TEST(world, an_open_after_a_height_edit_decodes_no_layer_image_and_derives_the_same_descriptor) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-layers-edit", false);
    (void)make_terrain_world(tmp.path());
    const std::string descriptor = p::join(tmp.path(), "cache/streaming/world/terrain.layers.json");
    const auto open = [&](bool edit, std::uint64_t& decoded) {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error, text;
        JAGE_CHECK(s.open_project(tmp.path(), error));
        const std::uint64_t before = jage::terrain::layer_images_decoded();
        JAGE_CHECK(open_terrain(s).ok);
        decoded = jage::terrain::layer_images_decoded() - before;
        JAGE_CHECK(p::read_text(descriptor, text));
        if (edit) {
            settle(s);
            JAGE_CHECK(s.load_scene("world/000_000", false, error) != nullptr);
            s.set_active("world/000_000");
            JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(6.0)}, {"strength", j::Value(2.0)}})).ok);
            JAGE_CHECK(s.run("terrain.outline", obj({{"outline", json("[[10,10],[18,10],[18,18],[10,18]]")}})).ok && s.run("terrain.outline.apply").ok);
            JAGE_CHECK(s.run("world.save").ok);
        }
        s.shutdown();
        return text;
    };
    std::uint64_t first = 0, after_edit = 0, full = 0;
    const std::string old = open(true, first), kept = open(false, after_edit);
    JAGE_CHECK(p::remove_file(descriptor));
    const std::string derived = open(false, full);
    std::printf("    layer images decoded: %llu by the first open, %llu after the edit, %llu without a descriptor\n", static_cast<unsigned long long>(first), static_cast<unsigned long long>(after_edit),
                static_cast<unsigned long long>(full));
    JAGE_CHECK(first > 0 && full > 0 && old != kept);
    JAGE_CHECK(after_edit == 0);
    JAGE_CHECK(kept == derived);
}

// Bug: the windowed editor checked a streamed world's files on the main thread before its first frame with the world
JAGE_TEST(world, the_window_checks_the_world_in_the_background_and_opens_it_after) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-check", false);
    (void)make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("world", error) != nullptr);
    s.set_active("world");
    s.stream_active_world(false);
    const bool at_once = s.world_editing() != nullptr;
    bool reported = false;
    for (const jage::core::WorkState& w : jage::core::running_work()) reported = reported || (w.title == "Open world" && w.step == "Checking the world's files");
    const std::int64_t until = p::monotonic_ns() + 60'000'000'000;
    while (s.world_editing() == nullptr && p::monotonic_ns() < until) { s.tick(0.016f); p::sleep_ns(5'000'000); }
    const bool opened = s.world_editing() != nullptr && ed::scene_view(s).streamed() != nullptr;
    std::printf("    opened at once %d, the check reported %d, opened after %d\n", at_once ? 1 : 0, reported ? 1 : 0, opened ? 1 : 0);
    JAGE_CHECK(!at_once && reported && opened && !s.world_checking());
    s.shutdown();
}

// The asset index changes and is written while a window prepares a world: the world counts as a reader of the index before that.
JAGE_TEST(world, a_world_prepared_while_the_index_is_written_reads_it_again) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-index", false);
    (void)make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("world", error) != nullptr);
    s.assets()->scan();  // else the watcher's first pass changes the index once more
    s.touch("assets");
    std::uint64_t seen = ~std::uint64_t{0};
    JAGE_CHECK(s.publish_assets(seen));
    s.frame_loop = s.open_world_in_background = true;
    const std::uint64_t before = s.assets_written();
    std::atomic<bool> go{false};
    jage::assets::detail::set_save_index_pause([](void* u) {
        const jage::test::HangDeadline wait(60);
        while (!*static_cast<std::atomic<bool>*>(u) && wait.open()) p::sleep_ns(1'000'000);
    }, &go);
    s.touch("assets");
    JAGE_CHECK(!s.publish_assets(seen) && s.writing_assets());
    s.set_active("world");
    s.reopen_world = true;
    s.stream_active_world(false);
    JAGE_CHECK(s.world_checking());
    go = true;
    const jage::test::HangDeadline wait(120);
    while ((s.writing_assets() || ed::scene_view(s).streamed() == nullptr) && wait.open()) {
        s.tick(0.016f);
        if (ed::scene_view(s).streamed() == nullptr) (void)ed::scene_view(s).render_now(error, false);  // a frame takes the renderer started beside it
        p::sleep_ns(1'000'000);
    }
    jage::assets::detail::set_save_index_pause(nullptr, nullptr);
    ed::StreamedWorld* w = ed::scene_view(s).streamed();
    JAGE_CHECK(w != nullptr && s.assets_written() == s.assets_revision() && s.assets_written() != before);
    if (w != nullptr) JAGE_CHECK(w->assets_seen == before);
    s.frame_loop = s.open_world_in_background = false;
    s.shutdown();
}

// A second open of the world the window checks keeps that check: a fresh one would find the pack lock of the first and wait for it.
JAGE_TEST(world, a_second_open_during_the_background_check_keeps_the_running_check) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-check-twice", false);
    (void)make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("world", error) != nullptr);
    s.set_active("world");
    {
        const jage::core::McpCallScope call;
        s.stream_active_world(false);
    }
    s.stream_active_world(false);
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("world")}})).ok && s.world_editing() == nullptr);  // the person's own open takes the client's check over
    int checks = 0;
    for (const jage::core::WorkState& w : jage::core::running_work()) checks += w.title == "Open world" ? 1 : 0;
    const std::int64_t until = p::monotonic_ns() + 60'000'000'000;
    while (s.world_editing() == nullptr && p::monotonic_ns() < until) { s.tick(0.016f); p::sleep_ns(5'000'000); }
    std::printf("    checks running %d, opened %d, busy %d\n", checks, s.world_editing() != nullptr ? 1 : 0, s.world_busy ? 1 : 0);
    JAGE_CHECK(checks == 1 && s.world_editing() != nullptr && !s.world_busy);
    JAGE_CHECK(s.world_editing() == nullptr || !s.world_editing()->caller);
    s.shutdown();
}

// The scene view draws a streamed world's terrain with the project's layer table, and an edit of a chunk keeps its tile.
JAGE_TEST(world, the_scene_view_draws_the_terrain_of_a_streamed_world_also_after_an_edit) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-terrain", false);
    (void)make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error));
    const ed::CommandResult open = open_terrain(s, 0);  // the edited chunk leaves with the camera
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok);
    if (!open.ok) return;
    ed::scene_view(s).set_size(kW, kH);
    over_terrain(s, 96);
    settle(s);
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(ed::scene_view(s).read_display(rgba, error));
    const double drawn = magenta(rgba);
    std::printf("    terrain over %.3f of the view\n", drawn);
    JAGE_CHECK(drawn > 0.5 && every_chunk_has_its_tile(s));
    // a streamed world flies faster than a room
    JAGE_CHECK(s.run("view.fly_speed").ok && s.fly_speed == ed::kFlyWorld);
    // an edit re-bakes the chunk: its tile comes back with it
    ed::OpenDocument* d = s.load_scene("world/001_000", false, error);
    JAGE_CHECK(d != nullptr);
    if (d == nullptr) return;
    s.set_active("world/001_000");
    const sc::LocalId root = d->doc->roots().front();
    s.select({root}, root);
    JAGE_CHECK(s.run("transform.move", obj({{"y", j::Value(1.0)}})).ok);
    settle(s);
    JAGE_CHECK(status_int(s, "value_edits") == 1 && status_int(s, "rebakes") == 0 && s.run("entity.create", obj({{"name", j::Value("Note")}})).ok);
    settle(s);
    JAGE_CHECK(status_int(s, "rebakes") == 1 && resident(s, "001_000") && every_chunk_has_its_tile(s));
    JAGE_CHECK(ed::scene_view(s).read_display(rgba, error) && magenta(rgba) > 0.9 * drawn);
    // an edit of a chunk that is not the active document is drawn too, as Drop to Terrain makes one
    s.clear_selection();
    s.set_active("world");
    settle(s);
    s.set_active("world/001_000");
    s.select({root}, root);
    JAGE_CHECK(s.run("transform.move", obj({{"y", j::Value(1.0)}})).ok);
    s.set_active("world");
    JAGE_CHECK(ed::scene_view(s).stale());
    settle(s);
    JAGE_CHECK(status_int(s, "value_edits") == 2 && status_int(s, "rebakes") == 1 && !ed::scene_view(s).stale());
    // the ring follows the camera
    over_terrain(s, 352);
    settle(s);
    JAGE_CHECK(resident(s, "005_000") && !resident(s, "001_000") && ed::scene_view(s).read_display(rgba, error) && magenta(rgba) > 0.3);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

JAGE_TEST(world, a_streamed_hill_hides_the_grid_and_blocks_picking_the_crate_beyond_it) {
    if (!jage::test::require_native_backend("streamed terrain depth")) return;
    const jage::test::TempDir tmp("editor-hill-pick", false);
    const std::string renderer = make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(s.load_scene("world/001_000", false, error) != nullptr);
    s.set_active("world/001_000");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Crate")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Transform")}, {"value", json(R"({"position":[96,30,32],"rotation":[0,0,0,1],"scale":[4,4,4]})")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("MeshRenderer")}, {"value", json(renderer)}})).ok);
    const sc::LocalId crate = s.primary();
    s.clear_selection();
    // The crate stands above the valley. The sightline at z=48 crosses the 56 m ridge at 65 m, then at 34 m.
    const auto look = [&](double y) {
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(96.0)}, {"y", j::Value(y)}, {"z", j::Value(64.0)},
            {"yaw", j::Value(0.0)}, {"pitch", j::Value(std::atan((30.0 - y) / 32.0))}, {"fov", j::Value(60.0)}})).ok);
        settle(s);
        JAGE_CHECK(resident(s, "001_000") && every_chunk_has_its_tile(s));
    };
    look(100);
    JAGE_CHECK(pick_at(s, 96, 30, 32).ok && s.selection().size() == 1 && s.primary() == crate);
    look(38);
    JAGE_CHECK(pick_at(s, 96, 30, 32).ok && s.selection().empty());
    s.clear_selection();
    std::vector<std::uint8_t> bare, grid;
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(view.stale());
    JAGE_CHECK(view.read_display(bare, error));
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(true)}})).ok);
    JAGE_CHECK(view.stale());
    JAGE_CHECK(view.read_display(grid, error));
    JAGE_CHECK(bare.size() == kW * kH * 4 && grid.size() == bare.size());
    if (bare.size() != kW * kH * 4 || grid.size() != bare.size()) return;
    int terrain = 0, changed = 0;
    for (std::uint32_t y = kH / 2 - 16; y < kH / 2 + 16; ++y) {
        for (std::uint32_t x = kW / 2 - 16; x < kW / 2 + 16; ++x) {
            const std::size_t i = (y * kW + x) * 4;
            if (bare[i] > 40 && bare[i + 2] > 40 && 2 * bare[i + 1] < std::min(bare[i], bare[i + 2])) ++terrain;
            if (grid[i + 1] > bare[i + 1] + 8) ++changed;
        }
    }
    std::printf("    hill at the pick: %d terrain pixels, %d brightened by the grid\n", terrain, changed);
    JAGE_CHECK(terrain > 900 && changed < 10);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// The terrain world with a vegetation table of one plant, the box in a graph that shows green, and chunk (1, 0) covered.
bool add_cells(const std::string& dir, const std::string& renderer, std::uint32_t layers = 0) {
    namespace vg = jage::vegetation;
    std::string error;
    const std::string graph = R"({"format": "jage-shadergraph", "version": 1, "name": "Plants", "kind": "shader", "target": {"material": "unlit", "surface": "opaque", "render_face": "both"},
        "properties": [], "fragment_blocks": ["b_base"], "nodes": [{"id": "b_base", "kind": "Block", "position": [0.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}, "inputs": {"0": {"value": [0.0, 1.0, 0.0]}}}], "edges": []})";
    if (!p::create_directories(p::join(dir, "assets/plants")) || !p::write_text(p::join(dir, "assets/plants/plants.shadergraph.json"), graph) ||
        !p::write_text(p::join(dir, "assets/plants/plants.material.json"), R"({"shader": "ShaderGraph", "graph": "plants/plants.shadergraph.json"})")) return false;
    a::Database db(dir);
    if (!db.open()) return false;
    db.scan();
    if (!db.save()) return false;
    const auto material = db.find_path("plants/plants.material.json");
    vg::VegetationTable t;
    vg::VegetationClass k;
    k.material.id = material != nullptr ? material->id.value : 0;
    t.classes = {k};
    vg::VegetationPlant v;
    v.mesh.id = a::AssetId::parse(json(renderer).find("mesh")->as_string()).value;
    v.min_height = 1; v.max_height = 2; v.mesh_height = 1;
    v.full = 40; v.reach = 55; v.fade = 10;
    t.plants = {v};
    vg::VegetationCover c;
    c.places = 2;
    c.shares[0] = 1;
    c.layers[0] = layers;
    t.covers = {c};
    sc::Project project;
    sc::Document w;
    std::vector<sc::Issue> issues;
    if (!project.open(dir, error) || !w.load(p::join(dir, "scenes/world"), issues)) return false;
    if (!p::create_directories(p::join(dir, "scenes/world/vegetation")) || !p::write_text(p::join(dir, "scenes/world/vegetation/t.vegtable.json"), j::write(vg::table_to_json(t)))) return false;
    w.set_vegetation_table("vegetation/t.vegtable.json");
    if (!w.save(issues)) return false;
    vg::WorldCells cells;
    if (!project.open(dir, error) || !vg::open_world(project, "world", cells, error)) { std::printf("    %s\n", error.c_str()); return false; }
    const std::vector<std::uint32_t> words(static_cast<std::size_t>(cells.quads) * cells.quads, vg::cell_word(vg::Cell{1, 255, 255, 1}));
    const bool wrote = material != nullptr && vg::write_chunk(project, cells, 1, 0, words, error);
    if (!wrote) std::printf("    %s\n", error.c_str());
    return wrote;
}

std::int64_t plants_drawn(ed::Session& s) {
    const ed::CommandResult r = s.run("vegetation.info", obj({{"world", j::Value("world")}}));
    const j::Value* d = r.value.find("drawn");
    const j::Value* n = d != nullptr ? d->find("instances") : nullptr;
    return n != nullptr ? n->as_int() : -1;
}
}  // namespace

// A streamed world's cells stand on the terrain the view streams: after a chunk edit, a cell edit with its undo and a move there and back.
JAGE_TEST(world, the_scene_view_draws_a_streamed_worlds_cells_over_its_terrain_also_after_an_edit) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-cells", false);
    const std::string renderer = make_terrain_world(tmp.path());
    const bool planted = add_cells(tmp.path(), renderer);
    JAGE_CHECK(planted);
    if (!planted) return;
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error));
    const ed::CommandResult open = open_terrain(s);
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok);
    if (!open.ok) return;
    ed::scene_view(s).set_size(kW, kH);
    JAGE_CHECK(s.run("viewport.vegetation", obj({{"stage", j::Value("cpu")}})).ok);
    over_terrain(s, 96);
    settle(s);
    std::vector<std::uint8_t> with, without;
    JAGE_CHECK(ed::scene_view(s).read_display(with, error));
    const std::int64_t drawn = plants_drawn(s);
    JAGE_CHECK(drawn > 1000 && every_chunk_has_its_tile(s));
    // a move writes values in place, a new entity re-bakes the chunk: its cells come back with its tile
    ed::OpenDocument* d = s.load_scene("world/001_000", false, error);
    JAGE_CHECK(d != nullptr);
    if (d == nullptr) return;
    s.set_active("world/001_000");
    const sc::LocalId root = d->doc->roots().front();
    s.select({root}, root);
    JAGE_CHECK(s.run("transform.move", obj({{"y", j::Value(1.0)}})).ok);
    settle(s);
    JAGE_CHECK(status_int(s, "value_edits") == 1 && status_int(s, "rebakes") == 0 && s.run("entity.create", obj({{"name", j::Value("Note")}})).ok);
    settle(s);
    const std::int64_t edited = plants_drawn(s);
    JAGE_CHECK(status_int(s, "rebakes") == 1 && every_chunk_has_its_tile(s));
    // the whole chunk cleared by the command, then undone
    JAGE_CHECK(s.run("vegetation.set", obj({{"world", j::Value("world")}, {"chunk", json("[1, 0]")}, {"density", j::Value(0)}})).ok);
    settle(s);
    const std::int64_t cleared = plants_drawn(s);
    JAGE_CHECK(ed::scene_view(s).read_display(without, error));
    // the chunk leaves and comes back while it is cleared: the view reads the file, not the package of before the edit
    over_terrain(s, 352);
    settle(s);
    over_terrain(s, 96);
    settle(s);
    const std::int64_t returned = plants_drawn(s);
    JAGE_CHECK(s.run("edit.undo").ok);
    settle(s);
    const std::int64_t undone = plants_drawn(s);
    std::size_t apart = 0;
    for (std::size_t i = 0; i + 3 < with.size() && i + 3 < without.size(); i += 4) apart += with[i] != without[i] || with[i + 1] != without[i + 1] || with[i + 2] != without[i + 2] ? 1u : 0u;
    std::printf("    %lld plants, %lld after a chunk edit, %lld cleared, %lld back in the ring, %lld undone; %zu pixels are the plants'\n", static_cast<long long>(drawn), static_cast<long long>(edited),
                static_cast<long long>(cleared), static_cast<long long>(returned), static_cast<long long>(undone), apart);
    JAGE_CHECK(edited == drawn && cleared == 0 && returned == 0 && undone == drawn && apart > 500);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Paint with a layer the cover does not grow on: its plants leave the stroke, vegetation.info and the Terrain panel's Plants tab
// name the cells by chunk, cover and layer, and an undo brings the plants back.
JAGE_TEST(world, cells_whose_cover_does_not_grow_on_a_painted_layer_are_named_in_the_terrain_panel) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-cells-layers", false);
    const std::string renderer = make_terrain_world(tmp.path());
    const bool planted = add_cells(tmp.path(), renderer, 0x7u);  // cover 1 grows on the layers 0 to 2
    JAGE_CHECK(planted);
    if (!planted) return;
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error));
    const ed::CommandResult open = open_terrain(s);
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok);
    if (!open.ok) return;
    ed::scene_view(s).set_size(kW, kH);
    JAGE_CHECK(s.run("viewport.vegetation", obj({{"stage", j::Value("cpu")}})).ok);
    over_terrain(s, 96);
    settle(s);
    // the suppressed cells vegetation.info names in chunk 001_000 on layer 3
    const auto named = [&] {
        const ed::CommandResult r = s.run("vegetation.info", obj({{"world", j::Value("world")}}));
        std::int64_t n = 0;
        if (const j::Value* list = r.value.find("suppressed"))
            for (const j::Value& e : list->as_array())
                if (e.find("chunk")->as_string() == "001_000" && e.find("cover")->as_int() == 1 && e.find("layer")->as_int() == 3) n += e.find("cells")->as_int();
        return n;
    };
    const std::int64_t drawn = plants_drawn(s), before = named();
    // 12 quads of radius at (96, 32) m: the samples are half a metre
    JAGE_CHECK(s.run("terrain.paint", obj({{"x", j::Value(192.0)}, {"z", j::Value(64.0)}, {"radius", j::Value(6.0)}, {"strength", j::Value(1.0)}, {"falloff", j::Value("constant")}, {"layer", j::Value(3)}})).ok);
    settle(s);
    const std::int64_t painted = plants_drawn(s), after = named();
    std::unique_ptr<ed::Panel> panel = ed::make_panel("terrain");
    std::string theme;
    JAGE_CHECK(panel != nullptr && p::read_text(ed::editor_theme_path(), theme));
    if (panel == nullptr) return;
    const auto page = [&] {
        auto doc = std::make_unique<jage::ui::Document>();
        JAGE_CHECK(doc->add_stylesheet(theme, "editor"));
        doc->set_size(420, 640);
        panel->dirty = false;
        panel->build(s, doc->root());
        for (int i = 0; i < 4; ++i) (void)doc->update(0);
        return doc;
    };
    std::unique_ptr<jage::ui::Document> doc = page();
    jage::ui::Element* tab = doc->find("terrain-tab-plants");
    JAGE_CHECK(tab != nullptr && tab->on_click);
    if (tab == nullptr || !tab->on_click) return;
    tab->on_click(*tab);
    doc = page();
    const jage::ui::Element* count = doc->find("terrain-plants-count");
    const jage::ui::Element* row = doc->find("terrain-plants-0");
    std::string shown;
    if (row != nullptr) for (const auto& c : row->children()) for (const auto& l : c->children()) shown += l->text() + " | ";
    JAGE_CHECK(s.run("edit.undo").ok);
    settle(s);
    const std::int64_t undone = plants_drawn(s), named_undone = named();
    std::printf("    %lld plants, %lld after the stroke, %lld undone; suppressed on layer 3: %lld, %lld, %lld; panel: %s%s\n", static_cast<long long>(drawn), static_cast<long long>(painted),
                static_cast<long long>(undone), static_cast<long long>(before), static_cast<long long>(after), static_cast<long long>(named_undone), count != nullptr ? count->text().c_str() : "no count", (" / " + shown).c_str());
    JAGE_CHECK(after > before + 100 && painted < drawn && undone == drawn && named_undone == before);
    JAGE_CHECK(count != nullptr && shown.find("001_000 - cover 1") != std::string::npos && shown.find("(3)") != std::string::npos);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// A camera in the world document at (96, 60, 64).
bool world_open(ed::Session& s) { return s.run("world.status").value.find("open")->as_bool(); }
}  // namespace

namespace {
// The view's device, whose GPU a test holds: nothing submitted after `hold` counts as completed until `release`. It counts the waits for such work.
class HeldGpu final : public jage::rhi::testing::ForwardingDevice {
public:
    HeldGpu(std::unique_ptr<jage::rhi::Device> inner, const jage::rhi::Device& real) : ForwardingDevice(std::move(inner), "held-gpu"), real_(real) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return real_.capabilities(); }
    std::uint64_t completed_value(jage::rhi::QueueType q) const noexcept override { return std::min(ForwardingDevice::completed_value(q), held_ ? at_[static_cast<std::size_t>(q)].load() : ~std::uint64_t{0}); }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override { waits += held_ && v > at_[static_cast<std::size_t>(q)] ? 1 : 0; ForwardingDevice::wait(q, v); }
    void wait_idle() override { waits += held_ ? 1 : 0; ForwardingDevice::wait_idle(); }
    void hold() {
        ForwardingDevice::wait_idle();
        for (std::size_t q = 0; q < at_.size(); ++q) at_[q] = ForwardingDevice::completed_value(static_cast<jage::rhi::QueueType>(q));
        held_ = true;
    }
    void release() { held_ = false; ForwardingDevice::wait_idle(); }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> i) override { return refuses_views && d.name == "editor-viewport" ? jage::rhi::TextureHandle{} : ForwardingDevice::create_texture(d, i); }
    std::atomic<int> waits{0};
    bool refuses_views = false;  // the Scene view's own image is not made

private:
    const jage::rhi::Device& real_;
    std::array<std::atomic<std::uint64_t>, 3> at_{};
    std::atomic<bool> held_{false};
};

// The editor's loop without its app, whose frame gives the view the app's own device in place of a test's.
struct WindowLoop {
    explicit WindowLoop(ed::Session& session) : s(session), started(!jage::jobs::started()) {
        if (started) jage::jobs::start();
        s.frame_loop = s.open_world_in_background = true;
    }
    ~WindowLoop() { if (started) jage::jobs::stop(); }
    WindowLoop(const WindowLoop&) = delete;
    WindowLoop& operator=(const WindowLoop&) = delete;
    bool frame(float dt) { s.tick(dt); return true; }
    ed::Session& s;
    const bool started;
};
}  // namespace

// Bug: an object made in the pause after a hang was missing in the Scene view until its next edit
JAGE_TEST(world, the_scene_view_draws_an_edit_of_the_pause_after_a_hang_once_the_card_answers) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("editor-pause", true);
    if (!jage::test::require_graphics_device(native, "editor world rendering")) return;
    const auto caps = native->capabilities();
    jage::rhi::testing::PausableDevice gpu(std::move(native), caps);
    const jage::test::TempDir tmp("editor-pause", false);
    std::string error, why;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Pause", error));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        WindowLoop app(s);
        JAGE_CHECK(s.in_window() && s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
        ed::SceneView& v = ed::scene_view(s);
        v.use_device(&gpu);
        v.set_in_window(true);
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        const auto frame = [&] {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            if (v.shaders_ready() && v.stale()) (void)v.render_now(why, false, false);
            v.step_pictures();
            p::sleep_ns(1'000'000);
        };
        const auto rest = [&] {
            do frame(); while (v.stale() && deadline.open());
            std::vector<std::uint8_t> shown;
            JAGE_CHECK(!v.stale() && v.read_display(shown, error, false));
            return shown;
        };
        while (!v.shaders_ready() && deadline.open()) frame();  // until then the view counts as at rest
        const auto apart = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
            std::size_t n = x.size() == y.size() ? 0 : ~std::size_t{0};
            for (std::size_t i = 0; n != ~std::size_t{0} && i < x.size(); ++i) n += std::abs(int{x[i]} - int{y[i]}) > 24 ? 1 : 0;
            return n;
        };
        const auto empty = rest();
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("cube")}, {"position", json("[-1.5, 0, 0]")}})).ok);
        const auto before = rest();
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(s.primary().str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[1.5, 0, 0]")}})).ok);
        const auto moved = rest();
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("cube")}})).ok);
        const auto both = rest();
        JAGE_CHECK(apart(before, empty) > 500 && apart(moved, before) > 500 && apart(both, moved) > 500);
        for (const bool hang : {false, true}) {
            if (hang && caps.backend != jage::rhi::Backend::Metal) break;
            JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok);
            JAGE_CHECK(apart(rest(), before) < 50);
            gpu.wait_idle();
            const auto refused = gpu.refused_submits();
            why.clear();
            gpu.pause(hang);
            JAGE_CHECK(!gpu.takes_work() && s.run("edit.redo").ok && s.run("edit.redo").ok);
            bool waits = true;
            for (int i = 0; i < 5; ++i) { frame(); waits = waits && v.stale(); }
            JAGE_CHECK(waits && gpu.refused_submits() == refused && why.find("does not answer") != std::string::npos);
            gpu.resume();
            const auto shown = rest();
            std::printf("    %s pause: %zu bytes differ from both edits without a pause, %zu from the old picture\n",
                        hang ? "injected" : "simulated", apart(shown, both), apart(shown, before));
            JAGE_CHECK(apart(shown, both) < 50 && apart(shown, before) > 500);
        }
        ed::release_scene_view(s);
        s.shutdown();
    }
    gpu.wait_idle();
    p::set_batch_mode(batch);
}

// Bug: the first picture of a scene and every edit of its sky or ambient light held the window until the GPU had baked the ambient probe
JAGE_TEST(world, an_edited_environment_holds_no_frame_of_the_window_and_the_view_rests_with_its_light) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("editor-environment-beside", true);
    if (!jage::test::require_graphics_device(native, "editor world rendering")) return;
    const jage::rhi::Device& real = *native;
    HeldGpu gpu(std::move(native), real);
    const jage::test::TempDir tmp("editor-environment-beside", false);
    std::string error, why;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Light", error));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        WindowLoop app(s);
        JAGE_CHECK(s.in_window() && s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("sphere")}})).ok);
        const auto light = [&](double r, double g, double b) {
            const j::Value colour(j::Array{j::Value(r), j::Value(g), j::Value(b), j::Value(1.0)});
            JAGE_CHECK(s.run("environment.set", obj({{"field", j::Value("ambient_sky_color")}, {"value", colour}})).ok);
        };
        JAGE_CHECK(s.run("environment.set", obj({{"field", j::Value("ambient_mode")}, {"value", j::Value("Flat")}})).ok);
        light(1, 1, 1);
        ed::SceneView& v = ed::scene_view(s);
        v.use_device(&gpu);
        v.set_in_window(true);
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        const auto frame = [&] {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false, false));
            v.step_pictures();
            p::sleep_ns(1'000'000);
        };
        const auto rest = [&] {
            do frame(); while (v.stale() && deadline.open());
            std::vector<std::uint8_t> shown;
            JAGE_CHECK(!v.stale() && v.renderer()->environment_shown() == v.renderer()->environment_change() && v.read_display(shown, error, false));
            return shown;
        };
        const auto apart = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
            if (x.size() != y.size() || x.empty()) return ~std::size_t{0};
            std::size_t n = 0;
            for (std::size_t i = 0; i < x.size(); ++i) n += std::abs(int{x[i]} - int{y[i]}) > 1 ? 1 : 0;
            return n;
        };
        const auto look = [&] {
            auto picture = std::make_shared<jage::renderer::ViewPicture>();
            picture->width = kW;
            picture->height = kH;
            JAGE_CHECK(v.queue_picture(s.camera, picture, why));
            return picture;
        };
        while (!v.shaders_ready() && deadline.open()) { JAGE_CHECK(app.frame(1.0f / 60.0f)); p::sleep_ns(1'000'000); }
        // the first bake: the view knows its picture has no light yet, and goes on drawing
        gpu.hold();
        while (!v.first_picture_comes() && deadline.open()) frame();
        bool comes = true;
        for (int i = 0; i < 2; ++i) { frame(); comes = comes && v.first_picture_comes() && v.stale(); }
        JAGE_CHECK(comes && gpu.waits == 0);
        gpu.release();
        const std::vector<std::uint8_t> white = rest();
        JAGE_CHECK(!v.first_picture_comes());
        // a colour dragged over three steps, and a client's picture asked for after the last
        gpu.hold();
        for (int i = 1; i <= 3; ++i) { light(3, 0.3 * i, 0); frame(); }
        const std::shared_ptr<jage::renderer::ViewPicture> asked = look();
        for (int i = 0; i < 2; ++i) { frame(); comes = comes && v.stale() && !v.first_picture_comes() && !asked->ended && v.renderer()->environment_shown() != v.renderer()->environment_change(); }
        JAGE_CHECK(comes && gpu.waits == 0);
        gpu.release();
        const std::vector<std::uint8_t> red = rest();
        const std::shared_ptr<jage::renderer::ViewPicture> later = look();
        while (!(asked->ended && later->ended) && deadline.open()) frame();
        asked->encode();
        later->encode();
        JAGE_CHECK(asked->error.empty() && later->error.empty() && apart(asked->rgba, later->rgba) == 0);
        // a picture taken as a whole holds the edit before it, a bake in flight or not
        std::vector<std::uint8_t> back, again;
        light(1, 1, 1);
        JAGE_CHECK(v.read_display(back, error));
        light(0, 0, 5);
        frame();
        light(3, 0.9, 0);
        JAGE_CHECK(v.read_display(again, error));
        std::printf("    %zu bytes apart between the two lights; %zu and %zu for a picture taken as a whole\n", apart(white, red), apart(white, back), apart(red, again));
        JAGE_CHECK(apart(white, red) > 1000 && apart(white, back) == 0 && apart(red, again) == 0);
        (void)rest();
        ed::release_scene_view(s);
        s.shutdown();
    }
    gpu.wait_idle();
    p::set_batch_mode(batch);
}

JAGE_TEST(world, both_ambient_cards_apply_trilight_as_one_undoable_command) {
    const jage::test::TempDir tmp("editor-local-ambient", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Ambient", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Box")}})).ok);
    const auto id = s.primary();
    const auto component = [&](const char* type) { return s.active()->doc->find(id)->components.at(type); };
    for (const char* type : {"AmbientVolume", "RendererAmbient"}) {
        const auto initial = json(R"({"above":[1,0,0,1],"sides":[0,1,0,1],"below":[0,0,1,1],"c4":[1,2,3]})");
        JAGE_CHECK(s.run("component.add", obj({{"type", j::Value(type)}, {"value", initial}})).ok);
        const auto before = component(type);
        bool applied = false;
        for (const auto& action : ed::inspector_action_registry.all()) {
            if (action.component != type || action.command != "ambient.trilight") continue;
            j::Value args;
            JAGE_CHECK(action.params(s, id.str(), before, args));
            applied = s.run(action.command, args).ok;
        }
        JAGE_CHECK(applied);
        if (!applied) return;
        const auto value = component(type);
        JAGE_CHECK(std::fabs(value.find("c0")->as_array()[1].as_double() - 2.0 / 3.0) < 1e-6);
        JAGE_CHECK(value.find("c1")->as_array()[2].as_double() < -0.27 && value.find("c4")->as_array()[0].as_double() == 0);
        JAGE_CHECK(value.find("c8")->as_array()[1].as_double() == 0.15625);
        JAGE_CHECK(s.run("edit.undo").ok && j::write(component(type)) == j::write(before));
    }
    JAGE_CHECK(!s.run("ambient.trilight").ok);
    JAGE_CHECK(!s.run("ambient.trilight", json(R"({"component":"AmbientVolume","above":[1,0]})")).ok);
    JAGE_CHECK(!s.run("ambient.trilight", json(R"({"component":"AmbientVolume","sides":[1e38,0,0]})")).ok);
    ed::McpServer mcp(s);
    mcp.take_seat(1);
    auto args = json(R"({"component":"AmbientVolume","above":[1,0,0],"sides":[1,0,0],"below":[1,0,0]})");
    args.set("id", j::Value(id.str()));
    const auto params = obj({{"name", j::Value("ambient.trilight")}, {"arguments", std::move(args)}});
    const auto reply = mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")}, {"params", params}})));
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos);
    const auto changed = component("AmbientVolume");
    JAGE_CHECK(changed.find("c0") && changed.find("c0")->as_array()[0].as_double() == 1);
}

JAGE_TEST(world, the_lighting_command_takes_an_area_by_two_corners_or_the_whole_scene) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-refresh-lighting", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Lighting", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
    ed::scene_view(s).set_size(kW, kH);
    settle(s);
    const ed::CommandResult all = s.run("view.refresh_lighting"), area = s.run("view.refresh_lighting", json(R"({"from":[6,3,5],"to":[0,0,0]})"));
    JAGE_CHECK(all.ok && all.value.find("views")->as_uint() >= 1 && area.ok && ed::scene_view(s).stale());
    JAGE_CHECK(!s.run("view.refresh_lighting", json(R"({"from":[0,0,0]})")).ok && !s.run("view.refresh_lighting", json(R"({"from":[0,0],"to":[1,1,1]})")).ok);
    s.shutdown();
}

JAGE_TEST(world, a_probe_is_captured_by_its_command_and_after_a_move_and_the_inspector_says_when) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-probe-capture", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Probe", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("sphere")}})).ok && !s.run("probe.capture").ok);
    JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("reflection-probe")}})).ok);
    const std::string id = s.primary().str();
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    JAGE_CHECK(ed::reflection_probe_line(s, id) == "Not captured yet");
    settle(s);
    const auto updates = [&] {
        jage::renderer::ReflectionProbeReadback r;
        const sc::LocalId probe = s.primary();
        const std::vector<std::uint64_t> drawn = v.world_entities({&probe, 1});
        JAGE_CHECK(drawn.size() == 1 && v.renderer()->read_reflection_probe(drawn[0], r));
        return r.update_count;
    };
    const auto first = updates();
    const bool changed = s.active()->dirty;
    const ed::CommandResult r = s.run("probe.capture");
    JAGE_CHECK(r.ok && !r.value.find("capturing")->as_bool() && r.value.find("captured_at")->as_string().size() == 19);
    JAGE_CHECK(updates() == first + 1 && s.active()->dirty == changed && ed::reflection_probe_line(s, id).starts_with("Last captured "));
    JAGE_CHECK(s.run("probe.capture", obj({{"capture", j::Value(false)}})).ok && updates() == first + 1);
    settle(s);
    JAGE_CHECK(updates() == first + 1);
    // moved during a drag it keeps its capture, and gets one of its new place when the drag has ended
    s.set_pointer_drag_active(true);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[3.0, 1.0, 0.0]")}})).ok);
    settle(s);
    JAGE_CHECK(updates() == first + 1);
    s.set_pointer_drag_active(false);
    JAGE_CHECK(v.stale());
    settle(s);
    JAGE_CHECK(updates() == first + 2);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("ReflectionProbe")}, {"field", j::Value("type")}, {"value", j::Value("Baked")}})).ok);
    const ed::CommandResult baked = s.run("probe.capture");
    JAGE_CHECK(!baked.ok && baked.error.find("no Realtime probe") != std::string::npos);
    s.shutdown();
}

// Bug: a Realtime probe held the window until the GPU had drawn its capture, and the view could rest before the probe had its light
JAGE_TEST(world, a_new_probe_holds_no_frame_of_the_window_and_the_view_rests_with_its_capture) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("editor-probe-beside", true);
    if (!jage::test::require_graphics_device(native, "editor world rendering")) return;
    const jage::rhi::Device& real = *native;
    HeldGpu gpu(std::move(native), real);
    const jage::test::TempDir tmp("editor-probe-beside", false);
    std::string error, why;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Probe", error));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        WindowLoop app(s);
        JAGE_CHECK(s.in_window() && s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("sphere")}})).ok);
        ed::SceneView& v = ed::scene_view(s);
        v.use_device(&gpu);
        v.set_in_window(true);
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        const auto frame = [&] {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false, false));
            v.step_pictures();
            p::sleep_ns(1'000'000);
        };
        do frame(); while ((!v.shaders_ready() || v.stale()) && deadline.open());
        JAGE_CHECK(!v.stale() && v.renderer()->stats().reflection_probes == 0);
        const auto look = [&] {
            auto picture = std::make_shared<jage::renderer::ViewPicture>();
            picture->width = kW;
            picture->height = kH;
            JAGE_CHECK(v.queue_picture(s.camera, picture, why));
            return picture;
        };
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("reflection-probe")}})).ok);
        const std::shared_ptr<jage::renderer::ViewPicture> asked = look();
        int frames = 0, coming = 0;
        bool early = false;
        do {
            gpu.hold();
            frame();
            gpu.release();
            ++frames;
            coming += v.renderer()->reflection_probes_come() ? 1 : 0;
            early = early || (asked->ended && v.renderer()->reflection_probes_come());
        } while (v.stale() && deadline.open());
        std::printf("    %d frames, the capture under way in %d, %d waits for the GPU\n", frames, coming, gpu.waits.load());
        JAGE_CHECK(!v.stale() && coming > 1 && gpu.waits == 0);
        JAGE_CHECK(v.renderer()->stats().reflection_probes == 1 && !v.renderer()->reflection_probes_come());
        const std::shared_ptr<jage::renderer::ViewPicture> later = look();
        while (!(asked->ended && later->ended) && deadline.open()) frame();
        asked->encode();
        later->encode();
        std::size_t apart = 0;
        for (std::size_t i = 0; i < std::min(asked->rgba.size(), later->rgba.size()); ++i) apart += std::abs(int{asked->rgba[i]} - int{later->rgba[i]}) > 1 ? 1 : 0;
        JAGE_CHECK(!early && asked->error.empty() && later->error.empty() && !asked->rgba.empty() && asked->rgba.size() == later->rgba.size() && apart == 0);
        ed::release_scene_view(s);
        s.shutdown();
    }
    gpu.wait_idle();
    p::set_batch_mode(batch);
}

// Bug: a client's picture waited for ever for a view nobody sees whose frame failed, and no message told why
JAGE_TEST(world, a_failed_frame_of_a_hidden_view_ends_a_clients_picture_with_its_reason_and_says_it_once) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("editor-failed-frame", true);
    if (!jage::test::require_graphics_device(native, "editor world rendering")) return;
    const jage::rhi::Device& real = *native;
    HeldGpu gpu(std::move(native), real);
    const jage::test::TempDir tmp("editor-failed-frame", false);
    std::string error, why;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Failed", error));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    const std::string reason = "the scene view's targets were not created";
    struct Heard {
        const std::string& line;
        std::atomic<int> times{0};
        static void listen(const jage::core::Diagnostic& d, void* user, void*) { if (auto& h = *static_cast<Heard*>(user); d.message == h.line) ++h.times; }
        explicit Heard(const std::string& l) : line(l) { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
        ~Heard() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    };
    {
        ed::Session s;
        s.autosave_enabled = false;
        WindowLoop app(s);
        JAGE_CHECK(s.in_window() && s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
        ed::SceneView& v = ed::scene_view(s);
        v.use_device(&gpu);
        v.set_in_window(true);
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        do {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false, false));
            p::sleep_ns(1'000'000);
        } while ((!v.shaders_ready() || v.stale()) && deadline.open());
        const auto picture = [&] {
            auto asked = std::make_shared<jage::renderer::ViewPicture>();
            asked->width = kW;
            asked->height = kH;
            JAGE_CHECK(v.queue_picture(s.camera, asked, why));
            return asked;
        };
        const Heard heard(reason);
        v.set_visible(false);
        v.set_size(kW + 16, kH);
        gpu.refuses_views = true;
        for (int i = 0; i < 2; ++i) {
            const auto asked = picture();
            v.step_pictures();
            JAGE_CHECK(asked->ended && asked->error == reason && !v.pictures_waiting());
        }
        JAGE_CHECK(heard.times == 1);
        // the view that shows ends them too, and its caller says the reason
        const auto shown = picture();
        v.set_visible(true);
        JAGE_CHECK(!v.render_now(why, false, false) && why == reason && shown->ended && shown->error == reason && heard.times == 1);
        v.set_visible(false);
        gpu.refuses_views = false;
        const auto after = picture();
        while (!after->ended && deadline.open()) { v.step_pictures(); p::sleep_ns(1'000'000); }
        JAGE_CHECK(after->ended && after->error.empty());
        ed::release_scene_view(s);
        s.shutdown();
    }
    gpu.wait_idle();
    p::set_batch_mode(batch);
}

// A world opened while a window's renderer prepares its shaders streams from the renderer's first frame.
JAGE_TEST(world, a_world_opened_before_the_renderer_streams_from_its_first_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-preparing", false);
    (void)make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string error;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    ed::SceneView& v = ed::scene_view(s);
    v.set_in_window(true);
    v.set_size(kW, kH);
    const ed::CommandResult opened = s.run("world.open", obj({{"world", j::Value("world")}}));
    if (!opened.ok) std::printf("    %s\n", opened.error.c_str());
    JAGE_CHECK(opened.ok && opened.value.find("opening") != nullptr && v.streamed() == nullptr && s.run("world.status").value.find("opening") != nullptr);
    // a client's picture before the renderer is there is refused with its reason
    std::string why;
    if (!v.shaders_ready()) JAGE_CHECK(!v.queue_picture(s.camera, std::make_shared<jage::renderer::ViewPicture>(), why) && why.find("shaders") != std::string::npos);
    JAGE_CHECK(v.render_now(error) && v.streamed() != nullptr && world_open(s));
}

// While it holds, no chunk bakes beside the frames: its own jobs have every place the pool gives to background jobs.
class HeldBakes {
public:
    HeldBakes() {
        for (unsigned i = 0; i < jage::jobs::worker_count(); ++i)
            jage::jobs::run({.name = "held-bakes", .subsystem = "test", .fn = [go = go_] { while (!go->load(std::memory_order_acquire)) p::sleep_ns(1'000'000); }, .top_level = true, .background = true, .ahead = true});
    }
    ~HeldBakes() { release(); }
    HeldBakes(const HeldBakes&) = delete;
    HeldBakes& operator=(const HeldBakes&) = delete;
    void release() noexcept { go_->store(true, std::memory_order_release); }

private:
    std::shared_ptr<std::atomic<bool>> go_ = std::make_shared<std::atomic<bool>>(false);
};

// A world whose chunks all have to bake opens in the window on its index alone: they bake beside the frames, the nearest to the camera first.
JAGE_TEST(world_window, a_window_opens_a_world_before_its_chunks_are_baked_and_bakes_the_nearest_first) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-nearest", false);
    (void)make_terrain_world(tmp.path(), nullptr, 24, 4);
    struct Batch { bool before = p::batch_mode(); Batch() { p::set_batch_mode(false); } ~Batch() { p::set_batch_mode(before); } } const window;
    std::vector<std::uint32_t> made;
    for (const bool again : {false, true}) {
        ed::Session s;
        s.autosave_enabled = false;
        s.reopen_world = false;
        std::string error;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
        s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.set_size(kW, kH);
        // over the last chunks along x
        const double x = 23.5 * 64, z = 32;
        s.camera.x = static_cast<float>(x);
        s.camera.z = static_cast<float>(z);
        JAGE_CHECK(v.render_now(error, false));  // the renderer, which is made by background jobs too
        HeldBakes held;
        JAGE_CHECK(s.prepare_world_open("world", obj({{"world", j::Value("world")}, {"x", j::Value(x)}, {"y", j::Value(80.0)}, {"z", j::Value(z)}}), error) && s.world_checking());
        const jage::test::HangDeadline wait(240);
        std::uint32_t at_open = 0;
        bool seen = false;
        const auto done = [&] { return v.streamed() != nullptr && (v.streamed()->pending == nullptr || v.streamed()->pending->left() == 0) && v.streamed()->settled(); };
        while (!done() && wait.open()) {
            s.tick(0.016f);
            if (!seen && v.streamed() != nullptr) { seen = true; at_open = v.streamed()->pending != nullptr ? v.streamed()->pending->left() : 0; held.release(); }
            (void)v.render_now(error, false);
            p::sleep_ns(1'000'000);
        }
        ed::StreamedWorld* w = v.streamed();
        JAGE_CHECK(done());
        if (w == nullptr) return;
        if (again) { JAGE_CHECK(w->pending == nullptr && w->packed_baked == 0 && w->packed_reused == 96); }
        else {
            const bool left = w->pending != nullptr;
            JAGE_CHECK(left && w->packed_baked == 96 && w->packed_reused == 0);
            if (!left) return;
            made = w->pending->made();
            w->pending->wait();
            JAGE_CHECK(made.size() == 96 && s.run("world.status").value.find("left_to_bake")->as_int() == 0);
            // the first quarter baked is the quarter the camera is in, but for what other jobs took at the same time
            std::size_t near = 0;
            for (std::size_t i = 0; i < made.size() / 4; ++i) near += w->index.record(w->index.unit_chunk(made[i])).x >= 12 ? 1u : 0u;
            std::printf("    %u of 96 chunks left as the world opened; %zu of the first 24 baked lie in the camera's half\n", at_open, near);
            JAGE_CHECK(at_open == 96 && near == made.size() / 4);
        }
        s.frame_loop = s.open_world_in_background = false;
        s.shutdown();
    }
}

// The world in the step that hands it over to a view with a renderer, before a frame is drawn; null for a refused one.
ed::StreamedWorld* open_without_a_frame(ed::Session& s, const jage::test::HangDeadline& wait) {
    ed::SceneView& v = ed::scene_view(s);
    const ed::CommandResult asked = s.run("world.open", obj({{"world", j::Value("world")}, {"x", j::Value(32.0)}, {"y", j::Value(80.0)}, {"z", j::Value(32.0)}, {"hold_seconds", j::Value(0.0)}}));
    if (!asked.ok) std::printf("    world.open: %s\n", asked.error.c_str());
    while (asked.ok && v.streamed() == nullptr && (s.world_checking() || s.world_editing() != nullptr) && wait.open()) {
        s.tick(0.016f);
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(v.streamed() != nullptr);
    return v.streamed();
}

// Bug: the bakes of a world that closed held its pack lock, and the same world opened again was refused as if another process packed it.
JAGE_TEST(world_window, a_world_closed_while_its_chunks_bake_opens_again_without_a_refusal) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-again", false);
    (void)make_terrain_world(tmp.path(), nullptr, 24, 4);
    struct Batch { bool before = p::batch_mode(); Batch() { p::set_batch_mode(false); } ~Batch() { p::set_batch_mode(before); } } const window;
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string error;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
    ed::SceneView& v = ed::scene_view(s);
    v.set_in_window(true);
    v.set_size(kW, kH);
    const jage::test::HangDeadline wait(240);
    JAGE_CHECK(v.render_now(error, false));  // the renderer, which is made by background jobs too
    std::optional<HeldBakes> held(std::in_place);
    const ed::StreamedWorld* const first = open_without_a_frame(s, wait);
    JAGE_CHECK(first != nullptr && first->pending != nullptr);
    if (first == nullptr || first->pending == nullptr) return;
    const std::uint32_t left = first->pending->left();
    std::printf("    closed with %u of 96 chunks to bake\n", left);
    JAGE_CHECK(left == 96);
    held.reset();
    JAGE_CHECK(s.run("world.close").ok);
    if (open_without_a_frame(s, wait) != nullptr) JAGE_CHECK(v.render_now(error, false));
    for (const ed::ConsoleEntry& e : s.console())
        if (e.message.find("is not open") != std::string::npos) { std::printf("    %s\n", e.message.c_str()); JAGE_CHECK(false); }
    s.frame_loop = s.open_world_in_background = false;
    s.shutdown();
}

// A project closed while its world bakes: the window goes on, what was baked is there for the next open, and nothing is written after that.
JAGE_TEST(world_window, a_project_closed_while_its_world_bakes_keeps_the_bakes_and_is_left_alone) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-left", false);
    (void)make_terrain_world(tmp.path(), nullptr, 24, 4);
    struct Batch { bool before = p::batch_mode(); Batch() { p::set_batch_mode(false); } ~Batch() { p::set_batch_mode(before); } } const window;
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string error;
    ed::EditorApp app(s, true);
    const jage::test::HangDeadline wait(240);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    std::optional<HeldBakes> held;
    const auto opens = [&](bool hold) {
        s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
        ed::scene_view(s).set_in_window(true);
        ed::scene_view(s).set_size(kW, kH);
        JAGE_CHECK(ed::scene_view(s).render_now(error, false));  // the renderer, which is made by background jobs too
        if (hold) held.emplace();
        return open_without_a_frame(s, wait);
    };
    const auto files = [&] {
        std::map<std::string, std::int64_t> out;
        const std::function<void(const std::string&)> walk = [&](const std::string& at) {
            std::vector<p::FileInfo> entries;
            (void)p::list_directory(at, entries);
            for (const p::FileInfo& e : entries) if (e.directory) walk(p::join(at, e.name)); else out[p::join(at, e.name)] = e.modified_ns;
        };
        walk(tmp.path());
        return out;
    };
    const ed::StreamedWorld* first = opens(true);
    JAGE_CHECK(first != nullptr && first->pending != nullptr);
    if (first == nullptr || first->pending == nullptr) return;
    for (std::uint32_t unit = 0; unit < 4; ++unit) JAGE_CHECK(first->pending->ensure(unit, error));  // four on this thread
    const std::uint32_t left = first->pending->left();
    JAGE_CHECK(left == 92);
    if (left == 0) { std::printf("    all 96 chunks were baked before the project closed: nothing to look at\n"); return; }
    held.reset();
    s.close_project();
    while (s.writes_closed(tmp.path()) && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); }
    const std::map<std::string, std::int64_t> closed = files();
    while (jage::jobs::outstanding() != 0 && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); }
    JAGE_CHECK(wait.open() && files() == closed);
    const bool reopened = app.open_project(tmp.path(), error);
    if (!reopened) std::printf("    the project did not open again: %s\n", error.c_str());
    JAGE_CHECK(reopened);
    if (!reopened) return;
    const ed::StreamedWorld* again = opens(false);
    std::printf("    closed with %u of 96 chunks to bake; %u are kept\n", left, again != nullptr ? again->packed_reused : 0);
    JAGE_CHECK(again != nullptr && again->packed_reused >= 4 && ed::scene_view(s).render_now(error, false));
    s.frame_loop = s.open_world_in_background = false;
    s.shutdown();
}

// A graphics device lost while the view's renderer is still being made: the next device gets a renderer of its own within the following
// frames, the waiting world opens on it, and frames that name the same device again keep both.
JAGE_TEST(world, a_new_device_while_the_renderer_is_made_gets_its_own_renderer_and_the_waiting_world) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-new-device", false);
    (void)make_terrain_world(tmp.path());
    std::unique_ptr<jage::rhi::Device> lost = jage::test::try_create_native_device("editor-lost-device");
    const std::unique_ptr<jage::rhi::Device> fresh = jage::test::try_create_native_device("editor-new-device");
    JAGE_CHECK(lost != nullptr && fresh != nullptr);
    if (lost == nullptr || fresh == nullptr) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error));
    s.frame_loop = s.open_world_in_background = true;
    ed::SceneView& v = ed::scene_view(s);
    v.set_in_window(true);
    v.set_size(kW, kH);
    const auto frame = [&](jage::rhi::Device& device) {
        v.use_device(&device);
        s.tick(0.016f);
        device.begin_frame();
        std::string why;
        if (v.stale() || v.renderer() == nullptr) (void)v.render_in_frame(why);
        device.end_frame();
        p::sleep_ns(1'000'000);
    };
    frame(*lost);
    JAGE_CHECK(v.renderer() == nullptr);
    const bool asked = s.run("world.open", obj({{"world", j::Value("world")}, {"hold_seconds", j::Value(0.0)}})).ok;
    JAGE_CHECK(asked);
    if (!asked) return;
    frame(*lost);
    std::size_t done = 0, total = 0;
    JAGE_CHECK(v.renderer() == nullptr && v.streamed() == nullptr && v.preparing(done, total));
    v.use_device(nullptr);
    lost.reset();
    const jage::test::HangDeadline wait(120);
    int frames = 0;
    for (; v.streamed() == nullptr && frames < 40000 && wait.open(); ++frames) frame(*fresh);
    std::printf("    the world streams on the new device after %d frames\n", frames);
    const jage::renderer::Renderer* const made = v.renderer();
    const ed::StreamedWorld* const stream = v.streamed();
    JAGE_CHECK(made != nullptr && stream != nullptr && world_open(s));
    for (int i = 0; i < 5; ++i) frame(*fresh);
    JAGE_CHECK(v.renderer() == made && v.streamed() == stream);
    s.shutdown();
}

// The window's start with a client beside it: the project's world is checked while a command opens it before the renderer is there. The view takes
// the check's answer, so the world is packed once, the check's own lock refuses nothing, and what the client saved meanwhile is in the world.
JAGE_TEST(world, a_cold_open_before_the_renderer_packs_once_and_takes_the_windows_check) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    for (const bool client : {false, true}) {
        const jage::test::TempDir tmp("editor-world-cold", false);
        (void)make_terrain_world(tmp.path());
        ed::Session s;
        s.autosave_enabled = false;
        s.reopen_world = false;
        std::string error;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
        s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.set_size(kW, kH);
        JAGE_CHECK(s.open_scene("world", error) != nullptr);
        s.set_active("world");
        s.reopen_world = true;
        s.stream_active_world(false);
        JAGE_CHECK(s.world_checking());
        const ed::CommandResult opened = s.run("world.open", obj({{"world", j::Value("world")}}));
        JAGE_CHECK(opened.ok && v.streamed() == nullptr);
        ed::McpServer mcp(s);
        mcp.take_seat(1);
        const jage::test::HangDeadline wait(120);
        std::int64_t longest = 0, at = 0, frames = 0, asked = 0;
        std::size_t failed = 0;
        bool save = client;
        const auto hear = [&](const std::string& line) { if (!line.empty() && line.find("\"isError\":false") == std::string::npos) { ++failed; std::printf("    %.200s\n", line.c_str()); } };
        const auto call = [&](const char* tool, j::Value args) {
            hear(mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(++asked)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}}))));
        };
        while ((v.streamed() == nullptr || s.saving() || save) && wait.open()) {
            const std::int64_t t0 = p::monotonic_ns();
            s.tick(0.016f);
            JAGE_CHECK(v.render_now(error));
            if (client) {
                if (frames == 0) call("entity.create", obj({{"name", j::Value("Early")}}));
                else if (save && v.streamed() != nullptr) { call("world.save", obj({})); save = false; }  // before that no world is open to save
                else call("world.status", obj({}));
                for (const std::string& line : mcp.poll()) hear(line);
            }
            if (const std::int64_t took = p::monotonic_ns() - t0; took > longest) { longest = took; at = frames; }
            ++frames;
            p::sleep_ns(1'000'000);
        }
        ed::StreamedWorld* w = v.streamed();
        JAGE_CHECK(w != nullptr && world_open(s) && failed == 0);
        if (w != nullptr) {
            std::printf("    %s a client: %lld frames until the world streams, longest %.1f ms at frame %lld; %u chunks baked, %u reused, %.0f ms of packing\n", client ? "with" : "without", static_cast<long long>(frames),
                        static_cast<double>(longest) / 1e6, static_cast<long long>(at), w->packed_baked, w->packed_reused, w->pack_seconds * 1e3);
            JAGE_CHECK(w->packed_baked > 0 && w->packed_reused == 0);  // a second pack finds all of them
        }
        for (const ed::ConsoleEntry& e : s.console())
            if (e.message.find("did not open") != std::string::npos || e.message.find("is not open") != std::string::npos) { std::printf("    %s\n", e.message.c_str()); JAGE_CHECK(false); }
        if (client) JAGE_CHECK(s.document("world") != nullptr && s.document("world")->doc->find_name("Early") != nullptr && !s.has_unsaved_changes());
        s.frame_loop = s.open_world_in_background = false;
        s.shutdown();
    }
}

// On a streamed world's terrain End sets a box's base onto the highest ground below it, and a surface snap sets it on the point under the
// pointer, upright or turned along the ground.
JAGE_TEST(world, objects_drop_and_snap_onto_the_terrain_of_a_streamed_world) {
    if (!jage::test::require_native_backend("snapping onto a streamed world's terrain")) return;
    const jage::test::TempDir tmp("editor-world-ground", false);
    std::string cut;
    const std::string renderer = make_terrain_world(tmp.path(), &cut);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    over_terrain(s, 96);
    JAGE_CHECK(s.load_scene("world/001_000", false, error) != nullptr);
    s.set_active("world/001_000");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Crate")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Transform")}, {"value", json(R"({"position": [100.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("MeshRenderer")}, {"value", json(renderer)}})).ok);
    settle(s);
    const sc::LocalId crate = s.primary();
    const auto field = [&](const char* key, std::size_t i) { return static_cast<float>(s.active()->doc->find(crate)->components.at("Transform").find(key)->as_array()[i].as_double()); };
    // samples every 0.5 m, the cells between them taken as flat along x and z
    const auto ground = [](float x, float z) {
        const float u = x / 0.5f, v = z / 0.5f, fu = std::floor(u), fv = std::floor(v);
        const auto h = [&](int i, int k) { return sc::synthetic_terrain_height(static_cast<std::int64_t>(fu) + i, static_cast<std::int64_t>(fv) + k, sc::WorldSpec{}.seed); };
        return (h(0, 0) * (1 - (u - fu)) + h(1, 0) * (u - fu)) * (1 - (v - fv)) + (h(0, 1) * (1 - (u - fu)) + h(1, 1) * (u - fu)) * (v - fv);
    };
    const ed::CommandResult drop = s.run("transform.drop");
    if (!drop.ok) std::printf("    %s\n", drop.error.c_str());
    JAGE_CHECK(drop.ok);
    settle(s);
    float highest = -1e9f;
    for (int i = 0; i < 9; ++i) highest = std::max(highest, ground(100 + 0.48f * static_cast<float>(i % 3 - 1), 32 + 0.48f * static_cast<float>(i / 3 - 1)));
    const float dropped = field("position", 1) - 0.5f - highest;
    std::printf("    dropped onto %.3f m of ground, %.4f m off\n", static_cast<double>(highest), static_cast<double>(dropped));
    JAGE_CHECK(std::fabs(dropped) < 0.03f && field("position", 0) == 100.0f && field("position", 2) == 32.0f);
    // the pointer goes to a point of the ground 6 m on
    const auto drag = [&](float x, float z) {
        const float from[3] = {field("position", 0), field("position", 1), field("position", 2)}, to[3] = {x, ground(x, z), z};
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, from, x0, y0, depth) && ed::world_to_view(s.camera, kWf, kHf, to, x1, y1, depth));
        const ed::CommandResult r = s.run("gizmo.drag", obj({{"handle", j::Value("move-view")}, {"x0", j::Value(static_cast<double>(x0))}, {"y0", j::Value(static_cast<double>(y0))}, {"x", j::Value(static_cast<double>(x1))},
            {"y", j::Value(static_cast<double>(y1))}, {"width", j::Value(static_cast<double>(kWf))}, {"height", j::Value(static_cast<double>(kHf))}}));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok);
        settle(s);
    };
    JAGE_CHECK(s.run("tool.move").ok && s.run("view.snap", obj({{"surface", j::Value(true)}, {"align", j::Value(false)}})).ok);
    drag(104, 36);
    const float upright = field("position", 1) - 0.5f - ground(field("position", 0), field("position", 2));
    std::printf("    upright at %.2f %.2f, its base %.4f m off the ground\n", static_cast<double>(field("position", 0)), static_cast<double>(field("position", 2)), static_cast<double>(upright));
    JAGE_CHECK(std::fabs(upright) < 0.03f && std::fabs(field("position", 0) - 104) < 0.1f && std::fabs(field("position", 2) - 36) < 0.1f && field("rotation", 3) == 1.0f);
    JAGE_CHECK(s.run("view.snap", obj({{"surface", j::Value(true)}, {"align", j::Value(true)}})).ok);
    drag(98, 38);
    // the box's up from its rotation against the ground's normal from the samples around the foot
    const float qx = field("rotation", 0), qy = field("rotation", 1), qz = field("rotation", 2), qw = field("rotation", 3);
    const float up[3] = {2 * (qx * qy - qw * qz), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz + qw * qx)};
    const float foot[3] = {field("position", 0) - 0.5f * up[0], field("position", 1) - 0.5f * up[1], field("position", 2) - 0.5f * up[2]};
    const float gx = (ground(foot[0] + 0.25f, foot[2]) - ground(foot[0] - 0.25f, foot[2])) / 0.5f, gz = (ground(foot[0], foot[2] + 0.25f) - ground(foot[0], foot[2] - 0.25f)) / 0.5f;
    const float along = (up[1] - gx * up[0] - gz * up[2]) / std::sqrt(1 + gx * gx + gz * gz);
    std::printf("    aligned: the foot %.4f m off the ground, its up %.2f degrees off the normal on a slope of %.1f degrees\n", static_cast<double>(foot[1] - ground(foot[0], foot[2])), std::acos(std::min(1.0, static_cast<double>(along))) * 57.2958,
        std::atan(std::hypot(static_cast<double>(gx), static_cast<double>(gz))) * 57.2958);
    JAGE_CHECK(std::fabs(foot[1] - ground(foot[0], foot[2])) < 0.03f && along > 0.99f);
    // a drag sideways past the box's own body, a frame after each move: the edit makes the chunk's entity anew, and the box is never its own ground
    float crest = -1e9f;
    for (int x = 94; x < 108; ++x) for (int z = 30; z < 56; ++z) crest = std::max(crest, ground(static_cast<float>(x), static_cast<float>(z)));
    JAGE_CHECK(s.run("view.snap", obj({{"align", j::Value(false)}})).ok && s.run("view.camera", obj({{"x", j::Value(100.0)}, {"y", j::Value(static_cast<double>(crest) + 12)}, {"z", j::Value(50.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-std::atan2(static_cast<double>(crest) + 12 - static_cast<double>(ground(99, 36)), 14.0))}, {"fov", j::Value(60.0)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(crate.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(99.0), j::Value(static_cast<double>(ground(99, 36)) + 0.5), j::Value(36.0)})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(crate.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")}, {"value", json("[0.0, 0.0, 0.0, 1.0]")}})).ok);
    settle(s);
    const float grip[3] = {field("position", 0), field("position", 1), field("position", 2)};
    float gx0 = 0, gy0 = 0, gdepth = 0, worst = 0;
    JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, grip, gx0, gy0, gdepth));
    for (int i = 1; i <= 16; ++i) {
        const ed::CommandResult r = s.run("gizmo.drag", obj({{"handle", j::Value("move-view")}, {"x0", j::Value(static_cast<double>(gx0))}, {"y0", j::Value(static_cast<double>(gy0))}, {"x", j::Value(static_cast<double>(gx0) + 1.5 * i)},
            {"y", j::Value(static_cast<double>(gy0) + 1.0)}, {"width", j::Value(static_cast<double>(kWf))}, {"height", j::Value(static_cast<double>(kHf))}, {"live", j::Value(true)}}));
        JAGE_CHECK(r.ok);
        settle(s);
        worst = std::max(worst, std::fabs(field("position", 1) - 0.5f - ground(field("position", 0), field("position", 2))));
    }
    std::printf("    sideways past itself: at most %.3f m off the ground in 16 moves\n", static_cast<double>(worst));
    JAGE_CHECK(worst < 0.05f);
    over_terrain(s, 96);
    settle(s);
    // nobody sees a collider, a mesh that only casts a shadow or one its alpha mask cuts away: a drag and a drop go through it
    JAGE_CHECK(s.run("view.snap", obj({{"align", j::Value(false)}})).ok);
    j::Value shadow = json(renderer);
    shadow.as_object().emplace_back("shadow_casting_mode", j::Value("ShadowsOnly"));
    const struct { const char* name; const char* type; j::Value value; } unseen[] = {{"a collider", "Collider", json(R"({"shape": "Box"})")}, {"a shadow caster", "MeshRenderer", shadow}, {"a cut-away mesh", "MeshRenderer", json(cut)}};
    for (const auto& u : unseen) {
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Unseen")}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Transform")}, {"value", json(R"({"position": [100.0, 45.0, 44.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [24.0, 1.0, 24.0]})")}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"type", j::Value(u.type)}, {"value", u.value}})).ok);
        const sc::LocalId over = s.primary();
        s.select({crate}, crate);
        settle(s);
        drag(102.1f, 42.2f);  // off the samples: a ray through one can slip between its triangles
        const float dragged = field("position", 1) - 0.5f - ground(field("position", 0), field("position", 2));
        JAGE_CHECK(s.run("transform.move", obj({{"y", j::Value(60.0)}})).ok);
        settle(s);
        JAGE_CHECK(s.run("transform.drop").ok);
        settle(s);
        const float fell = field("position", 1) - 0.5f - ground(field("position", 0), field("position", 2));
        std::printf("    under %s: dragged %.3f m, dropped %.3f m off the ground\n", u.name, static_cast<double>(dragged), static_cast<double>(fell));
        JAGE_CHECK(std::fabs(dragged) < 0.05f && fell > -0.05f && fell < 1.5f);
        s.select({over}, over);
        JAGE_CHECK(s.run("entity.delete").ok);
        s.select({crate}, crate);
    }
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A frame whose camera moved draws the selection alone into the id pass and none without one; the next standing frame and a pick draw it whole.
// At half scale display and pick keep the view's size; Auto steps down only after frames that stay slow and draws 1:1 once the camera stood.
JAGE_TEST(world, a_moving_scene_view_leaves_the_id_pass_out_and_draws_its_scene_at_the_views_scale) {
    if (!jage::test::require_native_backend("the scene view's id pass and scale")) return;
    const jage::test::TempDir tmp("editor-world-moving", false);
    const std::string renderer = make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    over_terrain(s, 96);
    JAGE_CHECK(s.load_scene("world/001_000", false, error) != nullptr);
    s.set_active("world/001_000");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Crate")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Transform")}, {"value", json(R"({"position": [100.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("MeshRenderer")}, {"value", json(renderer)}})).ok);
    settle(s);
    const sc::LocalId crate = s.primary();
    // the outline's colour as the display pass writes it
    const auto outline = [&](bool render) {
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(v.read_display(rgba, error, render) && rgba.size() == static_cast<std::size_t>(kW) * kH * 4);
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) n += rgba[i] > 245 && rgba[i + 1] > 130 && rgba[i + 1] < 150 && rgba[i + 2] > 16 && rgba[i + 2] < 36 ? 1 : 0;
        return n;
    };
    const auto turn = [&](double yaw) { JAGE_CHECK(s.run("view.camera", obj({{"yaw", j::Value(yaw)}})).ok); };
    const auto hit = [&]() {
        const float w[3] = {100, 60, 32};
        float sx = 0, sy = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, w, sx, sy, depth));
        std::vector<sc::LocalId> hits;
        JAGE_CHECK(v.pick(static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sy), 1, 1, hits, error, false));
        return hits.size() == 1 && hits.front() == crate;
    };
    const std::size_t standing = outline(true);
    std::uint64_t whole = v.stats().id_frames;
    JAGE_CHECK(standing > 0 && whole > 0 && !v.stale());
    turn(0.02);
    JAGE_CHECK(v.render_now(error, false) && v.stats().id_frames == whole && v.stale());
    const std::size_t moving = outline(false);
    std::printf("    outline pixels: %zu standing, %zu in the frame that moved\n", standing, moving);
    JAGE_CHECK(moving > standing / 2);
    JAGE_CHECK(v.render_now(error, false) && v.stats().id_frames == whole + 1 && !v.stale() && outline(false) > standing / 2);
    JAGE_CHECK(s.run("selection.clear").ok);
    settle(s);
    whole = v.stats().id_frames;
    turn(0.04);
    JAGE_CHECK(v.render_now(error, false) && v.stats().id_frames == whole && outline(false) == 0);
    turn(0.06);
    JAGE_CHECK(hit() && v.stats().id_frames > whole);
    // half the sides: the scene's targets shrink, the display and the ids do not
    JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value(50.0)}})).ok);
    settle(s);
    JAGE_CHECK(std::fabs(v.stats().render_scale - 0.5f) < 1e-6f && v.width() == kW && hit());
    JAGE_CHECK(!s.run("view.scale", obj({{"scale", j::Value(60.0)}})).ok);
    JAGE_CHECK(s.save_preferences(error) && s.load_preferences() && s.view_scale == 50);
    // Auto: at most 3840 x 2160 pixels of a larger view, a step lower after kAutoSlowFrames slow frames in a row, back after kAutoFastFrames with room
    v.set_size(4800, 2700);
    const ed::CommandResult fitted = s.run("view.scale", obj({{"scale", j::Value("auto")}}));
    JAGE_CHECK(fitted.ok && fitted.value.find("width")->as_double() == 3840 && fitted.value.find("height")->as_double() == 2160);
    v.set_size(kW, kH);
    settle(s);
    const float fit = v.moving_scale();
    for (std::uint32_t i = 0; i + 1 < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);
    v.auto_scale_frame(20);
    for (std::uint32_t i = 0; i + 1 < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);
    JAGE_CHECK(fit == 1 && v.moving_scale() == fit);
    v.auto_scale_frame(40);
    const float lower = v.moving_scale();
    JAGE_CHECK(std::fabs(lower - fit * ed::kAutoStep) < 1e-4f);
    for (std::uint32_t i = 0; i < ed::kAutoFastFrames * 2; ++i) v.auto_scale_frame(i % 2 == 0 ? 20 : 10);
    JAGE_CHECK(v.moving_scale() == lower);
    // below 1:1 a frame that moves and the frame right after it draw at Auto's scale, and a camera that stood for kSharpAfterNs draws 1:1
    turn(0.08);
    JAGE_CHECK(v.render_now(error, false) && std::fabs(v.stats().render_scale - lower) < 1e-6f);
    JAGE_CHECK(v.render_now(error, false));
    v.auto_scale_frame(20);
    std::this_thread::sleep_for(std::chrono::nanoseconds(ed::kSharpAfterNs + 50'000'000));
    JAGE_CHECK(v.render_now(error, false) && v.stats().render_scale == 1 && !v.stale());
    // an edit moves the picture as the camera does: the frame that shows it is at Auto's scale again
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Second")}})).ok);
    JAGE_CHECK(v.render_now(error, false) && std::fabs(v.stats().render_scale - lower) < 1e-6f);
    turn(0.1);
    JAGE_CHECK(v.render_now(error, false) && std::fabs(v.stats().render_scale - lower) < 1e-6f);
    for (std::uint32_t i = 0; i < ed::kAutoFastFrames; ++i) v.auto_scale_frame(10);
    JAGE_CHECK(std::fabs(v.moving_scale() - fit) < 1e-4f);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Auto scale resets on view.scale or viewport size changes, ignores synchronous settling frames, and tracks moving_ms_ via auto_scale_frame.
JAGE_TEST(world, auto_scale_resets_on_mode_and_size_change_and_ignores_settling_frames) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-autoscale", false);
    const std::string renderer = make_terrain_world(tmp.path());
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    over_terrain(s, 96);
    JAGE_CHECK(s.load_scene("world/001_000", false, error) != nullptr);
    s.set_active("world/001_000");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Crate")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Transform")}, {"value", json(R"({"position": [100.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("MeshRenderer")}, {"value", json(renderer)}})).ok);
    JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value("auto")}})).ok);
    settle(s);
    // Mode switch between fixed scale and Auto resets the Auto step immediately without waiting for a render.
    for (std::uint32_t i = 0; i < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);
    JAGE_CHECK(std::fabs(v.moving_scale() - ed::kAutoStep) < 1e-4f);
    JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value(50.0)}})).ok);
    JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value("auto")}})).ok);
    JAGE_CHECK(v.moving_scale() == 1.0f);
    // Resizing the viewport resets Auto step and slow-frame streak from the previous size.
    for (std::uint32_t i = 0; i < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);
    JAGE_CHECK(std::fabs(v.moving_scale() - ed::kAutoStep) < 1e-4f);
    v.set_size(kW + 16, kH);
    JAGE_CHECK(v.moving_scale() == 1.0f);
    for (std::uint32_t i = 0; i + 1 < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);
    v.set_size(kW, kH);
    for (std::uint32_t i = 0; i + 1 < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);
    JAGE_CHECK(v.moving_scale() == 1.0f);
    // Settling frames (settle=true: captures, picks, startup settle) must neither increment nor clear the interactive Auto slow-frame streak.
    v.set_size(kW + 8, kH);
    v.set_size(kW, kH);
    for (std::uint32_t i = 0; i + 1 < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);
    JAGE_CHECK(v.moving_scale() == 1.0f);
    JAGE_CHECK(s.run("view.camera", obj({{"yaw", j::Value(0.04)}})).ok);
    JAGE_CHECK(v.render_now(error, true));
    JAGE_CHECK(v.moving_scale() == 1.0f);
    v.auto_scale_frame(40);
    const float lower = v.moving_scale();
    JAGE_CHECK(std::fabs(lower - ed::kAutoStep) < 1e-4f);
    // auto_scale_frame updates the resting 1:1 GPU-time bound check cleanly on both fast and slow GPUs.
    JAGE_CHECK(s.run("view.camera", obj({{"yaw", j::Value(0.08)}})).ok);
    JAGE_CHECK(v.render_now(error, false) && std::fabs(v.stats().render_scale - lower) < 1e-6f);
    v.auto_scale_frame(120);
    JAGE_CHECK(!v.resting() && std::fabs(v.frame_scale() - lower) < 1e-6f);
    // Resizing above kAutoScalePixels or passing through a fixed scale must not clear moving_ms_ and admit a 1:1 resting frame on a slow GPU.
    JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value(50.0)}})).ok);
    v.auto_scale_frame(5);
    JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value("auto")}})).ok);
    v.set_size(4096, 2304);
    JAGE_CHECK(v.moving_scale() < 1.0f && !v.resting());
    v.set_size(kW, kH);
    for (std::uint32_t i = 0; i < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(120);
    JAGE_CHECK(!v.resting());
    v.auto_scale_frame(20);
    JAGE_CHECK(v.resting());
    std::this_thread::sleep_for(std::chrono::nanoseconds(ed::kSharpAfterNs + 50'000'000));
    JAGE_CHECK(v.render_now(error, false) && v.stats().render_scale == 1.0f && !v.stale());
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// While armed, the window's thread waits in a world's destructor until another thread is in one: with two chunks to bake, one of
// them is a job thread's.
std::atomic<bool> g_hold_worlds{false}, g_world_elsewhere{false};
std::thread::id g_window_thread;
void hold_world(jage::ecs::World&) {
    if (!g_hold_worlds.load(std::memory_order_acquire)) return;
    if (std::this_thread::get_id() != g_window_thread) { g_world_elsewhere.store(true, std::memory_order_release); return; }
    const jage::test::HangDeadline deadline(10.0);
    while (!g_world_elsewhere.load(std::memory_order_acquire) && deadline.open()) std::this_thread::yield();
}
const bool g_hold_worlds_registered = (jage::ecs::on_world_destroy(&hold_world), true);
}  // namespace

// Bug: one object whose collider names no usable mesh kept the whole world from opening and from playing.
JAGE_TEST(world, a_world_with_a_collider_that_does_not_bake_opens_and_plays_and_names_the_object) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::uint64_t bad = 0;
    const WorldFixture f = make_world("editor-world-bad-collider", [&bad](sc::Document& doc, WorldFixture& w) {
        sc::Entity& e = doc.create("Broken rock", {});
        e.components["Transform"] = json(R"({"position": [100.0, 2.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        e.components["MeshRenderer"] = doc.find(id_of(doc, w.stables[0]))->components.at("MeshRenderer");
        e.components["Collider"] = json(R"({"shape": "Mesh", "mesh": "00000000deadbeef"})");
        bad = e.stable;
    });
    add_camera(f.dir, "[0.0, 0.0, 0.0, 1.0]", "w");
    {
        sc::Document own;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(own.load(p::join(f.dir, "scenes/w"), issues));
        sc::Entity& gate = own.create("Broken gate", {});
        gate.components["Transform"] = json(R"({"position": [100.0, 2.0, 40.0]})");
        gate.components["Collider"] = json(R"({"shape": "Mesh", "mesh": "00000000deadbeef"})");
        JAGE_CHECK(own.save(p::join(f.dir, "scenes/w"), issues));
    }
    std::string error;
    ed::Session s;
    s.install_console_sink();
    const bool opened = s.open_project(f.dir, error) && open_at(s, 64).ok;
    settle(s);
    JAGE_CHECK(opened && world_open(s));
    // the always-loaded set has no bake that names its objects
    JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& c) {
        return c.severity == jage::core::Severity::Error && c.message.find("scene w: object \"Broken gate\"") != std::string::npos && c.message.find("its Collider is left out") != std::string::npos;
    }));
    JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& c) {
        return c.severity == jage::core::Severity::Error && c.message.find("chunk 001_000: object \"Broken rock\"") != std::string::npos && c.message.find("its Collider is left out") != std::string::npos;
    }));
    if (!opened || !world_open(s)) return;
    // a click on the entry selects the object
    s.select({}, {});
    for (const ed::ConsoleEntry& c : s.console())
        if (c.message.find("\"Broken rock\"") != std::string::npos) { JAGE_CHECK(s.run("console.select", obj({{"sequence", j::Value(static_cast<std::int64_t>(c.sequence))}})).ok); break; }
    JAGE_CHECK(s.selection().size() == 1 && s.active()->doc->find(s.selection().front())->stable == bad);
    ed::game_view(s).set_visible(true);
    JAGE_CHECK(s.play(error));
    const jage::test::HangDeadline deadline(50.0);
    const auto there = [&](std::uint64_t id) { return jage::ecs::find_stable(*s.world(), id).valid(); };
    while (s.playing() && !(there(bad) && there(f.stables[2])) && deadline.open()) { s.tick(1.0f / 60.0f); (void)ed::game_view(s).render_now(error); }
    JAGE_CHECK(s.playing() && there(bad) && there(f.stables[2]));
    s.stop();
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// Bug: play's start held the services lock while job threads baked the chunks edited since the last pack, and the worlds of those
// bakes ask for that lock as they end: the editor hung for good. The watch ends a hung run with its reason.
JAGE_TEST(world, play_starts_while_job_threads_bake_the_chunks_edited_before_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-play-bake");
    add_camera(f.dir, "[0.0, 0.0, 0.0, 1.0]", "w");
    std::string error;
    ed::Session s;
    JAGE_CHECK(g_hold_worlds_registered && s.open_project(f.dir, error) && open_at(s, 64).ok);
    settle(s);
    for (const auto& [chunk, stable] : {std::pair{"w/000_000", f.stables[0]}, std::pair{"w/001_000", f.stables[2]}}) {
        select_stable(s, chunk, stable);
        JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(0.5)}, {"z", j::Value(0.0)}})).ok);
    }
    settle(s);
    ed::game_view(s).set_visible(true);
    JAGE_CHECK(s.play(error));
    std::mutex m;
    std::condition_variable ended;
    bool done = false;
    std::thread watch([&] {
        std::unique_lock lock(m);
        if (ended.wait_for(lock, std::chrono::seconds(60), [&] { return done; })) return;
        std::printf("    FAIL play hung for 60 s while job threads baked chunks\n");
        std::fflush(stdout);
        std::_Exit(1);
    });
    g_window_thread = std::this_thread::get_id();
    g_world_elsewhere = false;
    g_hold_worlds = true;
    s.tick(1.0f / 60.0f);
    g_hold_worlds = false;
    JAGE_CHECK(g_world_elsewhere);
    const jage::test::HangDeadline deadline(50.0);
    while (s.playing() && !jage::ecs::find_stable(*s.world(), f.stables[2]).valid() && deadline.open()) { s.tick(1.0f / 60.0f); (void)ed::game_view(s).render_now(error); }
    JAGE_CHECK(s.playing() && jage::ecs::find_stable(*s.world(), f.stables[2]).valid());
    s.stop();
    { const std::lock_guard lock(m); done = true; }
    ended.notify_one();
    watch.join();
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    (void)p::remove_directory(f.dir);
}

// A value kept from Play is a step of the world document the Play ran; the chunk that was edited before is active again, and untouched.
JAGE_TEST(world, a_value_kept_from_play_goes_into_the_world_document) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-keep");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    s.set_active("w");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Sun")}})).ok && s.run("component.add", obj({{"type", j::Value("Light")}, {"value", json(R"({"intensity": 2.0})")}})).ok);
    const sc::LocalId sun = s.primary();
    JAGE_CHECK(s.run("world.save").ok);
    select_stable(s, "w/000_000", f.stables[1]);
    const sc::LocalId box = s.primary();
    const std::size_t steps = s.document("w")->undo->undo_count();
    const auto light = [&] { return s.document("w")->doc->find(sun)->components.at("Light").find("intensity")->as_double(); };
    JAGE_CHECK(s.play(error) && s.play_streamed() == "w");
    const ed::CommandResult chunk = s.run("play.keep", obj({{"id", j::Value(sc::LocalId{40000}.str())}}));
    std::printf("    %s\n", chunk.error.c_str());
    JAGE_CHECK(!chunk.ok && chunk.error.ends_with("in w: objects of a chunk take no edits in Play"));
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(sun.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(700.0)}})).ok);
    JAGE_CHECK(s.run("play.keep", obj({{"id", j::Value(sun.str())}})).ok && light() == 2);
    s.stop();
    JAGE_CHECK(light() == 700 && s.kept_values().values == 1 && s.document("w")->undo->undo_count() == steps + 1);
    JAGE_CHECK(s.active()->name == "w/000_000" && s.primary() == box && !s.active()->dirty && s.document("w")->dirty);
    JAGE_CHECK(s.run("edit.undo").ok && light() == 2);
}

// Play mode streams the open world's chunks before each step, a box placed and not yet saved included, and Stop gives the edited world back.
JAGE_TEST(world, play_mode_streams_the_open_world_and_stop_restores_the_edited_one) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-play", false);
    const std::string renderer = make_terrain_world(tmp.path());
    std::string error;
    add_camera(tmp.path(), "[0.0, 0.0, 0.0, 1.0]");
    ed::Session s;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    over_terrain(s, 96);
    JAGE_CHECK(s.load_scene("world/001_000", false, error) != nullptr);
    s.set_active("world/001_000");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Marker")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Transform")}, {"value", json(R"({"position": [100.0, 20.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("MeshRenderer")}, {"value", json(renderer)}})).ok);
    const std::uint64_t marker = selected_stable(s);
    const sc::LocalId selected = s.primary();
    settle(s);
    JAGE_CHECK(marker != 0 && s.active()->name == "world/001_000" && s.active()->dirty);
    JAGE_CHECK(s.play(error));
    s.tick(1.0f / 60.0f);
    JAGE_CHECK(ed::game_view(s).render_now(error));
    for (int i = 0; i < 60; ++i) s.tick(1.0f / 60.0f);
    JAGE_CHECK(ed::game_view(s).render_now(error));
    JAGE_CHECK(s.playing() && s.world() != nullptr && jage::ecs::find_stable(*s.world(), marker).valid());
    // Bug: the meshes and materials of the played chunks stayed in the Game View's renderer after Stop
    jage::renderer::Renderer* const played = ed::game_view(s).host() != nullptr ? ed::game_view(s).host()->renderer() : nullptr;
    const std::uint64_t box = std::strtoull(json(renderer).find("mesh")->as_string().c_str(), nullptr, 16);
    JAGE_CHECK(played != nullptr && played->streamed_asset(box) && played->asset_bound_now(box));
    s.stop();
    JAGE_CHECK(played != nullptr && !played->streamed_asset(box) && !played->asset_bound_now(box));
    // Bug: the ended stream stayed with its terrain until the next Play
    const std::size_t at_stop = played->meshes().live_count();
    for (const jage::test::HangDeadline ended(30.0); played->meshes().live_count() != 0 && ended.open();) { ed::game_view(s).begin_frame(); p::sleep_ns(5'000'000); }
    std::printf("    meshes of the Game View at Stop %zu, once the stream has ended %zu\n", at_stop, played->meshes().live_count());
    JAGE_CHECK(played->meshes().live_count() == 0);
    JAGE_CHECK(s.active()->name == "world/001_000" && s.primary() == selected && !s.active()->dirty && s.world_editing() != nullptr);
    settle(s);
    JAGE_CHECK(resident(s, "001_000") && every_chunk_has_its_tile(s));
    // the next Play binds them again
    JAGE_CHECK(s.play(error));
    for (int i = 0; i < 2000 && s.playing() && s.play_frames() == 0; ++i) s.tick(1.0f / 60.0f);
    for (int i = 0; i < 60; ++i) s.tick(1.0f / 60.0f);
    JAGE_CHECK(ed::game_view(s).render_now(error));
    JAGE_CHECK(ed::game_view(s).host() != nullptr && ed::game_view(s).host()->renderer()->asset_bound_now(box));
    s.stop();
    JAGE_CHECK(s.run("world.close").ok);
}

namespace {
// the streamed world told for `w`: its name, its folder and whether its ground is in; services.scenes tests the script row
std::string streamed_text(jage::ecs::World& w) {
    const jage::streaming::StreamedWorld at = jage::streaming::streamed_world_of(w);
    return at.change == 0 ? "none" : at.name + " " + at.folder + (at.ground ? ", its ground in" : "");
}
}  // namespace

// In the first step of Play and of Play from here a system reads the open world's name and folder, with the ground in; Stop takes them back.
JAGE_TEST(world, a_play_names_its_streamed_world_in_its_first_step) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-named", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    add_camera(tmp.path(), "[0.0, 0.0, 0.0, 1.0]");
    ed::Session s;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    over_terrain(s, 96);
    settle(s);
    for (const bool from_view : {false, true}) {
        JAGE_CHECK((from_view ? s.run("play.from_view").ok : s.play(error)) && s.playing() && s.simulation() != nullptr);
        if (!s.playing() || s.simulation() == nullptr) return;
        std::string said;
        jage::sim::System asks;
        asks.name = "AsksItsStreamedWorld";
        asks.main = [](jage::ecs::World& w, const jage::sim::Tick&, void* user) { if (auto& to = *static_cast<std::string*>(user); to.empty()) to = streamed_text(w); };
        asks.user = &said;
        JAGE_CHECK(s.simulation()->add(asks) != jage::sim::kNoSystem);
        for (const jage::test::HangDeadline wait(60); s.playing() && said.empty() && wait.open();) s.tick(1.0f / 60.0f);
        std::printf("    the first step of %s: %s\n", from_view ? "Play from here" : "Play", said.c_str());
        JAGE_CHECK(said == "world scenes/world, its ground in");
        s.stop();
        JAGE_CHECK(jage::streaming::joined_streamed_world().name.empty());
    }
    JAGE_CHECK(s.run("world.close").ok);
}

// Bug: an import in Play reached neither view of a streamed world: the edited world takes no frame then, and the game asked the prefabs' streamer alone.
JAGE_TEST(world, an_import_in_play_shows_in_both_views_of_a_streamed_world_before_stop) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-play-import", false);
    const std::string renderer = make_terrain_world(tmp.path());
    {
        // the generated chunks hold colliders alone: a drawn object in the first one
        sc::Document chunk;
        std::vector<sc::Issue> issues;
        const std::string first = p::join(tmp.path(), "scenes/world/chunks/000_000");
        JAGE_CHECK(chunk.load(first, issues));
        sc::Entity& crate = chunk.create("Crate", {});
        crate.components["Transform"] = json(R"({"position": [40.0, 60.0, 40.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        crate.components["MeshRenderer"] = json(renderer);
        JAGE_CHECK(chunk.save(first, issues));
    }
    add_camera(tmp.path(), "[0.0, 0.0, 0.0, 1.0]");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    over_terrain(s, 96);
    settle(s);
    const std::uint64_t material = std::strtoull(json(renderer).find("material")->as_string().c_str(), nullptr, 16);
    const auto red = [&](jage::renderer::Renderer* r) {
        const jage::renderer::GpuMaterial* m = r != nullptr && r->bound_material(material) != 0 ? r->materials().record(r->bound_material(material)) : nullptr;
        return m != nullptr && m->base_color[0] > 0.8f && m->base_color[1] < 0.2f;
    };
    JAGE_CHECK(s.play(error));
    for (int i = 0; i < 2000 && s.playing() && s.play_frames() == 0; ++i) s.tick(1.0f / 60.0f);
    const auto scene = [&] { return red(ed::scene_view(s).renderer()); };
    const auto game = [&] { return ed::game_view(s).host() != nullptr && red(ed::game_view(s).host()->renderer()); };
    JAGE_CHECK(s.playing() && ed::game_view(s).render_now(error) && ed::scene_view(s).render_now(error) && !scene() && !game());
    a::Model model;
    model.meshes = {box()};
    a::MaterialData grey;
    grey.name = "Grey";
    grey.base_color = {0.9f, 0.1f, 0.1f, 1.0f};
    model.materials = {grey};
    JAGE_CHECK(p::write_file(p::join(tmp.path(), "assets/models/box.glb"), a::save_glb(model)));
    int frames = 0;
    for (const jage::test::HangDeadline deadline(120.0); s.playing() && !(scene() && game()) && deadline.open(); ++frames) {
        s.poll_assets();
        s.tick(1.0f / 60.0f);
        JAGE_CHECK(ed::game_view(s).render_now(error) && ed::scene_view(s).render_now(error));
    }
    std::printf("    the changed material after %d frames of Play: Scene view %s, Game view %s\n", frames, scene() ? "drawn" : "missing", game() ? "drawn" : "missing");
    JAGE_CHECK(s.playing() && scene() && game());
    s.stop();
    JAGE_CHECK(s.run("world.close").ok);
}

JAGE_TEST(play_from_view, streamed_play_prepares_the_default_air_before_drawing) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    namespace air = jage::weather;
    const jage::test::TempDir tmp("stream-air", false);
    (void)make_terrain_world(tmp.path());
    add_camera(tmp.path(), "[0.0, 0.0, 0.0, 1.0]");
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    over_terrain(s, 96);
    const auto atmosphere = air::atmosphere_of(air::Sky{}, air::ResolvedWeather{});
    const auto queued = air::tables_prefetched();
    const auto built = air::tables_built_in_frame();
    JAGE_CHECK(s.play(error));
    for (const jage::test::HangDeadline wait; s.playing() && !s.play_frames() && wait.open();) s.tick(1.0f / 60.0f);
    JAGE_CHECK(s.play_frames() && ed::game_view(s).streams());
    if (air::tables_prefetched() != queued) {
        for (const jage::test::HangDeadline wait; !air::ready_tables(atmosphere) && wait.open();) p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(air::ready_tables(atmosphere) != nullptr);
    JAGE_CHECK(ed::game_view(s).render_now(error));
    JAGE_CHECK(air::tables_built_in_frame() == built);
    s.stop();
    s.shutdown();
}

JAGE_TEST(play_from_view, profiler_measures_the_blocking_world_read) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("profile-stream-wait", false);
    const auto model = make_terrain_world(tmp.path());
    std::string error;
    {
        sc::Document chunk;
        std::vector<sc::Issue> problems;
        const auto folder = p::join(tmp.path(), "scenes/world/chunks/005_000");
        JAGE_CHECK(chunk.load(folder, problems));
        auto& prop = chunk.create("Held mesh", {});
        prop.components["Transform"] = json(R"({"position":[352.0,40.0,32.0]})");
        prop.components["MeshRenderer"] = json(model);
        JAGE_CHECK(chunk.save(folder, problems));
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& body = w.create("Player", {});
        const sc::LocalId id = body.id;
        body.components["Transform"] = json(R"({"position": [32.0, 60.0, 64.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        body.components["CharacterMotor"] = json("{}");
        body.components["StreamingSource"] = json(R"({"activate_radius": 1, "load_radius": 1})");
        sc::Entity& eye = w.create("Camera", id);
        eye.components["Transform"] = json(R"({"position": [0.0, 1.6, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        JAGE_CHECK(w.save(p::join(tmp.path(), "scenes/world"), issues));
    }
    ed::Session s;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    over_terrain(s, 352);
    p::ProfileRecorder recorder;
    JAGE_CHECK(recorder.start(tmp.path(), true));
    constexpr auto key = "JAGE_PLAYER_HOLD_STREAM_READS_MS";
    std::string before;
    const bool present = p::get_env(key, before);
    JAGE_CHECK(p::set_env(key, "80"));
    JAGE_CHECK(s.run("play.from_view").ok && s.playing());
    for (const jage::test::HangDeadline wait; s.playing() && !s.play_frames() && wait.open();) s.tick(1.0f / 60.0f);
    JAGE_CHECK(present ? p::set_env(key,before) : p::unset_env(key));
    jage::renderer::StreamedAssets::hold_reads_for(0);
    JAGE_CHECK(s.play_frames() > 0);
    recorder.finish();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    p::Recording capture;
    JAGE_CHECK(p::read_recording(recorder.path(),capture,error));
    std::int64_t held = 0;
    for (const auto& r : capture.rows)
        if (r.kind == jage::core::TraceKind::Step && std::string_view(r.name) == "Wait for the world around the start")
            held += r.end - r.start;
    std::printf("    80 ms read hold, measured %.3f ms\n", static_cast<double>(held) / 1e6);
    JAGE_CHECK(held >= 80'000'000);
    s.stop();
    s.shutdown();
}

namespace {
// Bug: a start far from the world's own one let the character go before the ground under it was loaded.
void far_start(bool window) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-play-from-view", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    {
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& body = w.create("Player", {});
        const sc::LocalId id = body.id;
        body.components["Transform"] = json(R"({"position": [32.0, 60.0, 64.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        body.components["CharacterMotor"] = json("{}");
        body.components["StreamingSource"] = json(R"({"activate_radius": 1, "load_radius": 1})");
        sc::Entity& eye = w.create("Camera", id);
        eye.components["Transform"] = json(R"({"position": [0.0, 1.6, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        JAGE_CHECK(w.save(p::join(tmp.path(), "scenes/world"), issues));
    }
    ed::Session s;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    over_terrain(s, 352);
    s.open_world_in_background = s.frame_loop = window;
    const auto app = [](std::uint32_t what) { return jage::scripting::api().app_get(what); };
    // a window's Play starts beside its frames
    const auto play = [&] {
        bool ok = s.run("play.from_view").ok;
        for (const jage::test::HangDeadline wait(60); ok && !s.playing() && s.play_starting() && wait.open(); std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
            s.tick(1.0f / 60.0f);
            (void)s.start_ready_play();
        }
        ok = ok && s.playing() && s.world() != nullptr;
        JAGE_CHECK(ok);
        return ok;
    };
    if (!play()) return;
    // the ground comes from jobs, and a run without a window loads it before its first tick: a number of ticks says nothing of when
    const auto first_step = [&] {
        int ticks = 0;
        for (const jage::test::HangDeadline wait(60); wait.open() && s.playing() && s.play_frames() == 0; ++ticks) {
            s.tick(1.0f / 60.0f);
            if (window) { (void)ed::game_view(s).render_now(error); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        }
        return ticks;
    };
    const int waited = first_step();
    std::printf("    the first step came with tick %d\n", waited);
    JAGE_CHECK(s.playing() && s.play_frames() == 1 && app(JAGE_APP_START_GROUND) == 1);
    const float ground = static_cast<float>(std::bit_cast<double>(app(JAGE_APP_START_GROUND_Y)));
    const auto cameras = jage::renderer::cameras_in_render_order(*s.world());
    const auto body = cameras.empty() ? jage::ecs::Entity{} : jage::ecs::parent_of(*s.world(), cameras.back().entity);
    JAGE_CHECK(body.valid());
    if (!body.valid()) return;
    const auto feet = s.world()->get_read<sc::LocalToWorld>(body)->position();
    std::printf("    ground at %.2f, feet at %.2f %.2f %.2f\n", static_cast<double>(ground), static_cast<double>(feet.x), static_cast<double>(feet.y), static_cast<double>(feet.z));
    JAGE_CHECK(std::fabs(feet.x - 352) < 0.01f && std::fabs(feet.z - 64) < 0.01f && feet.y >= ground - 0.01f && feet.y < ground + 0.3f && ground < 100);
    s.stop();
    if (window) {  // the recording of a start beside the frames: its named steps, the job's and the wait for the ground
        const p::ProfileRecorder& recorder = p::play_recorder();
        for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
        p::Recording capture;
        JAGE_CHECK(!recorder.busy() && p::read_recording(recorder.path(), capture, error) && capture.result == p::RecordingEnd::Cancelled);
        const auto rows = [&](std::string_view area, std::string_view name) {
            return std::count_if(capture.rows.begin(), capture.rows.end(), [&](const jage::core::TracePacket& r) {
                return r.kind == jage::core::TraceKind::Step && std::string_view(r.area) == area && (name.empty() || std::string_view(r.name) == name);
            });
        };
        JAGE_CHECK(rows("Play start", {}) > 0 && rows("Streaming", "Check world packages") == 1 && rows("Streaming", "Wait for the world around the start") == 1);
    }

    // the view 39 m under the terrain: up onto it, at the same ground
    JAGE_CHECK(s.run("view.camera", obj({{"y", j::Value(static_cast<double>(ground) - 39)}})).ok);
    if (!play()) return;
    (void)first_step();
    const auto again = jage::renderer::cameras_in_render_order(*s.world());
    const auto walker = again.empty() ? jage::ecs::Entity{} : jage::ecs::parent_of(*s.world(), again.back().entity);
    JAGE_CHECK(walker.valid() && app(JAGE_APP_START_GROUND) == 1);
    if (!walker.valid()) return;
    const float up = s.world()->get_read<sc::LocalToWorld>(walker)->position().y;
    std::printf("    from under the terrain: feet at %.2f\n", static_cast<double>(up));
    JAGE_CHECK(up >= ground - 0.01f && up < ground + 0.3f && s.unmoved_count == 0);

    // a floor that lies on the terrain there: onto it, not into it
    const auto floor = s.world()->create<sc::Transform, jage::physics::Collider>();
    s.world()->get<sc::Transform>(floor)->position = {352, ground + 0.2f, 64};
    s.world()->get<jage::physics::Collider>(floor)->size = {4, 0.4f, 4};
    ed::PlayStart below;
    below.view.x = 352; below.view.y = ground - 39; below.view.z = 64;
    JAGE_CHECK(ed::ground_play_start(*s.world(), below) && std::fabs(static_cast<float>(std::bit_cast<double>(app(JAGE_APP_START_GROUND_Y))) - ground - 0.4f) < 0.01f);
    s.stop();
}
}  // namespace

JAGE_TEST(play_from_view, a_far_start_in_a_streamed_world_stands_on_loaded_ground) { far_start(false); }

JAGE_TEST(play_from_view, a_far_start_in_a_window_stands_on_loaded_ground) { far_start(true); }

// Bug: from world.open's answer "opening" until the world was read world.status named no world, as after a refused open, and one that did
// not open again on a new device was "opening" for good.
JAGE_TEST(world, the_status_names_a_world_on_its_way_in_and_none_that_did_not_open) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-status", false);
    (void)make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error));
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    settle(s);
    const auto opening = [&] {
        const j::Value status = s.run("world.status").value;
        const j::Value* world = status.find("opening");
        return world != nullptr ? std::string(world->as_string()) : std::string();
    };
    JAGE_CHECK(opening().empty() && s.run("viewport.render").value.find("complete")->as_bool());
    s.open_world_in_background = true;
    const ed::CommandResult opened = open_terrain(s);
    JAGE_CHECK(opened.ok && opened.value.find("opening") != nullptr && s.world_editing() == nullptr && opening() == "world");
    JAGE_CHECK(!s.run("viewport.render").value.find("complete")->as_bool());
    const jage::test::HangDeadline wait(120);
    while (!opening().empty() && wait.open()) {
        s.tick(0.016f);
        JAGE_CHECK(v.render_now(error, false));
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(opening().empty() && v.streamed() != nullptr);
    s.open_world_in_background = false;
    settle(s);
    const std::unique_ptr<jage::rhi::Device> other = jage::test::try_create_native_device("editor-world-status-device");
    const std::string folder = p::join(tmp.path(), "scenes/world");
    JAGE_CHECK(other != nullptr && p::rename(folder, folder + ".away"));
    v.use_device(other.get());
    (void)v.render_now(error);
    JAGE_CHECK(v.streamed() == nullptr && s.world_editing() != nullptr && opening().empty());
    JAGE_CHECK(p::rename(folder + ".away", folder) && s.run("world.close").ok);
    s.shutdown();
}

// Bug: a window read the opened world's own document on its thread, every always-loaded object of it.
JAGE_TEST(world, a_windows_open_reads_the_worlds_own_document_with_its_check) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-own");
    {
        std::vector<sc::Issue> issues;
        sc::Document world;
        const std::string dir = p::join(f.dir, "scenes/w");
        JAGE_CHECK(world.load(dir, issues));
        for (int i = 0; i < 40; ++i) world.create("Always " + std::to_string(i), {}).components["Transform"] = json("{}");
        JAGE_CHECK(world.save(dir, issues));
    }
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own) jage::jobs::stop(); } } const pool;
    ed::Session s;
    s.autosave_enabled = s.reopen_world = false;
    s.frame_loop = s.open_world_in_background = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    ed::test::ThreadReads reads = ed::test::thread_reads([&] { JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}})).ok); });
    const jage::test::HangDeadline wait(120);
    while ((v.streamed() == nullptr || v.stale()) && wait.open()) {
        reads += ed::test::thread_reads([&] { s.tick(0.016f); JAGE_CHECK(v.render_now(error, false)); });
        p::sleep_ns(1'000'000);
    }
    std::printf("    %zu documents read on the window's thread\n", reads.documents);
    JAGE_CHECK(v.streamed() != nullptr && s.document("w") != nullptr && s.document("w")->doc->find_name("Always 39") != nullptr && reads.documents == 0);
    s.shutdown();
}

// A project whose boot document is a world opens it streamed, the first time at the world's camera, and the stream outlives a change of
// the view's device, which left an open world without its chunks that world.open refused to open.
JAGE_TEST(world, a_boot_world_opens_streamed_at_its_camera_and_again_on_another_device) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-boot", false);
    (void)make_terrain_world(tmp.path());
    add_camera(tmp.path(), "[0.0, 0.7071068, 0.0, 0.7071068]");  // a quarter turn to the left: it looks along -x
    std::string error, text;
    JAGE_CHECK(p::read_text(p::join(tmp.path(), "project.json"), text));
    j::Value project = json(text);
    for (j::Value& d : project.find("documents")->as_array()) d.set("boot", j::Value(d.find("name")->as_string() == "world"));
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "project.json"), j::write(project)));
    ed::Session s;
    s.autosave_enabled = false;
    {
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
        JAGE_CHECK(world_open(s) && s.world_editing() != nullptr && s.active() != nullptr && s.active()->name == "world");
        std::printf("    camera (%.1f, %.1f, %.1f) yaw %.3f pitch %.3f\n", static_cast<double>(s.camera.x), static_cast<double>(s.camera.y), static_cast<double>(s.camera.z), static_cast<double>(s.camera.yaw), static_cast<double>(s.camera.pitch));
        JAGE_CHECK(s.camera.x == 96.0f && s.camera.y == 60.0f && s.camera.z == 64.0f && std::fabs(s.camera.yaw + 1.5707963f) < 1e-3f && std::fabs(s.camera.pitch) < 1e-3f);
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(kW, kH);
        settle(s);
        JAGE_CHECK(resident(s, "001_000"));
        const std::unique_ptr<jage::rhi::Device> other = jage::test::try_create_native_device("editor-world-other-device");
        JAGE_CHECK(other != nullptr);
        v.use_device(other.get());
        settle(s);
        JAGE_CHECK(world_open(s) && resident(s, "001_000"));
        s.shutdown();
    }
}

// A boot world the window checks in the background opens the second time at the stored camera: the window opened the boot document
// meanwhile, which put the document's camera in place and checked again, so the world opened late and at the origin.
JAGE_TEST(world, a_boot_world_checked_in_the_background_opens_again_at_the_stored_camera) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-boot-check", false);
    (void)make_terrain_world(tmp.path());
    add_camera(tmp.path(), "[0.0, 0.7071068, 0.0, 0.7071068]");
    std::string error, text;
    JAGE_CHECK(p::read_text(p::join(tmp.path(), "project.json"), text));
    j::Value project = json(text);
    for (j::Value& d : project.find("documents")->as_array()) d.set("boot", j::Value(d.find("name")->as_string() == "world"));
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "project.json"), j::write(project)));
    for (int run = 0; run < 3; ++run) {
        ed::Session s;
        s.autosave_enabled = false;
        s.open_world_in_background = true;
        ed::EditorApp app(s, true);
        const bool opened = app.init(error) && app.open_project(tmp.path(), error);
        if (!opened) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(opened);
        // a place asked for while the world is checked is where it opens
        const float x = run < 2 ? 96.0f : 40.0f;
        if (run == 2) JAGE_CHECK(s.world_checking() && s.run("world.open", obj({{"world", j::Value("world")}, {"x", j::Value(40.0)}, {"y", j::Value(60.0)}, {"z", j::Value(64.0)}})).ok);
        const std::int64_t until = p::monotonic_ns() + 60'000'000'000;
        while ((s.world_editing() == nullptr || s.world_checking()) && p::monotonic_ns() < until) { s.tick(0.016f); p::sleep_ns(5'000'000); }
        std::printf("    run %d: open %d, busy %d, camera (%.1f, %.1f, %.1f) yaw %.3f\n", run, s.world_editing() != nullptr ? 1 : 0, s.world_busy ? 1 : 0, static_cast<double>(s.camera.x), static_cast<double>(s.camera.y),
                    static_cast<double>(s.camera.z), static_cast<double>(s.camera.yaw));
        JAGE_CHECK(s.world_editing() != nullptr && !s.world_busy && s.camera.x == x && s.camera.y == 60.0f && s.camera.z == 64.0f && (run == 2 || std::fabs(s.camera.yaw + 1.5707963f) < 1e-3f));
        s.close_project();
        s.shutdown();
    }
}

// The frame after a client's project.open opens the boot world: it is the client's, with its limits, as the open itself.
JAGE_TEST(world, the_boot_world_of_a_project_a_client_opened_is_the_clients) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-world-boot-client", false);
    (void)make_terrain_world(tmp.path());
    std::string error, text;
    JAGE_CHECK(p::read_text(p::join(tmp.path(), "project.json"), text));
    j::Value project = json(text);
    for (j::Value& d : project.find("documents")->as_array()) d.set("boot", j::Value(d.find("name")->as_string() == "world"));
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "project.json"), j::write(project)));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(1280, 800);
    {
        const jage::core::McpCallScope call;
        JAGE_CHECK(s.open_project(tmp.path(), error) && s.world_editing() == nullptr);
    }
    const std::int64_t until = p::monotonic_ns() + 60'000'000'000;
    while (s.world_editing() == nullptr && p::monotonic_ns() < until) JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.world_editing() != nullptr && static_cast<bool>(s.world_editing()->caller) && !jage::core::mcp_call());
    s.close_project();
    s.shutdown();
}

// The right click in a streamed world: the menu is for the object of the loaded chunk under the pointer, and the world's ground takes a new object.
JAGE_TEST(world, the_scene_view_menu_acts_on_objects_of_loaded_chunks) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-menu");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    {
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(f.dir, error) && open_at(s, 32).ok);
        app.set_size(1280, 800);
        JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
        look(s, 32);
        for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
        settle(s);
        const auto click = [&](p::MouseButton button, float x, float y) {
            p::Event e;
            e.x = x; e.y = y; e.button = button;
            for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) { e.type = type; app.handle_event(e); JAGE_CHECK(app.frame(0.016f)); }
            for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
        };
        const auto at = [&](float x, float y, float z) {
            const jage::ui::Rect r = app.main_window().doc->root().find("viewport-canvas")->box().world;
            const float w[3] = {x, y, z};
            float sx = 0, sy = 0, depth = 0;
            JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, w, sx, sy, depth));
            return std::array<float, 2>{r.x + sx, r.y + sy};
        };
        const auto row = [&](const char* name) { return app.main_window().doc->root().find(std::string("menu-item-") + name); };
        const auto press = [&](const char* name) {
            const jage::ui::Element* e = row(name);
            JAGE_CHECK(e != nullptr);
            if (e != nullptr) click(p::MouseButton::Left, e->box().world.x + 20, e->box().world.y + e->box().world.height / 2);
        };
        const jage::ui::Rect canvas = app.main_window().doc->root().find("viewport-canvas")->box().world;
        ed::scene_view(s).set_size(static_cast<std::uint32_t>(canvas.width), static_cast<std::uint32_t>(canvas.height));  // as the panel does when it presents
        settle(s);
        const std::array<float, 2> box_at = at(24, 2, 34), ground = at(32, 0, 40);
        click(p::MouseButton::Right, box_at[0], box_at[1]);
        JAGE_CHECK(app.main_window().doc->menu().is_open() && s.active()->name == "w/000_000" && selected_stable(s) == f.stables[0]);
        const std::size_t count = s.active()->doc->entity_count();
        press("duplicate");
        JAGE_CHECK(s.active()->doc->entity_count() == count + 1 && s.run("edit.undo").ok && s.active()->doc->entity_count() == count);
        settle(s);
        click(p::MouseButton::Right, ground[0], ground[1]);
        press("object.create:cube");
        const sc::Entity* cube = s.active()->doc->find(s.primary());
        JAGE_CHECK(cube != nullptr && cube->name == "Cube");
        if (cube != nullptr) {
            float w[3];
            ed::entity_position(s, *s.active()->doc, cube->id, w);
            std::printf("    a cube in %s at %.2f %.2f %.2f\n", s.active()->name.c_str(), static_cast<double>(w[0]), static_cast<double>(w[1]), static_cast<double>(w[2]));
            JAGE_CHECK(std::fabs(w[0] - 32) < 0.2f && std::fabs(w[1]) < 0.01f && std::fabs(w[2] - 40) < 0.2f);
        }
        s.shutdown();
    }
}

// Bug: an open world at rest kept the old asset index when its reader had opened the written one after the last frame.
JAGE_TEST(world, an_open_world_at_rest_takes_an_index_written_later) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-index", [](sc::Document&, WorldFixture&) {});
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    {
        WindowLoop loop(s);
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(120.0);
        const auto rest = [&] {
            do { JAGE_CHECK(loop.frame(0.016f) && v.render_now(error, false)); p::sleep_ns(500'000); }
            while ((s.world_editing() == nullptr || !v.shaders_ready() || s.writing_assets() || v.stale()) && deadline.open());
        };
        rest();
        look(s, 32);
        rest();
        JAGE_CHECK(v.streamed() != nullptr);
        constexpr int kWrites = 20;  // the view's own reader and the world's open it at the same time: one alone may hide the other
        int left = 0;
        for (int i = 0; i < kWrites && v.streamed() != nullptr; ++i) {
            s.touch("assets");
            v.redraw();
            rest();
            left += v.streamed()->assets->index_under_way() ? 1 : 0;
        }
        std::printf("    %d indices written at rest, %d not taken\n", kWrites, left);
        JAGE_CHECK(left == 0 && deadline.open());
        s.shutdown();
    }
}

// Bug: a click into a chunk whose document was closed was noted before it had selected, so a further click there chose the same object again
JAGE_TEST(world, a_further_click_into_a_chunk_that_was_closed_selects_the_object_behind) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::uint64_t near_one = 0;
    const WorldFixture f = make_world("editor-world-behind", [&](sc::Document& doc, WorldFixture& w) {
        sc::Entity& e = doc.create("Near", {});
        e.components = doc.find(id_of(doc, w.stables[0]))->components;
        e.components["Transform"] = json(R"({"position": [28.0, 16.0, 47.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");  // half way from the camera to box 0
        near_one = e.stable;
    });
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = true;
    std::string error;
    {
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(f.dir, error) && open_at(s, 32).ok);
        app.set_size(1280, 800);
        JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
        const jage::test::HangDeadline deadline(120.0);
        while (s.world_editing() == nullptr && deadline.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(1'000'000); }
        look(s, 32);
        for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
        settle(s);
        const jage::ui::Rect canvas = app.main_window().doc->root().find("viewport-canvas")->box().world;
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(static_cast<std::uint32_t>(canvas.width), static_cast<std::uint32_t>(canvas.height));  // as the panel does when it presents
        settle(s);
        JAGE_CHECK(s.load_scene("w/001_000", false, error) != nullptr);
        s.set_active("w/001_000");
        s.select({}, {});
        if (s.document("w/000_000") != nullptr) s.close_scene("w/000_000");
        JAGE_CHECK(s.document("w/000_000") == nullptr);
        const float box_at[3] = {24, 2, 34};
        float x = 0, y = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, canvas.width, canvas.height, box_at, x, y, depth));
        const auto click = [&] {
            p::Event e;
            e.x = canvas.x + x; e.y = canvas.y + y; e.button = p::MouseButton::Left;
            for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) { e.type = type; app.handle_event(e); JAGE_CHECK(app.frame(0.016f)); }
            while (v.pick_waits() && deadline.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(1'000'000); }
            settle(s);
            return selected_stable(s);
        };
        const std::uint64_t first = click();
        JAGE_CHECK(first == near_one && s.active()->name == "w/000_000");
        JAGE_CHECK(click() == f.stables[0]);
        s.shutdown();
    }
}

// Bug: a click into a view that still prepared its shaders waited for them on the window's thread, then hit nothing and dropped the selection
JAGE_TEST(world, a_click_into_a_view_without_a_picture_waits_for_nothing_and_keeps_the_selection) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-early-click");
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = true;
    std::string error;
    {
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(f.dir, error) && s.open_scene("w/000_000", error) != nullptr);
        app.set_size(1280, 800);
        JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
        look(s, 32);
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Held")}})).ok);
        const sc::LocalId held = s.primary();
        for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
        ed::SceneView& v = ed::scene_view(s);
        const jage::ui::Rect canvas = app.main_window().doc->root().find("viewport-canvas")->box().world;
        v.set_size(static_cast<std::uint32_t>(canvas.width), static_cast<std::uint32_t>(canvas.height));  // as the panel does when it presents
        const float box_at[3] = {24, 2, 34};
        float x = 0, y = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, canvas.width, canvas.height, box_at, x, y, depth));
        const auto click = [&] {
            p::Event e;
            e.x = canvas.x + x; e.y = canvas.y + y; e.button = p::MouseButton::Left;
            for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) { e.type = type; app.handle_event(e); }
        };
        click();
        JAGE_CHECK(v.stats().renders == 0);
        JAGE_CHECK(held.valid() && s.selection() == std::vector<sc::LocalId>{held});
        settle(s);
        click();
        JAGE_CHECK(v.stats().renders > 0 && selected_stable(s) == f.stables[0]);
        s.shutdown();
    }
}

// world.open takes over a world document that was opened plainly: its unsaved edit and the undo of it stay.
JAGE_TEST(world, world_open_takes_over_a_plainly_opened_world_and_keeps_its_edits) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-takeover");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("w", error) != nullptr && !world_open(s));
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Kept")}})).ok);
    const std::uint64_t kept = selected_stable(s);
    const ed::CommandResult open = open_at(s, 64);
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok && world_open(s) && s.document("w")->dirty && holds(s, "w", kept));
    // the same world with another ring: the stream starts again, the edit stays
    JAGE_CHECK(open_at(s, 64, 2, 2).ok && world_open(s) && holds(s, "w", kept));
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    JAGE_CHECK(resident(s, "002_000") && resident(s, "003_000"));
    while (holds(s, "w", kept) && s.run("edit.undo").ok) {}
    JAGE_CHECK(!holds(s, "w", kept));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Bug: until its stream had opened, a world's own document gave to another scene and took from it as a plain scene does
JAGE_TEST(world, a_world_not_streamed_yet_neither_gives_to_another_scene_nor_takes_from_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-move-early");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(s.open_scene("w", error) != nullptr && !world_open(s));
    if (s.document("other") == nullptr) JAGE_CHECK(s.open_scene("other", error) != nullptr);
    for (const auto& [from, to] : {std::pair{"w", "other"}, std::pair{"other", "w"}}) {
        s.set_active(from);
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Kept")}})).ok);
        const std::uint64_t kept = selected_stable(s);
        const std::size_t there = s.document(to)->doc->entity_count();
        const ed::CommandResult r = s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(s.primary().str())})}, {"from", j::Value(from)}, {"to", j::Value(to)}}));
        std::printf("    %s to %s: %s\n", from, to, r.ok ? "moved" : r.error.c_str());
        JAGE_CHECK(!r.ok && r.error.find("by position") != std::string::npos && holds(s, from, kept) && s.document(to)->doc->entity_count() == there);
    }
}

// With a streamed world open the Game tab in Edit Mode makes no host and binds nothing of the active chunk document.
JAGE_TEST(world, the_game_tab_binds_no_chunk_document_while_a_streamed_world_is_edited) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-gametab");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok && s.load_scene("w/001_000", false, error) != nullptr);
    s.set_active("w/001_000");
    ed::GameView& g = ed::game_view(s);
    g.set_visible(true);
    const std::int64_t start = p::monotonic_ns();
    JAGE_CHECK(g.present(0.0f, error) && !g.stale());
    std::printf("    the tab's frame took %.2f ms\n", static_cast<double>(p::monotonic_ns() - start) / 1e6);
    JAGE_CHECK(g.host() == nullptr);
    JAGE_CHECK(!g.render_now(error) && error.find("Scene view") != std::string::npos);
    JAGE_CHECK(s.run("world.close").ok);
}

// A picture taken while impostors are still being made shows meshes in their place: the answer counts them and the console says so.
JAGE_TEST(world, a_picture_names_the_impostors_still_being_made) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-impostor-picture", [](sc::Document& doc, WorldFixture& fx) {
        doc.find(id_of(doc, fx.stables[0]))->components["Impostor"] = json(R"({"frames": 4, "frame_size": 32, "screen_fraction": 1.0})");
    });
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = true;
    s.open_world_in_background = true;
    std::string error;
    struct Held { Held() { jage::renderer::ImpostorsBeside::hold(true); } ~Held() { jage::renderer::ImpostorsBeside::hold(false); } } held;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    const auto until = [&](std::size_t left) {
        for (const std::int64_t end = p::monotonic_ns() + 60'000'000'000; p::monotonic_ns() < end; p::sleep_ns(2'000'000)) {
            s.finish_ended_background();  // as the tick does: a picture waits for the index being written and for the shaders
            v.redraw();
            if (!v.render_now(error, false)) return false;
            if (v.impostors_left() == left && v.assets_loading() == 0 && !s.writing_assets() && !v.shader_wait().waiting()) return true;
        }
        return false;
    };
    const auto picture = [&] { return s.run("viewport.render", obj({{"out", j::Value("cache/impostors.png")}})); };
    const auto said = [&] {
        std::int64_t times = 0;  // a line said twice in a row is one entry with a count
        for (const ed::ConsoleEntry& e : s.console()) times += e.message.find("1 impostor is still being made") != std::string::npos ? static_cast<std::int64_t>(e.count) : 0;
        return times;
    };
    JAGE_CHECK(until(1));
    const ed::CommandResult during = picture();
    JAGE_CHECK(during.ok && during.value.find("impostors_left") != nullptr && during.value.find("impostors_left")->as_int() == 1 && said() == 1);
    // Bug: a client's picture, drawn beside the window's frames, said nothing of them.
    ed::McpServer mcp(s);
    mcp.take_seat(1);
    const auto client = [&](int id) {
        std::string answer = mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(id)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value("viewport.render")}, {"arguments", obj({{"width", j::Value(160.0)}, {"height", j::Value(90.0)}, {"out", j::Value("client.png")}})}})}})));
        for (const jage::test::HangDeadline wait(120); answer.empty() && wait.open(); p::sleep_ns(1'000'000)) {
            s.tick(0.016f);
            for (std::string& a : mcp.poll()) answer = std::move(a);
        }
        std::erase_if(answer, [](char c) { return c == '\\' || c == ' ' || c == '\n'; });
        std::printf("    %.400s\n", answer.c_str());
        return answer;
    };
    const std::string beside = client(1);
    JAGE_CHECK(beside.find("\"beside\":true") != std::string::npos && beside.find("\"impostors_left\":1") != std::string::npos && said() == 2);
    jage::renderer::ImpostorsBeside::hold(false);
    JAGE_CHECK(until(0));
    const ed::CommandResult after = picture();
    JAGE_CHECK(after.ok && after.value.find("impostors_left")->as_int() == 0 && said() == 2);
    JAGE_CHECK(client(2).find("\"impostors_left\":0") != std::string::npos && said() == 2);
}

// An impostor of a shader graph that does not prepare is refused: the refusal names the material once, however many entities carry it.
JAGE_TEST(world, impostors_of_an_unreadable_shader_graph_are_refused_once_by_the_materials_name) {
    const jage::test::TempDir tmp("editor-impostor-graph", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.path(), "Graph", error));
    a::Model model;
    model.meshes = {box()};
    model.materials = {a::MaterialData{}};
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/models")) && p::write_file(p::join(tmp.path(), "assets/models/box.glb"), a::save_glb(model)));
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/materials")) &&
               p::write_text(p::join(tmp.path(), "assets/materials/leaf.material.json"), R"({"format": "jage-material", "version": 1, "name": "leaf", "shader": "ShaderGraph", "graph": "graphs/leaf.shadergraph.json"})"));
    a::Database db(tmp.path());
    JAGE_CHECK(db.open());
    db.scan();
    const auto leaf = db.find_path("materials/leaf.material.json");
    JAGE_CHECK(leaf != nullptr);
    if (leaf == nullptr) return;
    sc::Project project;
    sc::Document doc;
    JAGE_CHECK(project.open(tmp.path(), error));
    for (const char* name : {"Tree 1", "Tree 2", "Tree 3"}) {
        sc::Entity& e = doc.create(name, {});
        e.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        e.components["MeshRenderer"] = json("{\"mesh\": \"" + sub_id(db, "mesh:Box") + "\", \"material\": \"" + leaf->id.str() + "\"}");
        e.components["Impostor"] = json("{}");
    }
    std::vector<jage::renderer::ProjectImpostor> made;
    error.clear();
    JAGE_CHECK(!jage::renderer::derive_project_impostors(project, db, doc, jage::renderer::RenderSettings{}, "desktop", made, error));
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(made.empty() && error.find("and 2 more: no impostor, its material materials/leaf.material.json is a shader graph") != std::string::npos && error.find("leaf", error.find("leaf") + 1) == std::string::npos);
}

namespace {
// Scene "main" seen from `z` metres in front of the group at (24, 2, 32), after the poses before it in one view.
std::vector<std::uint8_t> seen_from(const std::string& dir, std::initializer_list<double> poses) {
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
    s.overlays = false;
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    for (const double z : poses) {
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(24.0)}, {"y", j::Value(2.0)}, {"z", j::Value(32.0 + z)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok);
        for (int i = 0; i < 64 && v.stale(); ++i) JAGE_CHECK(v.render_now(error));
    }
    JAGE_CHECK(v.read_display(rgba, error));
    return rgba;
}
}  // namespace

// Bug: an animated cross-fade runs on the frame's time, which stands still in Edit Mode: after the camera moved the view kept drawing the
// level it came from.
JAGE_TEST(world, a_lod_group_with_an_animated_fade_shows_the_level_of_the_editor_cameras_pose) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-lod-pose", [](sc::Document& doc, WorldFixture& fx) {
        // the two boxes of the first cell become the levels of one group: the second half as large, at the first one's place
        sc::Entity& g = doc.create("Group", {});
        const sc::LocalId group = g.id;
        g.components["Transform"] = json(R"({"position": [24.0, 2.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        g.components["LodGroup"] = json(R"({"size": 4.0, "cross_fade": true, "animate_cross_fade": true, "levels": [{"screen_height": 0.2, "fade_width": 0.0}, {"screen_height": 0.001, "fade_width": 0.0}]})");
        for (int k = 0; k < 2; ++k) doc.find(id_of(doc, fx.stables[static_cast<std::size_t>(k)]))->components["LodMember"] = json("{\"group\": \"" + group.str() + "\", \"level\": " + std::to_string(k) + "}");
        doc.find(id_of(doc, fx.stables[1]))->components["Transform"] = json(R"({"position": [24.0, 2.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})");
    });
    const std::vector<std::uint8_t> near = seen_from(f.dir, {8.0}), far = seen_from(f.dir, {30.0});
    JAGE_CHECK(!far.empty() && near != far);
    JAGE_CHECK(seen_from(f.dir, {8.0, 30.0}) == far);
    JAGE_CHECK(seen_from(f.dir, {30.0, 8.0}) == near);
}

namespace {
// The world document of make_world gets a far object for the cell 001_000, whose mesh hangs on a child, and the player's camera.
void add_stand_in(const WorldFixture& f, const std::string& chunk, const std::string& look_of = "001_000", std::size_t look = 2) {
    sc::Document w, cell;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.load(p::join(f.dir, "scenes/w"), issues) && cell.load(p::join(f.dir, "scenes/w/chunks/" + look_of), issues));
    const j::Value renderer = cell.find(id_of(cell, f.stables[look]))->components.at("MeshRenderer");
    sc::Entity& far = w.create("Far", {});
    const sc::LocalId id = far.id;
    far.components["Transform"] = json(R"({"position": [96.0, 12.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    if (!chunk.empty()) far.components["ChunkStandIn"] = json("{\"chunk\": \"" + chunk + "\"}");
    sc::Entity& mesh = w.create("Far mesh", id);
    mesh.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [20.0, 20.0, 20.0]})");
    if (!chunk.empty()) mesh.components["MeshRenderer"] = renderer;
    sc::Entity& cam = w.create("Camera", {});
    cam.components["Transform"] = json(R"({"position": [96.0, 30.0, 90.0], "rotation": [-0.2588190, 0.0, 0.0, 0.9659258], "scale": [1.0, 1.0, 1.0]})");
    cam.components["Camera"] = json("{}");
    JAGE_CHECK(w.save(p::join(f.dir, "scenes/w"), issues));
}
void view_from(ed::Session& s, double x, double yaw) {
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(x)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"yaw", j::Value(yaw)}, {"pitch", j::Value(-0.3)}, {"fov", j::Value(60.0)}})).ok);
}
std::vector<std::uint8_t> shown(ed::Session& s) {
    std::vector<std::uint8_t> rgba;
    std::string error;
    settle(s);
    JAGE_CHECK(ed::scene_view(s).read_display(rgba, error));
    return rgba;
}
}  // namespace

// A far object with ChunkStandIn and its child draw in the Scene view only while the chunk's objects do not, switched in one frame, and Play
// streams it the same way; the document is never written.
JAGE_TEST(world, a_stand_in_draws_only_while_its_chunk_does_not_in_the_scene_view_and_in_play) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture with = make_world("editor-stand-in"), without = make_world("editor-stand-in-none");
    add_stand_in(with, "001_000");
    add_stand_in(without, "");
    std::vector<std::uint8_t> pictures[2][3];
    for (int k = 0; k < 2; ++k) {
        const WorldFixture& f = k == 0 ? with : without;
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
        s.overlays = false;
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(kW, kH);
        const std::int64_t count = k == 0 ? 1 : 0;
        view_from(s, 96, 0);
        pictures[k][0] = shown(s);
        JAGE_CHECK(resident(s, "001_000") && status_int(s, "stand_ins") == count && status_int(s, "stand_ins_hidden") == count);
        // past the activate ring and its margin, looking back: the far object alone
        view_from(s, 296, -1.5707963);
        bool together = true;
        for (int i = 0; i < 400 && v.stale(); ++i) { JAGE_CHECK(v.render_now(error)); together = together && (k != 0 || (status_int(s, "stand_ins_hidden") == 1) == resident(s, "001_000")); }
        pictures[k][1] = shown(s);
        JAGE_CHECK(together && !resident(s, "001_000") && status_int(s, "stand_ins_hidden") == 0);
        view_from(s, 96, 0);
        for (int i = 0; i < 400 && v.stale(); ++i) { JAGE_CHECK(v.render_now(error)); together = together && (k != 0 || (status_int(s, "stand_ins_hidden") == 1) == resident(s, "001_000")); }
        JAGE_CHECK(together && shown(s) == pictures[k][0]);
        JAGE_CHECK(!s.document("w")->dirty);
        ed::game_view(s).set_visible(true);
        JAGE_CHECK(s.play(error));
        for (int i = 0; i < 60; ++i) s.tick(1.0f / 60.0f);
        JAGE_CHECK(ed::game_view(s).render_now(error, &pictures[k][2]));
        s.stop();
    }
    JAGE_CHECK(pictures[0][0] == pictures[1][0] && pictures[0][1] != pictures[1][1]);
    std::size_t differing = 0;
    for (std::size_t i = 0; i < std::min(pictures[0][2].size(), pictures[1][2].size()); ++i) differing += pictures[0][2][i] != pictures[1][2][i] ? 1 : 0;
    std::printf("    in Play %zu of %zu bytes differ, %zu in the other picture\n", differing, pictures[0][2].size(), pictures[1][2].size());
    JAGE_CHECK(!pictures[0][2].empty() && pictures[0][2] == pictures[1][2]);
}

// ---- loading beside the frames ------------------------------------------------------------

namespace {
// make_world with a model, a material and a texture of its own for each cell, whose bytes no cache has seen.
WorldFixture make_textured_world(const std::string& tag) {
    return make_world(tag, [](sc::Document& doc, WorldFixture& f) {
        const auto salt = static_cast<std::uint32_t>(p::monotonic_ns());
        for (int cell = 0; cell < 5; ++cell) {
            const std::string name = "cell" + std::to_string(cell);
            a::Image img;
            img.width = img.height = 128;
            for (std::uint32_t i = 0; i < 128 * 128; ++i) {
                const std::uint32_t v = (i * 2654435761u) ^ (salt + static_cast<std::uint32_t>(cell));
                img.pixels.insert(img.pixels.end(), {static_cast<std::uint8_t>(v >> 24), static_cast<std::uint8_t>(64 + 30 * cell), static_cast<std::uint8_t>(v >> 16), 255});
            }
            JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/" + name + ".png"), a::encode_png(img)));
            a::Model model;
            model.meshes = {box()};
            model.meshes[0].name = name;
            for (a::Vec3& at : model.meshes[0].primitives[0].positions) at.y *= 1.0f + 0.1f * static_cast<float>(cell);  // a shape of its own: nothing derived is shared
            a::MaterialData m;
            m.name = name;
            m.base_color_texture.image = name + ".png";
            model.materials = {m};
            model.images = {name + ".png"};
            JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/" + name + ".glb"), a::save_glb(model)));
        }
        a::Database db(f.dir);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        for (int cell = 0; cell < 5; ++cell) {
            const std::string name = "cell" + std::to_string(cell), mesh = sub_id(db, "mesh:" + name), mat = sub_id(db, "material:" + name);
            JAGE_CHECK(!mesh.empty() && !mat.empty());
            for (int k = 0; k < 2; ++k)
                for (const sc::LocalId id : doc.all())
                    if (sc::Entity* e = doc.find(id); e->stable == f.stables[static_cast<std::size_t>(2 * cell + k)]) e->components["MeshRenderer"] = json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + mat + "\"}");
        }
    });
}

// What the frame loop of the window does with the session and its view, and the longest one.
struct WindowFrames {
    ed::Session& s;
    std::int64_t longest_ns = 0;
    std::uint64_t frames = 0;
    void one() {
        std::string error;
        const std::int64_t t0 = p::monotonic_ns();
        {
            const jage::core::FrameThread here("the test's frame");
            s.tick(1.0f / 60.0f);
            if (s.world_editing() != nullptr) JAGE_CHECK(ed::scene_view(s).render_now(error, false));
        }
        longest_ns = std::max(longest_ns, p::monotonic_ns() - t0);
        ++frames;
    }
};

// Every entity of the streamed world by stable id with its place, and the units that are active.
std::map<std::uint64_t, std::array<float, 3>> placed_rows(ed::Session& s) {
    std::map<std::uint64_t, std::array<float, 3>> out;
    const jage::ecs::World* w = ed::scene_view(s).stream_world();
    if (w == nullptr) return out;
    jage::ecs::Query q(const_cast<jage::ecs::World&>(*w), jage::ecs::QueryDesc{{jage::ecs::type_id<jage::ecs::StableId>(), jage::ecs::type_id<sc::LocalToWorld>()}, {}, {}, {}, true});
    for (jage::ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const auto at = v.get_read<sc::LocalToWorld>()[r].position();
            out[v.get_read<jage::ecs::StableId>()[r].value] = {at.x, at.y, at.z};
        }
    return out;
}
}  // namespace

// With an empty cache and half a second more a derivation, the window opens the world and flies through it without one long frame; what stands
// there in the end is what a command that waits for everything gets.
JAGE_TEST(world, slow_derivations_and_an_empty_cache_hold_no_frame_and_change_nothing_of_the_finished_world) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_textured_world("editor-world-slow");
    constexpr std::int64_t kSlow = 500'000'000, kMost = 100'000'000;
    struct Slow { Slow() { jage::renderer::StreamedAssets::slow_derivations(kSlow); } ~Slow() { jage::renderer::StreamedAssets::slow_derivations(0); } };
    std::map<std::uint64_t, std::array<float, 3>> rows;
    std::vector<std::uint8_t> picture;
    std::string units, error;
    {
        const Slow slow;
        jage::core::reset_frame_load_waits();
        ed::Session s;
        s.autosave_enabled = false;
        s.open_world_in_background = s.frame_loop = true;
        JAGE_CHECK(s.open_project(f.dir, error));
        s.view_look = {};  // the picture of the session without a window below
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(kW, kH);
        s.overlays = false;
        // the renderer's own start, before any world: no loading of a project's content
        JAGE_CHECK(s.open_scene("main", error) != nullptr && v.render_now(error, false));
        WindowFrames w{s};
        const std::int64_t t0 = p::monotonic_ns();
        JAGE_CHECK(open_at(s, 32).ok);
        const std::int64_t opened = p::monotonic_ns() - t0;
        const jage::test::HangDeadline deadline(120.0);
        while (s.world_editing() == nullptr && deadline.open()) w.one();
        // a flight while the first cells are still derived: the camera answers in every frame, late cells come in later frames
        std::uint64_t moved = 0, late = 0;
        for (int i = 0; i <= 60; ++i) {
            const double x = 32.0 + 3.0 * i;
            look(s, x);
            w.one();
            moved += std::fabs(static_cast<double>(s.camera.x) - x) < 0.01 ? 1u : 0u;
            late += status_int(s, "pending") > 0 ? 1u : 0u;
        }
        while (v.stale() && deadline.open()) { w.one(); late += status_int(s, "pending") > 0 ? 1u : 0u; }
        // the way once more, waiting at each step: which cells the margin keeps behind the camera is then the way's and not the clock's
        for (int i = 0; i <= 60; i += 6) { look(s, 32.0 + 3.0 * i); do w.one(); while (v.stale() && deadline.open()); }
        const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
        std::printf("    world.open answered after %.1f ms, %llu frames, longest %.1f ms, camera moved in %llu of 61, late chunks in %llu, loading waits %llu (%s)\n", static_cast<double>(opened) / 1e6,
                    static_cast<unsigned long long>(w.frames), static_cast<double>(w.longest_ns) / 1e6, static_cast<unsigned long long>(moved), static_cast<unsigned long long>(late), static_cast<unsigned long long>(waits.count), waits.longest.c_str());
        JAGE_CHECK(!v.stale() && (!jage::core::timing_asserted() || (opened < kMost && w.longest_ns < kMost)));
        JAGE_CHECK(moved == 61 && late > 0);
        JAGE_CHECK(waits.count == 0);
        rows = placed_rows(s);
        units = j::write(*s.run("world.status").value.find("resident"));
        JAGE_CHECK(v.read_display(picture, error));
        s.shutdown();
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
    s.overlays = false;
    ed::scene_view(s).set_size(kW, kH);
    for (int i = 0; i <= 60; i += 6) { look(s, 32.0 + 3.0 * i); settle(s); }
    std::vector<std::uint8_t> waited;
    JAGE_CHECK(ed::scene_view(s).read_display(waited, error));
    const auto expected = placed_rows(s);
    const std::string expected_units = j::write(*s.run("world.status").value.find("resident"));
    std::printf("    rows %zu and %zu, units %s and %s, pictures %s\n", rows.size(), expected.size(), units.c_str(), expected_units.c_str(), picture == waited ? "equal" : "differ");
    JAGE_CHECK(!expected.empty() && rows == expected && units == expected_units);
    JAGE_CHECK(!waited.empty() && picture == waited);
}

// Bug: a probe of the always-loaded world that woke before its chunk was there kept a picture without the chunk's objects
JAGE_TEST(world, a_probe_is_captured_again_when_the_chunk_around_it_has_come) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-probe-chunk");
    sc::Document w;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.load(p::join(f.dir, "scenes/w"), issues));
    sc::Entity& e = w.create("Probe", {});
    e.components["Transform"] = json(R"({"position": [96.0, 8.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    e.components["ReflectionProbe"] = json(R"({"type": "Realtime", "refresh_mode": "OnAwake", "resolution": 16, "box_size": [40.0, 40.0, 40.0], "far_clip": 30.0})");
    const sc::LocalId id = e.id;
    JAGE_CHECK(w.save(p::join(f.dir, "scenes/w"), issues));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 296).ok);
    s.overlays = false;
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    const std::string document = "w";
    const auto captures = [&] {
        jage::renderer::ReflectionProbeReadback r;
        const std::vector<std::uint64_t> drawn = v.world_entities({&id, 1}, &document);
        JAGE_CHECK(drawn.size() == 1 && v.renderer() != nullptr && v.renderer()->read_reflection_probe(drawn[0], r));
        return r;
    };
    view_from(s, 296, -1.5707963);
    settle(s);
    const auto alone = captures();
    JAGE_CHECK(!resident(s, "001_000") && alone.has_content && !v.renderer()->reflection_probes_lack());
    view_from(s, 96, 0);
    settle(s);
    const auto together = captures();
    std::printf("    %u captures without the chunk, %u with it\n", unsigned{alone.update_count}, unsigned{together.update_count});
    JAGE_CHECK(resident(s, "001_000") && together.update_count > alone.update_count && together.chain != alone.chain && !v.renderer()->reflection_probes_lack());
    s.shutdown();
}

// While a chunk is late its stand-in draws; in the frame it becomes active the stand-in goes: never both, never neither.
JAGE_TEST(world, a_late_chunk_keeps_its_stand_in_until_the_frame_it_becomes_active) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_textured_world("editor-world-handover");
    add_stand_in(f, "001_000", "004_000", 8);
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = s.frame_loop = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 296, 0, 0).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    WindowFrames w{s};
    const jage::test::HangDeadline deadline(120.0);
    while ((s.world_editing() == nullptr || v.stale()) && deadline.open()) w.one();
    const auto one_of_both = [&] { return (status_int(s, "stand_ins_hidden") == 1) != resident(s, "001_000") ? 0 : 1; };
    JAGE_CHECK(!resident(s, "001_000") && one_of_both() == 1);
    struct Held { Held() { jage::renderer::StreamedAssets::hold_reads(true); } ~Held() { jage::renderer::StreamedAssets::hold_reads(false); } };
    int clean = 0, frames = 0, late = 0;
    {
        const Held held;
        look(s, 96);
        while (late < 30 && deadline.open()) { w.one(); ++frames; clean += one_of_both(); late += status_int(s, "pending") > 0 && !resident(s, "001_000") ? 1 : 0; }
    }
    while (!resident(s, "001_000") && deadline.open()) { w.one(); ++frames; clean += one_of_both(); }
    for (int i = 0; i < 5; ++i) { w.one(); ++frames; clean += one_of_both(); }
    std::printf("    %d frames, one of both in %d, late in %d, %lld chunks activated late\n", frames, clean, late, static_cast<long long>(status_int(s, "late")));
    JAGE_CHECK(late > 0 && clean == frames && resident(s, "001_000"));
    s.shutdown();
}

namespace {
// The terrain world with `each` boxes a chunk, every box with a model, a material and a noise texture of `side` texels of its own; `spare` is
// one more box, its renderer and its collider, that no chunk places.
bool make_heavy_world(const std::string& dir, int each, std::uint32_t side, std::array<std::string, 2>& spare) {
    (void)make_terrain_world(dir);
    add_camera(dir, "[-0.5, 0.0, 0.0, 0.8660254]");
    std::vector<p::FileInfo> chunks;
    if (!p::list_directory(p::join(dir, "scenes/world/chunks"), chunks)) return false;
    std::sort(chunks.begin(), chunks.end(), [](const p::FileInfo& x, const p::FileInfo& y) { return x.name < y.name; });
    std::erase_if(chunks, [](const p::FileInfo& f) { return !f.directory; });
    auto noise = static_cast<std::uint32_t>(p::monotonic_ns()) | 1u;
    const int count = each * static_cast<int>(chunks.size());
    for (int i = 0; i <= count; ++i) {
        const std::string name = "heavy" + std::to_string(i);
        a::Image img;
        img.width = img.height = side;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
        for (std::uint8_t& b : img.pixels) { noise ^= noise << 13; noise ^= noise >> 17; noise ^= noise << 5; b = static_cast<std::uint8_t>(noise >> 24); }
        for (std::size_t at = 3; at < img.pixels.size(); at += 4) img.pixels[at] = 255;
        a::Model model;
        model.meshes = {box()};
        model.meshes[0].name = name;
        a::MaterialData m;
        m.name = name;
        m.base_color_texture.image = name + ".png";
        model.materials = {m};
        model.images = {name + ".png"};
        if (!p::write_file(p::join(dir, "assets/models/" + name + ".png"), a::encode_png(img)) || !p::write_file(p::join(dir, "assets/models/" + name + ".glb"), a::save_glb(model))) return false;
    }
    a::Database db(dir);
    if (!db.open()) return false;
    db.scan();
    if (!db.save()) return false;
    const std::string last = "heavy" + std::to_string(count);
    spare = {"{\"mesh\": \"" + sub_id(db, "mesh:" + last) + "\", \"material\": \"" + sub_id(db, "material:" + last) + "\"}",
             "{\"shape\": \"Mesh\", \"mesh\": \"" + sub_id(db, "mesh:" + last) + "\"}"};
    int next = 0;
    for (const p::FileInfo& c : chunks) {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        const std::string path = p::join(dir, "scenes/world/chunks/" + c.name);
        if (!doc.load(path, issues)) return false;
        const int cx = std::atoi(c.name.substr(0, 3).c_str()), cz = std::atoi(c.name.substr(4, 3).c_str());
        for (int k = 0; k < each; ++k, ++next) {
            const std::string name = "heavy" + std::to_string(next);
            sc::Entity& e = doc.create(name, {});
            char at[200];
            std::snprintf(at, sizeof at, R"({"position": [%d.0, 60.0, %d.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})", 64 * cx + 8 + 6 * (k % 8), 64 * cz + 8 + 6 * (k / 8));
            e.components["Transform"] = json(at);
            e.components["MeshRenderer"] = json("{\"mesh\": \"" + sub_id(db, "mesh:" + name) + "\", \"material\": \"" + sub_id(db, "material:" + name) + "\"}");
        }
        if (!doc.save(path, issues)) return false;
    }
    sc::Project project;
    std::string error;
    jage::streaming::BuildResult built;
    return project.open(dir, error) && jage::streaming::build_world_index(project, "world", {}, built, error);
}
int from_environment(const char* name, int otherwise) { const char* v = std::getenv(name); return v != nullptr && *v != 0 ? std::atoi(v) : otherwise; }

void print_play_memory(const std::string& path) {
    p::Recording capture;
    std::string error;
    if (!p::read_recording(path, capture, error)) { std::printf("    Play recording: %s\n", error.c_str()); return; }
    for (const std::string_view name : {"memory.named_heap_bytes", "memory.footprint_bytes", "memory.heap_bytes", "memory.engine_owned_bytes", "memory.committed_bytes", "memory.device_bytes"}) {
        std::size_t count = 0;
        for (const auto& row : capture.rows)
            if (row.kind == jage::core::TraceKind::Counter && row.name == name && !(row.thread & 0x80000000u)) ++count;
        if (count) std::printf("    Play counter %.*s: %zu samples\n", static_cast<int>(name.size()), name.data(), count);
    }
    for (const std::string_view name : {"editor.profile.memory", "editor.profile.areas", "memory.report", "memory.heap", "memory.devices", "player.profile.counters"}) {
        const jage::core::TracePacket* peak = nullptr;
        std::size_t count = 0;
        for (const auto& row : capture.rows) {
            if (row.kind != jage::core::TraceKind::Zone || row.name != name || (row.thread & 0x80000000u)) continue;
            ++count;
            if (!peak || row.end - row.start > peak->end - peak->start) peak = &row;
        }
        if (peak) std::printf("    Play memory %s: %zu samples, longest %.3f ms at %.3f ms on thread %u\n", peak->name, count,
                              static_cast<double>(peak->end - peak->start) / 1e6, static_cast<double>(peak->start) / 1e6, peak->thread);
    }
}
}  // namespace

// The whole editor opens a terrain world of textures no cache has seen, flies through it and plays it: no frame of the main thread is long.
// JAGE_LOADING_BOXES a chunk and JAGE_LOADING_SIDE texels a side make it heavy for a measurement, JAGE_LOADING_MAKE only writes it there.
static jage::test::TimingMeasure opened_flown_and_played_a_world_of_unseen_textures() {
    const jage::test::TempDir tmp("editor-heavy-world", false);
    const int each = from_environment("JAGE_LOADING_BOXES", 2), side = from_environment("JAGE_LOADING_SIDE", 256);
    std::array<std::string, 2> spare;
    if (const char* there = std::getenv("JAGE_LOADING_MAKE"); there != nullptr) { JAGE_CHECK(make_heavy_world(there, each, static_cast<std::uint32_t>(side), spare)); return {true, "written, not opened"}; }
    // JAGE_LOADING_PROJECT: its world JAGE_LOADING_WORLD instead, from JAGE_LOADING_FROM to JAGE_LOADING_TO ("x y z yaw pitch"), no edit
    const char* own = std::getenv("JAGE_LOADING_PROJECT");
    std::array<double, 5> from{96, 120, 64, 0, -1.3}, to{336, 120, 64, 0, -1.3};
    const auto pose = [](const char* name, std::array<double, 5>& out) {
        if (const char* v = std::getenv(name); v != nullptr) (void)std::sscanf(v, "%lf %lf %lf %lf %lf", &out[0], &out[1], &out[2], &out[3], &out[4]);
    };
    pose("JAGE_LOADING_FROM", from);
    pose("JAGE_LOADING_TO", to);
    if (own == nullptr) { const bool made = make_heavy_world(tmp.path(), each, static_cast<std::uint32_t>(side), spare); JAGE_CHECK(made); if (!made) return {}; }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    const bool started = app.init(error);
    JAGE_CHECK(started);
    if (!started) { p::set_batch_mode(batch); return {}; }
    if (app.device() != nullptr) {
        const auto& caps = app.device()->capabilities();
        std::printf("    flight device %s, software %d\n", caps.device_name.c_str(), static_cast<int>(caps.software));
    }
    s.open_world_in_background = s.watch_in_background = true;  // a headless editor walks the project on its frames, a window on a job
    jage::core::reset_frame_load_waits();  // those of the tests before it
    // the first start of an engine version: no shader was compiled before, so one a view builds on its frame is a loading wait with its name
    const std::string shader_cache = jage::shaders::cache_directory();
    struct CacheBack { const std::string& dir; ~CacheBack() { jage::shaders::set_cache_directory(dir); } } cache_back{shader_cache};
    if (own == nullptr) jage::shaders::set_cache_directory(p::join(tmp.path(), "no-shaders"));
    JAGE_CHECK(s.open_project(own != nullptr ? std::string(own) : tmp.path(), error));
    std::int64_t longest = 0, busiest = 0;  // of a frame, and the thread's own work in one: a machine under load takes the thread away
    std::uint64_t frames = 0;
    bool timing_play = false;
    const auto name_zones = [](std::int64_t took) {
        const auto since = jage::core::now() - took - 5'000'000;
        for (const auto taken = jage::core::capture(); const jage::core::Zone& z : taken.zones)
            if (z.start >= since && z.end - z.start > 2'000'000)
                std::printf("      thread %u depth %u %.*s %.1f ms\n", z.thread, static_cast<unsigned>(z.depth), static_cast<int>(z.name.size()), z.name.data(), static_cast<double>(z.end - z.start) / 1e6);
    };
    const auto frame = [&] {
        const bool playing = s.playing();
        const auto cursor = jage::core::thread_zone_cursor();
        const std::int64_t t0 = p::monotonic_ns(), work0 = p::thread_cpu_ns();
        JAGE_CHECK(app.frame(1.0f / 60.0f));
        const auto app_done = p::monotonic_ns();
        const jage::core::FrameThread paint("the editor's paint");
        // an app without windows draws neither view in its frame: what a window's paint does
        std::string view_error;
        if (ed::SceneView& v = ed::scene_view(s); v.shaders_ready() && !s.playing() && v.stale()) JAGE_CHECK(v.render_now(view_error, false));
        const auto scene_done = p::monotonic_ns();
        if (s.playing() && ed::game_view(s).stale()) JAGE_CHECK(ed::game_view(s).render_now(view_error));
        const auto end = p::monotonic_ns();
        const std::int64_t took = end - t0, work = p::thread_cpu_ns() - work0;
        if (took >= 100'000'000) { std::printf("    a frame of %.1f ms\n", static_cast<double>(took) / 1e6); name_zones(took); }
        if (timing_play && (frames == 0 || playing != s.playing() || took > longest || work > busiest)) {
            const auto ms = [](std::int64_t ns) { return static_cast<double>(ns) / 1e6; };
            std::printf("    Play frame %llu (%s) %.2f ms, work %.2f, app %.2f, Scene paint %.2f, Game paint %.2f\n", static_cast<unsigned long long>(frames),
                        playing ? (s.playing() ? "playing" : "left Play") : (s.playing() ? "entered Play" : "starting"),
                        ms(took), ms(work), ms(app_done - t0), ms(scene_done - app_done), ms(end - scene_done));
            std::vector<jage::core::Zone> zones;
            jage::core::thread_zones(cursor, zones);
            for (const auto& z : zones) if (z.end - z.start > 500'000 || z.name.starts_with("memory.") || z.name == "editor.profile.memory")
                std::printf("      depth %u %.*s %.3f ms\n", static_cast<unsigned>(z.depth), static_cast<int>(z.name.size()), z.name.data(), ms(z.end - z.start));
        }
        longest = std::max(longest, took);
        busiest = std::max(busiest, work);
        ++frames;
        p::sleep_ns(2'000'000);
    };
    app.set_size(1280, 720);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
    // the editor's own start is over before the world is asked for
    ed::scene_view(s).set_size(1280, 720);
    ed::scene_view(s).set_in_window(true);
    // Play pressed meanwhile waits in sight, the editor goes on, and Stop, Cancel and Escape each take it back
    const auto toolbar = [&](std::string_view name) { return app.main_window().doc->root().find(name); };
    if (own == nullptr && s.active() == nullptr) JAGE_CHECK(!s.project()->documents().empty() && s.load_scene(s.project()->documents().front().name, false, error) != nullptr);
    for (int way = 0; own == nullptr && way < 3; ++way) {
        frame();
        JAGE_CHECK(s.run("play.start").ok && s.play_ready() && !s.playing());
        if (!s.play_ready()) break;
        JAGE_CHECK(app.frame(0));
        jage::ui::Element* line = toolbar("play-starting");
        JAGE_CHECK(s.play_ready() && line != nullptr && line->text().starts_with("Play starts: preparing the shaders, ") && toolbar("play-toggle")->enabled() && !s.run("play.start").ok);
        if (line != nullptr) std::printf("    %s\n", std::string(line->text()).c_str());
        p::Event escape;
        escape.type = p::EventType::KeyDown;
        escape.key = p::Key::Escape;
        if (way == 0) JAGE_CHECK(s.run("play.stop").ok);
        else if (way == 1) { toolbar("play-starting-cancel")->on_click(*toolbar("play-starting-cancel")); }
        else app.handle_event(escape);
        JAGE_CHECK(!s.play_ready() && s.play_refusal().find("cancelled") != std::string::npos);
        frame();
        JAGE_CHECK(!s.playing() && toolbar("play-starting") == nullptr);
    }
    for (const std::int64_t t0 = p::monotonic_ns(); (frames < 60 || !ed::scene_view(s).shaders_ready()) && p::monotonic_ns() - t0 < 120'000'000'000;) frame();
    { const jage::ui::Rect c = app.main_window().doc->root().find("viewport-canvas")->box().world; ed::scene_view(s).set_size(static_cast<std::uint32_t>(c.width), static_cast<std::uint32_t>(c.height)); }  // as the panel does when it presents
    std::int64_t began = p::monotonic_ns();
    const jage::test::HangDeadline deadline(own != nullptr ? 3600.0 : 300.0);
    bool within = true;
    std::string figures;
    const auto phase = [&](const char* name, std::int64_t since) {
        const jage::core::FrameLoadWaits w = jage::core::frame_load_waits();
        std::printf("    %-5s %6.1f s, %5llu frames, longest %8.1f ms, of work %8.1f ms, loading waits %llu %s\n", name, static_cast<double>(p::monotonic_ns() - since) / 1e9, static_cast<unsigned long long>(frames),
                    static_cast<double>(longest) / 1e6, static_cast<double>(busiest) / 1e6, static_cast<unsigned long long>(w.count), w.longest.c_str());
        for (const std::string& cause : w.causes) std::printf("      waited: %s\n", cause.c_str());
        if (!deadline.open()) std::printf("    not done in time: world %d, view %d\n", s.world_editing() != nullptr ? 1 : 0, ed::scene_view(s).stale() ? 1 : 0);
        (void)std::fflush(stdout);
        JAGE_CHECK(w.count == 0);  // at any machine's pace
        within = within && (longest < 100'000'000 || (busiest < 100'000'000 && longest < 400'000'000));
        char line[96];
        std::snprintf(line, sizeof line, "%s %.1f ms (%.1f of work), ", name, static_cast<double>(longest) / 1e6, static_cast<double>(busiest) / 1e6);
        figures += line;
        longest = busiest = 0;
        frames = 0;
        jage::core::reset_frame_load_waits();
    };
    const auto look_from = [&](double t) {
        const auto at = [&](std::size_t k) { return j::Value(from[k] + (to[k] - from[k]) * t); };
        JAGE_CHECK(s.run("view.camera", obj({{"x", at(0)}, {"y", at(1)}, {"z", at(2)}, {"yaw", at(3)}, {"pitch", at(4)}, {"fov", j::Value(60.0)}})).ok);
    };
    while (ed::scene_view(s).stale() && deadline.open()) frame();
    phase("start", began);  // the editor without a world: its own shaders were compiled beside its frames
    began = p::monotonic_ns();
    const char* named = own != nullptr ? std::getenv("JAGE_LOADING_WORLD") : nullptr;
    JAGE_CHECK((own == nullptr ? open_terrain(s) : s.run("world.open", obj({{"world", j::Value(named != nullptr ? named : "world")}, {"x", j::Value(from[0])}, {"y", j::Value(from[1])}, {"z", j::Value(from[2])}, {"activate", j::Value(3.0)}, {"load", j::Value(4.0)}}))).ok);
    longest = p::monotonic_ns() - began;
    while (s.world_editing() == nullptr && deadline.open()) frame();
    look_from(0);  // the open put the camera at its point, looking its own way
    // what a user does meanwhile, each through the window's own events, and the time until the editor shows it
    std::int64_t slowest = 0;
    std::int64_t clicked = 0, outlined = 0;  // the last click, the ones before hit nothing drawn; the frame that outlined its object
    const auto answer = [&](const char* what, const std::function<void()>& act, const std::function<bool()>& shown) {
        const auto loads = [&] { return status_int(s, "loading") + status_int(s, "pending_assets"); };
        const std::int64_t before = loads(), t0 = p::monotonic_ns();
        act();
        do frame(); while (!shown() && deadline.open());
        const std::int64_t took = p::monotonic_ns() - t0;
        std::printf("    %-22s %8.1f ms, %8.1f ms after world.open, %lld loading\n", what, static_cast<double>(took) / 1e6, static_cast<double>(t0 + took - began) / 1e6, static_cast<long long>(before));
        const std::int64_t heard = (clicked > t0 && outlined > clicked ? outlined : p::monotonic_ns()) - std::max(t0, clicked);
        if (clicked > t0) std::printf("      the click that hit was outlined in %.1f ms and selected in %.1f ms\n", static_cast<double>(heard) / 1e6, static_cast<double>(p::monotonic_ns() - clicked) / 1e6);
        JAGE_CHECK(shown());
        slowest = std::max(slowest, heard);
    };
    const auto find = [&](std::string_view name) { return app.main_window().doc->root().find(name); };
    const auto send = [&](p::EventType type, float x, float y, bool alt = false, p::MouseButton button = p::MouseButton::Left) {
        p::Event e;
        e.type = type;
        e.x = x;
        e.y = y;
        e.button = button;
        e.mods.alt = alt;
        (void)app.handle_event(e);
    };
    const auto middle = [&](const char* name) { const jage::ui::Rect b = find(name)->box().world; return std::array<float, 2>{b.x + b.width / 2, b.y + b.height / 2}; };
    answer("a menu opens", [&] { JAGE_CHECK(app.open_menu("Edit")); }, [&] { return find("menu-item-edit.undo") != nullptr; });
    { const auto c = middle("viewport-canvas"); send(p::EventType::MouseDown, c[0], c[1]); send(p::EventType::MouseUp, c[0], c[1]); frame(); }  // closes it
    const float yaw = s.camera.yaw;
    const ed::Camera seen = s.camera;
    answer("Alt and a drag orbit", [&] { const auto c = middle("viewport-canvas"); send(p::EventType::MouseDown, c[0], c[1], true); send(p::EventType::MouseMove, c[0] + 30, c[1], true); send(p::EventType::MouseMove, c[0] + 60, c[1], true); send(p::EventType::MouseUp, c[0] + 60, c[1], true); },
           [&] { return std::fabs(s.camera.yaw - yaw) > 0.01f; });
    s.camera = seen;
    answer("a letter in a field", [&] {
        const auto c = middle("hierarchy-search");
        send(p::EventType::MouseDown, c[0], c[1]);
        send(p::EventType::MouseUp, c[0], c[1]);
        frame();
        p::Event e;
        e.type = p::EventType::Text;
        e.codepoint = 'H';
        (void)app.handle_event(e);
    }, [&] { return find("hierarchy-search") != nullptr && find("hierarchy-search")->text() == "H"; });
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Made meanwhile")}})).ok);
    const std::uint64_t edits = s.edit_count();
    answer("undo", [&] { p::Event e; e.type = p::EventType::KeyDown; e.key = p::Key::Z; e.mods.super = true; (void)app.run_shortcut(e); }, [&] { return s.edit_count() != edits; });
    while (status_int(s, "activated") < 1 && deadline.open()) frame();
    s.select({});
    std::vector<std::array<float, 2>> points;
    std::vector<std::array<float, 3>> tops;  // of the boxes at the points: the middle of the face that looks up
    const jage::ui::Rect canvas = find("viewport-canvas")->box().world;
    for (int k = 0; own == nullptr && k < 3 * each; ++k) {
        float x = 0, y = 0, d = 0;
        const std::array<float, 3> box{static_cast<float>(64 * (k / each) + 8 + 6 * (k % each)), 60, 72};
        if (!ed::world_to_view(s.camera, canvas.width, canvas.height, box.data(), x, y, d) || x <= 4 || y <= 4 || x >= canvas.width - 4 || y >= canvas.height - 4) continue;
        points.push_back({canvas.x + x, canvas.y + y});
        tops.push_back({box[0], 62, box[2]});
    }
    for (int k = 0; own != nullptr && k < 25; ++k) points.push_back({canvas.x + canvas.width * (0.1f + 0.2f * static_cast<float>(k % 5)), canvas.y + canvas.height * (0.9f - 0.2f * static_cast<float>(k / 5))});
    // the depth of a picture drawn from now on, not its colour: the light still settles while the world loads
    const auto picture_holds = [&](std::size_t point) {
        ed::SceneView& v = ed::scene_view(s);
        const std::array<float, 3>& top = tops[point];
        const jage::schema::Vec3 on_box{top[0], top[1], top[2]};
        const jage::schema::Vec3 before_it{(top[0] + s.camera.x) / 2, (top[1] + s.camera.y) / 2, (top[2] + s.camera.z) / 2};
        do {
            v.want_drawn();
            while (v.drawn_pending() && deadline.open()) { v.redraw(); frame(); v.take_drawn(); }
        } while (!v.sees_past(before_it, 0) && deadline.open());  // that frame had no depth yet
        return !v.sees_past(on_box, 0);
    };
    std::size_t next_point = 0;
    // a click that selected nothing: allowed only where no picture before it held the box
    struct Tried { std::size_t point; bool held; };
    std::vector<Tried> missed;
    Tried tried{};
    const auto click = [&] {
        const std::size_t point = next_point++ % points.size();
        tried = {point, own == nullptr && picture_holds(point)};
        const std::array<float, 2> at = points[point];
        clicked = p::monotonic_ns();
        send(p::EventType::MouseDown, at[0], at[1]);
        send(p::EventType::MouseUp, at[0], at[1]);
    };
    if (!points.empty()) answer("a click selects", click, [&, asked = 0]() mutable {
        if (s.primary().valid()) return true;
        if (ed::scene_view(s).pick_waits()) { if (outlined < clicked) outlined = p::monotonic_ns(); return false; }
        if (++asked % 30 == 0) { missed.push_back(tried); click(); }
        return false;
    });
    if (!points.empty()) {
        // of another chunk than the click's, whose document nobody opened yet
        const auto at = points.back();
        answer("the right button's menu", [&] { send(p::EventType::MouseDown, at[0], at[1], false, p::MouseButton::Right); send(p::EventType::MouseUp, at[0], at[1], false, p::MouseButton::Right); }, [&] { return app.main_window().doc->menu().is_open(); });
        app.main_window().doc->menu().close();
        s.select({});
    }
    std::printf("    %zu clicks on %zu points\n", next_point, points.size());
    JAGE_CHECK(own != nullptr || !points.empty());
    while (ed::scene_view(s).stale() && deadline.open()) frame();
    for (const Tried& m : missed) {
        std::printf("    a click on box %zu selected nothing, a picture before it %s the box\n", m.point, own != nullptr ? "may hold" : m.held ? "held" : "did not hold");
        JAGE_CHECK(!m.held);
    }
    for (std::size_t k = 0; k < tops.size(); ++k) JAGE_CHECK(picture_holds(k));  // everything is in: the question finds each box
    phase("open", began);
    began = p::monotonic_ns();
    for (int i = 0; i < 240; ++i) {
        look_from(i / 240.0);
        frame();
    }
    while (ed::scene_view(s).stale() && deadline.open()) frame();
    phase("fly", began);
    // an object nobody placed before, with a collider, comes into the chunk in view
    if (own == nullptr) {
        began = p::monotonic_ns();
        const auto measure_step = [&](const char* what, bool ok, std::int64_t since) {
            const std::int64_t took = p::monotonic_ns() - since;
            JAGE_CHECK(ok);
            if (took >= 100'000'000) { std::printf("    %s took %.1f ms\n", what, static_cast<double>(took) / 1e6); name_zones(took); }
            longest = std::max(longest, took);
        };
        const auto measure_command = [&](const char* command, j::Value params) { const std::int64_t t0 = p::monotonic_ns(); measure_step(command, s.run(command, params).ok, t0); };
        measure_step("the chunk's scene", s.load_scene("world/001_000", false, error) != nullptr, began);
        s.set_active("world/001_000");
        measure_command("entity.create", obj({{"name", j::Value("Spare")}}));
        measure_command("component.add", obj({{"type", j::Value("Transform")}, {"value", json(R"({"position": [100.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})")}}));
        measure_command("component.add", obj({{"type", j::Value("MeshRenderer")}, {"value", json(spare[0])}}));
        measure_command("component.add", obj({{"type", j::Value("Collider")}, {"value", json(spare[1])}}));
        for (int i = 0; i < 30; ++i) frame();
        while (ed::scene_view(s).stale() && deadline.open()) frame();
        phase("edit", began);
    }
    ed::game_view(s).set_visible(true);
    const auto previous_trace = p::play_recorder().path();
    const auto renders = ed::game_view(s).stats().renders;
    began = p::monotonic_ns();
    JAGE_CHECK(s.run("play.start").ok && (s.playing() || s.play_ready()));
    longest = p::monotonic_ns() - began;
    std::printf("    the press on Play %.1f ms\n", static_cast<double>(longest) / 1e6);
    timing_play = true;
    while (!s.playing() && s.play_ready() && deadline.open()) frame();  // the game view's renderer is made beside the frames
    std::printf("    in play %.1f ms after it\n", static_cast<double>(p::monotonic_ns() - began) / 1e6);
    JAGE_CHECK(s.playing());
    for (int i = 0; i < 240 || p::monotonic_ns() - began < 5'000'000'000; ++i) frame();
    timing_play = false;
    phase("play", began);
    auto& game = ed::game_view(s);
    const bool streamed = s.playing() && s.play_frames() > 0 && game.streams() && game.host()->stream_start().stage == jage::player::StreamStage::Running;
    std::printf("    Play still streaming %d, simulation frames %llu, Game draws %llu, %s\n", int(streamed), static_cast<unsigned long long>(s.play_frames()),
                static_cast<unsigned long long>(game.stats().renders), s.play_refusal().c_str());
    if (own == nullptr) JAGE_CHECK(streamed && game.stats().renders > renders);
    s.stop();
    for (int i = 0; i < 3; ++i) frame();
    phase("stop", p::monotonic_ns());
    // no frame slept for the shader worker, and they come before the loading jobs
    const jage::renderer::Renderer* drew = ed::scene_view(s).renderer();
    JAGE_CHECK(drew != nullptr && drew->threaded_jobs_asked() > 0 && drew->threaded_waits() == 0);
#if defined(__APPLE__)
    JAGE_CHECK(::qos_class_self() == QOS_CLASS_USER_INTERACTIVE);
#endif
    s.shutdown();
    const auto& recorder = p::play_recorder();
    if (!recorder.busy() && recorder.path() != previous_trace) print_play_memory(recorder.path());
    p::set_batch_mode(batch);
    return {within && slowest < 200'000'000, figures + "slowest answer " + std::to_string(slowest / 1'000'000) + " ms"};
}

JAGE_TEST(world, the_editor_opens_flies_and_plays_a_world_of_unseen_textures_without_a_long_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    jage::test::timing_holds("the editor opens, flies through and plays a world of unseen textures",
                             "each frame below 100 ms, or below 400 ms with less than 100 ms of work; each answer below 200 ms",
                             opened_flown_and_played_a_world_of_unseen_textures);
}

JAGE_TEST(world, the_play_profiler_reads_the_heap_beside_the_frames) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("play-memory");
    ed::Session s;
    ed::EditorApp app(s, true);
    std::string error;
    if (!app.init(error)) { JAGE_CHECK(false); return; }
    p::ProfileRecorder recording;
    static std::thread::id owner;
    static std::atomic<bool> entered, on_owner, release, expired;
    owner = std::this_thread::get_id();
    entered = on_owner = release = expired = false;
    if (!recording.start(tmp.path(), true)) { JAGE_CHECK(false); return; }
    auto source = jage::core::exchange_heap_source({[]() noexcept -> std::uint64_t {
        entered = true;
        if (std::this_thread::get_id() == owner) on_owner = true;
        else {
            for (const jage::test::HangDeadline wait(5); !release && wait.open();) p::sleep_ns(1'000'000);
            if (!release) expired = true;
        }
        return std::uint64_t{1} << 40;
    }, "held heap"});
    for (const jage::test::HangDeadline wait(5); !entered && wait.open();) {
        JAGE_CHECK(app.frame(.016f));
        p::sleep_ns(1'000'000);
    }
    // Both another frame and the registration of a device must get through while the heap is held.
    JAGE_CHECK(app.frame(.016f));
    { const jage::core::MemoryDeviceSource device("preview", nullptr, nullptr, nullptr, jage::core::DeviceMemoryModel::None); }
    release = true;
    recording.finish();
    for (const jage::test::HangDeadline wait(10); recording.busy() && wait.open();) p::sleep_ns(1'000'000);
    jage::core::exchange_heap_source(std::move(source));
    p::Recording capture;
    JAGE_CHECK(!recording.busy() && p::read_recording(recording.path(), capture, error));
    const bool saved = std::ranges::any_of(capture.rows, [](const auto& row) {
        return row.kind == jage::core::TraceKind::Memory && std::string_view(row.name) == "Not named yet" && row.value > (std::int64_t{1} << 39);
    });
    std::printf("    heap sampled %d, on editor thread %d, timed out %d, area saved %d\n", int(entered.load()), int(on_owner.load()), int(expired.load()), int(saved));
    JAGE_CHECK(entered && !on_owner && !expired && saved);
    s.shutdown();
}

// Bug: a view at rest kept a picture without the draws whose programs the lazy pipelines' worker made, and a saved picture lacked them
JAGE_TEST(world, what_a_frame_leaves_out_comes_by_itself_and_a_saved_picture_waits_for_it) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-left-out", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Left", error) && p::create_directories(p::join(tmp.child("project"), "assets")));
    std::string sky;
    JAGE_CHECK(p::read_text(p::join(JAGE_REPO_ROOT, "templates/game/assets/materials/default-sky.skybox.json"), sky) && p::write_text(p::join(tmp.child("project"), "assets/sky.skybox.json"), sky));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
        s.picture_options = {};
        s.picture_options.folder = tmp.child("pictures");
        { const auto lock = s.asset_lock(); s.assets()->scan(); }  // the watcher's first pass comes frames later
        s.touch("assets");
        const std::string skybox = s.assets() != nullptr && s.assets()->manifest().find_path("sky.skybox.json") != nullptr ? s.assets()->manifest().find_path("sky.skybox.json")->id.str() : std::string();
        JAGE_CHECK(!skybox.empty() && s.run("object.create", obj({{"kind", j::Value("sphere")}})).ok);
        for (const auto& [field, value] : std::map<std::string, std::string>{{"skybox", skybox}, {"ambient_mode", "Skybox"}, {"reflection_mode", "Skybox"}})
            JAGE_CHECK(s.run("environment.set", obj({{"field", j::Value(field)}, {"value", j::Value(value)}})).ok);
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.use_device(app.device());  // the first frame gives it, and without one the view asks for no shaders
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        std::string why;
        const auto frame = [&] {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false));
            p::sleep_ns(1'000'000);
        };
        while (!v.shaders_ready() && deadline.open()) { JAGE_CHECK(app.frame(1.0f / 60.0f)); p::sleep_ns(1'000'000); }
        // no pass is made from before the view's first frame on, which asks for the sky's bake
        jage::rhi::set_lazy_pipelines_off_frame(*app.device(), true);
        jage::test::MakersHeld held(*app.device());
        // the first frames are held until the stand-ins' programs are made, which a software device takes long for
        do frame(); while ((v.stats().renders == 0 || v.renderer()->threaded_jobs_unfinished() != 0) && deadline.open());
        int rests = 0;
        for (int i = 0; i < 60; ++i) { frame(); rests += v.stale() ? 0 : 1; }
        std::vector<std::uint8_t> without, with;
        JAGE_CHECK(rests == 0 && v.read_display(without, error, false));
        ed::CommandResult shot = s.run("view.screenshot", obj({{"view", j::Value("scene")}}));
        JAGE_CHECK(shot.ok && shot.later != nullptr && shot.value.find("waits") != nullptr);
        const auto answered = [&](ed::CommandResult& r) { return r.later == nullptr || r.later(s, r); };
        for (int i = 0; i < 20; ++i) { frame(); JAGE_CHECK(!answered(shot)); }
        held.release();
        jage::rhi::set_lazy_pipelines_off_frame(*app.device(), false);
        // nobody changes anything: the view draws what it left out by itself
        while (v.stale() && deadline.open()) frame();
        JAGE_CHECK(!v.stale() && v.read_display(with, error, false));
        std::size_t changed = 0;
        for (std::size_t i = 0; i + 3 < std::min(without.size(), with.size()); i += 4) changed += std::abs(int{without[i]} - int{with[i]}) + std::abs(int{without[i + 1]} - int{with[i + 1]}) + std::abs(int{without[i + 2]} - int{with[i + 2]}) > 12 ? 1 : 0;
        const auto picture = [&](ed::CommandResult& r) {
            while (!answered(r) && deadline.open()) frame();
            s.finish_background();
            const ed::ConsoleEntry* note = s.last_said();
            a::Image image;
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(r.ok && note != nullptr && p::read_file(ed::picture_of_note(s, note->sequence), bytes) && a::decode_image_rgba8(bytes, image, error));
            return image.pixels;
        };
        const std::vector<std::uint8_t> waited = picture(shot);
        ed::CommandResult again = s.run("view.screenshot", obj({{"view", j::Value("scene")}}));
        JAGE_CHECK(again.value.find("waits") == nullptr);
        const std::vector<std::uint8_t> rested = picture(again);
        std::size_t apart = waited.size() == rested.size() && !waited.empty() ? 0 : ~std::size_t{0};
        for (std::size_t i = 0; apart != ~std::size_t{0} && i < waited.size(); ++i) apart += std::abs(int{waited[i]} - int{rested[i]}) > 3 ? 1 : 0;
        std::printf("    %d frames at rest without the bake, %zu pixels changed with it, %zu bytes of the picture that waited differ from one at rest\n", rests, changed, apart);
        JAGE_CHECK(changed > 200 && apart == 0);  // the sphere alone takes light from the sky that was baked, and it covers about 530 pixels
        // the window's end, not a hang, when a check failed above
        held.release();
        s.shutdown();
    }
    p::set_batch_mode(batch);
}

// Bug: a client's picture of a view nobody sees waited 20 s for a sky's tables, which only a frame of that view takes over
JAGE_TEST(world, a_clients_picture_of_a_hidden_view_comes_with_the_changed_sky_and_no_time_limit) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-hidden-picture", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Sky", error) && p::create_directories(p::join(tmp.child("project"), "assets")));
    for (const char* turbidity : {"2", "8"}) {
        const std::string sky = std::string("{\"format\": \"jage-material\", \"version\": 1, \"name\": \"Sky\", \"shader\": \"JAGE/PhysicalSky\", \"properties\": {\"turbidity\": ") + turbidity + "}, \"textures\": {}}";
        JAGE_CHECK(p::write_text(p::join(tmp.child("project"), std::string("assets/sky") + turbidity + ".skybox.json"), sky));
    }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
        { const auto lock = s.asset_lock(); s.assets()->scan(); }  // the watcher's first pass comes frames later
        s.touch("assets");
        const auto choose = [&](const std::string& turbidity) {
            const a::ManifestEntry* e = s.assets() != nullptr ? s.assets()->manifest().find_path("sky" + turbidity + ".skybox.json") : nullptr;
            JAGE_CHECK(e != nullptr && s.run("environment.set", obj({{"field", j::Value("skybox")}, {"value", j::Value(e != nullptr ? e->id.str() : std::string())}})).ok);
        };
        for (const char* field : {"ambient_mode", "reflection_mode"}) JAGE_CHECK(s.run("environment.set", obj({{"field", j::Value(field)}, {"value", j::Value("Skybox")}})).ok);
        choose("2");
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        std::string why;
        const auto rest = [&] {
            do {
                JAGE_CHECK(app.frame(1.0f / 60.0f));
                if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false, false));
                p::sleep_ns(1'000'000);
            } while ((!v.shaders_ready() || v.stale()) && deadline.open());
        };
        double seconds = 0;
        const auto picture = [&] {
            const auto asked = std::make_shared<jage::renderer::ViewPicture>();
            asked->width = kW;
            asked->height = kH;
            const std::int64_t from = p::monotonic_ns();
            JAGE_CHECK(v.queue_picture(s.camera, asked, why));
            while (!asked->ended && deadline.open()) { v.step_pictures(); p::sleep_ns(1'000'000); }
            seconds = static_cast<double>(p::monotonic_ns() - from) / 1e9;
            JAGE_CHECK(asked->ended && asked->error.empty());
            asked->encode();
            return asked->rgba;
        };
        rest();
        v.set_visible(false);
        JAGE_CHECK(!v.wanted());
        const std::vector<std::uint8_t> before = picture();
        choose("8");
        const std::vector<std::uint8_t> hidden = picture();
        std::printf("    the picture of a hidden view came %.2f s after its sky changed\n", seconds);
        (void)jage::test::hang_guard("a client's picture of a hidden view after its sky changed, a held one lasting 20 s", seconds, 15, "s");
        v.set_visible(true);
        rest();
        const std::vector<std::uint8_t> shown = picture();
        std::size_t apart = 0;
        for (std::size_t i = 0; i < std::min(hidden.size(), shown.size()); ++i) apart += std::abs(int{hidden[i]} - int{shown[i]}) > 1 ? 1 : 0;
        JAGE_CHECK(!hidden.empty() && hidden.size() == shown.size() && apart == 0 && hidden != before);
        s.shutdown();
    }
    p::set_batch_mode(batch);
}

// Bug: a physical sky's atmosphere was built on the window's thread, at its first picture and at every value a person dragged it over
JAGE_TEST(world, a_changed_physical_sky_builds_beside_the_windows_frames) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-sky-beside", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.child("project"), "Sky", error) && p::create_directories(p::join(tmp.child("project"), "assets")));
    constexpr int kSkies = 12;  // and one for the saved picture
    for (int i = 0; i <= kSkies; ++i) {
        const std::string sky = "{\"format\": \"jage-material\", \"version\": 1, \"name\": \"Sky\", \"shader\": \"JAGE/PhysicalSky\", \"properties\": {\"turbidity\": " + std::to_string(1.5 + 0.6 * i) + "}, \"textures\": {}}";
        JAGE_CHECK(p::write_text(p::join(tmp.child("project"), "assets/sky" + std::to_string(i) + ".skybox.json"), sky));
    }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(tmp.child("project"), error) && s.open_scene("main", error) != nullptr);
        s.picture_options = {};
        s.picture_options.folder = tmp.child("pictures");
        { const auto lock = s.asset_lock(); s.assets()->scan(); }  // the watcher's first pass comes frames later
        s.touch("assets");
        JAGE_CHECK(s.run("object.create", obj({{"kind", j::Value("sphere")}})).ok);
        const auto choose = [&](int i) {
            const a::ManifestEntry* e = s.assets() != nullptr ? s.assets()->manifest().find_path("sky" + std::to_string(i) + ".skybox.json") : nullptr;
            JAGE_CHECK(e != nullptr && s.run("environment.set", obj({{"field", j::Value("skybox")}, {"value", j::Value(e != nullptr ? e->id.str() : std::string())}})).ok);
        };
        for (const char* field : {"ambient_mode", "reflection_mode"}) JAGE_CHECK(s.run("environment.set", obj({{"field", j::Value(field)}, {"value", j::Value("Skybox")}})).ok);
        choose(0);
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.use_device(app.device());  // the first frame gives it, and without one the view asks for no shaders
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        std::int64_t longest = 0;
        const auto frame = [&] {
            const std::int64_t t0 = p::monotonic_ns();
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            std::string why;
            if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false, false));
            longest = std::max(longest, p::monotonic_ns() - t0);
            p::sleep_ns(1'000'000);
        };
        const auto rest = [&] {
            do frame(); while (v.stale() && deadline.open());
            std::vector<std::uint8_t> shown;
            JAGE_CHECK(!v.stale() && v.read_display(shown, error, false));
            return shown;
        };
        const auto apart = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
            if (x.size() != y.size() || x.empty()) return ~std::size_t{0};
            std::size_t n = 0;
            for (std::size_t i = 0; i < x.size(); ++i) n += std::abs(int{x[i]} - int{y[i]}) > 3 ? 1 : 0;
            return n;
        };
        const auto light = [](const std::vector<std::uint8_t>& x) {
            std::uint64_t sum = 0;
            for (std::size_t i = 0; i < x.size(); ++i) sum += (i & 3u) != 3u ? x[i] : 0u;
            return sum;
        };
        while (!v.shaders_ready() && deadline.open()) { JAGE_CHECK(app.frame(1.0f / 60.0f)); p::sleep_ns(1'000'000); }
        const std::uint32_t built = jage::weather::tables_built_in_frame(), waited = jage::weather::tables_waited_in_frame();
        const std::vector<std::uint8_t> first = rest();
        longest = 0;
        // a value dragged over eleven steps, one a frame: the view keeps a sky all the way
        std::uint64_t darkest = light(first);
        for (int i = 1; i < kSkies; ++i) {
            choose(i);
            frame();
            std::vector<std::uint8_t> shown;
            JAGE_CHECK(v.read_display(shown, error, false));
            darkest = std::min(darkest, light(shown));
        }
        // nobody changes anything: the last value's sky, its ambient light and its reflection come by themselves
        const std::vector<std::uint8_t> last = rest();
        const std::uint32_t on_frame = jage::weather::tables_built_in_frame() - built, waits = jage::weather::tables_waited_in_frame() - waited;
        const double worst = static_cast<double>(longest) / 1e6;
        // the same sky chosen again with its tables there before the frame that draws it
        choose(0);
        const std::vector<std::uint8_t> back = rest();
        choose(kSkies - 1);
        const std::vector<std::uint8_t> again = rest();
        std::printf("    %u tables built and %u waited for on the window's thread, the longest frame %.1f ms; %zu bytes changed from the first sky to the last, %zu and %zu apart when chosen again\n", on_frame, waits, worst,
                    apart(first, last), apart(first, back), apart(last, again));
        JAGE_CHECK(on_frame == 0 && waits == 0);
        JAGE_CHECK(apart(first, last) > std::size_t{kW} * kH / 20 && apart(first, back) == 0 && apart(last, again) == 0);
        JAGE_CHECK(darkest * 10 > std::min(light(first), light(last)) * 9);
        jage::test::timing_bound("longest frame while a physical sky changes", jage::test::Bound::AtMost, 50, "ms", [&] { return worst; });
        // a picture asked for as the sky changes waits for it
        const auto picture = [&] {
            ed::CommandResult r = s.run("view.screenshot", obj({{"view", j::Value("scene")}}));
            while (r.later != nullptr && !r.later(s, r) && deadline.open()) frame();
            s.finish_background();
            const ed::ConsoleEntry* note = s.last_said();
            a::Image image;
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(r.ok && note != nullptr && p::read_file(ed::picture_of_note(s, note->sequence), bytes) && a::decode_image_rgba8(bytes, image, error));
            return image.pixels;
        };
        choose(kSkies);
        const std::vector<std::uint8_t> asked = picture();
        (void)rest();
        JAGE_CHECK(apart(asked, picture()) == 0);
        s.shutdown();
    }
    p::set_batch_mode(batch);
}

// A driver without its cache compiles for seconds as a renderer starts: the window's first view, its fresh one after a re-import and the first
// Play each start theirs on a thread of its own, and the re-imported model's old picture stands until then.
JAGE_TEST(world, no_renderer_starts_on_a_frame_of_the_window) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-renderer-start", false), second("editor-renderer-start-second", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(second.path(), "Second", error) && sc::Project::create(tmp.path(), "Starts", error) && p::create_directories(p::join(tmp.path(), "assets/models")));
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/scene.glb", glb) && p::write_file(p::join(tmp.path(), "assets/models/scene.glb"), glb));
    { a::Database db(tmp.path()); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr && s.run("model.place", obj({{"path", j::Value("models/scene.glb")}})).ok);
        ed::SceneView* v = &ed::scene_view(s);  // the view open_project made anew
        v->set_size(kW, kH);
        ed::game_view(s).set_visible(true);
        const jage::test::HangDeadline deadline(240);
        std::array<int, 2> starts{};  // renderers started on a frame, and beside the frames
        // Bug: the first picture made the programs that present it and the script UI's canvases on the window's thread (1.5 s with an empty driver cache)
        std::array<int, 2> presents{};
        // Bug: the Scene view's own shaders and pipelines were made at its first draw (2.4 s in the first frame of a large world)
        std::array<int, 2> made{};
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();  // those of the tests before it
        std::int64_t seen = jage::core::now();
        const auto frame = [&] {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            const jage::core::FrameThread paint("the editor's paint");
            std::string why;
            if (v->shaders_ready() && !s.playing() && v->stale()) JAGE_CHECK(v->render_now(why, false));
            if (s.playing()) JAGE_CHECK(ed::game_view(s).render_now(why));
            { const jage::core::ScopedZone mark("end-of-a-test-frame", "editor"); }
            // a thread's ring holds its last 4096 zones: looked at in every frame
            const std::int64_t now = jage::core::now();
            const auto zones = jage::core::capture().zones;
            std::uint32_t here = ~std::uint32_t{0};
            for (const jage::core::Zone& z : zones) if (z.end >= seen && z.name == "end-of-a-test-frame") here = z.thread;
            for (const jage::core::Zone& z : zones) if (z.end >= seen && z.end < now && z.name == "renderer.init") ++starts[z.thread == here ? 0 : 1];
            seen = now;
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
                if (o.kind != "shader" && !o.kind.ends_with("pipeline")) continue;
                const bool first = o.name.contains("fsPresent") || o.name.contains("fsTurn") || o.name.contains("fsBackground") || o.name.contains("ui-canvas");
                const bool on_frame = o.thread == p::current_thread_id();
                ++made[on_frame ? 0 : 1];
                if (on_frame && !first) std::printf("    on a frame: %s %s\n", o.kind.c_str(), o.name.c_str());
                if (!first) continue;
                ++presents[on_frame ? 0 : 1];
                if (on_frame) std::printf("    on a frame: %s %s\n", o.kind.c_str(), o.name.c_str());
            }
            std::this_thread::yield();
        };
        const auto said = [&](const char* what) {
            std::printf("    %s: %d renderer starts on a frame, %d beside them\n", what, starts[0], starts[1]);
            return starts;
        };
        jage::core::reset_frame_load_waits();
        do frame(); while ((v->renderer() == nullptr || v->stale()) && deadline.open());
        JAGE_CHECK((said("the first view") == std::array<int, 2>{0, 1}));
        const jage::renderer::Renderer* first = v->renderer();
        v->end_beside();  // keep the old renderer until the new one has taken over
        JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("models/scene.glb")}, {"field", j::Value("scale_factor")}, {"value", j::Value(1.5)}})).ok);
        while (v->renderer() == first && deadline.open()) { frame(); JAGE_CHECK(v->renderer() != nullptr); }
        JAGE_CHECK(v->renderer() != nullptr && v->renderer() != first && ed::streams_closing() && v->renderer()->threaded_pipelines());
        JAGE_CHECK(jage::rhi::lazy_pipelines_off_frame(*app.device()));
        std::printf("    replacement active, old renderer queued for release\n");
        ed::finish_closed_streams();
        jage::rhi::OffFrameBuild effect;
        std::thread::id built;
        {
            const jage::core::FrameThread paint("the replacement's first effect");
            JAGE_CHECK(!effect.ready(*app.device(), [&] { built = std::this_thread::get_id(); }));
        }
        effect.wait();
        const bool on_window = built == std::this_thread::get_id();
        std::printf("    old renderer released, replacement's new effect built on %s\n", on_window ? "window" : "worker");
        JAGE_CHECK(effect.done() && built != std::thread::id{} && !on_window);
        while (v->stale() && deadline.open()) frame();
        JAGE_CHECK((said("a re-import") == std::array<int, 2>{0, 2}));
        JAGE_CHECK(s.run("play.start").ok);
        while (!s.playing() && s.play_ready() && deadline.open()) frame();
        for (int i = 0; i < 10; ++i) frame();
        JAGE_CHECK((said("the first Play") == std::array<int, 2>{0, 3}) && s.playing() && ed::game_view(s).host() != nullptr);
        jage::rhi::note_objects(false);
        JAGE_CHECK(presents[0] == 0 && presents[1] > 0);
        std::printf("    shaders and pipelines on the window %d, beside it %d\n", made[0], made[1]);
        JAGE_CHECK(made[0] == 0 && made[1] > 0);
        for (const std::string& cause : jage::core::frame_load_waits().causes) JAGE_CHECK(cause.find("renderer") == std::string::npos);
        s.stop();
        // Bug: open_project makes the Scene view anew, and the new one did not know it was in a window: its renderer started on a frame
        const int before = starts[1];
        JAGE_CHECK(s.open_project(second.path(), error) && s.open_scene("main", error) != nullptr);
        v = &ed::scene_view(s);
        v->set_size(kW, kH);
        do frame(); while ((v->renderer() == nullptr || v->stale()) && deadline.open());
        said("a second project");
        JAGE_CHECK(starts[0] == 0 && starts[1] > before && v->renderer() != nullptr);
        s.shutdown();
        JAGE_CHECK(!jage::rhi::lazy_pipelines_off_frame(*app.device()));
    }
    p::set_batch_mode(batch);
}

// Bug: the pass that scales the view's picture up made its shaders and its pipeline on the window's frame, at the first frame Auto drew smaller
JAGE_TEST(world, a_view_of_another_size_or_scale_makes_no_pipeline_on_a_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-view-size", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.path(), "Sizes", error));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr);
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        int on_frame = 0, beside = 0;
        const auto frame = [&] {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            const jage::core::FrameThread paint("the editor's paint");
            std::string why;
            if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false));
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
                if (o.kind != "shader" && !o.kind.ends_with("pipeline")) continue;
                const bool here = o.thread == p::current_thread_id();
                ++(here ? on_frame : beside);
                if (here) std::printf("    on a frame: %s %s\n", o.kind.c_str(), o.name.c_str());
            }
            p::sleep_ns(2'000'000);
        };
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();  // those of the tests before it
        do frame(); while ((v.renderer() == nullptr || v.stale()) && deadline.open());
        // the least scale of a few frames whose camera moves, since Auto draws a resting view 1:1
        const auto moved = [&](const char* what) {
            float scale = 1;
            for (int i = 0; i < 6; ++i) {
                s.camera.x += 0.01f;
                frame();
                scale = std::min(scale, v.stats().render_scale);
            }
            std::printf("    %s: scale %.2f, made on a frame %d, beside them %d\n", what, static_cast<double>(scale), on_frame, beside);
            return scale;
        };
        v.set_size(kW - 32, kH - 16);
        JAGE_CHECK(moved("another size") == 1.0f);
        for (std::uint32_t i = 0; i < ed::kAutoSlowFrames; ++i) v.auto_scale_frame(40);  // a slow card's frames
        JAGE_CHECK(moved("Auto after slow frames") < 1.0f);
        JAGE_CHECK(s.run("view.scale", obj({{"scale", j::Value(50.0)}})).ok);
        v.set_size(kW, kH);
        JAGE_CHECK(moved("half the sides at another size") == 0.5f);
        jage::rhi::note_objects(false);
        JAGE_CHECK(on_frame == 0 && beside > 0);
        s.shutdown();
    }
    p::set_batch_mode(batch);
}

// 4000 stand-ins with one child each: what a frame without a switch costs, and one that switches all of them.
JAGE_TEST(world, four_thousand_stand_ins_cost_nothing_in_a_frame_without_a_switch) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-stand-in-count");
    std::string error;
    sc::Project project;
    jage::streaming::BuildResult built;
    jage::streaming::WorldIndex index;
    JAGE_CHECK(project.open(f.dir, error) && jage::streaming::build_world_index(project, "w", {}, built, error) && jage::streaming::WorldIndex::parse(built.bytes, index, error));
    const std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("stand-ins");
    JAGE_CHECK(device != nullptr);
    if (device == nullptr) return;
    jage::renderer::Renderer renderer(*device);
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    for (int i = 0; i < 4000; ++i) {
        const jage::ecs::Entity e = world.create<sc::Transform, sc::LocalToWorld, jage::streaming::ChunkStandIn>();
        world.get<jage::streaming::ChunkStandIn>(e)->chunk = jage::schema::intern(index.name(static_cast<std::uint32_t>(i) % 5));
        JAGE_CHECK(jage::ecs::set_parent(world, world.create<sc::Transform, sc::LocalToWorld>(), e));
    }
    jage::player::ChunkStandIns stand_ins;
    stand_ins.start(renderer, index);
    const auto frame_ns = [&](int frames) {
        const std::int64_t t0 = p::monotonic_ns();
        for (int i = 0; i < frames; ++i) { world.advance_tick(); stand_ins.frame(world); }
        return static_cast<double>(p::monotonic_ns() - t0) / frames;
    };
    const double listed = frame_ns(1), idle = frame_ns(1000);
    for (std::uint32_t c = 0; c < 5; ++c) stand_ins.switched(c, true);
    const double all = frame_ns(1);
    std::printf("    4000 stand-ins: listed in %.0f us, a frame without a switch %.2f us, the switch of all %.0f us\n", listed / 1e3, idle / 1e3, all / 1e3);
    JAGE_CHECK(stand_ins.stand_ins() == 4000 && stand_ins.hidden() == 4000);
    stand_ins.switched(2, false);
    (void)frame_ns(1);
    JAGE_CHECK(stand_ins.hidden() == 3200);
}

// Another process packs the world while the project opens: the window does not wait, says who packs, and opens the world once that has ended.
JAGE_TEST(world, a_world_another_process_packs_opens_by_itself_when_that_pack_has_ended) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-busy");
    std::string error, path;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok && jage::streaming::streaming_cache_path(*s.project(), "w", "pack.lock", path, error));
        s.close_project();
    }
    p::FileLock pack;
    JAGE_CHECK(pack.acquire(path) && pack.write_note(std::to_string(p::current_process_id())));
    ed::Session s;
    s.autosave_enabled = false;
    const std::int64_t t0 = p::monotonic_ns();
    JAGE_CHECK(s.open_project(f.dir, error) && s.world_editing() == nullptr && s.world_busy);
    std::printf("    opened without the world in %.2f s\n", static_cast<double>(p::monotonic_ns() - t0) / 1e9);
    const bool named = std::any_of(s.console().begin(), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.find("process " + std::to_string(p::current_process_id()) + " packs world w") != std::string::npos; });
    s.tick(1.5f);
    JAGE_CHECK(named && s.world_editing() == nullptr);
    pack.release();
    s.tick(1.5f);
    JAGE_CHECK(s.world_editing() != nullptr && !s.world_busy);
    JAGE_CHECK(s.run("world.close").ok);
}

// A client's seat in a streamed world: its edits are steps of the common history it takes back alone, and a picture from its own camera
// brings the chunks around that camera while the window's stay.
JAGE_TEST(world, a_client_seat_edits_and_looks_elsewhere_and_the_windows_chunks_stay) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-seats");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0, 0).ok);  // no edited chunk is kept: the agent's leaves with its camera
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    look(s, 32);
    settle(s);
    JAGE_CHECK(resident(s, "000_000") && !resident(s, "004_000"));
    select_stable(s, "w/000_000", f.stables[0]);
    const sc::LocalId picked = s.primary();
    std::int64_t loads = 0;
    ed::Seat client;
    client.name = "Agent";
    {
        const ed::SeatScope scope(s, &client);
        look(s, 288);
        settle(s);
        JAGE_CHECK(resident(s, "004_000") && resident(s, "000_000"));
        loads = status_int(s, "loads");
        select_stable(s, "w/004_000", f.stables[8]);
        JAGE_CHECK(s.run("entity.rename", obj({{"name", j::Value("Agent's")}})).ok);
    }
    JAGE_CHECK(s.camera.x == 32.0f && s.active()->name == "w/000_000" && s.primary() == picked);
    settle(s);
    JAGE_CHECK(resident(s, "000_000") && !resident(s, "004_000") && status_int(s, "loads") == loads);  // the window's chunk never left
    JAGE_CHECK(s.run("entity.rename", obj({{"name", j::Value("Window's")}})).ok);
    const auto named = [&](const std::string& document, std::uint64_t stable) { return s.document(document)->doc->find(id_of(*s.document(document)->doc, stable))->name; };
    {
        const ed::SeatScope scope(s, &client);
        JAGE_CHECK(s.active()->name == "w/004_000" && s.camera.x == 288.0f);
        JAGE_CHECK(s.run("edit.undo").ok && named("w/004_000", f.stables[8]) == "Box 4.0" && named("w/000_000", f.stables[0]) == "Window's");
        JAGE_CHECK(s.run("edit.redo").ok && named("w/004_000", f.stables[8]) == "Agent's");
    }
    JAGE_CHECK(s.run("edit.undo").ok && named("w/000_000", f.stables[0]) == "Box 0.0" && named("w/004_000", f.stables[8]) == "Agent's");
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A client's picture of a place far from the person, in an open window: the chunks around its camera come for it and go again, the person's stay.
JAGE_TEST(world, a_clients_picture_from_afar_waits_for_the_chunks_around_its_camera) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-afar");
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 288, 0, 0).ok && s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(kW, kH);
        look(s, 288);
        settle(s);
        std::vector<std::uint8_t> there;
        JAGE_CHECK(resident(s, "004_000") && v.read_display(there, error, false));
        look(s, 32);
        settle(s);
        JAGE_CHECK(resident(s, "000_000") && !resident(s, "004_000"));
        s.frame_loop = true;
        ed::McpServer mcp(s);
        mcp.take_seat(1);
        const auto call = [&](int id, const char* tool, j::Value args) {
            return mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(id)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}})));
        };
        JAGE_CHECK(!call(1, "view.camera", obj({{"x", j::Value(288.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.7)}, {"fov", j::Value(60.0)}})).empty());
        JAGE_CHECK(call(2, "viewport.render", obj({{"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"out", j::Value("afar.png")}})).empty());
        std::vector<std::string> answers;
        const jage::test::HangDeadline wait(120);
        while (answers.empty() && wait.open()) {
            s.tick(0.016f);
            for (std::string& a : mcp.poll()) answers.push_back(std::move(a));
            JAGE_CHECK(s.camera.x == 32.0f && resident(s, "000_000"));
            p::sleep_ns(1'000'000);
        }
        for (const std::string& a : answers) std::printf("    %.400s\n", a.c_str());
        JAGE_CHECK(answers.size() == 1 && answers[0].find("\"isError\":false") != std::string::npos);
        JAGE_CHECK(resident(s, "004_000"));
        std::vector<std::uint8_t> bytes;
        a::Image img;
        JAGE_CHECK(p::read_file(p::join(f.dir, "afar.png"), bytes) && a::decode_png(bytes, img, error) && img.pixels.size() == there.size());
        double sum = 0;
        for (std::size_t i = 0; i < std::min(img.pixels.size(), there.size()); ++i) sum += std::abs(static_cast<int>(img.pixels[i]) - static_cast<int>(there[i]));
        std::printf("    mean difference to the person's picture from there: %.2f of 255\n", sum / static_cast<double>(std::max<std::size_t>(1, there.size())));
        JAGE_CHECK(sum / static_cast<double>(std::max<std::size_t>(1, there.size())) < 4);
        while (resident(s, "004_000") && wait.open()) { if (v.stale()) JAGE_CHECK(v.render_now(error)); p::sleep_ns(1'000'000); }
        JAGE_CHECK(!resident(s, "004_000") && resident(s, "000_000") && s.camera.x == 32.0f);
        s.frame_loop = false;
        JAGE_CHECK(s.run("world.close").ok);
    }
    if (!started) jage::jobs::stop();
}

// Hides over two chunks are one step, which undo brings back after their chunks left the view and an edit lies in between.
JAGE_TEST(world, undo_hides_again_what_was_hidden_in_chunks_that_left_the_view) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-marks");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0, 0).ok);  // the chunk leaves with the camera
    ed::scene_view(s).set_size(kW, kH);
    look(s, 32);
    settle(s);
    select_stable(s, "w/004_000", f.stables[8]);
    JAGE_CHECK(s.run("view.hide", obj({{"on", j::Value(true)}})).ok);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("view.hide", obj({{"on", j::Value(true)}})).ok);
    const std::set<std::uint64_t> hidden = s.edit_marks.hidden;
    JAGE_CHECK(hidden == std::set<std::uint64_t>({f.stables[0], f.stables[8]}) && s.run("view.show_all").ok && s.edit_marks.hidden.empty());
    look(s, 288);
    settle(s);
    JAGE_CHECK(resident(s, "004_000") && !resident(s, "000_000"));
    select_stable(s, "w/004_000", f.stables[9]);
    JAGE_CHECK(s.run("entity.rename", obj({{"name", j::Value("Between")}})).ok && s.run("edit.undo").ok && s.edit_marks.hidden.empty());
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden == hidden && s.active()->name == "w/004_000" && selected_stable(s) == f.stables[9]);
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden == std::set<std::uint64_t>({f.stables[8]}));
    JAGE_CHECK(s.run("edit.redo").ok && s.run("edit.redo").ok && s.edit_marks.hidden.empty());
    for (const auto& d : s.documents()) JAGE_CHECK(!d->dirty || d->name == "w/004_000");  // the rename and its undo alone
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
// Another program writes a chunk: the same document loaded and saved by a project of its own, with one box moved in height.
bool written_by_another(const WorldFixture& f, const std::string& document, std::uint64_t stable, double height) {
    sc::Project project;
    sc::Document d;
    std::vector<sc::Issue> issues;
    std::string error;
    if (!project.open(f.dir, error) || !project.load_document(document, d, issues, error)) return false;
    sc::Entity* e = d.find(id_of(d, stable));
    if (e == nullptr) return false;
    j::Object transform = e->components["Transform"].as_object();
    for (auto& [key, value] : transform) if (key == "position") value.as_array()[1] = j::Value(height);
    e->components["Transform"] = j::Value(std::move(transform));
    return project.save_document(document, d, issues, error);
}

double saved_height(const WorldFixture& f, const std::string& key, std::uint64_t stable) {
    sc::Document d;
    std::vector<sc::Issue> issues;
    if (!d.load(p::join(f.dir, "scenes/w/chunks/" + key), issues) || !id_of(d, stable).valid()) return -1;
    for (const auto& [name, value] : d.find(id_of(d, stable))->components["Transform"].as_object()) if (name == "position") return value.as_array()[1].as_double();
    return -1;
}

bool raise_box(ed::Session& s, const std::string& document, std::uint64_t stable, double by) {
    select_stable(s, document, stable);
    return s.run("transform.move", obj({{"y", j::Value(by)}})).ok;
}
struct Flushes {
    std::mutex mutex;
    std::thread::id caller = std::this_thread::get_id();
    std::size_t all = 0, by_caller = 0;
    std::int64_t each_ns = 0;
    explicit Flushes(std::int64_t ns = 0) : each_ns(ns) {
        p::detail::set_flush_pause([](void* user, std::string_view path) {
            Flushes& me = *static_cast<Flushes*>(user);
            if (me.each_ns != 0 && std::this_thread::get_id() == me.caller) std::printf("    a flush on the frame's thread: %.*s\n", static_cast<int>(path.size()), path.data());
            { const std::lock_guard lock(me.mutex); ++me.all; me.by_caller += std::this_thread::get_id() == me.caller ? 1 : 0; }
            p::sleep_ns(me.each_ns);
        }, this);
    }
    ~Flushes() { p::detail::set_flush_pause(nullptr, nullptr); }
};
}  // namespace

// A press of Play writes the world and the recovery copy beside the frames, and what is edited meanwhile is on the disk before the game's code loads.
JAGE_TEST(world, a_press_of_play_saves_beside_the_frames_and_before_the_game_starts) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-play-saves");
    ed::Session s;
    s.autosave_quiet_seconds = 1000;
    s.reopen_world = false;
    std::string error;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
    s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
    const jage::test::HangDeadline wait(180);
    ed::SceneView& v = ed::scene_view(s);
    const auto frame = [&] { return app.frame(1.0f / 60) && (s.playing() || !v.stale() || v.render_now(error, false)); };  // an app without windows draws no view in its frame
    const auto frames_until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(frame()); p::sleep_ns(1'000'000); } };
    JAGE_CHECK(s.open_scene("main", error) != nullptr && s.run("entity.create", obj({{"name", j::Value("Loose")}})).ok);
    v.set_in_window(true);
    v.set_size(kW, kH);
    JAGE_CHECK(open_at(s, 64).ok);
    frames_until([&] { return v.streamed() != nullptr; });
    // an entity of main, which the world's save leaves unsaved: only the recovery copy holds it
    const auto copied = [&] {
        std::vector<std::string> folders{p::join(f.dir, "cache/recovery/documents")};
        while (!folders.empty()) {
            const std::string at = folders.back();
            folders.pop_back();
            std::vector<p::FileInfo> files;
            (void)p::list_directory(at, files);
            for (const p::FileInfo& file : files) {
                if (file.directory) { if (!file.name.ends_with(".partial")) folders.push_back(p::join(at, file.name)); continue; }
                if (std::string text; p::read_text(p::join(at, file.name), text) && text.find("Loose") != std::string::npos) return true;
            }
        }
        return false;
    };
    for (const bool edited : {false, true}) {
        const double first = saved_height(f, "000_000", f.stables[0]), second = saved_height(f, "000_000", f.stables[1]);
        JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1));
        double first_then = -1, second_then = -1;
        std::size_t on_the_frame = 0;
        bool copy_then = false;
        Flushes slow(100'000'000);
        const std::uint64_t hook = s.add_view_hook([&](ed::Session::ViewEvent event) {
            if (event != ed::Session::ViewEvent::PlayStarted) return;
            { const std::lock_guard lock(slow.mutex); on_the_frame = slow.by_caller; }
            first_then = saved_height(f, "000_000", f.stables[0]);
            second_then = saved_height(f, "000_000", f.stables[1]);
            copy_then = copied();
        });
        JAGE_CHECK(s.run("play.start").ok && s.play_ready() && !s.playing());
        if (edited) {
            frames_until([&] { return s.saving() || s.playing(); });
            JAGE_CHECK(s.saving() && raise_box(s, "w/000_000", f.stables[1], 1));
        }
        frames_until([&] { return s.playing(); });
        s.remove_view_hook(hook);
        std::printf("    %zu flushes on the frame's thread before the game started\n", on_the_frame);
        JAGE_CHECK(s.playing() && copy_then && std::fabs(first_then - first - 1) < 1e-3);
        JAGE_CHECK(edited ? std::fabs(second_then - second - 1) < 1e-3 : on_the_frame == 0);
        JAGE_CHECK(s.run("play.stop").ok && !s.playing() && app.frame(1.0f / 60));
    }
    // a Play taken back while it saves does not start, and the next one does
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.run("play.start").ok && s.play_ready() && s.run("play.stop").ok && !s.play_ready());
    for (int i = 0; i < 20; ++i) JAGE_CHECK(app.frame(1.0f / 60) && !s.playing());
    JAGE_CHECK(s.run("play.start").ok);
    frames_until([&] { return s.playing(); });
    JAGE_CHECK(s.playing() && s.run("play.stop").ok);
}

// Review M1: a save of the world left its recovery copies, and the next start offered the older chunk over the saved one
JAGE_TEST(world, m1_a_save_of_the_world_takes_its_recovery_copies_away) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-copies");
    const std::string copies = p::join(f.dir, "cache/recovery/documents");
    std::vector<p::FileInfo> sessions;
    {
        ed::Session s;
        s.autosave_quiet_seconds = 1;
        std::string error;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        ed::scene_view(s).set_size(kW, kH);
        for (const char* save : {"world.save", "scene.save"}) {
            JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1));
            s.tick(1.1f);
            sessions.clear();
            JAGE_CHECK(p::list_directory(copies, sessions) && sessions.size() == 1);
            JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.run(save).ok);
            sessions.clear();
            (void)p::list_directory(copies, sessions);
            JAGE_CHECK(sessions.empty());
        }
        JAGE_CHECK(s.run("world.close").ok);
    }
    ed::Session next;
    std::string error;
    JAGE_CHECK(next.open_project(f.dir, error) && next.recoverable().empty() && std::fabs(saved_height(f, "000_000", f.stables[0]) - 6) < 1e-3);
}

// Review M5: overwrite=true for one chunk also blessed a clean one another program had changed, and its next save overwrote that
JAGE_TEST(world, m5_overwrite_replaces_only_what_the_save_writes) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-overwrite");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.load_scene("w/001_000", false, error) != nullptr);
    JAGE_CHECK(written_by_another(f, "w/000_000", f.stables[0], 20) && written_by_another(f, "w/001_000", f.stables[2], 30));
    JAGE_CHECK(!s.run("world.save").ok && s.run("world.save", obj({{"overwrite", j::Value(true)}})).ok && std::fabs(saved_height(f, "000_000", f.stables[0]) - 3) < 1e-3);
    // the chunk that was clean then keeps its question
    JAGE_CHECK(raise_box(s, "w/001_000", f.stables[3], 1) && !s.run("world.save").ok && std::fabs(saved_height(f, "001_000", f.stables[2]) - 30) < 1e-3);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

namespace {
std::string object_file(const WorldFixture& f, const std::string& key, std::uint64_t stable) {
    sc::Document d;
    std::vector<sc::Issue> issues;
    const std::string dir = p::join(f.dir, "scenes/w/chunks/" + key);
    return d.load(dir, issues) ? p::join(dir, "objects/" + id_of(d, stable).str() + ".json") : std::string();
}
}  // namespace

// An object file in another spelling, as an older engine wrote it, stays untouched while its object is; one that changed is written.
JAGE_TEST(world, a_save_writes_only_the_objects_that_changed) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-only-changed");
    const std::string edited = object_file(f, "000_000", f.stables[0]), other = object_file(f, "000_000", f.stables[1]);
    std::string was_edited, text;
    JAGE_CHECK(p::read_text(other, text) && p::write_text(other, text + "\n") && p::read_text(edited, was_edited));
    const std::map<std::string, std::string> before = world_files(f.dir);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.run("world.save").ok);
    const std::map<std::string, std::string> after = world_files(f.dir);
    JAGE_CHECK(after.size() == before.size());
    for (const auto& [file, hash] : after) {
        const auto was = before.find(file);
        const bool same = was != before.end() && was->second == hash;
        if (same == edited.ends_with(file)) std::printf("    %s %s\n", file.c_str(), same ? "did not change" : "changed");
        JAGE_CHECK(same != edited.ends_with(file));
    }
    // its own edit and the undo of a saved one are written, also when the text is the one it was loaded as
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[1], 1) && s.run("world.save").ok && std::fabs(saved_height(f, "000_000", f.stables[1]) - 3) < 1e-3);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("world.save").ok && std::fabs(saved_height(f, "000_000", f.stables[1]) - 2) < 1e-3);
    JAGE_CHECK(!s.document("w/000_000")->dirty && s.run("world.close").ok);
}

// Bug: the load kept no size and time of the files it read, so the first save of a chunk read every one of them again on the window's thread
JAGE_TEST(world, the_first_save_of_a_chunk_reads_only_the_files_that_changed_since_its_load) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-files-read");
    const std::string other = object_file(f, "000_000", f.stables[1]);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error, text;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok && raise_box(s, "w/000_000", f.stables[0], 1));
    const ed::OpenDocument* d = s.document("w/000_000");
    std::size_t objects = 0;
    for (const auto& [name, hash] : d->known) {
        if (!name.starts_with("objects/")) continue;
        ++objects;
        const auto it = d->seen.find(name);
        JAGE_CHECK(it != d->seen.end() && it->second.hash == hash);
    }
    JAGE_CHECK(objects >= 2);
    // what another program writes after the load is still found, also at the same length
    JAGE_CHECK(p::read_text(other, text) && text.find("\"Box ") != std::string::npos);
    std::string changed = text;
    changed.replace(changed.find("\"Box "), 5, "\"Bix ");
    JAGE_CHECK(p::write_text(other, changed));
    const ed::CommandResult refused = s.run("world.save");
    JAGE_CHECK(!refused.ok && refused.error.find("changed on disk") != std::string::npos && p::read_text(other, text) && text == changed);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Two moves over a border and an edit, killed at every step of the save in turn: the next open finds every document as before the save,
// after the last step as saved, never a mix and nothing left beside the files.
JAGE_TEST(world, a_save_killed_at_any_step_leaves_all_documents_as_before_or_all_saved) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-kill");
    const std::map<std::string, std::string> before = world_files(f.dir);
    std::size_t stops = 0, rolled = 0;
    for (std::size_t stop = 0; stop < 200; ++stop) {
        bool hit = false;
        std::string error;
        {
            ed::Session s;
            s.autosave_enabled = false;
            JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
            select_stable(s, "w/000_000", f.stables[1]);
            JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok);
            select_stable(s, "w/001_000", f.stables[2]);
            JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(-32.0)}})).ok && raise_box(s, "w/001_000", f.stables[3], 1));
            std::size_t at = 0;
            ed::set_file_fault([&](std::string_view) { if (hit || at++ != stop) return ed::FileFault::None; hit = true; return ed::FileFault::Crash; });
            const bool saved = s.run("world.save").ok;
            ed::set_file_fault({});
            JAGE_CHECK(saved != hit);
            rolled += hit && world_files(f.dir) != before ? 1 : 0;
        }
        ed::Session next;
        next.autosave_enabled = false;
        JAGE_CHECK(next.open_project(f.dir, error) && p::unfinished_file_step(f.dir).empty());
        const std::map<std::string, std::string> now = world_files(f.dir);
        if (!hit) {
            JAGE_CHECK(now != before && saved_in(f, "001_000", f.stables[1]) && saved_in(f, "000_000", f.stables[2]) && std::fabs(saved_height(f, "001_000", f.stables[3]) - 3) < 1e-3);
            JAGE_CHECK(saved_copies(f, f.stables[1]) == 1 && saved_copies(f, f.stables[2]) == 1);
            break;
        }
        ++stops;
        if (now != before) std::printf("    a kill at step %zu left a mix\n", stop);
        JAGE_CHECK(now == before);
    }
    std::printf("    killed at %zu steps, %zu of them with files changed\n", stops, rolled);
    JAGE_CHECK(stops >= 10 && rolled >= 4);
}

// A save cut short leaves its journal; the same save made again and finished stays, however often the project is opened.
JAGE_TEST(world, a_finished_save_is_never_taken_back_by_the_journal_of_an_earlier_one) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    for (const bool pulled : {false, true}) {  // the disk went away and came back in one session; a kill, then another program wrote one of its files
        const WorldFixture f = make_world(pulled ? "editor-world-journal-pull" : "editor-world-journal-disk");
        const std::string first = object_file(f, "000_000", f.stables[0]);
        const auto edit = [&](ed::Session& s) { return raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/001_000", f.stables[2], 1); };
        const auto cut = [](ed::Session& s) {
            ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
            const bool saved = s.run("world.save").ok;
            ed::set_file_fault({});
            return !saved;
        };
        std::string error, was;
        std::vector<std::string> told;
        JAGE_CHECK(p::read_text(first, was));
        {
            ed::Session s;
            s.autosave_enabled = false;
            JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok && edit(s) && cut(s));
            if (!pulled) {
                // in a window: what was left open goes back beside the frames, then the save runs there
                s.frame_loop = s.watch_in_background = true;
                bool saved = false;
                s.save_beside({.world = true}, [&](ed::Session&, const ed::SaveResult& r) { saved = r.ok; if (!r.ok) std::printf("    %s\n", r.error.c_str()); });
                JAGE_CHECK(s.saving() && !saved);
                s.finish_save();
                JAGE_CHECK(saved && !s.document("w/000_000")->dirty);
                s.frame_loop = s.watch_in_background = false;
            }
        }
        if (pulled) {
            JAGE_CHECK(p::write_text(first, was + " "));
            ed::Session s;
            s.autosave_enabled = false;
            s.tell_recovered = [&](const std::string& text) { told.push_back(text); };
            JAGE_CHECK(s.open_project(f.dir, error) && told.size() == 1 && told.front().find(p::file_name(first)) != std::string::npos);
            JAGE_CHECK(open_at(s, 64).ok && edit(s) && s.run("world.save").ok);
        }
        const std::map<std::string, std::string> saved = world_files(f.dir);
        JAGE_CHECK(std::fabs(saved_height(f, "000_000", f.stables[0]) - 3) < 1e-3 && std::fabs(saved_height(f, "001_000", f.stables[2]) - 3) < 1e-3);
        for (int open = 0; open < 2; ++open) {
            ed::Session s;
            s.autosave_enabled = false;
            JAGE_CHECK(s.open_project(f.dir, error) && p::unfinished_file_step(f.dir).empty());
            const bool stays = world_files(f.dir) == saved;
            if (!stays) std::printf("    open %d took the finished save back (%s)\n", open + 1, pulled ? "pull" : "disk");
            JAGE_CHECK(stays);
        }
    }
}

namespace {
// Takes the disk under an open project away: every path below fails, open files stay valid. Windows moves no folder with an open file in it.
bool drop_disk(const std::string& folder) {
#if defined(_WIN32)
    p::detail::set_gone_folder(folder);
#else
    if (!p::rename(folder, folder + "-away") || !p::write_text(folder, "")) return false;  // a file in its place: nothing makes the folder again
#endif
    return !p::is_directory(folder) && !p::exists(p::join(folder, "scenes")) && !p::write_text(p::join(folder, "new.txt"), "") && !p::create_directories(p::join(folder, "new"));
}
bool return_disk(const std::string& folder) {
#if defined(_WIN32)
    p::detail::set_gone_folder({});
#else
    if (!p::remove_file(folder) || !p::rename(folder + "-away", folder)) return false;
#endif
    return p::exists(p::join(folder, "scenes")) && !p::exists(p::join(folder, "new.txt")) && !p::exists(p::join(folder, "new"));
}
}  // namespace

// The disk drops out while a box that changed its chunk is saved and comes back in the same editor: however the half state is met, the box stays in one file.
JAGE_TEST(world, a_disk_that_drops_out_of_a_save_and_returns_loses_no_object) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    for (const std::string how : {"world", "project", "reload", "later"}) {  // `later`: the step cannot go back yet when the documents are loaded
        const WorldFixture f = make_world("editor-world-dropped-" + how);
        std::string error;
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        select_stable(s, "w/000_000", f.stables[0]);
        JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(64.0)}})).ok && holds(s, "w/001_000", f.stables[0]) && !holds(s, "w/000_000", f.stables[0]));
        bool gone = false;
        ed::set_file_fault([&](std::string_view at) {
            if (at != "end" || gone) return ed::FileFault::None;
            gone = drop_disk(f.dir);
            return ed::FileFault::Fail;
        });
        const bool saved = s.run("world.save").ok;
        ed::set_file_fault({});
        const bool back = return_disk(f.dir);
        JAGE_CHECK(!saved && gone && back);
        p::FileLock busy;
        if (how == "later") JAGE_CHECK(busy.acquire(p::join(f.dir, "cache/recovery/kept/running.lock")));
        if (how == "project") JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        else if (std::vector<std::string> tied; how == "reload") JAGE_CHECK(s.reload_scenes({"w/000_000", "w/001_000"}, tied, error));  // together: one alone keeps the move
        else JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok && open_at(s, 64).ok);
        JAGE_CHECK(s.load_scene("w/000_000", false, error) != nullptr && s.load_scene("w/001_000", false, error) != nullptr);
        busy.release();
        // another object of the chunk the box left
        JAGE_CHECK(raise_box(s, "w/000_000", f.stables[1], 1));
        ed::CommandResult again = s.run("world.save");
        std::printf("    %s: save %s, the box is in %d files%s%s\n", how.c_str(), again.ok ? "ok" : "refused", saved_copies(f, f.stables[0]), again.ok ? "" : ": ", again.error.c_str());
        JAGE_CHECK(saved_copies(f, f.stables[0]) == 1);
        if (!again.ok) {
            JAGE_CHECK(how == "later" && s.reload_scene("w/000_000", error) && raise_box(s, "w/000_000", f.stables[1], 1));
            again = s.run("world.save");
        }
        JAGE_CHECK(again.ok && saved_copies(f, f.stables[0]) == 1 && holds(s, "w/000_000", f.stables[0]) && std::fabs(saved_height(f, "000_000", f.stables[1]) - 3) < 1e-3);
        JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
        const std::map<std::string, std::string> after = world_files(f.dir);
        ed::Session next;
        next.autosave_enabled = false;
        JAGE_CHECK(next.open_project(f.dir, error) && world_files(f.dir) == after);
    }
}

// Bug: a step cut short could not be taken back before a save, and a save that changed no file said ok on its half state.
JAGE_TEST(world, no_save_ends_on_the_half_state_of_a_step_that_is_still_open) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-open-step");
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(64.0)}})).ok);
    bool gone = false;
    ed::set_file_fault([&](std::string_view at) {
        if (at != "end" || gone) return ed::FileFault::None;
        gone = drop_disk(f.dir);
        return ed::FileFault::Fail;
    });
    const bool cut = !s.run("world.save").ok;
    ed::set_file_fault({});
    const bool back = return_disk(f.dir);
    JAGE_CHECK(cut && gone && back);
    p::FileLock busy;
    JAGE_CHECK(busy.acquire(p::join(f.dir, "cache/recovery/kept/running.lock")));
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok && open_at(s, 64).ok);
    ed::OpenDocument* d = s.load_scene("w/000_000", false, error);
    JAGE_CHECK(d != nullptr);
    if (d == nullptr) return;
    d->dirty = true;  // what it holds is what the half state has on disk
    const std::map<std::string, std::string> half = world_files(f.dir);
    for (const char* save : {"world.save", "scene.save"}) {
        const bool world = std::string_view(save) == "world.save";
        const ed::CommandResult r = s.run(save, world ? obj({{"overwrite", j::Value(true)}}) : obj({{"overwrite", j::Value(true)}, {"name", j::Value("w/000_000")}}));
        std::printf("    %s: %s\n", save, r.ok ? "ok" : r.error.c_str());
        JAGE_CHECK(!r.ok && r.error.find("cut short") != std::string::npos && d->dirty && world_files(f.dir) == half);
    }
    busy.release();
    const bool reloaded = s.reload_scene("w/000_000", error);
    if (!reloaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(reloaded && saved_copies(f, f.stables[0]) == 1 && holds(s, "w/000_000", f.stables[0]) && raise_box(s, "w/000_000", f.stables[1], 1));
    JAGE_CHECK(s.run("world.save").ok && saved_copies(f, f.stables[0]) == 1 && std::fabs(saved_height(f, "000_000", f.stables[1]) - 3) < 1e-3);
}

#if defined(_WIN32) || defined(__linux__)
// Windows moves no folder with an open file in it, and Linux lists a process's open files: only cache/ holds some, the editor's locks and a scene's journal.
JAGE_TEST(world, an_open_project_keeps_no_file_open_outside_its_cache) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-open-files");
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.run("world.save").ok);
    std::vector<p::FileInfo> all;
    int locks = 0;
#if defined(_WIN32)
    JAGE_CHECK(p::list_directory(f.dir, all) && all.size() > 1);
    for (const p::FileInfo& e : all) {
        const std::string at = p::join(f.dir, e.name);
        const bool moved = p::rename(at, at + "-away");
        if (moved) JAGE_CHECK(p::rename(at + "-away", at));
        else if (e.name == "cache") ++locks;
        else std::printf("    %s holds an open file\n", e.name.c_str());
        JAGE_CHECK(moved == (e.name != "cache"));
    }
    const bool project = p::rename(f.dir, f.dir + "-away");
    if (project) (void)p::rename(f.dir + "-away", f.dir);
    JAGE_CHECK(!project);
#else
    const std::string root = p::resolved_path(f.dir) + "/";
    JAGE_CHECK(p::list_directory_all("/proc/self/fd", all));
    for (const p::FileInfo& e : all) {
        std::string file;
        if (!p::read_directory_link("/proc/self/fd/" + e.name, file) || !file.starts_with(root)) continue;
        const bool cached = file.starts_with(root + "cache/");
        locks += cached && file.ends_with(".lock") ? 1 : 0;
        if (!cached) std::printf("    %s is open\n", file.c_str());
        JAGE_CHECK(cached);
    }
#endif
    JAGE_CHECK(locks > 0);
}
#endif

// Two files hold one id, as a merge or a copy in the Finder leaves them: a save of another object changes neither.
JAGE_TEST(world, a_save_beside_two_files_of_one_id_keeps_both_and_the_one_named_after_it_is_open) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-one-id");
    const std::string named = object_file(f, "000_000", f.stables[0]), twin = p::join(p::parent_path(named), "a.json");
    const std::string chunk = p::join(f.dir, "scenes/w/chunks/000_000/chunk.json"), id = std::string(p::file_name(named)).substr(0, p::file_name(named).size() - 5);
    std::string text, list, error;
    JAGE_CHECK(p::read_text(named, text) && p::read_text(chunk, list));
    const std::size_t name = text.find("Box 0.0"), entry = list.find("\"" + id + "\"");
    JAGE_CHECK(name != std::string::npos && entry != std::string::npos);
    if (name == std::string::npos || entry == std::string::npos) return;
    std::string shown = text;
    shown.replace(name, 7, "Box new");
    JAGE_CHECK(p::write_text(twin, shown) && p::write_text(chunk, list.insert(entry, "\"a\", ")));  // read first
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error));
    const ed::OpenDocument* d = s.load_scene("w/000_000", false, error);
    JAGE_CHECK(d != nullptr && id_of(*d->doc, f.stables[0]).valid() && d->doc->find(id_of(*d->doc, f.stables[0]))->name == "Box 0.0");
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[1], 1));
    const bool saved = s.run("scene.save").ok;
    std::string in_named, in_twin;
    (void)p::read_text(named, in_named);
    (void)p::read_text(twin, in_twin);
    JAGE_CHECK(saved && in_named == text && in_twin == shown);
}

// Between a killed save and the next open another program, an older engine for one, wrote a file of it: that file stays, the rest goes back.
JAGE_TEST(world, a_file_written_after_a_killed_save_is_not_taken_back) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-kill-edit");
    const std::string first = object_file(f, "000_000", f.stables[0]), second = object_file(f, "001_000", f.stables[2]);
    std::string first_was, second_was, foreign, text, error;
    JAGE_CHECK(p::read_text(first, first_was) && p::read_text(second, second_was));
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/001_000", f.stables[2], 1));
        ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
        JAGE_CHECK(!s.run("world.save").ok);
        ed::set_file_fault({});
    }
    JAGE_CHECK(p::read_text(first, foreign) && foreign != first_was && p::read_text(second, text) && text != second_was);
    foreign += "\n";
    JAGE_CHECK(p::write_text(first, foreign));
    ed::Session next;
    next.autosave_enabled = false;
    JAGE_CHECK(next.open_project(f.dir, error));
    JAGE_CHECK(p::read_text(first, text) && text == foreign);
    JAGE_CHECK(p::read_text(second, text) && text == second_was);
    const bool named = std::any_of(next.console().begin(), next.console().end(), [&](const ed::ConsoleEntry& e) { return e.message.find(first.substr(first.rfind('/') + 1)) != std::string::npos && e.message.find("kept") != std::string::npos; });
    JAGE_CHECK(named);
}

// One chunk whose folder takes no files among several edited ones: nothing is saved, the message names it, a copy holds all, and the rest goes without it.
JAGE_TEST(world, a_document_that_cannot_be_written_does_not_keep_the_rest_unsaved) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-unwritable");
    const std::map<std::string, std::string> before = world_files(f.dir);
    const std::string locked = p::join(f.dir, "scenes/w/chunks/002_000/objects");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error, text;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    // 002_000 cannot be written; a box of 001_000 moved into it, 000_000 has nothing to do with either
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/002_000", f.stables[4], 1));
    select_stable(s, "w/001_000", f.stables[3]);
    JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok);
    const std::uint32_t mode = p::file_mode(locked);
    (void)p::set_file_mode(locked, 0555);
    // a system administrator and Windows write there all the same: the fault stands in for the refusal
    if (p::writable(locked)) ed::set_file_fault([](std::string_view at) { return at.starts_with("write scenes/w/chunks/002_000/") ? ed::FileFault::Fail : ed::FileFault::None; });
    const ed::CommandResult all = s.run("world.save");
    std::printf("    %s\n", all.error.c_str());
    JAGE_CHECK(!all.ok && all.error.find("002_000/objects/") != std::string::npos && all.error.find("without=w/002_000") != std::string::npos);
    JAGE_CHECK(world_files(f.dir) == before && s.document("w/000_000")->dirty);
    std::vector<p::FileInfo> copies;
    JAGE_CHECK(p::list_directory(p::join(f.dir, "cache/recovery/documents"), copies) && copies.size() == 1);
    const ed::CommandResult rest = s.run("world.save", obj({{"without", j::Value("w/002_000")}}));
    if (!rest.ok) std::printf("    %s\n", rest.error.c_str());
    JAGE_CHECK(rest.ok && std::fabs(saved_height(f, "000_000", f.stables[0]) - 3) < 1e-3 && !s.document("w/000_000")->dirty);
    // the moved box is on disk once, where it was, and both its documents are still unsaved
    JAGE_CHECK(saved_copies(f, f.stables[3]) == 1 && saved_in(f, "001_000", f.stables[3]) && s.document("w/001_000")->dirty && s.document("w/002_000")->dirty);
    // a person is asked, and the save that was to end with everything saved says it did not
    int asked = 0;
    s.ask_save_rest = [&](const std::string& question) { ++asked; text = question; return true; };
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && !s.save_world(nullptr, error) && asked == 1 && text.find("w/002_000") != std::string::npos);
    JAGE_CHECK(error.find("stays unsaved") != std::string::npos && std::fabs(saved_height(f, "000_000", f.stables[0]) - 4) < 1e-3 && s.document("w/002_000")->dirty);
    // what a client's command left for a later frame asks nobody and names the way on
    {
        const jage::core::McpCallScope call;
        JAGE_CHECK(!s.save_world(nullptr, error) && asked == 1 && error.find("without=w/002_000") != std::string::npos);
    }
    ed::set_file_fault({});
    (void)p::set_file_mode(locked, mode);
    JAGE_CHECK(s.run("world.save").ok && saved_copies(f, f.stables[3]) == 1 && saved_in(f, "002_000", f.stables[3]) && std::fabs(saved_height(f, "002_000", f.stables[4]) - 3) < 1e-3);
    // two documents fail while their contents are written: both are named at once
    ed::set_file_fault([](std::string_view at) { return at.starts_with("content scenes/w/chunks/001_000/") || at.starts_with("content scenes/w/chunks/002_000/") ? ed::FileFault::Fail : ed::FileFault::None; });
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[1], 1) && raise_box(s, "w/001_000", f.stables[2], 1) && raise_box(s, "w/002_000", f.stables[4], 1));
    const ed::CommandResult two = s.run("world.save");
    std::printf("    %s\n", two.error.c_str());
    JAGE_CHECK(!two.ok && two.error.find("w/001_000") != std::string::npos && two.error.find("w/002_000") != std::string::npos && s.document("w/002_000")->dirty);
    ed::set_file_fault({});
    JAGE_CHECK(s.run("world.save").ok);
    // a read-only file alone is replaced, as every save did
    const std::string only = object_file(f, "000_000", f.stables[0]);
    (void)p::set_file_mode(only, 0444);
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.run("world.save").ok && std::fabs(saved_height(f, "000_000", f.stables[0]) - 5) < 1e-3);
    JAGE_CHECK(s.run("world.close").ok);
}

// In a window: every flush takes 100 ms, the person goes on editing and takes an edit back, and none of it waits or is lost.
JAGE_TEST(world, a_save_in_a_window_runs_beside_the_frames_and_keeps_later_edits_unsaved) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-beside");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/001_000", f.stables[2], 1));
    s.frame_loop = s.watch_in_background = true;
    {
        const Flushes flushes(100'000'000);
        std::int64_t longest = 0, at = p::monotonic_ns();
        const auto step = [&] { const std::int64_t now = p::monotonic_ns(); longest = std::max(longest, now - std::exchange(at, now)); };
        JAGE_CHECK(s.run("world.save").ok && s.saving());
        step();
        // both documents change while their copies are written; one change is taken back again
        JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/000_000", f.stables[1], 5) && s.run("edit.undo").ok && s.saving());
        step();
        // a second save waits for the first
        std::size_t ended = 0;
        bool as_client = false;
        {
            const jage::core::McpCallScope call;  // and is still the client's when its turn comes
            s.save_beside({.world = true}, [&](ed::Session&, const ed::SaveResult& r) { ended += r.ok ? 1 : 0; as_client = jage::core::mcp_call(); });
        }
        JAGE_CHECK(ended == 0);
        bool first_seen = false;
        const std::int64_t limit = p::monotonic_ns() + 60'000'000'000;
        while (s.saving() && p::monotonic_ns() < limit) {
            at = p::monotonic_ns();
            s.tick(0.016f);
            step();
            if (!first_seen && !s.document("w/001_000")->dirty) {
                first_seen = true;  // the first save has ended: what it copied is on disk, the later edit is unsaved
                JAGE_CHECK(std::fabs(saved_height(f, "000_000", f.stables[0]) - 3) < 1e-3 && s.document("w/000_000")->dirty);
            }
            p::sleep_ns(2'000'000);
        }
        std::printf("    %zu flushes of 100 ms, %zu on the window's thread, longest step there %.1f ms\n", flushes.all, flushes.by_caller, static_cast<double>(longest) / 1e6);
        JAGE_CHECK(first_seen && ended == 1 && as_client && flushes.by_caller == 0);
    }
    s.frame_loop = false;
    JAGE_CHECK(std::fabs(saved_height(f, "000_000", f.stables[0]) - 4) < 1e-3 && std::fabs(saved_height(f, "000_000", f.stables[1]) - 2) < 1e-3 && !s.document("w/000_000")->dirty);
    JAGE_CHECK(s.run("world.close").ok);
}

// The process ends while a save runs beside the frames and later edits are open: the next open has every document as before the save.
JAGE_TEST(world, a_kill_during_a_save_beside_the_frames_leaves_the_documents_as_before) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-beside-kill");
    const std::map<std::string, std::string> before = world_files(f.dir);
    std::string error;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/001_000", f.stables[2], 1));
        s.frame_loop = s.watch_in_background = true;
        ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
        JAGE_CHECK(s.run("world.save").ok && s.saving() && raise_box(s, "w/000_000", f.stables[1], 1));
        s.finish_save();
        ed::set_file_fault({});
        JAGE_CHECK(world_files(f.dir) != before && s.document("w/000_000")->dirty && s.document("w/001_000")->dirty);
        s.frame_loop = false;
    }
    ed::Session next;
    next.autosave_enabled = false;
    JAGE_CHECK(next.open_project(f.dir, error) && world_files(f.dir) == before);
}

// While the question about one document is open another program writes a second one, which had been looked at: that file is not replaced unasked.
JAGE_TEST(world, a_file_written_while_a_save_asks_is_not_overwritten) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-asked");
    const std::string first = object_file(f, "000_000", f.stables[0]), second = object_file(f, "001_000", f.stables[2]);
    std::string first_was, second_was, now, error;
    JAGE_CHECK(p::read_text(first, first_was) && p::read_text(second, second_was));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/001_000", f.stables[2], 1));
    JAGE_CHECK(p::write_text(first, first_was + " ") && p::write_text(second, second_was + " "));
    int asked = 0;
    std::string pulled;
    s.ask_reload = [&](const std::string& name, bool) {  // whichever is asked about first is pulled again while the second question is open, and asked about again
        if (++asked == 3) { pulled = name; return ed::ReloadAnswer::Later; }
        if (asked == 2) JAGE_CHECK(name == "w/000_000" ? p::write_text(second, second_was + "  ") : p::write_text(first, first_was + "  "));
        return ed::ReloadAnswer::KeepMine;
    };
    const ed::CommandResult saved = s.run("world.save");
    std::printf("    %s\n", saved.error.c_str());
    JAGE_CHECK(!saved.ok && asked == 3 && saved.error.find(pulled) != std::string::npos);
    JAGE_CHECK((p::read_text(first, now) && now == first_was + "  ") || (p::read_text(second, now) && now == second_was + "  "));
    JAGE_CHECK(s.document("w/000_000")->dirty && s.document("w/001_000")->dirty);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A colleague's newer engine saved a chunk while the world was open here: its files stay, whatever the save is told, and the rest can be saved.
JAGE_TEST(world, a_save_never_writes_over_a_document_a_newer_engine_saved_meanwhile) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-newer-meanwhile");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    const std::string object = object_file(f, "002_000", f.stables[4]), chunk = p::join(f.dir, "scenes/w/chunks/002_000/chunk.json");
    double height = 2;
    const auto refused = [&](const std::string& file, const std::string& newer, std::string_view version) {
        JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && raise_box(s, "w/002_000", f.stables[4], 1));
        std::string was;
        JAGE_CHECK(p::read_text(file, was) && p::remove_file(file) && p::write_text(file, newer));
        const std::map<std::string, std::string> before = world_files(f.dir);
        const ed::CommandResult all = s.run("world.save", obj({{"overwrite", j::Value(true)}}));
        if (all.ok || all.error.find(version) == std::string::npos) std::printf("    %s\n", all.error.c_str());
        JAGE_CHECK(!all.ok && all.error.find(version) != std::string::npos && all.error.find("newer engine") != std::string::npos && all.error.find(p::file_name(file)) != std::string::npos);
        JAGE_CHECK(all.error.find("without=w/002_000") != std::string::npos && world_files(f.dir) == before && s.document("w/002_000")->dirty);
        JAGE_CHECK(s.run("world.save", obj({{"overwrite", j::Value(true)}, {"without", j::Value("w/002_000")}})).ok);
        std::string now;
        JAGE_CHECK(std::fabs(saved_height(f, "000_000", f.stables[0]) - ++height) < 1e-3 && p::read_text(file, now) && now == newer && s.document("w/002_000")->dirty);
        JAGE_CHECK(p::remove_file(file) && p::write_text(file, was));
    };
    std::string text;
    JAGE_CHECK(p::read_text(object, text));
    // the version of a component
    std::string component = text;
    const std::size_t at = component.find("\"Transform\": {");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    if (const std::size_t v = component.find("\"$v\": ", at); v != std::string::npos && v < component.find('}', at)) component.replace(v + 6, component.find_first_of(",\n}", v) - v - 6, "77");
    else component.insert(at + 14, "\"$v\": 77, ");
    refused(object, component, "version 77");
    // the version of the chunk's own file, which this save would not change
    JAGE_CHECK(p::read_text(chunk, text));
    const std::size_t version = text.find("\"version\": ");
    JAGE_CHECK(version != std::string::npos);
    if (version == std::string::npos) return;
    refused(chunk, text.replace(version + 11, text.find_first_of(",\n}", version) - version - 11, "99"), "version 99");
    // an object deleted here that the newer engine changed is not removed either
    select_stable(s, "w/002_000", f.stables[4]);
    JAGE_CHECK(s.run("entity.delete").ok && p::remove_file(object) && p::write_text(object, component));
    JAGE_CHECK(!s.run("world.save", obj({{"overwrite", j::Value(true)}})).ok && p::read_text(object, text) && text == component);
}

// Forty changed objects on a disk whose every flush is slow: the saving thread waits for the groups, not for each file.
JAGE_TEST(world, a_save_flushes_its_files_beside_each_other) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::vector<std::uint64_t> more;
    const WorldFixture f = make_world("editor-world-flush", [&](sc::Document& doc, WorldFixture&) {
        for (int i = 0; i < 40; ++i) {
            sc::Entity& e = doc.create("Post " + std::to_string(i), {});
            e.components["Transform"] = json("{\"position\": [" + std::to_string(4 + i) + ".0, 1.0, 8.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [1.0, 1.0, 1.0]}");
            more.push_back(e.stable);
        }
    });
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    for (const std::uint64_t stable : more) JAGE_CHECK(raise_box(s, "w/000_000", stable, 1));
    const Flushes flushes(20'000'000);
    const std::int64_t began = p::monotonic_ns();
    JAGE_CHECK(s.run("world.save").ok);
    std::printf("    %zu flushes of 20 ms, %zu on the saving thread, %.2f s\n", flushes.all, flushes.by_caller, static_cast<double>(p::monotonic_ns() - began) / 1e9);
    JAGE_CHECK(flushes.all >= 40 && flushes.by_caller <= 30);
}

// Review M6 a and c: a chunk below the world's folder and terrain files beside chunk.json counted as changes of the document
JAGE_TEST(world, m6_chunks_and_terrain_files_are_no_change_of_the_documents_beside_them) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-own-files");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    const auto edit_world = [&](const char* name) { s.set_active("w"); return s.active() != nullptr && s.active()->name == "w" && s.run("entity.create", obj({{"name", j::Value(name)}})).ok; };
    JAGE_CHECK(edit_world("First") && raise_box(s, "w/000_000", f.stables[0], 1) && s.run("world.save").ok);
    JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.run("world.save").ok);
    JAGE_CHECK(edit_world("Second"));
    const ed::CommandResult after_chunk = s.run("world.save");
    if (!after_chunk.ok) std::printf("    %s\n", after_chunk.error.c_str());
    JAGE_CHECK(after_chunk.ok);
    // a stroke writes its layer beside chunk.json
    JAGE_CHECK(p::write_text(p::join(f.dir, "scenes/w/chunks/000_000/terrain.paint"), "a stroke") && raise_box(s, "w/000_000", f.stables[0], 1));
    const ed::CommandResult after_stroke = s.run("world.save");
    if (!after_stroke.ok) std::printf("    %s\n", after_stroke.error.c_str());
    JAGE_CHECK(after_stroke.ok && p::remove_file(p::join(f.dir, "scenes/w/chunks/000_000/terrain.paint")));
    JAGE_CHECK(s.run("world.close").ok);
}

namespace {
std::string ground_digest(const std::string& dir) {
    std::string all;
    std::vector<p::FileInfo> chunks;
    JAGE_CHECK(p::list_directory(p::join(dir, "scenes/world/chunks"), chunks));
    for (const p::FileInfo& e : chunks) {
        std::vector<std::uint8_t> bytes;
        if (p::read_file(p::join(p::join(p::join(dir, "scenes/world/chunks"), e.name), "terrain.sculpt"), bytes)) all += e.name + " " + jage::core::sha256(bytes).hex() + "\n";
    }
    return all;
}

struct Mouse {
    ed::EditorApp& app;
    jage::ui::Rect canvas;
    void post(p::EventType type, float x, float y) {
        p::Event e;
        e.type = type;
        e.x = canvas.x + x * canvas.width;
        e.y = canvas.y + y * canvas.height;
        app.handle_event(e);
    }
    void send(p::EventType type, float x, float y) {
        post(type, x, y);
        std::string error;
        JAGE_CHECK(app.frame(0.016f) && ed::scene_view(app.session()).render_now(error));
    }
};
}  // namespace

// An editor over the generator's terrain world, looking straight down on the corner of its chunks 000_000, 001_000, 000_001 and 001_001.
struct TerrainBench {
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    ed::TerrainEditing* tool = nullptr;
    std::optional<Mouse> mouse;
    explicit TerrainBench(const std::string& dir) {
        std::string error;
        s.autosave_enabled = false;
        app = std::make_unique<ed::EditorApp>(s, true);
        if (!app->init(error) || !app->open_project(dir, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
        app->set_size(1280, 800);
        JAGE_CHECK(app->frame(0.016f) && open_terrain(s).ok);  // the first frame gives the view the app's device
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(64.0)}, {"y", j::Value(140.0)}, {"z", j::Value(64.5)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-1.57)}, {"fov", j::Value(60.0)}})).ok);
        JAGE_CHECK(s.run("tool.terrain").ok);
        for (int i = 0; i < 4; ++i) JAGE_CHECK(app->frame(0.016f));
        settle(s);
        const jage::ui::Element* canvas = app->main_window().doc->root().find("viewport-canvas");
        tool = ed::scene_view(s).terrain_editing();
        JAGE_CHECK(canvas != nullptr && tool != nullptr && app->main_window().doc->root().find("viewport-terrain-bar") != nullptr);
        if (canvas != nullptr) mouse.emplace(Mouse{*app, canvas->box().world});
    }
    void key(p::Key k) {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.key = k;
        app->handle_event(e);
        JAGE_CHECK(app->frame(0.016f));
    }
    // the canvas again: the bar over it may have taken another height
    void place() { JAGE_CHECK(app->frame(0.016f) && app->frame(0.016f)); mouse->canvas = app->main_window().doc->root().find("viewport-canvas")->box().world; }
};

// A SplineCorridor follows the spline tool's edits over streamed terrain: the stretch an edit changed is clamped in the edit's undo step.
JAGE_TEST(spline_tool, a_corridor_on_streamed_terrain_follows_point_edits_in_the_edits_undo_step) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-spline-corridor", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    over_terrain(s, 96);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    // a river of 200 points across the world, set onto the ground, with a corridor
    j::Array points;
    for (int i = 0; i < 200; ++i) points.emplace_back(j::Value(j::Array{j::Value(4.0 + 1.9 * i), j::Value(30.0), j::Value(64.0 + 6.0 * std::sin(i * 0.1))}));
    JAGE_CHECK(s.run("spline.add", obj({{"name", j::Value("River")}, {"points", j::Value(std::move(points))}})).ok);
    const sc::LocalId river = s.primary();
    JAGE_CHECK(s.run("spline.point.drop", obj({{"id", j::Value(river.str())}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(river.str())}, {"type", j::Value("SplineCorridor")}, {"value", obj({{"width", j::Value(6.0)}, {"shoulder", j::Value(6.0)}, {"mode", j::Value("Carve")}, {"depth", j::Value(1.5)}})}})).ok);
    // the river follows the sloped, uneven ground; the corridor is applied whole first
    sc::Document world_doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world_doc.load(p::join(tmp.path(), "scenes/world"), issues));
    const std::uint32_t wide = world_doc.grid().count_x * (world_doc.terrain().samples - 1) + 1, deep = world_doc.grid().count_z * (world_doc.terrain().samples - 1) + 1;
    const auto heights = [&] {
        jage::terrain::Stamp all;
        std::string e;
        JAGE_CHECK(jage::terrain::read_region(p::join(tmp.path(), "scenes/world"), world_doc.terrain(), world_doc.grid(), {0, 0, wide, deep}, all, e));
        return all.heights;
    };
    const std::vector<float> untouched = heights();
    std::int64_t began = p::monotonic_ns();
    JAGE_CHECK(s.run("spline.corridor.apply", obj({{"id", j::Value(river.str())}, {"terrain", j::Value(true)}})).ok);
    const double whole_ms = static_cast<double>(p::monotonic_ns() - began) / 1e6;
    const std::vector<float> clamped = heights();
    JAGE_CHECK(clamped != untouched);
    JAGE_CHECK(s.run("tool.spline").ok && s.run("window.close", obj({{"panel", j::Value("inspector")}})).ok);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    JAGE_CHECK(ed::scene_view(s).render_now(error));
    const jage::ui::Rect r = app.main_window().doc->root().find("viewport-canvas")->box().world;
    const auto point = [&](std::size_t i) {
        const j::Array& q = s.active()->doc->find(river)->components.at("Spline").find("points")->as_array()[i].as_array();
        const float w[3] = {static_cast<float>(q[0].as_double()), static_cast<float>(q[1].as_double()), static_cast<float>(q[2].as_double())};
        float x = 0, y = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, w, x, y, depth));
        return std::array<double, 3>{q[0].as_double(), static_cast<double>(x), static_cast<double>(y)};
    };
    const std::string before = ground_digest(tmp.path());
    const j::Value spline_before = s.active()->doc->find(river)->components.at("Spline");
    const auto at = point(48);
    j::Array path;
    for (int i = 0; i <= 20; ++i) path.emplace_back(j::Value(j::Array{j::Value(at[1]), j::Value(at[2] + 2.0 * i)}));
    const ed::CommandResult d = s.run("spline.drag", obj({{"points", j::Value(std::move(path))}, {"width", j::Value(static_cast<double>(r.width))}, {"height", j::Value(static_cast<double>(r.height))}, {"frames", j::Value(true)}}));
    JAGE_CHECK(d.ok);
    if (!d.ok) { std::printf("    %s\n", d.error.c_str()); return; }
    std::printf("    %s\n", j::write(d.value).c_str());
    const std::string after = ground_digest(tmp.path());
    JAGE_CHECK(after != before && d.value.find("corridor_ms")->as_double() >= 0 && j::write(s.active()->doc->find(river)->components.at("Spline")) != j::write(spline_before));
    // one undo puts the points and the ground back
    JAGE_CHECK(s.run("edit.undo").ok && ground_digest(tmp.path()) == before && j::write(s.active()->doc->find(river)->components.at("Spline")) == j::write(spline_before));
    JAGE_CHECK(s.run("edit.redo").ok && ground_digest(tmp.path()) == after);
    // outside the old and the new band of the changed stretch (segments 46 to 49) every sample is as the whole application left it
    const j::Array& now = s.active()->doc->find(river)->components.at("Spline").find("points")->as_array();
    const j::Array& was = spline_before.find("points")->as_array();
    double box[4] = {1e300, 1e300, -1e300, -1e300};
    for (const j::Array* list : {&was, &now})
        for (std::size_t i = 45; i <= 50; ++i) {
            const double x = (*list)[i].as_array()[0].as_double(), z = (*list)[i].as_array()[2].as_double();
            box[0] = std::min(box[0], x - 10); box[1] = std::min(box[1], z - 10); box[2] = std::max(box[2], x + 10); box[3] = std::max(box[3], z + 10);
        }
    const std::vector<float> edited = heights();
    const double spacing = static_cast<double>(world_doc.grid().cell) / static_cast<double>(world_doc.terrain().samples - 1);
    std::size_t outside = 0, differ = 0;
    for (std::uint32_t z = 0; z < deep; ++z)
        for (std::uint32_t x = 0; x < wide; ++x) {
            const double wx = world_doc.grid().origin_x + spacing * x, wz = world_doc.grid().origin_z + spacing * z;
            if (wx >= box[0] && wx <= box[2] && wz >= box[1] && wz <= box[3]) continue;
            ++outside;
            const std::size_t i = std::size_t{z} * wide + x;
            if (std::memcmp(&edited[i], &clamped[i], sizeof(float)) != 0) ++differ;
        }
    std::printf("    %zu samples outside the changed stretch, %zu of them differ from the whole application\n", outside, differ);
    JAGE_CHECK(differ == 0);
    // the whole application after the edit writes nothing: the edit built the same ground
    const std::uint64_t steps = s.edit_count();
    const ed::CommandResult again = s.run("spline.corridor.apply", obj({{"id", j::Value(river.str())}, {"terrain", j::Value(true)}}));
    const std::vector<float> reapplied = heights();
    std::size_t moved_samples = 0;
    float most = 0;
    double where[2] = {0, 0};
    for (std::size_t i = 0; i < reapplied.size(); ++i)
        if (reapplied[i] != edited[i]) { ++moved_samples; if (std::fabs(reapplied[i] - edited[i]) > most) { most = std::fabs(reapplied[i] - edited[i]); where[0] = world_doc.grid().origin_x + spacing * static_cast<double>(i % wide); where[1] = world_doc.grid().origin_z + spacing * static_cast<double>(i / wide); } }
    std::printf("    the whole application after the edit: %zu steps, %zu samples changed, at most %.6f m at %.1f %.1f (box %.1f %.1f %.1f %.1f)\n", static_cast<std::size_t>(s.edit_count() - steps), moved_samples, static_cast<double>(most), where[0], where[1], box[0], box[1], box[2], box[3]);
    JAGE_CHECK(again.ok && s.edit_count() == steps && moved_samples == 0);
    // End twice sets the points where End once did, on the ground as it was before the corridor
    JAGE_CHECK(s.run("spline.point.select", obj({{"id", j::Value(river.str())}, {"mode", j::Value("all")}})).ok);
    JAGE_CHECK(ed::spline_tool_drop(s));
    const std::string once = j::write(s.active()->doc->find(river)->components.at("Spline"));
    const std::vector<float> ground_once = heights();
    JAGE_CHECK(ed::spline_tool_drop(s));
    JAGE_CHECK(j::write(s.active()->doc->find(river)->components.at("Spline")) == once && heights() == ground_once);
    // the release of a drag of every point, and the delete, which gives the ground back as it was before the first application
    const auto mid = point(60);
    j::Array all_path;
    for (int i = 0; i <= 10; ++i) all_path.emplace_back(j::Value(j::Array{j::Value(mid[1]), j::Value(mid[2] + 2.0 * i)}));
    const ed::CommandResult all = s.run("spline.drag", obj({{"points", j::Value(std::move(all_path))}, {"width", j::Value(static_cast<double>(r.width))}, {"height", j::Value(static_cast<double>(r.height))}, {"frames", j::Value(true)}}));
    JAGE_CHECK(all.ok && all.value.find("indices")->as_array().size() == 200);
    began = p::monotonic_ns();
    JAGE_CHECK(s.run("entity.delete", obj({{"ids", j::Value(j::Array{j::Value(river.str())})}})).ok);
    const double delete_ms = static_cast<double>(p::monotonic_ns() - began) / 1e6;
    std::printf("    whole application %.1f ms; one-point release corridor %.1f ms, event to frame %.1f ms; all-points release corridor %.1f ms, event to frame %.1f ms; delete %.1f ms\n", whole_ms,
                d.value.find("corridor_ms")->as_double(), d.value.find("release_ms")->as_double(), all.value.find("corridor_ms")->as_double(), all.value.find("release_ms")->as_double(), delete_ms);
    JAGE_CHECK(heights() == untouched && !p::exists(p::join(tmp.path(), "scenes/world/corridors.base")));
}

// Acceptance: while the button is down the drawn ground and its collider follow the dragged point and no file is written; Escape brings the
// ground back, the release writes it in the drag's one undo step.
JAGE_TEST(spline_tool, the_ground_follows_a_dragged_point_before_the_release) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-spline-live", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    over_terrain(s, 96);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    // the layer the near tile draws at a place, 64 m and 128 quads a chunk
    const auto layer = [&](double x, double z) {
        const double qx = x * 2, qz = z * 2;
        const auto cx = static_cast<std::uint32_t>(qx / 128), cz = static_cast<std::uint32_t>(qz / 128);
        const jage::terrain::RenderTile* tile = ed::scene_view(s).streamed()->terrain.terrain->near_terrain().tile(cx, cz);
        JAGE_CHECK(tile != nullptr);
        return tile == nullptr ? -1 : static_cast<int>(tile->quad(static_cast<int>(qx) % 128, static_cast<int>(qz) % 128));
    };
    // a layer that neither place shows before the river
    int river_layer = 0;
    while (river_layer == layer(96.2, 63.8) || river_layer == layer(96.2, 74.2)) ++river_layer;
    const ed::CommandResult made = s.run("spline.add", obj({{"points", [] { j::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(j::Value(j::Array{j::Value(48.0 + 12 * i), j::Value(60.0), j::Value(64.0)})); return j::Value(std::move(a)); }()}}));
    JAGE_CHECK(made.ok);
    if (!made.ok) { std::printf("    %s\n", made.error.c_str()); return; }
    const sc::LocalId river = sc::LocalId::parse(made.value.find("created")->as_string());
    JAGE_CHECK(s.run("spline.corridor.apply", obj({{"id", j::Value(river.str())}, {"terrain", j::Value(true)}, {"width", j::Value(6)}, {"shoulder", j::Value(6)}, {"step", j::Value(1)}, {"bed_layer", j::Value("layer-00" + std::to_string(river_layer))}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(river.str())})}})).ok && s.run("tool.spline").ok);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    JAGE_CHECK(s.run("spline.point.select", obj({{"id", j::Value(river.str())}, {"indices", j::Value(j::Array{j::Value(4)})}})).ok);
    ed::TerrainEditing* ground = ed::scene_view(s).terrain_editing();
    const auto height = [&](float x, float z) { float y = 0; JAGE_CHECK(ground->ground_height(x, z, y)); return y; };
    // one frame at least: an undo's ground is read with the next one
    const auto until_shown = [&] { for (int i = 0; i < 400 && (i == 0 || ground->corridor_busy() || ground->ground_behind()); ++i) { JAGE_CHECK(app.frame(0.016f) && ed::scene_view(s).render_now(error));  // a headless frame draws no Scene view
        std::this_thread::sleep_for(std::chrono::milliseconds(1)); } };
    const float w = 1000, h = 700;
    const auto on_screen = [&](float x, float y, float z, float& px, float& py) { const float at[3] = {x, y, z}; float depth = 0; JAGE_CHECK(ed::world_to_view(s.camera, w, h, at, px, py, depth)); };
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    on_screen(96, 60, 64, x0, y0);
    on_screen(96, 60, 74, x1, y1);
    const auto pointer = [&](const char* kind, float x, float y) { return ed::spline_tool_pointer(s, jage::ui::PointerEventRef{kind, x, y, 1, 0, 0, false, false, false}, x, y, w, h); };
    // the point moves in the view's plane, and the view looks down at a slant: the bed goes to the point's own height
    const std::string home = s.active()->name;
    const auto level = [&] { return static_cast<float>(s.document(home)->doc->find(river)->components.at("Spline").find("points")->as_array()[4].as_array()[1].as_double()); };
    const std::string before = ground_digest(tmp.path());
    const float wild = height(96, 80), bed = height(96, 64);
    const int wild_layer = layer(96.2, 74.2);
    JAGE_CHECK(std::fabs(bed - 60) < 0.05f && std::fabs(wild - 60) > 1 && layer(96.2, 63.8) == river_layer && wild_layer != river_layer);
    for (const bool release : {false, true}) {
        JAGE_CHECK(pointer("down", x0, y0));
        for (int i = 1; i <= 5; ++i) { (void)pointer("move", x0 + (x1 - x0) * static_cast<float>(i) / 5, y0 + (y1 - y0) * static_cast<float>(i) / 5); JAGE_CHECK(app.frame(0.016f)); }
        until_shown();
        const float moved = height(96, 76);
        std::printf("    button down: the point at %.2f m, the ground at the new bed's edge %.2f m, %llu steps asked and %llu shown, build at most %.2f ms, swap at most %.2f ms\n", static_cast<double>(level()), static_cast<double>(moved), static_cast<unsigned long long>(ground->corridor_stats().asked),
                    static_cast<unsigned long long>(ground->corridor_stats().shown), ground->corridor_stats().build_ms, ground->corridor_stats().show_ms);
        JAGE_CHECK(std::fabs(moved - level()) < 0.3f && height(96, 64) != bed && layer(96.2, 74.2) == river_layer && ground_digest(tmp.path()) == before);
        if (!release) JAGE_CHECK(ed::spline_tool_key(s, jage::platform::Key::Escape));
        else {
            // the release writes nothing itself: a job builds the ground, the view keeps the drag's, and the files come with a later frame
            JAGE_CHECK(pointer("up", x1, y1) && s.background_running("corridor-ground") && ground_digest(tmp.path()) == before && std::fabs(height(96, 76) - moved) < 0.01f);
            for (const jage::test::HangDeadline hang(30); s.background_running("corridor-ground") && hang.open();) JAGE_CHECK(app.frame(0.016f));
            JAGE_CHECK(!s.background_running("corridor-ground") && ground_digest(tmp.path()) != before && std::fabs(height(96, 76) - moved) < 0.01f);
        }
        until_shown();
        if (!release) JAGE_CHECK(ground_digest(tmp.path()) == before && height(96, 64) == bed && height(96, 80) == wild && layer(96.2, 74.2) == wild_layer);
    }
    JAGE_CHECK(ground_digest(tmp.path()) != before && std::fabs(height(96, 76) - level()) < 0.3f && layer(96.2, 74.2) == river_layer);
    JAGE_CHECK(s.run("edit.undo").ok && ground_digest(tmp.path()) == before);
    until_shown();
    JAGE_CHECK(height(96, 64) == bed && height(96, 80) == wild);
    const auto drag = [&] {
        JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(river.str())})}})).ok && s.run("tool.spline").ok);
        JAGE_CHECK(s.run("spline.point.select", obj({{"id", j::Value(river.str())}, {"indices", j::Value(j::Array{j::Value(4)})}})).ok);
        JAGE_CHECK(pointer("down", x0, y0));
        for (int i = 1; i <= 5; ++i) (void)pointer("move", x0 + (x1 - x0) * static_cast<float>(i) / 5, y0 + (y1 - y0) * static_cast<float>(i) / 5);
        JAGE_CHECK(pointer("up", x1, y1) && s.background_running("corridor-ground"));
    };
    const auto until_built = [&] { for (const jage::test::HangDeadline hang(30); s.background_running("corridor-ground") && hang.open();) JAGE_CHECK(app.frame(0.016f)); };
    // a click in another chunk while the ground is built: it is written under its river, and that chunk's spline of the same id gets no corridor
    const std::string there = "world/001_000";
    const ed::OpenDocument* chunk = s.load_scene(there, false, error);
    JAGE_CHECK(chunk != nullptr && home != there);
    if (chunk == nullptr || home == there) return;
    const bool has = chunk->doc->find(river) != nullptr;
    s.set_active(there);
    JAGE_CHECK(s.run("spline.add", obj({{has ? "entity" : "id", j::Value(river.str())}, {"position", j::Value(j::Array{j::Value(96.0), j::Value(60.0), j::Value(32.0)})}})).ok);
    const auto other = [&] { return s.document(there)->doc->find(river); };
    JAGE_CHECK(other() != nullptr && other()->components.contains("Spline"));
    s.set_active(home);
    drag();
    const ed::SelectionMark was = s.selection_mark();
    s.set_active(there);
    s.select_undoable({river}, river, &was);
    until_built();
    until_shown();
    JAGE_CHECK(s.active()->name == there && s.primary() == river && other() != nullptr && !other()->components.contains("SplineCorridor"));
    JAGE_CHECK(ground_digest(tmp.path()) != before && std::fabs(height(96, 76) - level()) < 0.3f);
    JAGE_CHECK(s.run("edit.undo").ok && ground_digest(tmp.path()) == before && s.active()->name == home);
    // a brush stroke begun while the ground is built stands on the finished ground
    drag();
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(4.0)}, {"strength", j::Value(2.0)}})).ok);
    ed::TerrainPoint on{};
    JAGE_CHECK(ground->point_at(x1, y1, w, h, on) && ground->begin_drag(on, false, error));
    until_built();
    ground->settle();
    const float flat = height(96, 74);
    ground->advance(20);
    const ed::CommandResult stroke = ground->end_drag();
    if (!stroke.ok) std::printf("    %s\n", stroke.error.c_str());
    ground->settle();
    JAGE_CHECK(stroke.ok && std::fabs(flat - level()) < 0.3f && height(96, 74) > flat + 0.05f);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok);
    ground->settle();
    JAGE_CHECK(ground_digest(tmp.path()) == before);
    // an undo right after the release takes the drag and its ground back, a save writes both
    for (const bool save : {false, true}) {
        drag();
        JAGE_CHECK(save ? s.save_all(error) : s.run("edit.undo").ok);
        JAGE_CHECK(!s.background_running("corridor-ground") && (ground_digest(tmp.path()) == before) != save);
    }
}

// Acceptance: a river that ends in a river of another chunk follows it in the edit's undo step, and a layer renamed in the palette is renamed
// in the corridors of every open chunk in the palette's step.
JAGE_TEST(spline_tool, a_river_follows_the_one_of_another_chunk_and_the_palette) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-spline-chunks", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    over_terrain(s, 96);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const auto run = [&](const char* name, j::Value args) { ed::CommandResult r = s.run(name, args); if (!r.ok) std::printf("    %s: %s\n", name, r.error.c_str()); JAGE_CHECK(r.ok); return r; };
    const auto triple = [](double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); };
    struct River { std::string document; sc::LocalId id; };
    const auto river = [&](const char* chunk, j::Value position, j::Value points, double width) {
        JAGE_CHECK(s.load_scene(chunk, false, error) != nullptr);
        s.set_active(chunk);
        const ed::CommandResult made = run("spline.add", obj({{"position", std::move(position)}, {"points", std::move(points)}}));
        const River out{s.active()->name, made.ok ? sc::LocalId::parse(made.value.find("created")->as_string()) : sc::LocalId{}};
        run("spline.sweep", obj({{"id", j::Value(out.id.str())}, {"preset", j::Value("river")}, {"widths", triple(width, width, width)}}));
        run("component.add", obj({{"id", j::Value(out.id.str())}, {"type", j::Value("Water")}, {"value", obj({{"kind", j::Value("River")}})}}));
        return out;
    };
    const River large = river("world/001_000", triple(96, 60, 16), j::Value(j::Array{triple(0, 0, 0), triple(0, 0, 44), triple(0, 0, 88)}), 8);
    const River side = river("world/000_000", triple(30, 60, 40), j::Value(j::Array{triple(0, 0, 0), triple(28, 0, 0), triple(58, 0, 0)}), 4);
    std::printf("    the rivers are in %s and %s\n", large.document.c_str(), side.document.c_str());
    JAGE_CHECK(large.document != side.document && s.document(side.document)->doc->find(side.id) != nullptr);
    run("spline.mouth", obj({{"id", j::Value(side.id.str())}}));
    const auto end = [&](std::size_t axis) { return s.document(side.document)->doc->find(side.id)->components.at("SplineMouth").find("end")->as_array()[axis].as_double(); };
    JAGE_CHECK(std::fabs(end(0) - 92) < 1e-2 && std::fabs(end(1) - 60) < 1e-2);
    s.set_active(large.document);
    std::size_t steps = s.undo_mark();
    run("spline.point.move", obj({{"id", j::Value(large.id.str())}, {"indices", triple(0, 1, 2)}, {"delta", triple(8, -1, 0)}}));
    JAGE_CHECK(s.undo_mark() == steps + 1 && s.active()->name == large.document && std::fabs(end(0) - 100) < 1e-2 && std::fabs(end(1) - 59) < 1e-2);
    JAGE_CHECK(s.undo().ok && std::fabs(end(0) - 92) < 1e-2 && std::fabs(end(1) - 60) < 1e-2);
    s.set_active(side.document);
    run("spline.corridor.apply", obj({{"id", j::Value(side.id.str())}, {"terrain", j::Value(true)}, {"shoulder", j::Value(4)}, {"step", j::Value(1)}, {"bed_layer", j::Value("layer-001")}}));
    const auto layer = [&] { return s.document(side.document)->doc->find(side.id)->components.at("SplineCorridor").find("bed_layer")->as_string(); };
    s.set_active(large.document);
    steps = s.undo_mark();
    const std::string ground = ground_digest(tmp.path());
    run("terrain.layer.rename", obj({{"index", j::Value(1)}, {"name", j::Value("river mud")}}));
    JAGE_CHECK(layer() == "river mud" && s.undo_mark() == steps + 1 && ground_digest(tmp.path()) == ground);
    JAGE_CHECK(s.undo().ok && layer() == "layer-001");
    // a bend made without a command has still to be followed: the renaming keeps that, and its step brings the ground
    s.set_active(side.document);
    run("entity.create", obj({{"name", j::Value("Stone")}}));
    JAGE_CHECK(s.apply(sc::cmd_set_property(side.id, "Spline", "points", j::Value(j::Array{triple(0, 0, 0), triple(28, 0, 6), triple(58, 0, 0)})), false).ok && ground_digest(tmp.path()) == ground);
    steps = s.undo_mark();
    run("terrain.layer.rename", obj({{"index", j::Value(1)}, {"name", j::Value("river mud")}}));
    JAGE_CHECK(layer() == "river mud" && s.undo_mark() == steps + 1 && ground_digest(tmp.path()) != ground);
}

// Bug: a client's object placed while the person drags a river's point went into the drag's undo step with the ground, and one undo of the
// person's took it away
JAGE_TEST(spline_tool, a_clients_object_stays_when_the_undo_of_a_dragged_river_takes_its_ground) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-spline-client", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    over_terrain(s, 96);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const ed::CommandResult made = s.run("spline.add", obj({{"points", [] { j::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(j::Value(j::Array{j::Value(48.0 + 12 * i), j::Value(60.0), j::Value(64.0)})); return j::Value(std::move(a)); }()}}));
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    const sc::LocalId river = sc::LocalId::parse(made.value.find("created")->as_string());
    const std::string home = s.active()->name;
    JAGE_CHECK(s.run("spline.corridor.apply", obj({{"id", j::Value(river.str())}, {"terrain", j::Value(true)}, {"width", j::Value(6)}, {"shoulder", j::Value(6)}, {"step", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(river.str())})}})).ok && s.run("tool.spline").ok);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const float w = 1000, h = 700;
    const auto on_screen = [&](float z) { const float at[3] = {96, 60, z}; std::array<float, 2> out{}; float depth = 0; JAGE_CHECK(ed::world_to_view(s.camera, w, h, at, out[0], out[1], depth)); return out; };
    const std::array<float, 2> from = on_screen(64), to = on_screen(74);
    const auto pointer = [&](const char* kind, float share) {
        const float x = from[0] + (to[0] - from[0]) * share, y = from[1] + (to[1] - from[1]) * share;
        return ed::spline_tool_pointer(s, jage::ui::PointerEventRef{kind, x, y, 1, 0, 0, false, false, false}, x, y, w, h);
    };
    ed::Seat client;
    client.name = "mcp-2";
    const auto place = [&](const char* name) { const ed::SeatScope scope(s, &client); JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value(name)}, {"transform", j::Value(true)}})).ok); };
    const auto take_back = [&] { const ed::SeatScope scope(s, &client); JAGE_CHECK(s.run("edit.undo").ok); };
    const auto stands = [&](const char* name) { return std::ranges::any_of(s.documents(), [&](const auto& d) { return d->doc->find_name(name) != nullptr; }); };
    const auto points = [&] { return j::write(*s.document(home)->doc->find(river)->components.at("Spline").find("points")); };
    const std::string before = ground_digest(tmp.path()), course = points();
    for (const bool released : {false, true}) {
        // the client's object comes with the button down, is taken back and placed again; then it comes while the ground of the release is still being built
        const char* const name = released ? "Barrel" : "Crate";
        JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(river.str())})}})).ok && s.run("tool.spline").ok);
        JAGE_CHECK(s.run("spline.point.select", obj({{"id", j::Value(river.str())}, {"indices", j::Value(j::Array{j::Value(4)})}})).ok);
        const std::size_t steps = s.undo_mark();
        JAGE_CHECK(pointer("down", 0));
        for (int i = 1; i <= 5; ++i) {
            (void)pointer("move", static_cast<float>(i) / 5);
            if (i == 4 && !released) take_back();
            if (i >= 3 && i <= 4 && !released) place(name);
        }
        JAGE_CHECK(pointer("up", 1) && s.background_running("corridor-ground"));
        if (released) place(name);
        for (const jage::test::HangDeadline hang(30); s.background_running("corridor-ground") && hang.open();) JAGE_CHECK(app.frame(0.016f));
        std::printf("    %s: %zu steps before the drag, %zu after it\n", name, steps, s.undo_mark());
        JAGE_CHECK(stands(name) && ground_digest(tmp.path()) != before && points() != course && s.undo_mark() == steps + 2);
        JAGE_CHECK(s.run("edit.undo").ok && stands(name) && ground_digest(tmp.path()) == before && points() == course);
        JAGE_CHECK(s.run("edit.redo").ok && stands(name) && ground_digest(tmp.path()) != before && points() != course);
        take_back();
        JAGE_CHECK(!stands(name) && ground_digest(tmp.path()) != before && s.run("edit.undo").ok && ground_digest(tmp.path()) == before && points() == course);
    }
}

// Bug: with a prefab open, a river that had to follow its water and a renamed layer joined every step of the world into one
JAGE_TEST(spline_tool, a_prefabs_edit_leaves_the_worlds_undo_steps_alone) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-spline-prefab", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    over_terrain(s, 96);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const auto run = [&](const char* name, j::Value args) { ed::CommandResult r = s.run(name, args); if (!r.ok) std::printf("    %s: %s\n", name, r.error.c_str()); JAGE_CHECK(r.ok); return r; };
    const auto triple = [](double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); };
    const auto river = [&](const char* chunk, j::Value position, j::Value points, double width) {
        JAGE_CHECK(s.load_scene(chunk, false, error) != nullptr);
        s.set_active(chunk);
        const ed::CommandResult made = run("spline.add", obj({{"position", std::move(position)}, {"points", std::move(points)}}));
        const sc::LocalId id = made.ok ? sc::LocalId::parse(made.value.find("created")->as_string()) : sc::LocalId{};
        run("spline.sweep", obj({{"id", j::Value(id.str())}, {"preset", j::Value("river")}, {"widths", triple(width, width, width)}}));
        run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Water")}, {"value", obj({{"kind", j::Value("River")}})}}));
        return id;
    };
    const std::string water = "world/001_000", home = "world/000_000";
    const sc::LocalId large = river(water.c_str(), triple(96, 60, 16), j::Value(j::Array{triple(0, 0, 0), triple(0, 0, 44), triple(0, 0, 88)}), 8);
    const sc::LocalId side = river(home.c_str(), triple(30, 60, 40), j::Value(j::Array{triple(0, 0, 0), triple(28, 0, 0), triple(58, 0, 0)}), 4);
    run("spline.mouth", obj({{"id", j::Value(side.str())}}));
    run("spline.corridor.apply", obj({{"id", j::Value(side.str())}, {"terrain", j::Value(true)}, {"shoulder", j::Value(4)}, {"step", j::Value(1)}, {"bed_layer", j::Value("layer-001")}}));
    const auto end = [&] { return s.document(home)->doc->find(side)->components.at("SplineMouth").find("end")->as_array()[0].as_double(); };
    const auto layer = [&] { return s.document(home)->doc->find(side)->components.at("SplineCorridor").find("bed_layer")->as_string(); };
    const auto steps = [&] { return s.world_editing()->undo.size(); };
    s.set_active(water);
    run("entity.create", obj({{"name", j::Value("Post")}, {"transform", j::Value(true)}}));
    run("prefab.create", obj({{"name", j::Value("Post")}}));
    s.set_active(water);
    // moved without a command: the river that ends here has still to follow
    JAGE_CHECK(s.apply(sc::cmd_set_property(large, "Spline", "points", j::Value(j::Array{triple(8, 0, 0), triple(8, 0, 44), triple(8, 0, 88)})), false).ok);
    const std::size_t made = steps();
    const std::string ground = ground_digest(tmp.path());
    JAGE_CHECK(made > 5 && std::fabs(end() - 92) < 1e-2);
    run("prefab.open", obj({{"path", j::Value("prefabs/Post")}}));
    JAGE_CHECK(!s.in_edited_world(s.active()->name) && s.active()->doc->find_name("Post") != nullptr);
    run("component.add", obj({{"id", j::Value(s.active()->doc->find_name("Post")->id.str())}, {"type", j::Value("Light")}}));
    std::printf("    %zu steps of the world before the prefab's edit, %zu after it\n", made, steps());
    JAGE_CHECK(steps() == made && std::fabs(end() - 92) < 1e-2 && ground_digest(tmp.path()) == ground);
    run("terrain.layer.rename", obj({{"index", j::Value(1)}, {"name", j::Value("river mud")}}));
    JAGE_CHECK(steps() == made + 1 && layer() == "river mud" && ground_digest(tmp.path()) == ground);
    // the next edit in the world brings the river's end and its ground along, in its own step
    s.set_active(water);
    run("entity.create", obj({{"name", j::Value("Stone")}}));
    JAGE_CHECK(steps() == made + 2 && std::fabs(end() - 100) < 1e-2 && ground_digest(tmp.path()) != ground);
    run("edit.undo", obj({}));
    JAGE_CHECK(steps() == made + 1 && s.document(water)->doc->find_name("Stone") == nullptr && std::fabs(end() - 92) < 1e-2 && ground_digest(tmp.path()) == ground && layer() == "river mud");
    run("edit.undo", obj({}));
    JAGE_CHECK(steps() == made && layer() == "layer-001");
}

// Acceptance: a point's bed, bank and depth have handles in the view; a drag of each sets that number there, with the ground, in one undo step.
JAGE_TEST(spline_tool, bed_bank_and_depth_are_dragged_at_a_point) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-spline-handles", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    over_terrain(s, 96);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const ed::CommandResult made = s.run("spline.add", obj({{"points", [] { j::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(j::Value(j::Array{j::Value(48.0 + 12 * i), j::Value(25.0), j::Value(64.0)})); return j::Value(std::move(a)); }()}}));
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    const sc::LocalId river = sc::LocalId::parse(made.value.find("created")->as_string());
    JAGE_CHECK(s.run("spline.corridor.apply", obj({{"id", j::Value(river.str())}, {"terrain", j::Value(true)}, {"width", j::Value(6)}, {"shoulder", j::Value(6)}, {"depth", j::Value(2)}, {"mode", j::Value("Carve")}, {"step", j::Value(1)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(river.str())})}})).ok && s.run("tool.spline").ok);
    JAGE_CHECK(s.run("spline.point.select", obj({{"id", j::Value(river.str())}, {"indices", j::Value(j::Array{j::Value(4)})}})).ok);
    // from the side, so that up and across are both seen
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(110.0)}, {"y", j::Value(55.0)}, {"z", j::Value(104.0)}, {"yaw", j::Value(0.33)}, {"pitch", j::Value(-0.62)}, {"fov", j::Value(60.0)}})).ok);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    const float w = 1000, h = 700;
    const auto on_screen = [&](float x, float y, float z) { const float at[3] = {x, y, z}; std::array<float, 2> out{}; float depth = 0; JAGE_CHECK(ed::world_to_view(s.camera, w, h, at, out[0], out[1], depth)); return out; };
    const auto pointer = [&](const char* kind, std::array<float, 2> at) { return ed::spline_tool_pointer(s, jage::ui::PointerEventRef{kind, at[0], at[1], 1, 0, 0, false, false, false}, at[0], at[1], w, h); };
    const auto number = [&](const char* list) { const j::Value* v = s.active()->doc->find(river)->components.at("SplineCorridor").find(list); return v != nullptr && v->as_array().size() == 9 ? v->as_array()[4].as_double() : -1; };
    struct Drag { const char* list; ed::SplineToolHit::Kind kind; float from[3], to[3]; double value; };
    // the river lies below the ground around it: a cut's banks change only ground that is higher
    const Drag drags[] = {{"widths", ed::SplineToolHit::Kind::Bed, {96, 23, 67}, {96, 23, 69}, 10}, {"shoulders", ed::SplineToolHit::Kind::Bank, {96, 25, 73}, {96, 25, 77}, 10}, {"depths", ed::SplineToolHit::Kind::Depth, {96, 23, 64}, {96, 20, 64}, 5}};
    for (const Drag& d : drags) {
        float from[3] = {d.from[0], d.from[1], d.from[2]}, to[3] = {d.to[0], d.to[1], d.to[2]};
        const std::array<float, 2> a = on_screen(from[0], from[1], from[2]), b = on_screen(to[0], to[1], to[2]);
        const std::string before = ground_digest(tmp.path());
        const ed::SplineToolHit hit = ed::spline_tool_hit(s, w, h, a[0], a[1]);
        JAGE_CHECK(hit.kind == d.kind && hit.index == 4);
        JAGE_CHECK(pointer("down", a));
        for (int i = 1; i <= 4; ++i) { const float t = static_cast<float>(i) / 4; (void)pointer("move", {a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t}); JAGE_CHECK(app.frame(0.016f)); }
        JAGE_CHECK(ground_digest(tmp.path()) == before && pointer("up", b));
        s.finish_background_job("corridor-ground");
        const std::string after = ground_digest(tmp.path());
        std::printf("    %s at the point %.3f (%.0f asked)\n", d.list, number(d.list), d.value);
        JAGE_CHECK(std::fabs(number(d.list) - d.value) < 0.05 && after != before);
        JAGE_CHECK(s.run("edit.undo").ok && ground_digest(tmp.path()) == before && number(d.list) < 0);
        JAGE_CHECK(s.run("edit.redo").ok && ground_digest(tmp.path()) == after);
        JAGE_CHECK(s.run("edit.undo").ok && ground_digest(tmp.path()) == before);  // each handle is taken where the corridor was made with it
    }
}

// An annotation over a streamed world with an unsaved stroke and a dirty scene reaches the inbox, and Share writes its path.
JAGE_TEST(annotate, a_save_and_a_share_work_over_a_streamed_world_with_unsaved_edits) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-annotate-streamed", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    TerrainBench bench(tmp.path());
    ed::Session& s = bench.s;
    ed::EditorApp& app = *bench.app;
    if (bench.tool == nullptr || !bench.mouse) return;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(12.0)}, {"strength", j::Value(30.0)}})).ok);
    bench.place();
    const std::uint64_t edits = s.edit_count();
    bench.mouse->send(p::EventType::MouseDown, 0.45f, 0.5f);
    bench.mouse->send(p::EventType::MouseMove, 0.55f, 0.5f);
    bench.mouse->send(p::EventType::MouseUp, 0.55f, 0.5f);
    bench.tool->settle();
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Unsaved")}})).ok);
    JAGE_CHECK(s.world_editing() != nullptr && s.active() != nullptr && s.active()->dirty && s.edit_count() >= edits + 2);
    const auto click = [&](const char* name) {
        const jage::ui::Element* e = app.main_window().doc->root().find(name);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const jage::ui::Rect r = e->box().world;
        p::Event ev;
        ev.x = r.x + r.width / 2;
        ev.y = r.y + r.height / 2;
        for (const p::EventType t : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) { ev.type = t; app.handle_event(ev); }
        JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
    };
    namespace ann = jage::player::annotate;
    for (const char* button : {"vp-ann-save", "vp-ann-share"}) {
        JAGE_CHECK(s.run("annotate.open").ok);
        bench.place();
        bench.mouse->send(p::EventType::MouseDown, 0.5f, 0.5f);
        bench.mouse->send(p::EventType::MouseUp, 0.5f, 0.5f);
        const std::size_t before = ann::list_inbox(tmp.path(), "project").size();
        click(button);
        const std::vector<ann::InboxEntry> kept = ann::list_inbox(tmp.path(), "project");
        std::printf("    %s: %zu then %zu annotations, active %d\n", button, before, kept.size(), ed::viewport_annotate_state(s).active);
        JAGE_CHECK(kept.size() == before + 1);
        for (const ann::InboxEntry& e : kept) JAGE_CHECK(e.annotation.pins.size() == 1 && e.annotation.world.streamed_world == "world");
    }
    ann::Latest latest;
    JAGE_CHECK(ann::read_latest(ann::project_root(tmp.path()), latest, error) && p::exists(p::join(ann::project_root(tmp.path()), latest.annotated_rel)));
    // the unsaved work is as it was
    JAGE_CHECK(s.active()->dirty);
}

// Mouse drags of the terrain tool over the corner of four chunks: the ground follows while the button is down, a drag is one undo step,
// Escape leaves nothing, and the session's log replays to the same files.
JAGE_TEST(terrain_tool, a_mouse_drag_paints_the_ground_as_one_undo_step_and_replays_byte_identically) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-tool", false), copy("editor-terrain-tool-replay", false);
    (void)make_terrain_world(tmp.path());
    (void)make_terrain_world(copy.path());
    std::string error;
    TerrainBench bench(tmp.path());
    ed::Session& s = bench.s;
    ed::EditorApp& app = *bench.app;
    ed::TerrainEditing* tool = bench.tool;
    if (tool == nullptr || !bench.mouse) return;
    const std::string log = p::join(tmp.path(), "session.jsonl");
    s.set_command_log(log);
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(12.0)}, {"strength", j::Value(30.0)}})).ok);
    bench.place();
    Mouse& mouse = *bench.mouse;
    const std::string untouched = ground_digest(tmp.path());
    float before = 0, live = 0, kept = 0, undone = 0;
    JAGE_CHECK(tool->ground_height(64.0f, 64.0f, before));

    // raise: the physics ground is up before the button is
    mouse.send(p::EventType::MouseDown, 0.45f, 0.5f);
    for (int i = 0; i <= 10; ++i) mouse.send(p::EventType::MouseMove, 0.45f + 0.01f * static_cast<float>(i), 0.5f);
    tool->settle();
    JAGE_CHECK(tool->dragging() && tool->ground_height(64.0f, 64.0f, live) && live > before + 1 && ground_digest(tmp.path()) == untouched);
    const std::uint64_t edits = s.edit_count();
    mouse.send(p::EventType::MouseUp, 0.55f, 0.5f);
    tool->settle();
    JAGE_CHECK(!tool->dragging() && s.edit_count() == edits + 1 && tool->ground_height(64.0f, 64.0f, kept) && kept >= live);
    const std::string raised = ground_digest(tmp.path());
    JAGE_CHECK(std::count(raised.begin(), raised.end(), '\n') == 4);

    // flatten takes the ground's height where it starts
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("flatten")}, {"strength", j::Value(1.0)}, {"falloff", j::Value("constant")}})).ok);
    ed::TerrainPoint from;
    JAGE_CHECK(tool->point_at(0.4f * mouse.canvas.width, 0.5f * mouse.canvas.height, mouse.canvas.width, mouse.canvas.height, from));
    mouse.send(p::EventType::MouseDown, 0.4f, 0.5f);
    mouse.send(p::EventType::MouseMove, 0.5f, 0.5f);
    mouse.send(p::EventType::MouseUp, 0.5f, 0.5f);
    tool->settle();
    float flat = 0;
    JAGE_CHECK(tool->ground_height(64.0f, 64.0f, flat) && std::fabs(flat - from.y) < 0.02f);
    const std::string flattened = ground_digest(tmp.path());

    // Escape: the ground and the files as they were, no step
    const std::uint64_t steps = s.edit_count();
    mouse.send(p::EventType::MouseDown, 0.5f, 0.5f);
    mouse.send(p::EventType::MouseMove, 0.6f, 0.6f);
    bench.key(p::Key::Escape);
    mouse.send(p::EventType::MouseUp, 0.6f, 0.6f);
    tool->settle();
    JAGE_CHECK(!tool->dragging() && s.edit_count() == steps && ground_digest(tmp.path()) == flattened && tool->ground_height(64.0f, 64.0f, undone) && undone == flat);

    // another client's stroke no frame has shown yet: a drag begun over it paints on top, Escape gives that stroke's ground back
    s.set_command_log({});
    JAGE_CHECK(s.run("terrain.raise", obj({{"x", j::Value(128.0)}, {"z", j::Value(128.0)}, {"radius", j::Value(8.0)}, {"strength", j::Value(5.0)}, {"falloff", j::Value("constant")}})).ok);
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"strength", j::Value(30.0)}})).ok);
    mouse.send(p::EventType::MouseDown, 0.5f, 0.5f);
    mouse.send(p::EventType::MouseMove, 0.5f, 0.51f);
    tool->settle();
    float over = 0, beneath = 0;
    JAGE_CHECK(tool->dragging() && tool->ground_height(64.0f, 64.0f, over) && over > flat + 5);
    bench.key(p::Key::Escape);
    tool->settle();
    JAGE_CHECK(tool->ground_height(64.0f, 64.0f, beneath) && std::fabs(beneath - flat - 5) < 0.02f);
    JAGE_CHECK(s.undo().ok && ground_digest(tmp.path()) == flattened);
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("flatten")}})).ok);

    // a drag whose release never comes, the window loses the focus or play is pressed, ends as its one undo step
    s.set_command_log({});
    for (const bool blur : {true, false}) {
        mouse.send(p::EventType::MouseDown, 0.5f, 0.45f);
        mouse.send(p::EventType::MouseMove, 0.5f, 0.6f);
        JAGE_CHECK(tool->dragging());
        p::Event lost;
        lost.type = p::EventType::WindowBlur;
        if (blur) app.handle_event(lost);
        else { JAGE_CHECK(s.play(error)); s.stop(); }
        tool->settle();
        JAGE_CHECK(!tool->dragging() && ground_digest(tmp.path()) != flattened && s.undo().ok && ground_digest(tmp.path()) == flattened);
    }
    JAGE_CHECK(s.undo().ok && ground_digest(tmp.path()) == raised && s.undo().ok && ground_digest(tmp.path()) == untouched);
    JAGE_CHECK(ed::scene_view(s).render_now(error));
    tool->settle();
    JAGE_CHECK(tool->ground_height(64.0f, 64.0f, undone) && undone == before);

    ed::Session other;
    other.autosave_enabled = false;
    std::size_t applied = 0;
    JAGE_CHECK(other.open_project(copy.path(), error) && other.open_scene("world", error) != nullptr);
    const bool replayed = other.replay(log, applied, error);
    if (!replayed) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(replayed && applied == 2 && ground_digest(copy.path()) == flattened);
}

// The button is down over the ground when the graphics device goes: the stroke is its undo step, and a second loss finds the next stroke in the files too.
JAGE_TEST(terrain_tool, a_stroke_held_over_a_lost_device_is_its_undo_step) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-device-lost", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    ed::Session& s = bench.s;
    ed::EditorApp& app = *bench.app;
    if (bench.tool == nullptr || !bench.mouse) return;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(12.0)}, {"strength", j::Value(30.0)}})).ok);
    bench.place();
    const auto hold = [&] {
        bench.mouse->send(p::EventType::MouseDown, 0.45f, 0.5f);
        for (int i = 0; i <= 5; ++i) bench.mouse->send(p::EventType::MouseMove, 0.45f + 0.02f * static_cast<float>(i), 0.5f);
        const ed::TerrainEditing* tool = ed::scene_view(s).terrain_editing();
        return tool != nullptr && tool->dragging();
    };
    const auto settled = [&] { if (ed::TerrainEditing* t = ed::scene_view(s).terrain_editing(); t != nullptr) t->settle(); return ground_digest(tmp.path()); };
    const std::string untouched = settled();
    const std::uint64_t edits = s.edit_count();
    JAGE_CHECK(hold());
    if (!lose_device(app)) return;
    const bool went_on = app.frame(0.016f);
    JAGE_CHECK(went_on && app.device_lost().empty());
    if (!went_on) return;
    bench.mouse->send(p::EventType::MouseUp, 0.55f, 0.5f);
    JAGE_CHECK(open_terrain(s).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const std::string painted = settled();
    JAGE_CHECK(s.edit_count() == edits + 1 && painted != untouched);
    JAGE_CHECK(s.undo().ok && settled() == untouched && s.redo().ok && settled() == painted);
    bench.place();
    JAGE_CHECK(hold());
    const std::uint64_t before = s.edit_count();
    JAGE_CHECK(lose_device(app) && !app.frame(0.016f) && !app.device_lost().empty());
    JAGE_CHECK(s.edit_count() == before + 1);
}

// A region by the mouse: corners clicked, the ring closed on its first corner, a hole drawn as a lasso, Enter; the hole keeps its ground,
// one undo gives the files back, and an outline that crosses itself is refused with its edge named.
JAGE_TEST(terrain_tool, a_region_is_drawn_by_clicks_and_a_lasso_and_applied_as_one_undo_step) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-region", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr || !bench.mouse) return;
    ed::Session& s = bench.s;
    ed::TerrainEditing& tool = *bench.tool;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("flatten")}, {"height", j::Value(60.0)}})).ok && s.run("terrain.outline", obj({{"drawing", j::Value(true)}, {"mode", j::Value("fill")}})).ok);
    bench.place();
    Mouse& mouse = *bench.mouse;
    const auto click = [&](float x, float y) { mouse.send(p::EventType::MouseDown, x, y); mouse.send(p::EventType::MouseUp, x, y); };
    const ed::TerrainOutline& line = ed::terrain_brush(s).outline;
    // crossing itself: refused, Backspace and Escape take it away
    for (const auto& [x, y] : {std::pair{0.35f, 0.3f}, {0.65f, 0.7f}, {0.65f, 0.3f}, {0.35f, 0.7f}}) click(x, y);
    bench.key(p::Key::Enter);
    JAGE_CHECK(line.rings.size() == 1 && !line.issue.empty() && line.issue_ring == 0 && line.issue_edge >= 0 && !s.run("terrain.outline.apply").ok);
    bench.key(p::Key::Backspace);
    JAGE_CHECK(line.rings.empty() && line.open.points.size() == 4);
    bench.key(p::Key::Escape);
    JAGE_CHECK(line.empty() && line.issue.empty());
    // a square over the chunks' corner, closed on its first corner
    for (const auto& [x, y] : {std::pair{0.35f, 0.25f}, {0.65f, 0.25f}, {0.65f, 0.75f}, {0.35f, 0.75f}, {0.35f, 0.25f}}) click(x, y);
    JAGE_CHECK(line.rings.size() == 1 && line.rings.front().points.size() == 4 && line.open.points.empty() && line.issue.empty());
    // the hole: a lasso around the middle
    mouse.send(p::EventType::MouseDown, 0.55f, 0.5f);
    for (int i = 1; i <= 24; ++i) mouse.send(p::EventType::MouseMove, 0.5f + 0.05f * std::cos(static_cast<float>(i) * 0.26f), 0.5f + 0.08f * std::sin(static_cast<float>(i) * 0.26f));
    mouse.send(p::EventType::MouseUp, 0.55f, 0.5f);
    JAGE_CHECK(line.rings.size() == 2 && line.issue.empty());
    {
        // the tool's two bars and the outline over the ground
        std::string error;
        settle(s);
        std::vector<std::uint8_t> window, pixels, ref;
        JAGE_CHECK(bench.app->frame(0.016f) && bench.app->screenshot(window, error) && window.size() == std::size_t{1280} * 800 * 4);
        const jage::ui::Rect panel = bench.app->main_window().doc->root().find("panel-viewport")->box().world;
        const std::size_t x = static_cast<std::size_t>(panel.x), width = static_cast<std::size_t>(panel.width);
        for (std::size_t y = static_cast<std::size_t>(panel.y); y < static_cast<std::size_t>(panel.y + panel.height) && window.size() == std::size_t{1280} * 800 * 4; ++y)
            pixels.insert(pixels.end(), window.begin() + static_cast<std::ptrdiff_t>((y * 1280 + x) * 4), window.begin() + static_cast<std::ptrdiff_t>((y * 1280 + x + width) * 4));
        if (bench.app->device()->capabilities().backend == jage::rhi::Backend::Metal) {
            const std::string file = std::string(JAGE_EDITOR_REFS) + "/terrain-tool.rgba";
            if (jage::test::load_reference(file, pixels, ref, true)) {
                const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 3);
                if (diff != 0) { std::printf("    %zu bytes differ from the reference of %zu x %.0f\n", diff, width, static_cast<double>(panel.height)); jage::test::keep_actual(file, pixels); }
                JAGE_CHECK(diff == 0);
            }
        }
    }
    const std::string untouched = ground_digest(tmp.path());
    float centre = 0, corner = 0, kept = 0, filled = 0;
    ed::TerrainPoint inside;
    JAGE_CHECK(tool.point_at(0.4f * mouse.canvas.width, 0.35f * mouse.canvas.height, mouse.canvas.width, mouse.canvas.height, inside));
    JAGE_CHECK(tool.ground_height(64.0f, 64.0f, centre) && tool.ground_height(inside.x, inside.z, corner) && corner < 59);
    const std::uint64_t edits = s.edit_count();
    bench.key(p::Key::Enter);
    tool.settle();
    JAGE_CHECK(s.edit_count() == edits + 1 && tool.ground_height(64.0f, 64.0f, kept) && std::fabs(kept - centre) < 1e-4f && tool.ground_height(inside.x, inside.z, filled) && std::fabs(filled - 60) < 0.02f);
    const std::string applied = ground_digest(tmp.path());
    JAGE_CHECK(std::count(applied.begin(), applied.end(), '\n') == 4 && s.undo().ok && ground_digest(tmp.path()) == untouched);

    // the same outline as the source of a copy: moved and turned on the gizmo, Escape takes a held drag back, Enter lays it down, Escape ends it
    const ed::TerrainCopyMode& copy = ed::terrain_brush(s).copy;
    JAGE_CHECK(s.run("terrain.copy.mode", obj({{"active", j::Value(true)}, {"height_offset", j::Value(0.0)}, {"falloff", j::Value(4.0)}, {"paint", j::Value(false)}})).ok);
    bench.place();
    JAGE_CHECK(copy.active && copy.preview.size() == 2 && copy.issue.empty() && bench.app->main_window().doc->root().find("viewport-copy-bar") != nullptr);
    const auto on_view = [&](float x, float y, float z) {
        const ed::GizmoFrame f = tool.copy_gizmo(mouse.canvas.height);
        const float at[3] = {f.origin[0] + f.size * x, f.origin[1] + f.size * y, f.origin[2] + f.size * z};
        std::array<float, 2> v{};
        float depth = 0;
        JAGE_CHECK(f.valid && f.ground && ed::world_to_view(s.camera, mouse.canvas.width, mouse.canvas.height, at, v[0], v[1], depth));
        return std::array<float, 2>{v[0] / mouse.canvas.width, v[1] / mouse.canvas.height};
    };
    const std::array<double, 2> stood{copy.spec.target_x, copy.spec.target_z};
    const std::array<float, 2> arrow = on_view(0.55f, 0, 0), along = on_view(1.0f, 0, 0);
    mouse.send(p::EventType::MouseDown, arrow[0], arrow[1]);
    mouse.send(p::EventType::MouseMove, along[0], along[1]);
    JAGE_CHECK(copy.handle == ed::GizmoHandle::MoveX && copy.spec.target_x > stood[0] + 0.5 && copy.spec.target_z == stood[1]);
    bench.key(p::Key::Escape);
    JAGE_CHECK(copy.active && copy.handle == ed::GizmoHandle::None && copy.spec.target_x == stood[0]);
    mouse.send(p::EventType::MouseUp, along[0], along[1]);
    mouse.send(p::EventType::MouseDown, arrow[0], arrow[1]);
    mouse.send(p::EventType::MouseMove, along[0], along[1]);
    mouse.send(p::EventType::MouseUp, along[0], along[1]);
    JAGE_CHECK(copy.handle == ed::GizmoHandle::None && copy.spec.target_x > stood[0] + 0.5);
    const std::array<float, 2> ring = on_view(0.7071f, 0, 0.7071f), turned = on_view(0.5f, 0, 0.866f);
    mouse.send(p::EventType::MouseDown, ring[0], ring[1]);
    mouse.send(p::EventType::MouseMove, turned[0], turned[1]);
    mouse.send(p::EventType::MouseUp, turned[0], turned[1]);
    JAGE_CHECK(copy.spec.angle > 5 && copy.spec.angle < 40);  // from +x towards +z
    const std::uint64_t before_copy = s.edit_count();
    bench.key(p::Key::Enter);
    tool.settle();
    JAGE_CHECK(s.edit_count() == before_copy + 1 && ground_digest(tmp.path()) != untouched && s.undo().ok && ground_digest(tmp.path()) == untouched);
    bench.key(p::Key::Escape);
    JAGE_CHECK(!copy.active && line.drawing && line.rings.size() == 2);
}

// Bug: an Enter while the copy before it ran waited without its pose and laid the area down where the gizmo stood by then
JAGE_TEST(terrain_tool, an_enter_during_a_copy_lays_the_next_one_down_where_the_gizmo_stood) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own && jage::jobs::started()) jage::jobs::stop(); } } const pool;
    const jage::test::TempDir tmp("editor-terrain-copies", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr) return;
    ed::Session& s = bench.s;
    const std::string untouched = ground_digest(tmp.path());
    const auto corner = [](double x, double z) { return j::Value(j::Array{j::Value(x), j::Value(z)}); };
    JAGE_CHECK(s.run("terrain.outline", obj({{"outline", j::Value(j::Array{corner(20, 20), corner(44, 20), corner(44, 44), corner(20, 44)})}})).ok);
    // each target lies in one chunk of 128 quads
    const auto drag_to = [&](double x, double z) {
        return s.run("terrain.copy.mode", obj({{"active", j::Value(true)}, {"target_x", j::Value(x)}, {"target_z", j::Value(z)}, {"height_offset", j::Value(6.0)}, {"falloff", j::Value(0.0)}, {"paint", j::Value(false)}})).ok;
    };
    s.frame_loop = s.watch_in_background = true;
    JAGE_CHECK(drag_to(160, 40));
    const ed::CommandResult first = s.run("terrain.copy.apply");
    JAGE_CHECK(first.ok && first.later != nullptr && !s.files_running().empty() && drag_to(40, 160));
    const ed::CommandResult second = s.run("terrain.copy.apply");
    JAGE_CHECK(second.ok && second.later != nullptr && !s.files_running().empty() && drag_to(160, 160));
    for (const ed::CommandResult& r : {first, second}) {
        ed::CommandResult out = ed::CommandResult::fail("no answer");
        for (const jage::test::HangDeadline end(60); r.later != nullptr && !r.later(s, out) && end.open(); p::sleep_ns(1'000'000)) s.tick(0.016f);
        if (!out.ok) std::printf("    %s\n", out.error.c_str());
        JAGE_CHECK(out.ok);
    }
    s.finish_background();
    s.frame_loop = s.watch_in_background = false;
    const std::string both = ground_digest(tmp.path());
    std::printf("%s", both.c_str());
    JAGE_CHECK(untouched.empty() && both.find("001_000 ") != std::string::npos && both.find("000_001 ") != std::string::npos && std::count(both.begin(), both.end(), '\n') == 2);
    JAGE_CHECK(s.undo().ok && s.undo().ok && ground_digest(tmp.path()) == untouched);
}

JAGE_TEST(terrain_tool, an_edit_of_many_chunks_is_shown_over_frames_from_the_camera_outwards) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-spread", false);
    (void)make_terrain_world(tmp.path(), nullptr, 6, 3);
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr || !bench.mouse) return;
    ed::Session& s = bench.s;
    const auto codes = [&] {
        std::vector<int> out;  // the middle of each chunk as its near tile holds it, -1 without one
        for (std::uint32_t z = 0; z < 3; ++z) for (std::uint32_t x = 0; x < 6; ++x) { const jage::terrain::RenderTile* tile = ed::scene_view(s).streamed()->terrain.terrain->near_terrain().tile(x, z); out.push_back(tile != nullptr ? static_cast<int>(tile->code(64, 64)) : -1); }
        return out;
    };
    const auto off = [&](const std::vector<int>& from) { const std::vector<int> now = codes(); std::size_t n = 0; for (std::size_t i = 0; i < now.size(); ++i) n += now[i] != from[i] ? 1u : 0u; return n; };
    const std::vector<int> flat = codes();
    const auto shown = static_cast<std::size_t>(std::count_if(flat.begin(), flat.end(), [](int c) { return c >= 0; }));
    JAGE_CHECK(flat[6] >= 0 && flat[7] >= 0 && shown > 4);
    JAGE_CHECK(s.run("terrain.raise", obj({{"x", j::Value(384)}, {"z", j::Value(192)}, {"radius", j::Value(600)}, {"strength", j::Value(0.1875)}, {"falloff", j::Value("constant")}})).ok);  // its highest place is 0.22 m under the top of the range
    // no frame has time for it: it waits, then comes chunk by chunk, the nearest to the camera first
    jage::core::FrameBudget none(0);
    bench.tool->spread_ns = 0;  // one chunk a step on every machine
    for (int i = 1; i < 8; ++i) bench.tool->before_frame(&none);
    JAGE_CHECK(off(flat) == 0 && bench.tool->active() && bench.tool->ground_behind());
    bench.tool->before_frame(&none);
    const std::vector<int> first = codes();
    JAGE_CHECK(off(flat) == 1 && (first[6] > flat[6] || first[7] > flat[7]));  // the camera stands at z 64.5, over the edge between them
    // a camera that moves meanwhile has the chunk under it next
    std::size_t under = 0;
    for (std::size_t i = 0; i < flat.size(); ++i) if (flat[i] >= 0 && first[i] == flat[i]) under = i;
    s.camera.x = 64.0f * static_cast<float>(under % 6) + 32.0f;
    s.camera.z = 64.0f * static_cast<float>(under / 6) + 32.0f;
    for (int i = 0; i < 8; ++i) bench.tool->before_frame(&none);
    JAGE_CHECK(under > 7 && off(flat) == 2 && codes()[under] > flat[under]);
    for (int i = 0; i < 8 * 18; ++i) bench.tool->before_frame(&none);
    JAGE_CHECK(off(flat) == shown);
    JAGE_CHECK(s.undo().ok);
    bench.tool->before_frame();
    JAGE_CHECK(off(flat) == 0);
}

namespace {
// Every terrain file of the world, by chunk and name.
std::string terrain_files(const std::string& dir) {
    std::string all;
    std::vector<p::FileInfo> chunks;
    JAGE_CHECK(p::list_directory(p::join(dir, "scenes/world/chunks"), chunks));
    for (const p::FileInfo& e : chunks)
        for (const char* f : {"terrain.heights", "terrain.sculpt", "terrain.paint", "terrain.blend", "terrain.holes"}) {
            std::vector<std::uint8_t> bytes;
            if (p::read_file(p::join(p::join(p::join(dir, "scenes/world/chunks"), e.name), f), bytes)) all += e.name + "/" + f + " " + jage::core::sha256(bytes).hex() + "\n";
        }
    return all;
}
// The chunks near the camera whose package in the view differs from one baked from the files now.
std::size_t stale_packages(ed::Session& s, std::size_t& compared) {
    ed::StreamedWorld& w = *ed::scene_view(s).streamed();
    std::size_t stale = 0;
    compared = 0;
    for (std::uint32_t u = 0; u < w.index.chunk_count(); ++u) {
        if (!w.residency.activated(u)) continue;
        std::vector<std::uint8_t> held;
        std::string error, dir;
        JAGE_CHECK(w.read_package(u, held, error));
        jage::streaming::ClientPackage package;
        const bool read = jage::streaming::decode_client_package(held, package, error) && s.project()->scene_path(w.unit_document(u), "", dir, error);
        if (!read) std::printf("    chunk %s: %s\n", std::string(w.index.unit_name(u)).c_str(), error.c_str());
        JAGE_CHECK(read);
        if (!read) { ++stale; continue; }
        jage::streaming::ChunkSlot slot = jage::streaming::chunk_slot(w.index, w.index.unit_chunk(u));
        slot.chunk = u; slot.grid = &w.grid; slot.terrain = &w.terrain_block; slot.root = s.project()->resolved_root().get();
        std::vector<std::uint8_t> fresh;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(jage::streaming::bake_client_terrain(dir, slot, fresh, issues));
        ++compared;
        const std::size_t size = package.terrain_bytes;
        const auto* at = reinterpret_cast<const std::uint8_t*>(package.terrain.head);
        std::vector<std::uint16_t> soft;
        JAGE_CHECK(jage::streaming::bake_client_blend(dir, slot, soft, issues));
        const auto& blend = package.terrain.blend;
        if (!at || fresh.size() != size || std::memcmp(at, fresh.data(), size) != 0 || !std::equal(soft.begin(), soft.end(), blend.begin(), blend.end())) ++stale;
    }
    return stale;
}
double green(const std::vector<std::uint8_t>& rgba) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) n += rgba[i + 1] > 60 && rgba[i] < rgba[i + 1] / 2 && rgba[i + 2] < rgba[i + 1] / 2 ? 1u : 0u;
    return static_cast<double>(n) / (static_cast<double>(rgba.size()) / 4);
}
}  // namespace

JAGE_TEST(terrain_tool, a_release_and_the_next_press_in_one_frame_keep_two_distinct_paint_or_hole_strokes) {
    if (!jage::test::require_native_backend("terrain mouse releases")) return;
    const jage::test::TempDir tmp("editor-brush-release", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (!bench.mouse || bench.tool == nullptr) return;
    ed::Session& s = bench.s;
    Mouse& mouse = *bench.mouse;
    for (const char* brush : {"paint", "hole"}) {
        JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value(brush)}, {"radius", j::Value(4.0)}, {"strength", j::Value(1.0)},
            {"layer", j::Value(2)}, {"falloff", j::Value("constant")}})).ok);
        bench.place();
        const std::string before = terrain_files(tmp.path());
        const std::uint64_t edits = s.edit_count();
        mouse.send(p::EventType::MouseDown, 0.44f, 0.5f);
        JAGE_CHECK(bench.tool->dragging());
        const std::int64_t start = p::monotonic_ns();
        mouse.post(p::EventType::MouseUp, 0.44f, 0.5f);
        const double ms = static_cast<double>(p::monotonic_ns() - start) / 1e6;
        mouse.send(p::EventType::MouseDown, 0.56f, 0.5f);
        std::printf("    %s release %.3f ms, next drag active %d\n", brush, ms, bench.tool->dragging() ? 1 : 0);
        JAGE_CHECK(bench.tool->dragging() && s.edit_count() == edits + 1);
        mouse.send(p::EventType::MouseMove, 0.60f, 0.5f);
        mouse.send(p::EventType::MouseUp, 0.60f, 0.5f);
        bench.tool->settle();
        const std::string both = terrain_files(tmp.path());
        JAGE_CHECK(!bench.tool->dragging() && s.edit_count() == edits + 2 && both != before);
        JAGE_CHECK(s.undo().ok);
        bench.tool->settle();
        const std::string first = terrain_files(tmp.path());
        JAGE_CHECK(first != both && first != before);
        JAGE_CHECK(s.undo().ok);
        bench.tool->settle();
        JAGE_CHECK(terrain_files(tmp.path()) == before);
    }
}

namespace {
// A pen over the Scene view, in parts of it, as the window system sends it.
p::Event pen_at(const Mouse& mouse, p::EventType type, float x, float y, float pressure, bool eraser = false) {
    p::Event e;
    e.type = type;
    e.pointer_kind = p::PointerKind::Pen;
    e.touch = 7;
    e.x = mouse.canvas.x + x * mouse.canvas.width;
    e.y = mouse.canvas.y + y * mouse.canvas.height;
    e.pressure = pressure;
    e.eraser = eraser;
    return e;
}
}  // namespace

// Acceptance: 240 points of a pen, five turns of 20 metres, are one stroke that passes each of them in its order: where no frame is drawn before the lift, and where a drawn frame has more way than it paints.
JAGE_TEST(terrain_tool, a_fast_circle_of_the_pen_keeps_every_point_of_a_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-pen", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr || !bench.mouse) return;
    ed::Session& s = bench.s;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(4.0)}, {"strength", j::Value(5.0)}})).ok);
    bench.place();
    const Mouse& mouse = *bench.mouse;
    const float width = mouse.canvas.width, height = mouse.canvas.height;
    ed::TerrainPoint centre, side;
    JAGE_CHECK(bench.tool->point_at(0.5f * width, 0.5f * height, width, height, centre));
    JAGE_CHECK(bench.tool->point_at(0.5f * width + 100, 0.5f * height, width, height, side));
    const float points = 100 * 20 / std::hypot(side.x - centre.x, side.z - centre.z);
    for (const int drawn_each : {0, 24}) {
        const std::string log = p::join(tmp.path(), "session-" + std::to_string(drawn_each) + ".jsonl");
        s.set_command_log(log);
        std::vector<ed::TerrainPoint> hits;  // the ground is not flat: where each point meets it
        const auto at = [&](int i, p::EventType type, float pressure) {
            const float a = static_cast<float>(i) * 6.28318531f / 48, x = 0.5f + points * std::cos(a) / width, y = 0.5f + points * std::sin(a) / height;
            ed::TerrainPoint hit;
            if (type != p::EventType::TouchEnded && bench.tool->point_at(x * width, y * height, width, height, hit)) hits.push_back(hit);
            bench.app->handle_event(pen_at(mouse, type, x, y, pressure));
        };
        at(0, p::EventType::TouchBegan, 0.5f);
        for (int i = 1; i <= 240; ++i) {
            at(i, p::EventType::TouchMoved, 0.5f);
            if (i % 4 == 0) JAGE_CHECK(bench.app->frame(1.0f / 60));
            std::string error;
            if (drawn_each != 0 && i % drawn_each == 0) JAGE_CHECK(ed::scene_view(s).render_now(error));
        }
        at(240, p::EventType::TouchEnded, 0);
        bench.tool->settle();
        s.set_command_log({});
        std::string text;
        JAGE_CHECK(!bench.tool->dragging() && p::read_text(log, text));
        j::Value params;
        j::ParseError wrong;
        for (std::size_t from = 0, end = 0; from < text.size(); from = end + 1) {
            end = std::min(text.find('\n', from), text.size());
            j::Value line;
            if (!j::parse(text.substr(from, end - from), line, wrong)) continue;
            if (const j::Value* held = line.find("params"); held != nullptr && held->find("path") != nullptr) params = *held;
        }
        const j::Value* path = params.find("path");
        const j::Value* share = params.find("width");
        JAGE_CHECK(path != nullptr && share != nullptr && std::fabs(share->as_double() - 0.55) < 1e-6);
        if (path == nullptr) {
            std::printf("    no stroke with a path, %llu edits, the log: %s\n", static_cast<unsigned long long>(s.edit_count()), text.substr(0, 2000).c_str());
            for (const ed::ConsoleEntry& line : s.console()) std::printf("    %s\n", line.message.c_str());
            return;
        }
        // a dab each 0.55 m, a quarter of the pen's radius: each point has one within half of that, after the one of the point before
        const auto& w = *ed::scene_view(s).streamed();
        const double metre = w.grid.cell / (w.terrain_block.samples - 1);
        const j::Array& dabs = path->as_array();
        std::size_t met = 1, next = 0;
        for (std::size_t h = 1; h < hits.size(); ++h) {
            const auto off = [&](const j::Value& d) { return std::hypot(d.as_array()[0].as_double() * metre + w.grid.origin_x - static_cast<double>(hits[h].x), d.as_array()[1].as_double() * metre + w.grid.origin_z - static_cast<double>(hits[h].z)); };
            std::size_t d = next;
            while (d < dabs.size() && off(dabs[d]) > 0.3) ++d;
            if (d == dabs.size()) break;
            next = d;
            ++met;
        }
        std::printf("    a drawn frame each %d points: %zu dabs, %zu of %zu points met\n", drawn_each, dabs.size(), met, hits.size());
        JAGE_CHECK(hits.size() == 241 && met == hits.size());
    }
}

// Acceptance: the pen's eraser end lowers where its tip raises, and a tablet pulled out while it paints leaves one undo step with all it painted.
JAGE_TEST(terrain_tool, the_eraser_end_takes_away_and_a_lost_tablet_keeps_the_stroke) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-eraser", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr || !bench.mouse) return;
    ed::Session& s = bench.s;
    ed::TerrainEditing& tool = *bench.tool;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(12.0)}, {"strength", j::Value(30.0)}})).ok);
    bench.place();
    const auto send = [&](p::EventType type, float x, float pressure, bool eraser) {
        bench.app->handle_event(pen_at(*bench.mouse, type, x, 0.5f, pressure, eraser));
        JAGE_CHECK(bench.app->frame(0.016f));
    };
    float before = 0, raised = 0, lowered = 0;
    JAGE_CHECK(tool.ground_height(64.0f, 64.0f, before));
    const std::uint64_t edits = s.edit_count();
    send(p::EventType::TouchBegan, 0.45f, 1, false);
    for (int i = 0; i <= 10; ++i) send(p::EventType::TouchMoved, 0.45f + 0.01f * static_cast<float>(i), 1, false);
    JAGE_CHECK(tool.dragging());
    // the mouse lies beside the tablet and is pushed
    bench.mouse->post(p::EventType::MouseMove, 0.9f, 0.9f);
    bench.mouse->post(p::EventType::MouseUp, 0.9f, 0.9f);
    JAGE_CHECK(tool.dragging());
    send(p::EventType::TouchCancelled, 0.55f, 0, false);
    send(p::EventType::PenLeave, 0.55f, 0, false);
    tool.settle();
    JAGE_CHECK(!tool.dragging() && s.edit_count() == edits + 1 && tool.ground_height(64.0f, 64.0f, raised) && raised > before + 1);
    send(p::EventType::TouchBegan, 0.45f, 1, true);
    for (int i = 0; i <= 10; ++i) send(p::EventType::TouchMoved, 0.45f + 0.01f * static_cast<float>(i), 1, true);
    send(p::EventType::TouchEnded, 0.55f, 0, true);
    tool.settle();
    JAGE_CHECK(s.edit_count() == edits + 2 && tool.ground_height(64.0f, 64.0f, lowered) && lowered < raised - 1);
}

// Acceptance: a due autosave and a new layout wait until the pen is up; the stroke goes on through both.
JAGE_TEST(terrain_tool, nothing_but_the_pen_ends_a_stroke) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-waits", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr || !bench.mouse) return;
    ed::Session& s = bench.s;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(12.0)}, {"strength", j::Value(30.0)}})).ok);
    bench.place();
    s.autosave_enabled = true;
    s.autosave_quiet_seconds = 0;
    JAGE_CHECK(s.run("entity.create").ok && s.autosave_due());
    const auto send = [&](p::EventType type, float x, float pressure) {
        bench.app->handle_event(pen_at(*bench.mouse, type, x, 0.5f, pressure));
        JAGE_CHECK(bench.app->frame(0.016f));
    };
    send(p::EventType::TouchBegan, 0.45f, 1);
    const jage::ui::Element* const canvas = bench.app->main_window().doc->root().find("viewport-canvas");
    s.window_request = "reset";
    for (int i = 0; i <= 10; ++i) send(p::EventType::TouchMoved, 0.45f + 0.01f * static_cast<float>(i), 1);
    JAGE_CHECK(bench.tool->dragging() && s.stroke_held() && s.autosave_due());
    JAGE_CHECK(bench.app->main_window().doc->root().find("viewport-canvas") == canvas);
    send(p::EventType::TouchEnded, 0.55f, 0);
    for (int i = 0; i < 200 && s.autosave_due(); ++i) JAGE_CHECK(bench.app->frame(0.016f));
    JAGE_CHECK(!s.stroke_held() && !s.autosave_due());
    s.autosave_enabled = false;
}

// Acceptance: the window loses the focus under a pen that is down; the stroke goes on to the lift and is one undo step.
JAGE_TEST(terrain_tool, a_pen_stroke_outlives_the_focus_of_its_window) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-pen-focus", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr || !bench.mouse) return;
    ed::Session& s = bench.s;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(6.0)}, {"strength", j::Value(30.0)}})).ok);
    bench.place();
    const auto send = [&](p::EventType type, float x, float pressure) {
        bench.app->handle_event(pen_at(*bench.mouse, type, x, 0.5f, pressure));
        JAGE_CHECK(bench.app->frame(0.016f));
    };
    float before = 0, after = 0;
    JAGE_CHECK(bench.tool->ground_height(64.0f, 64.0f, before));
    const std::uint64_t edits = s.edit_count();
    send(p::EventType::TouchBegan, 0.4f, 1);
    for (int i = 0; i <= 5; ++i) send(p::EventType::TouchMoved, 0.4f + 0.01f * static_cast<float>(i), 1);
    p::Event lost;
    lost.type = p::EventType::WindowBlur;
    lost.pen_stays = true;
    bench.app->handle_event(lost);
    JAGE_CHECK(bench.app->frame(0.016f) && bench.tool->dragging() && s.stroke_held());
    for (int i = 5; i <= 20; ++i) send(p::EventType::TouchMoved, 0.4f + 0.01f * static_cast<float>(i), 1);
    JAGE_CHECK(bench.tool->dragging() && s.edit_count() == edits);
    send(p::EventType::TouchEnded, 0.6f, 0);
    bench.tool->settle();
    JAGE_CHECK(!bench.tool->dragging() && !s.stroke_held() && s.edit_count() == edits + 1);
    // the middle of the view was reached after the focus went
    JAGE_CHECK(bench.tool->ground_height(64.0f, 64.0f, after) && after > before + 0.2f);
}

// Acceptance: a file another program puts into the assets under a stroke is read after the lift, not before.
JAGE_TEST(terrain_tool, a_changed_file_on_disk_waits_until_the_pen_is_up) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-pen-disk", false);
    (void)make_terrain_world(tmp.path());
    TerrainBench bench(tmp.path());
    if (bench.tool == nullptr || !bench.mouse) return;
    ed::Session& s = bench.s;
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(8.0)}})).ok);
    bench.place();
    const auto listed = [&] { return s.assets() != nullptr && s.assets()->find_path("notes/under_the_pen.json") != nullptr; };
    bench.app->handle_event(pen_at(*bench.mouse, p::EventType::TouchBegan, 0.45f, 0.5f, 1));
    JAGE_CHECK(bench.app->frame(0.016f) && s.stroke_held());
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/notes")) && p::write_text(p::join(tmp.path(), "assets/notes/under_the_pen.json"), "{\"note\":1}"));
    // four seconds of frames are four looks of the watcher
    for (int i = 0; i < 16; ++i) {
        bench.app->handle_event(pen_at(*bench.mouse, p::EventType::TouchMoved, 0.45f + 0.005f * static_cast<float>(i), 0.5f, 1));
        JAGE_CHECK(bench.app->frame(0.25f));
        p::sleep_ns(2'000'000);
    }
    JAGE_CHECK(s.stroke_held() && !listed());
    bench.app->handle_event(pen_at(*bench.mouse, p::EventType::TouchEnded, 0.53f, 0.5f, 0));
    const jage::test::HangDeadline deadline(60.0);
    while (deadline.open() && !listed()) { JAGE_CHECK(bench.app->frame(0.25f)); p::sleep_ns(1'000'000); }
    JAGE_CHECK(!s.stroke_held() && listed());
}

// Paint and hole drags over the corner of four chunks: the drawn layer and the ground follow the pointer, each drag is one undo step,
// and the packages the view holds are the ones a bake of the files gives.
JAGE_TEST(terrain_tool, mouse_drags_paint_layers_and_cut_holes_over_a_chunk_corner_and_undo_restores_the_files) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-paint", false);
    (void)make_terrain_world(tmp.path());
    std::string error;
    {
        a::Image flat;
        flat.width = flat.height = 16;
        flat.format = a::PixelFormat::RGBA8;
        for (int i = 0; i < 16 * 16; ++i) flat.pixels.insert(flat.pixels.end(), {0, 255, 0, 255});
        JAGE_CHECK(p::write_file(p::join(tmp.path(), "assets/terrain_layers/green.png"), a::encode_png(flat)));
        std::string table;
        const std::string file = p::join(tmp.path(), "assets/terrain_layers/layers.json");
        JAGE_CHECK(p::read_text(file, table));
        const std::size_t third = table.find("flat.png", table.find("flat.png", table.find("flat.png") + 1) + 1);
        JAGE_CHECK(third != std::string::npos);
        // the generator paints the layers 0 to 3, so the green one is a fifth that nothing shows yet
        const std::size_t end = table.rfind(']');
        table.insert(end, R"(,{"index":4,"albedo":"green.png","tile_size":8.0})");
        JAGE_CHECK(p::write_text(file, table));
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::WorldTerrain t = w.terrain();
        t.layers.emplace_back("green");
        w.set_terrain(t);
        JAGE_CHECK(w.save(p::join(tmp.path(), "scenes/world"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(64.0)}, {"y", j::Value(140.0)}, {"z", j::Value(64.5)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-1.57)}, {"fov", j::Value(60.0)}})).ok);
    JAGE_CHECK(s.run("tool.terrain").ok && s.run("terrain.brush", obj({{"brush", j::Value("paint")}, {"layer", j::Value(4)}, {"radius", j::Value(14.0)}, {"strength", j::Value(1.0)}, {"falloff", j::Value("constant")}})).ok);
    // region drawing left on from another brush does not take paint's drags
    JAGE_CHECK(s.run("terrain.outline", obj({{"drawing", j::Value(true)}})).ok && !s.run("terrain.outline.apply").ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const jage::ui::Element* canvas = app.main_window().doc->root().find("viewport-canvas");
    ed::TerrainEditing* tool = ed::scene_view(s).terrain_editing();
    const jage::ui::Element* shown = app.main_window().doc->root().find("terrain-paint-layer");
    JAGE_CHECK(canvas != nullptr && tool != nullptr && shown != nullptr && shown->text() == "green");
    JAGE_CHECK(app.main_window().doc->root().find("terrain-outline-draw") == nullptr);
    if (canvas == nullptr || tool == nullptr) return;
    Mouse mouse{app, canvas->box().world};
    const std::string untouched = terrain_files(tmp.path());
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(ed::scene_view(s).read_display(rgba, error));
    const double none = green(rgba);

    // paint: green under the pointer while the button is down, the files with the release
    mouse.send(p::EventType::MouseDown, 0.45f, 0.5f);
    for (int i = 0; i <= 10; ++i) mouse.send(p::EventType::MouseMove, 0.45f + 0.01f * static_cast<float>(i), 0.5f);
    JAGE_CHECK(tool->dragging() && terrain_files(tmp.path()) == untouched && ed::scene_view(s).read_display(rgba, error));
    const double live = green(rgba);
    std::uint64_t edits = s.edit_count();
    mouse.send(p::EventType::MouseUp, 0.55f, 0.5f);
    tool->settle();
    const std::string painted = terrain_files(tmp.path());
    std::size_t compared = 0, stale = stale_packages(s, compared);
    std::printf("    green over %.4f of the view before, %.4f during the drag; %zu packages compared, %zu stale after it\n", none, live, compared, stale);
    JAGE_CHECK(none < 0.001 && live > 0.01 && !tool->dragging() && s.edit_count() == edits + 1 && painted != untouched && compared >= 4 && stale == 0);
    JAGE_CHECK(ed::terrain_layer_choice(s).recent == std::vector<std::string>{"green"});

    // the key takes the layer under the pointer; Shift paints with the layer the drag starts on
    JAGE_CHECK(s.run("terrain.brush", obj({{"layer", j::Value(1)}})).ok);
    mouse.send(p::EventType::MouseMove, 0.5f, 0.5f);
    const ed::CommandResult picked = s.run("terrain.layer.pick");
    JAGE_CHECK(picked.ok && picked.value.find("name")->as_string() == "green" && ed::terrain_layer_choice(s).layer == 4);
    JAGE_CHECK(s.run("terrain.drag", obj({{"points", json("[[" + std::to_string(0.3f * mouse.canvas.width) + "," + std::to_string(0.5f * mouse.canvas.height) + "],[" + std::to_string(0.6f * mouse.canvas.width) + "," +
                                                              std::to_string(0.5f * mouse.canvas.height) + "]]")}, {"width", j::Value(static_cast<double>(mouse.canvas.width))}, {"height", j::Value(static_cast<double>(mouse.canvas.height))}, {"dabs", j::Value(32)}, {"inverse", j::Value(true)}})).ok);
    JAGE_CHECK(ed::scene_view(s).render_now(error) && ed::scene_view(s).read_display(rgba, error) && green(rgba) < live / 2);
    stale = stale_packages(s, compared);
    JAGE_CHECK(stale == 0 && s.undo().ok && terrain_files(tmp.path()) == painted);

    // a falloff paints a soft border in the drag as in the packages after it, and one undo takes both files back
    JAGE_CHECK(s.run("terrain.brush", obj({{"layer", j::Value(4)}, {"radius", j::Value(20.0)}, {"falloff", j::Value("linear")}})).ok);
    mouse.send(p::EventType::MouseDown, 0.45f, 0.45f);
    mouse.send(p::EventType::MouseMove, 0.55f, 0.55f);
    mouse.send(p::EventType::MouseUp, 0.55f, 0.55f);
    tool->settle();
    stale = stale_packages(s, compared);
    const std::string soft = terrain_files(tmp.path());
    std::printf("    after the soft stroke: %zu packages compared, %zu stale\n", compared, stale);
    JAGE_CHECK(stale == 0 && soft.find("terrain.blend") != std::string::npos);
    JAGE_CHECK(s.undo().ok && ed::scene_view(s).render_now(error));
    tool->settle();
    JAGE_CHECK(terrain_files(tmp.path()) == painted && stale_packages(s, compared) == 0);

    // hole: the ground is gone under the pointer before the release, and the neighbours' shapes know the cut after it
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("hole")}, {"radius", j::Value(6.0)}, {"strength", j::Value(1.0)}, {"falloff", j::Value("constant")}})).ok);
    float y = 0;
    JAGE_CHECK(tool->ground_height(64.2f, 64.2f, y));
    edits = s.edit_count();
    mouse.send(p::EventType::MouseDown, 0.48f, 0.5f);
    mouse.send(p::EventType::MouseMove, 0.5f, 0.5f);
    tool->settle();
    JAGE_CHECK(tool->dragging() && !tool->ground_height(64.2f, 64.2f, y) && terrain_files(tmp.path()) == painted);
    mouse.send(p::EventType::MouseUp, 0.5f, 0.5f);
    tool->settle();
    stale = stale_packages(s, compared);
    std::printf("    after the cut: %zu packages compared, %zu stale\n", compared, stale);
    JAGE_CHECK(s.edit_count() == edits + 1 && !tool->ground_height(64.2f, 64.2f, y) && stale == 0);
    const std::string cut = terrain_files(tmp.path());
    JAGE_CHECK(s.undo().ok && ed::scene_view(s).render_now(error));
    tool->settle();
    stale = stale_packages(s, compared);
    JAGE_CHECK(terrain_files(tmp.path()) == painted && tool->ground_height(64.2f, 64.2f, y) && stale == 0);

    // the same cut from another client, as a command
    JAGE_CHECK(s.redo().ok && ed::scene_view(s).render_now(error));
    tool->settle();
    JAGE_CHECK(terrain_files(tmp.path()) == cut && !tool->ground_height(64.2f, 64.2f, y));
    JAGE_CHECK(s.undo().ok && s.undo().ok && ed::scene_view(s).render_now(error));
    tool->settle();
    JAGE_CHECK(terrain_files(tmp.path()) == untouched && ed::scene_view(s).read_display(rgba, error) && green(rgba) < 0.001 && stale_packages(s, compared) == 0);
}

// Builds a dense subdivided grid mesh so real HLOD simplification spans multiple editor frames.
namespace {
a::MeshData dense_grid_mesh(int n) {
    a::MeshPrimitive q;
    q.name = "DenseGrid";
    const float span = static_cast<float>(n) * 0.25f;
    for (int z = 0; z <= n; ++z)
        for (int x = 0; x <= n; ++x) {
            const float px = static_cast<float>(x) * 0.25f;
            const float py = std::sin(static_cast<float>(x) * 0.7f) * std::cos(static_cast<float>(z) * 0.7f) * 0.4f;
            const float pz = static_cast<float>(z) * 0.25f;
            q.positions.push_back({px, py, pz});
            q.normals.push_back({0.0f, 1.0f, 0.0f});
            q.uv0.push_back({static_cast<float>(x) / static_cast<float>(n), static_cast<float>(z) / static_cast<float>(n)});
        }
    for (int z = 0; z < n; ++z)
        for (int x = 0; x < n; ++x) {
            const auto i0 = static_cast<std::uint32_t>(z * (n + 1) + x);
            const auto i1 = i0 + 1;
            const auto i2 = static_cast<std::uint32_t>((z + 1) * (n + 1) + x);
            const auto i3 = i2 + 1;
            q.indices.insert(q.indices.end(), {i0, i2, i1, i1, i2, i3});
        }
    q.material = 0;
    q.bounds_min = {0.0f, -0.5f, 0.0f};
    q.bounds_max = {span, 0.5f, span};
    a::generate_tangents(q);
    return a::MeshData{"DenseGrid", {q}};
}

WorldFixture make_hlod_status_world(const std::string& tag, int cells) {
    WorldFixture f = make_world(tag, {});
    a::Model model;
    model.meshes = {dense_grid_mesh(16)};
    a::MaterialData mat;
    mat.name = "Stone";
    mat.base_color = {0.55f, 0.55f, 0.55f, 1.0f};
    model.materials = {mat};
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/dense.glb"), a::save_glb(model)));
    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string mesh = sub_id(db, "mesh:DenseGrid"), mat_id = sub_id(db, "material:Stone");
    JAGE_CHECK(db.save() && !mesh.empty() && !mat_id.empty());
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    const j::Value mr = json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + mat_id + "\", \"is_static\": true}");
    for (int i = 0; i < cells; ++i) {
        sc::Entity& copy = doc.create("Far " + std::to_string(i), {});
        copy.components["MeshRenderer"] = mr;
        copy.components["Transform"] = json("{\"position\": [" + std::to_string(600 + 300 * (i % 25)) + ".0, 2.0, " + std::to_string(600 + 300 * (i / 25)) + ".0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [4.0, 4.0, 4.0]}");
    }
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    return f;
}
}  // namespace

// hlod.bake in an open editor runs beside its frames, shows its progress and reports its end
JAGE_TEST(status, a_bake_runs_beside_the_frames_with_its_progress) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_hlod_status_world("editor-status-bake", 500);
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error) && s.open_scene("main", error) != nullptr && app.frame(0.016f));
    const ed::CommandResult started = s.run("hlod.bake", obj({{"scene", j::Value("main")}}));
    if (!started.ok) std::printf("    %s\n", started.error.c_str());
    JAGE_CHECK(started.ok && started.value.find("operation") != nullptr);
    const auto text = [&](const char* name) { const jage::ui::Element* e = app.main_window().doc->root().find(name); return e != nullptr ? e->text() : std::string(); };
    std::vector<std::string> shown;
    const jage::test::HangDeadline deadline(120);
    int frames = 0;
    for (; deadline.open() && !s.running_work().empty(); ++frames) {
        JAGE_CHECK(app.frame(0.016f));
        if (const std::string now = text("status-work-text") + " " + text("status-work-amount"); shown.empty() || shown.back() != now) shown.push_back(now);
        p::sleep_ns(4'000'000);
    }
    JAGE_CHECK(app.frame(0.016f));
    for (const std::string& line : shown) std::printf("    %s\n", line.c_str());
    JAGE_CHECK(frames > 5 && std::ranges::any_of(shown, [](const std::string& l) { return l.find("Bake far-field proxies of main: ") == 0 && l.ends_with(" %"); }));
    JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) { return e.subsystem == "bake" && e.message.find("Bake far-field proxies of main: done in ") == 0; }));
    JAGE_CHECK(p::exists(p::join(f.dir, "scenes/main/hlod/index.json")));
}

// Cancelling a running hlod.bake from the status bar stops the child cleanly without writing a half-baked index.
JAGE_TEST(status, cancelling_a_bake_stops_the_child_without_writing_an_index) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_hlod_status_world("editor-status-bake-cancel", 800);
    ed::Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    s.jage_program = JAGE_CLI_BINARY;
    std::string error;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error) && s.open_scene("main", error) != nullptr && app.frame(0.016f));
    const ed::CommandResult started = s.run("hlod.bake", obj({{"scene", j::Value("main")}}));
    JAGE_CHECK(started.ok && started.value.find("operation") != nullptr);
    const jage::test::HangDeadline deadline(120);
    bool cancelled = false;
    while (deadline.open() && !s.running_work().empty()) {
        JAGE_CHECK(app.frame(0.016f));
        if (!cancelled) {
            if (const jage::ui::Element* btn = app.main_window().doc->root().find("status-work-cancel")) {
                const jage::ui::Rect r = btn->box().world;
                const jage::ui::PointerEvent at{r.x + r.width * 0.5f, r.y + r.height * 0.5f, jage::ui::PointerButton::Left};
                app.main_window().doc->pointer_down(at);
                app.main_window().doc->pointer_up(at);
                cancelled = true;
            }
        }
        p::sleep_ns(2'000'000);
    }
    JAGE_CHECK(app.frame(0.016f) && cancelled && s.running_work().empty());
    const std::vector<p::OperationState> ops = s.operations().list();
    JAGE_CHECK(ops.size() == 1 && ops[0].stage == p::OperationState::Stage::Cancelled);
    JAGE_CHECK(!p::exists(p::join(f.dir, "scenes/main/hlod/index.json")));
    JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) { return e.subsystem == "bake" && e.message.find("cancelled") != std::string::npos; }));
}

// Dropping 300 selected objects onto a streamed world's terrain and ocean runs batched, aligns to the surface normal and undoes in one step.
JAGE_TEST(world, drop_to_ground_300_objects_on_streamed_terrain_and_water_is_fast) {
    if (!jage::test::require_native_backend("batched drop onto streamed terrain and water")) return;
    const jage::test::TempDir tmp("editor-world-drop-300", false);
    const std::string renderer = make_terrain_world(tmp.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(tmp.path(), error) && open_terrain(s).ok);
    ed::scene_view(s).set_size(kW, kH);
    over_terrain(s, 96);
    JAGE_CHECK(s.load_scene("world/001_000", false, error) != nullptr);
    s.set_active("world/001_000");

    const auto ground = [](float x, float z) {
        const float u = x / 0.5f, v = z / 0.5f, fu = std::floor(u), fv = std::floor(v);
        const auto h = [&](int i, int k) { return sc::synthetic_terrain_height(static_cast<std::int64_t>(fu) + i, static_cast<std::int64_t>(fv) + k, sc::WorldSpec{}.seed); };
        return (h(0, 0) * (1 - (u - fu)) + h(1, 0) * (u - fu)) * (1 - (v - fv)) + (h(0, 1) * (1 - (u - fu)) + h(1, 1) * (u - fu)) * (v - fv);
    };

    float min_h = 1e9f, max_h = -1e9f;
    for (int ix = 0; ix < 15; ++ix) {
        for (int iz = 0; iz < 20; ++iz) {
            const float x = 70.0f + 3.5f * static_cast<float>(ix);
            const float z = 8.0f + 2.5f * static_cast<float>(iz);
            const float h = ground(x, z);
            min_h = std::min(min_h, h);
            max_h = std::max(max_h, h);
        }
    }
    const float sea_level = 0.5f * (min_h + max_h);

    // Add calm Ocean at mid-elevation in the always-loaded world document, plus 300 props (30 Buoyant) in chunk 001_000
    s.set_active("world");
    JAGE_CHECK(s.run("ocean.add", obj({{"preset", j::Value("Calm")}, {"level", j::Value(static_cast<double>(sea_level))}, {"weather", j::Value("Manual")}})).ok);
    s.set_active("world/001_000");

    const j::Value mesh_val = json(renderer);
    std::vector<sc::Command> creates;
    creates.reserve(300);
    for (int n = 0; n < 300; ++n) {
        char name[32];
        std::snprintf(name, sizeof name, (n % 10 == 0) ? "Boat_%03d" : "Prop_%03d", n);
        creates.push_back(sc::cmd_create(name, {}));
    }
    JAGE_CHECK(s.apply(sc::cmd_batch(std::move(creates))).ok);

    std::map<std::string, sc::LocalId> by_name;
    for (const sc::LocalId id : s.active()->doc->all()) by_name[s.active()->doc->find(id)->name] = id;

    std::vector<sc::Command> comps;
    std::vector<sc::LocalId> ids;
    std::vector<bool> buoyant_flags;
    ids.reserve(300);
    buoyant_flags.reserve(300);
    int n = 0;
    for (int ix = 0; ix < 15; ++ix) {
        for (int iz = 0; iz < 20; ++iz) {
            const float x = 70.0f + 3.5f * static_cast<float>(ix);
            const float z = 8.0f + 2.5f * static_cast<float>(iz);
            const bool is_buoyant = (n % 10 == 0);
            char name[32];
            std::snprintf(name, sizeof name, is_buoyant ? "Boat_%03d" : "Prop_%03d", n);
            const sc::LocalId id = by_name.at(name);
            char tbuf[192];
            std::snprintf(tbuf, sizeof tbuf, R"({"position": [%g, 60.0, %g], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", static_cast<double>(x), static_cast<double>(z));
            comps.push_back(sc::cmd_set_component(id, "Transform", json(tbuf)));
            comps.push_back(sc::cmd_set_component(id, "MeshRenderer", mesh_val));
            if (is_buoyant) comps.push_back(sc::cmd_set_component(id, "Buoyant", json(R"({})")));
            ids.push_back(id);
            buoyant_flags.push_back(is_buoyant);
            ++n;
        }
    }
    JAGE_CHECK(s.apply(sc::cmd_batch(std::move(comps))).ok);
    settle(s);
    s.select(ids, ids.front());

    bool dropped_once = false;
    ed::CommandResult drop;
    const auto measure = [&]() -> double {
        if (dropped_once) { JAGE_CHECK(s.run("edit.undo").ok); settle(s); }
        dropped_once = true;
        const std::int64_t t0 = p::monotonic_ns();
        drop = s.run("transform.drop", obj({{"align", j::Value(true)}}));
        return static_cast<double>(p::monotonic_ns() - t0) / 1e6;
    };
    jage::test::timing_bound("editor.world drop 300 objects on streamed terrain and ocean", jage::test::Bound::Below, 500.0, "ms", measure);
    if (!drop.ok) std::printf("    %s\n", drop.error.c_str());
    JAGE_CHECK(drop.ok);
    JAGE_CHECK(drop.value.find("without_ground") != nullptr && drop.value.find("without_ground")->as_int() == 0);
    const std::int64_t on_water = drop.value.find("on_water") != nullptr ? drop.value.find("on_water")->as_int() : 0;
    std::printf("    300 objects on streamed terrain + ocean (sea=%.2f m): on_water=%lld\n", static_cast<double>(sea_level), static_cast<long long>(on_water));
    JAGE_CHECK(on_water > 0);

    float worst_terrain = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const j::Value& tr = s.active()->doc->find(ids[i])->components.at("Transform");
        const j::Array& pos = tr.find("position")->as_array();
        const j::Array& rot = tr.find("rotation")->as_array();
        const float px = static_cast<float>(pos[0].as_double());
        const float py = static_cast<float>(pos[1].as_double());
        const float pz = static_cast<float>(pos[2].as_double());
        const float qx = static_cast<float>(rot[0].as_double()), qy = static_cast<float>(rot[1].as_double()), qz = static_cast<float>(rot[2].as_double()), qw = static_cast<float>(rot[3].as_double());
        const float up[3] = {2.0f * (qx * qy - qw * qz), 1.0f - 2.0f * (qx * qx + qz * qz), 2.0f * (qy * qz + qw * qx)};
        const float foot[3] = {px - 0.5f * up[0], py - 0.5f * up[1], pz - 0.5f * up[2]};
        const float g = ground(foot[0], foot[2]);
        if (buoyant_flags[i] && sea_level > g + 0.3f) {
            JAGE_CHECK(std::fabs(foot[1] - sea_level) < 0.6f);
        } else if (!buoyant_flags[i]) {
            worst_terrain = std::max(worst_terrain, std::fabs(foot[1] - g));
        }
    }
    std::printf("    270 non-buoyant objects worst foot-to-terrain error: %.4f m\n", static_cast<double>(worst_terrain));
    JAGE_CHECK(worst_terrain < 0.08f);

    // One undo step restores all 300 entities to y = 60
    JAGE_CHECK(s.run("edit.undo").ok);
    for (const sc::LocalId id : ids) {
        const double y = s.active()->doc->find(id)->components.at("Transform").find("position")->as_array()[1].as_double();
        JAGE_CHECK(std::fabs(y - 60.0) < 1e-4);
    }
}

// Vertex snap drag across open air over resident and unloaded chunks: skips unloaded data, never re-homes mid-drag, stays one undo step, and keeps frames under 33 ms.
static double snap_drag_over_open_air() {
    std::string mesh_id, mat_id;
    std::uint64_t wall_a_stable = 0, wall_b_stable = 0;
    const WorldFixture f = make_world("editor-world-vsnap-drag", [&](sc::Document& doc, WorldFixture&) {
        const sc::Entity* sample = doc.find_name("Box 0.0");
        JAGE_CHECK(sample != nullptr);
        if (sample == nullptr) return;
        const j::Value& mr = sample->components.at("MeshRenderer");
        mesh_id = mr.find("mesh")->as_string();
        mat_id = mr.find("material")->as_string();
        // Two walls in 000_000 separated by an 8 m open-air gap along z, plus a resident neighbour in 001_000 behind the gap.
        sc::Entity& wa = doc.create("Wall A", {});
        wa.components["Transform"] = json(R"({"position": [28.0, 2.0, 24.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})");
        wa.components["MeshRenderer"] = mr;
        wall_a_stable = wa.stable;
        sc::Entity& wb = doc.create("Wall B", {});
        wb.components["Transform"] = json(R"({"position": [28.0, 2.0, 36.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [4.0, 4.0, 4.0]})");
        wb.components["MeshRenderer"] = mr;
        wall_b_stable = wb.stable;
        sc::Entity& nb = doc.create("Neighbour Wall", {});
        nb.components["Transform"] = json(R"({"position": [76.0, 2.0, 36.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [6.0, 6.0, 6.0]})");
        nb.components["MeshRenderer"] = mr;
    });
    // Add always-loaded far-stage geometry in unloaded chunks 004_000 and 005_000 directly behind the open-air gap.
    {
        sc::Document world_doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(world_doc.load(p::join(f.dir, "scenes/w"), issues));
        const j::Value mr = json("{\"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\"}");
        sc::Entity& far = world_doc.create("FarStage-004_000", {});
        far.components["Transform"] = json(R"({"position": [280.0, 2.0, 28.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [16.0, 16.0, 16.0]})");
        far.components["MeshRenderer"] = mr;
        sc::Entity& stand_in = world_doc.create("StandIn-005_000", {});
        stand_in.components["Transform"] = json(R"({"position": [340.0, 2.0, 14.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [16.0, 16.0, 16.0]})");
        stand_in.components["MeshRenderer"] = mr;
        stand_in.components["ChunkStandIn"] = json(R"({"chunk": "005_000"})");
        JAGE_CHECK(world_doc.save(p::join(f.dir, "scenes/w"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(12.0)}, {"y", j::Value(4.5)}, {"z", j::Value(30.0)},
                                        {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}, {"hold_seconds", j::Value(10.0)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(12.0)}, {"y", j::Value(4.5)}, {"z", j::Value(30.0)},
                                         {"yaw", j::Value(1.5707963)}, {"pitch", j::Value(-0.04)}, {"fov", j::Value(60.0)}})).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    JAGE_CHECK(resident(s, "000_000") && resident(s, "001_000") && !resident(s, "004_000") && !resident(s, "005_000"));
    select_stable(s, "w/000_000", wall_b_stable);
    const sc::LocalId wall_b_id = s.primary();
    JAGE_CHECK(wall_b_id.valid() && s.active()->name == "w/000_000");
    JAGE_CHECK(s.document("w/001_000") == nullptr && s.document("w/004_000") == nullptr && s.document("w/005_000") == nullptr);
    for (int i = 0; i < 2; ++i) JAGE_CHECK(app.frame(0.016f));
    // Direct snap queries aimed straight at unloaded far-stage and ChunkStandIn geometry skip unloaded chunks without loading them.
    {
        ed::VertexHit vh;
        ed::SurfaceHit sh;
        const bool far_v = ed::nearest_vertex(s, {220.0f, 10.0f, 20.0f}, {1.0f, 0.0f, 0.0f}, 0.1f, {}, false, vh, true);
        const bool far_s = ed::surface_ray(s, {220.0f, 2.0f, 28.0f}, {1.0f, 0.0f, 0.0f}, 200.0f, {}, sh, true);
        const bool standin_v = ed::nearest_vertex(s, {290.0f, 10.0f, 6.0f}, {1.0f, 0.0f, 0.0f}, 0.1f, {}, false, vh, true);
        const bool standin_s = ed::surface_ray(s, {300.0f, 2.0f, 14.0f}, {1.0f, 0.0f, 0.0f}, 200.0f, {}, sh, true);
        std::printf("    unloaded queries: far_v=%d far_s=%d standin_v=%d standin_s=%d\n", far_v ? 1 : 0, far_s ? 1 : 0, standin_v ? 1 : 0, standin_s ? 1 : 0);
        JAGE_CHECK(!far_v && !far_s && !standin_v && !standin_s);
        JAGE_CHECK(s.document("w/004_000") == nullptr && s.document("w/005_000") == nullptr);
    }
    const jage::ui::Element* canvas = app.main_window().doc->root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) return 0.0;
    const jage::ui::Rect r = canvas->box().world;
    const auto screen = [&](const float at[3]) -> std::array<float, 2> {
        float x = 0, y = 0, d = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, at, x, y, d));
        return {r.x + x, r.y + y};
    };
    const auto send_key = [&](p::EventType type) {
        p::Event e;
        e.type = type;
        e.key = p::Key::V;
        app.handle_event(e);
        JAGE_CHECK(app.frame(0.016f));
    };
    const auto send_mouse = [&](p::EventType type, float x, float y) {
        p::Event e;
        e.type = type;
        e.x = x;
        e.y = y;
        e.button = p::MouseButton::Left;
        app.handle_event(e);
        const bool drawn = app.frame(0.016f);
        JAGE_CHECK(drawn);
        return drawn;
    };
    const float grab_corner[3] = {26.0f, 4.0f, 34.0f};
    const float join_corner[3] = {26.0f, 4.0f, 26.0f};
    const std::array<float, 2> p0 = screen(grab_corner), p1 = screen(join_corner);
    const std::int64_t steps_before = status_int(s, "undo_steps");
    LongestStep longest;
    bool jumped_unloaded = false, mid_rehome = false, mid_unloaded_doc = false, mid_neighbour_doc = false;
    bool snapped_neighbour = false;
    send_key(p::EventType::KeyDown);
    (void)send_mouse(p::EventType::MouseMove, p0[0], p0[1]);
    (void)send_mouse(p::EventType::MouseDown, p0[0], p0[1]);
    constexpr int kSteps = 20;
    for (int i = 1; i <= kSteps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kSteps);
        const auto move = [&] { return send_mouse(p::EventType::MouseMove, p0[0] + (p1[0] - p0[0]) * t, p0[1] + (p1[1] - p0[1]) * t); };
        (void)(i > 1 ? longest.timed("a move of the drag", move) : move());
        if (status_int(s, "rehomes") != 0) mid_rehome = true;
        if (s.document("w/004_000") != nullptr || s.document("w/005_000") != nullptr) mid_unloaded_doc = true;
        if (s.document("w/001_000") != nullptr) mid_neighbour_doc = true;
        const bool in_home = holds(s, "w/000_000", wall_b_stable);
        const double bx = in_home ? x_of(s, "w/000_000", wall_b_stable) : -1e9;
        if (bx >= 200.0 || !in_home) jumped_unloaded = true;
        if (in_home && bx >= 64.0 && bx < 128.0) snapped_neighbour = true;
    }
    (void)longest.timed("the end of the drag", [&] { return send_mouse(p::EventType::MouseUp, p1[0], p1[1]); });
    send_key(p::EventType::KeyUp);
    const ed::CommandResult st = s.run("world.status");
    const std::int64_t steps_after = status_int(s, "undo_steps");
    const std::int64_t rehomes_after = status_int(s, "rehomes");
    std::vector<std::string> dirty;
    for (const j::Value& v : st.value.find("dirty")->as_array()) dirty.push_back(v.as_string());
    double pos[3] = {-1e9, -1e9, -1e9};
    if (const ed::OpenDocument* d0 = s.document("w/000_000"); d0 != nullptr) {
        if (const sc::Entity* e = d0->doc->find(id_of(*d0->doc, wall_b_stable)); e != nullptr) {
            const j::Array& arr = e->components.at("Transform").find("position")->as_array();
            for (std::size_t c = 0; c < 3; ++c) pos[c] = arr[c].as_double();
        }
    }
    std::printf("    walls drag: pos=(%.3f, %.3f, %.3f) undo=%lld->%lld rehomes=%lld dirty=%zu mid_rehome=%d unloaded=%d neighbour_hit=%d max_ms=%.2f\n",
                pos[0], pos[1], pos[2], static_cast<long long>(steps_before), static_cast<long long>(steps_after),
                static_cast<long long>(rehomes_after), dirty.size(), mid_rehome ? 1 : 0, jumped_unloaded ? 1 : 0, snapped_neighbour ? 1 : 0, longest.ms);
    longest.print();
    JAGE_CHECK(!jumped_unloaded && !mid_rehome && !mid_unloaded_doc && !mid_neighbour_doc && snapped_neighbour);
    JAGE_CHECK(std::fabs(pos[0] - 28.0) < 1e-2 && std::fabs(pos[1] - 2.0) < 1e-2 && std::fabs(pos[2] - 28.0) < 1e-2);
    JAGE_CHECK(steps_after == steps_before + 1 && rehomes_after == 0);
    JAGE_CHECK((dirty == std::vector<std::string>{"w/000_000"}));
    JAGE_CHECK(s.active() != nullptr && s.active()->name == "w/000_000" && s.primary() == wall_b_id);
    JAGE_CHECK(s.document("w/001_000") == nullptr && s.document("w/004_000") == nullptr && s.document("w/005_000") == nullptr);
    JAGE_CHECK(s.run("edit.undo").ok);
    const sc::Entity* undone = s.document("w/000_000") != nullptr ? s.document("w/000_000")->doc->find(wall_b_id) : nullptr;
    JAGE_CHECK(undone != nullptr && std::fabs(undone->components.at("Transform").find("position")->as_array()[2].as_double() - 36.0) < 1e-3);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    return longest.ms;
}

JAGE_TEST(world, vertex_snap_drag_across_open_air_stays_in_home_chunk_and_skips_unloaded_chunks) {
    if (!jage::test::require_native_backend("editor world vertex snap drag")) return;
    jage::test::timing_bound("editor.world vertex snap drag frame", jage::test::Bound::Below, 33.0, "ms", snap_drag_over_open_air);
}

// Live drag across chunk borders defers re-home until release, re-homes once in the same undo step, keeps free LocalIds stable, and remaps internal EntityRefs on collision.
JAGE_TEST(world, live_drag_across_chunks_rehomes_once_on_release_keeping_or_remapping_local_ids) {
    if (!jage::test::require_native_backend("editor world deferred re-home")) return;
    std::uint64_t leader_stable = 0, follower_stable = 0;
    const WorldFixture f = make_world("editor-world-live-rehome", [&](sc::Document& doc, WorldFixture&) {
        const sc::Entity* sample = doc.find_name("Box 0.0");
        if (sample == nullptr) return;
        const j::Value& mr = sample->components.at("MeshRenderer");
        sc::Entity& leader = doc.create("Leader", {});
        leader.components["Transform"] = json(R"({"position": [44.0, 2.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})");
        leader.components["MeshRenderer"] = mr;
        leader_stable = leader.stable;
        const sc::LocalId lid = leader.id;
        sc::Entity& follower = doc.create("Follower", {});
        follower.components["Transform"] = json(R"({"position": [48.0, 2.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})");
        follower.components["MeshRenderer"] = mr;
        follower.components["FollowCamera"] = json("{\"target\": \"" + lid.str() + "\"}");
        follower_stable = follower.stable;
    });
    // Put a squatter in 001_000 taking Leader's LocalId while leaving Box 0.1's and Follower's LocalIds free.
    sc::LocalId leader_id0, follower_id0, box_id0;
    {
        std::vector<sc::Issue> issues;
        sc::Document d0, d1;
        JAGE_CHECK(d0.load(p::join(f.dir, "scenes/w/chunks/000_000"), issues) && d1.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
        leader_id0 = id_of(d0, leader_stable);
        follower_id0 = id_of(d0, follower_stable);
        box_id0 = id_of(d0, f.stables[1]);
        JAGE_CHECK(leader_id0.valid() && follower_id0.valid() && box_id0.valid());
        JAGE_CHECK(d1.find(leader_id0) == nullptr && d1.find(follower_id0) == nullptr);
        if (d1.find(box_id0) != nullptr) JAGE_CHECK(d1.destroy(box_id0));
        d1.create("Squatter", {}, leader_id0).components["Transform"] = json(R"({"position": [110.0, 2.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        JAGE_CHECK(d1.save(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    s.tool = "move";

    // Part A: live drag Box 0.1 across 001_000 -> 002_000 -> release in 001_000.
    select_stable(s, "w/000_000", f.stables[1]);
    const ed::CommandResult g = s.run("gizmo.pick", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    JAGE_CHECK(g.ok && g.value.find("origin") != nullptr);
    if (!g.ok || g.value.find("origin") == nullptr) return;
    const double ox = g.value.find("origin")->as_array()[0].as_double(), oy = g.value.find("origin")->as_array()[1].as_double();
    const auto drag = [&](double to, bool live) {
        return s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(ox)}, {"y0", j::Value(oy)}, {"x", j::Value(to)}, {"y", j::Value(oy)},
                                        {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"live", j::Value(live)}}));
    };
    JAGE_CHECK(drag(ox + 10, false).ok);
    const double per_pixel = (x_of(s, "w/000_000", f.stables[1]) - 40.0) / 10.0;
    JAGE_CHECK(per_pixel > 0 && s.run("edit.undo").ok);
    const std::int64_t steps_a = status_int(s, "undo_steps");
    const double into_1 = std::ceil(32.0 / per_pixel), into_2 = std::ceil(100.0 / per_pixel), back_to_1 = std::ceil(40.0 / per_pixel);
    JAGE_CHECK(drag(ox + into_1, true).ok && status_int(s, "rehomes") == 0 && holds(s, "w/000_000", f.stables[1]) && s.document("w/001_000") == nullptr);
    JAGE_CHECK(drag(ox + into_2, true).ok && status_int(s, "rehomes") == 0 && holds(s, "w/000_000", f.stables[1]) && s.document("w/002_000") == nullptr);
    JAGE_CHECK(drag(ox + back_to_1, false).ok);
    JAGE_CHECK(status_int(s, "undo_steps") == steps_a + 1 && status_int(s, "rehomes") == 1);
    JAGE_CHECK(!holds(s, "w/000_000", f.stables[1]) && holds(s, "w/001_000", f.stables[1]) && s.document("w/002_000") == nullptr);
    if (const ed::OpenDocument* d1a = s.document("w/001_000"); d1a != nullptr) JAGE_CHECK(id_of(*d1a->doc, f.stables[1]) == box_id0);
    JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]) && id_of(*s.document("w/000_000")->doc, f.stables[1]) == box_id0);
    JAGE_CHECK(std::fabs(x_of(s, "w/000_000", f.stables[1]) - 40.0) < 1e-3);

    // Part B: multi-selection live drag of Leader + Follower (Follower -> Leader ref) across 002_000 -> release in 001_000 with LocalId collision on Leader.
    s.set_active("w/000_000");
    s.select({leader_id0, follower_id0}, leader_id0);
    const ed::CommandResult g2 = s.run("gizmo.pick", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    JAGE_CHECK(g2.ok && g2.value.find("origin") != nullptr);
    if (!g2.ok || g2.value.find("origin") == nullptr) return;
    const double ox2 = g2.value.find("origin")->as_array()[0].as_double(), oy2 = g2.value.find("origin")->as_array()[1].as_double();
    const auto drag2 = [&](double to, bool live) {
        return s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(ox2)}, {"y0", j::Value(oy2)}, {"x", j::Value(to)}, {"y", j::Value(oy2)},
                                        {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"live", j::Value(live)}}));
    };
    const std::int64_t steps_b = status_int(s, "undo_steps");
    const std::int64_t rehomes_b = status_int(s, "rehomes");
    JAGE_CHECK(drag2(ox2 + into_2, true).ok && status_int(s, "rehomes") == rehomes_b && s.document("w/002_000") == nullptr);
    JAGE_CHECK(drag2(ox2 + back_to_1, false).ok);
    JAGE_CHECK(status_int(s, "undo_steps") == steps_b + 1 && status_int(s, "rehomes") == rehomes_b + 1 && s.document("w/002_000") == nullptr);
    JAGE_CHECK(!holds(s, "w/000_000", leader_stable) && !holds(s, "w/000_000", follower_stable));
    JAGE_CHECK(holds(s, "w/001_000", leader_stable) && holds(s, "w/001_000", follower_stable));
    const ed::OpenDocument* d1 = s.document("w/001_000");
    const sc::LocalId leader_id1 = d1 != nullptr ? id_of(*d1->doc, leader_stable) : sc::LocalId{};
    const sc::LocalId follower_id1 = d1 != nullptr ? id_of(*d1->doc, follower_stable) : sc::LocalId{};
    JAGE_CHECK(leader_id1.valid() && follower_id1.valid());
    if (d1 != nullptr && leader_id1.valid() && follower_id1.valid()) {
        JAGE_CHECK(leader_id1 != leader_id0 && d1->doc->find(leader_id0)->name == "Squatter");
        JAGE_CHECK(follower_id1 == follower_id0);
        const std::string target_after = d1->doc->find(follower_id1)->components.at("FollowCamera").find("target")->as_string();
        JAGE_CHECK(target_after == leader_id1.str());
        JAGE_CHECK(s.active()->name == "w/001_000" && s.primary() == leader_id1 && s.selection().size() == 2);
        JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", leader_stable) && holds(s, "w/000_000", follower_stable));
        const ed::OpenDocument* d0 = s.document("w/000_000");
        JAGE_CHECK(d0->doc->find(follower_id0)->components.at("FollowCamera").find("target")->as_string() == leader_id0.str());
        JAGE_CHECK(s.run("edit.redo").ok && holds(s, "w/001_000", leader_stable) && holds(s, "w/001_000", follower_stable));
        JAGE_CHECK(d1->doc->find(follower_id1)->components.at("FollowCamera").find("target")->as_string() == leader_id1.str());
        JAGE_CHECK(s.run("edit.undo").ok);
    }

    // Part C: undo right after an unclosed live drag into another chunk never opens or dirties that chunk.
    select_stable(s, "w/000_000", f.stables[1]);
    const std::int64_t rehomes_c = status_int(s, "rehomes");
    JAGE_CHECK(drag(ox + into_2, true).ok && status_int(s, "rehomes") == rehomes_c && s.document("w/002_000") == nullptr);
    JAGE_CHECK(s.run("edit.undo").ok && status_int(s, "rehomes") == rehomes_c && s.document("w/002_000") == nullptr);
    JAGE_CHECK(std::fabs(x_of(s, "w/000_000", f.stables[1]) - 40.0) < 1e-3);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Unclosed live drags flush on save_all/write_world, keep caller active doc on implicit flush, re-home on redo after undo, stay per-seat across SeatScope, and carry through play, cancel, warning, and recovery.
JAGE_TEST(world, unclosed_live_drag_handles_save_unrelated_command_redo_seats_and_recovery) {
    if (!jage::test::require_native_backend("editor world unclosed live drag edge cases")) return;
    std::uint64_t lamp_stable = 0;
    const WorldFixture f = make_world("editor-world-unclosed-drag", [&](sc::Document& doc, WorldFixture&) {
        sc::Entity& lamp = doc.create("Lamp", {});
        lamp.components["Transform"] = json(R"({"position": [20.0, 4.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        lamp.components["Light"] = json(R"({"kind": "Point", "intensity": 1.0, "range": 10.0})");
        lamp_stable = lamp.stable;
    });
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 64);
    settle(s);
    s.tool = "move";

    select_stable(s, "w/000_000", f.stables[1]);
    const ed::CommandResult g = s.run("gizmo.pick", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    JAGE_CHECK(g.ok && g.value.find("origin") != nullptr);
    if (!g.ok || g.value.find("origin") == nullptr) return;
    const double ox = g.value.find("origin")->as_array()[0].as_double(), oy = g.value.find("origin")->as_array()[1].as_double();
    const auto drag = [&](double to, bool live) {
        return s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(ox)}, {"y0", j::Value(oy)}, {"x", j::Value(to)}, {"y", j::Value(oy)},
                                        {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"live", j::Value(live)}}));
    };
    const auto drain_undo = [&] {
        while (s.world_editing() != nullptr && !s.world_editing()->undo.empty()) {
            if (!s.run("edit.undo", obj({{"any", j::Value(true)}})).ok) break;
        }
    };
    JAGE_CHECK(drag(ox + 10, false).ok);
    const double per_pixel = (x_of(s, "w/000_000", f.stables[1]) - 40.0) / 10.0;
    JAGE_CHECK(per_pixel > 0 && s.run("edit.undo").ok);
    const double into_1 = std::ceil(36.0 / per_pixel), into_2 = std::ceil(100.0 / per_pixel);

    // Undo of an unclosed live drag, then redo, re-homes the entity into w/001_000.
    const std::int64_t r_m3 = status_int(s, "rehomes");
    JAGE_CHECK(drag(ox + into_1, true).ok && status_int(s, "rehomes") == r_m3 && holds(s, "w/000_000", f.stables[1]) && s.document("w/001_000") == nullptr);
    JAGE_CHECK(s.run("edit.undo").ok && status_int(s, "rehomes") == r_m3 && holds(s, "w/000_000", f.stables[1]) && s.document("w/001_000") == nullptr);
    JAGE_CHECK(s.run("edit.redo").ok && holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]) && status_int(s, "rehomes") == r_m3 + 1);
    JAGE_CHECK(s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]) && !holds(s, "w/001_000", f.stables[1]));
    drain_undo();

    // Implicit flush before an unrelated recorded command keeps the caller's active document and edits the right entity.
    s.set_active("w/000_000");
    const sc::LocalId lamp_id = id_of(*s.document("w/000_000")->doc, lamp_stable);
    JAGE_CHECK(lamp_id.valid());
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(drag(ox + into_1, true).ok && s.active()->name == "w/000_000" && holds(s, "w/000_000", f.stables[1]));
    const ed::CommandResult lit = s.run("property.set", obj({{"id", j::Value(lamp_id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(2.5)}}));
    JAGE_CHECK(lit.ok && s.active()->name == "w/000_000");
    JAGE_CHECK(holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]));
    const sc::Entity* lamp_now = s.document("w/000_000")->doc->find(lamp_id);
    JAGE_CHECK(lamp_now != nullptr && std::fabs(lamp_now->components.at("Light").find("intensity")->as_double() - 2.5) < 1e-4);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok && holds(s, "w/000_000", f.stables[1]));
    drain_undo();

    // Direct save_all during an unclosed live drag flushes the re-home first so disk files hold the entity in 001_000.
    s.set_active("w/000_000");
    select_stable(s, "w/000_000", f.stables[1]);
    const std::int64_t r_m1 = status_int(s, "rehomes");
    JAGE_CHECK(drag(ox + into_1, true).ok && status_int(s, "rehomes") == r_m1 && holds(s, "w/000_000", f.stables[1]));
    JAGE_CHECK(s.save_all(error));
    JAGE_CHECK(status_int(s, "rehomes") == r_m1 + 1 && holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]));
    {
        std::vector<sc::Issue> issues;
        sc::Document disk0, disk1;
        JAGE_CHECK(disk0.load(p::join(f.dir, "scenes/w/chunks/000_000"), issues) && disk1.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
        JAGE_CHECK(!id_of(disk0, f.stables[1]).valid() && id_of(disk1, f.stables[1]).valid());
    }
    drain_undo();
    JAGE_CHECK(s.save_all(error));

    // Autosave with no pointer gesture held flushes pending non-pointer re-homes into the recovery copy.
    s.set_active("w/000_000");
    select_stable(s, "w/000_000", f.stables[1]);
    const std::int64_t r_s2 = status_int(s, "rehomes");
    JAGE_CHECK(drag(ox + into_1, true).ok && status_int(s, "rehomes") == r_s2 && holds(s, "w/000_000", f.stables[1]));
    s.autosave_enabled = true;
    s.autosave_quiet_seconds = 0;
    s.autosave_step(1.0f);
    JAGE_CHECK(status_int(s, "rehomes") == r_s2 + 1 && holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]));
    s.autosave_enabled = false;
    drain_undo();

    // A second MCP seat (SeatScope) defers its own live drag across calls without re-homing or disturbing the window's live drag.
    s.set_active("w/000_000");
    select_stable(s, "w/000_000", f.stables[0]);
    const ed::CommandResult g0 = s.run("gizmo.pick", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    JAGE_CHECK(g0.ok && g0.value.find("origin") != nullptr);
    const double ox0 = g0.value.find("origin")->as_array()[0].as_double(), oy0 = g0.value.find("origin")->as_array()[1].as_double();
    const std::int64_t r_s1 = status_int(s, "rehomes");
    JAGE_CHECK(s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(ox0)}, {"y0", j::Value(oy0)}, {"x", j::Value(ox0 + into_1 + std::ceil(16.0 / per_pixel))},
                                        {"y", j::Value(oy0)}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}, {"live", j::Value(true)}})).ok);
    JAGE_CHECK(status_int(s, "rehomes") == r_s1 && holds(s, "w/000_000", f.stables[0]));
    ed::Seat client;
    client.name = "mcp-2";
    {
        ed::SeatScope scope(s, &client);
        select_stable(s, "w/000_000", f.stables[1]);
        JAGE_CHECK(drag(ox + into_1, true).ok);
    }
    JAGE_CHECK(status_int(s, "rehomes") == r_s1 && holds(s, "w/000_000", f.stables[0]) && holds(s, "w/000_000", f.stables[1]));
    {
        ed::SeatScope scope(s, &client);
        JAGE_CHECK(drag(ox + into_2, true).ok);
    }
    JAGE_CHECK(status_int(s, "rehomes") == r_s1 && s.document("w/002_000") == nullptr && holds(s, "w/000_000", f.stables[0]) && holds(s, "w/000_000", f.stables[1]));
    {
        ed::SeatScope scope(s, &client);
        JAGE_CHECK(drag(ox + into_1, false).ok);
    }
    JAGE_CHECK(status_int(s, "rehomes") == r_s1 + 1 && holds(s, "w/001_000", f.stables[1]) && holds(s, "w/000_000", f.stables[0]) && s.document("w/002_000") == nullptr);
    s.flush_world_rehome();
    JAGE_CHECK(status_int(s, "rehomes") == r_s1 + 2 && holds(s, "w/001_000", f.stables[0]));
    drain_undo();
    JAGE_CHECK(holds(s, "w/000_000", f.stables[0]) && holds(s, "w/000_000", f.stables[1]));

    // play.start flushes an unclosed live drag before entering play mode.
    s.set_active("w/000_000");
    select_stable(s, "w/000_000", f.stables[1]);
    const std::int64_t r_play = status_int(s, "rehomes");
    JAGE_CHECK(drag(ox + into_1, true).ok && status_int(s, "rehomes") == r_play && holds(s, "w/000_000", f.stables[1]));
    JAGE_CHECK(s.run("play.start").ok && s.playing() && status_int(s, "rehomes") == r_play + 1 && holds(s, "w/001_000", f.stables[1]) && !holds(s, "w/000_000", f.stables[1]));
    JAGE_CHECK(s.run("play.stop").ok && !s.playing());
    drain_undo();

    // A pending re-home that can no longer run logs a warning instead of dropping silently.
    s.set_active("w/000_000");
    select_stable(s, "w/000_000", f.stables[1]);
    JAGE_CHECK(drag(ox + into_1, true).ok && s.has_deferred_world_rehome());
    const std::size_t logs_before = s.console().size();
    const std::vector<std::uint64_t> saved_ids = s.world_editing()->undo_ids;
    s.world_editing()->undo_ids.clear();
    s.flush_world_rehome();
    s.world_editing()->undo_ids = saved_ids;
    bool warned_drop = false;
    for (std::size_t i = logs_before; i < s.console().size(); ++i)
        if (s.console()[i].severity == jage::core::Severity::Warning && s.console()[i].message.find("pending re-home") != std::string::npos && s.console()[i].message.find("w/000_000") != std::string::npos) warned_drop = true;
    JAGE_CHECK(warned_drop);
    drain_undo();
    JAGE_CHECK(s.save_all(error));

    // A held pointer drag written to an autosave copy carries pending_rehomes in state.json and re-homes after crash recovery.
    s.set_active("w/000_000");
    select_stable(s, "w/000_000", f.stables[1]);
    const std::int64_t r_rec = status_int(s, "rehomes");
    s.set_pointer_drag_active(true);
    JAGE_CHECK(drag(ox + into_1, true).ok && status_int(s, "rehomes") == r_rec && holds(s, "w/000_000", f.stables[1]));
    s.autosave_enabled = true;
    s.autosave_quiet_seconds = 0;
    s.autosave_step(1.0f);
    JAGE_CHECK(status_int(s, "rehomes") == r_rec && holds(s, "w/000_000", f.stables[1]));
    s.set_pointer_drag_active(false);
    s.autosave_enabled = false;
    const std::string rec_root = p::join(f.dir, "cache/recovery/documents");
    const std::string crash_dir = p::join(rec_root, "0-sim-crash");
    bool copied_state = false;
    std::vector<p::FileInfo> rec_sessions;
    if (p::list_directory(rec_root, rec_sessions)) {
        for (const p::FileInfo& sess : rec_sessions) {
            if (!sess.directory || sess.name == "0-sim-crash") continue;
            const std::string src_sess = p::join(rec_root, sess.name);
            std::vector<p::FileInfo> copies;
            if (!p::list_directory(src_sess, copies)) continue;
            for (const p::FileInfo& cp : copies) {
                if (!cp.directory) continue;
                const std::string src_cp = p::join(src_sess, cp.name), dst_cp = p::join(crash_dir, cp.name);
                std::string st_text;
                if (!p::read_text(p::join(src_cp, "state.json"), st_text) || st_text.find("pending_rehomes") == std::string::npos) continue;
                JAGE_CHECK(p::create_directories(dst_cp) && p::write_text(p::join(dst_cp, "state.json"), st_text));
                std::vector<p::FileInfo> subdocs;
                if (p::list_directory(src_cp, subdocs)) {
                    for (const p::FileInfo& sd : subdocs) {
                        if (!sd.directory) continue;
                        const std::string sdoc = p::join(src_cp, sd.name), ddoc = p::join(dst_cp, sd.name);
                        for (const sc::DocumentFile& df : sc::document_files(sdoc)) {
                            std::vector<std::uint8_t> bytes;
                            const std::string out_f = p::join(ddoc, df.name);
                            JAGE_CHECK(p::read_file(p::join(sdoc, df.name), bytes) && p::create_directories(p::parent_path(out_f)) && p::write_file(out_f, bytes));
                        }
                    }
                }
                copied_state = true;
            }
        }
    }
    JAGE_CHECK(copied_state);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    s.close_project();
    {
        ed::Session recovered;
        recovered.autosave_enabled = false;
        JAGE_CHECK(recovered.open_project(f.dir, error) && !recovered.recoverable().empty());
        JAGE_CHECK(recovered.run("project.recover", obj({{"choice", j::Value("keep")}})).ok);
        JAGE_CHECK(open_at(recovered, 64).ok);
        JAGE_CHECK(holds(recovered, "w/001_000", f.stables[1]) && !holds(recovered, "w/000_000", f.stables[1]));
        JAGE_CHECK(recovered.save_all(error));
        std::vector<sc::Issue> issues;
        sc::Document disk0, disk1;
        JAGE_CHECK(disk0.load(p::join(f.dir, "scenes/w/chunks/000_000"), issues) && disk1.load(p::join(f.dir, "scenes/w/chunks/001_000"), issues));
        JAGE_CHECK(!id_of(disk0, f.stables[1]).valid() && id_of(disk1, f.stables[1]).valid());
        JAGE_CHECK(recovered.run("world.close", obj({{"discard", j::Value(true)}})).ok);
        recovered.close_project();
    }

    // Viewport pointer cancel ends an active pointer drag and flushes the deferred re-home into the owning chunk.
    {
        ed::Session ps;
        ps.autosave_enabled = false;
        ps.reopen_world = false;
        ed::EditorApp app(ps, true);
        JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
        JAGE_CHECK(open_at(ps, 64).ok);
        look(ps, 64);
        settle(ps);
        ps.tool = "move";
        JAGE_CHECK(app.frame(0.016f));
        jage::ui::Element* canvas = app.main_window().doc->root().find("viewport-canvas");
        JAGE_CHECK(canvas != nullptr && static_cast<bool>(canvas->on_pointer));
        if (canvas != nullptr && canvas->on_pointer) {
            const jage::ui::Rect r = canvas->box().world;
            select_stable(ps, "w/001_000", f.stables[1]);
            const ed::CommandResult pg = ps.run("gizmo.pick", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"width", j::Value(static_cast<double>(r.width))}, {"height", j::Value(static_cast<double>(r.height))}}));
            JAGE_CHECK(pg.ok && pg.value.find("origin") != nullptr);
            if (pg.ok && pg.value.find("origin") != nullptr) {
                const float cx = static_cast<float>(pg.value.find("origin")->as_array()[0].as_double());
                const float cy = static_cast<float>(pg.value.find("origin")->as_array()[1].as_double());
                float hit_x = cx;
                for (float dx : {24.0f, 36.0f, 48.0f, 16.0f, -24.0f, -36.0f}) {
                    const ed::CommandResult h = ps.run("gizmo.pick", obj({{"x", j::Value(static_cast<double>(cx + dx))}, {"y", j::Value(static_cast<double>(cy))},
                                                                          {"width", j::Value(static_cast<double>(r.width))}, {"height", j::Value(static_cast<double>(r.height))}}));
                    if (h.ok && h.value.find("handle") != nullptr && h.value.find("handle")->as_string() == "move-x") { hit_x = cx + dx; break; }
                }
                const std::int64_t r_can = status_int(ps, "rehomes");
                canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", r.x + hit_x, r.y + cy, 1, 0, 0, false, false, false});
                canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", r.x + hit_x - 260.0f, r.y + cy, 1, 0, 0, false, false, false});
                JAGE_CHECK(ps.pointer_drag_active() && ps.has_deferred_world_rehome() && status_int(ps, "rehomes") == r_can && holds(ps, "w/001_000", f.stables[1]));
                canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"cancel", r.x + hit_x - 260.0f, r.y + cy, 1, 0, 0, false, false, false});
                JAGE_CHECK(!ps.pointer_drag_active() && !ps.has_deferred_world_rehome() && status_int(ps, "rehomes") == r_can + 1 && holds(ps, "w/000_000", f.stables[1]) && !holds(ps, "w/001_000", f.stables[1]));
            }
        }
        JAGE_CHECK(ps.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    }
}

JAGE_TEST(terrain_tool, write_behind_release_is_fast_with_held_disk_and_covers_hole_undo_region_apply_and_play) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-writebehind", false);
    (void)make_terrain_world(tmp.path());
    const jage::jobs::ScopedStart jobs(2);
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(64.0)}, {"y", j::Value(140.0)}, {"z", j::Value(64.5)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-1.57)}, {"fov", j::Value(60.0)}})).ok);
    JAGE_CHECK(s.run("tool.terrain").ok && s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(10.0)}, {"strength", j::Value(2.0)}, {"falloff", j::Value("constant")}})).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);

    const jage::ui::Element* canvas = app.main_window().doc->root().find("viewport-canvas");
    ed::TerrainEditing* tool = ed::scene_view(s).terrain_editing();
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(canvas != nullptr && tool != nullptr && kept != nullptr);
    if (canvas == nullptr || tool == nullptr || kept == nullptr) return;
    Mouse mouse{app, canvas->box().world};

    // 1. Measure main-thread release time with disk held back by 200 ms.
    kept->before_files = [](std::string&) { p::sleep_ns(200000000); return true; };
    jage::test::timing_holds("terrain.drag release with 200 ms disk hold", "all < 100 ms, command < 100 ms", [&] {
        const ed::CommandResult drag_res = s.run("terrain.drag", obj({
            {"points", json("[[" + std::to_string(0.45f * mouse.canvas.width) + "," + std::to_string(0.5f * mouse.canvas.height) + "],[" +
                            std::to_string(0.55f * mouse.canvas.width) + "," + std::to_string(0.5f * mouse.canvas.height) + "]]")},
            {"width", j::Value(static_cast<double>(mouse.canvas.width))},
            {"height", j::Value(static_cast<double>(mouse.canvas.height))},
            {"frames", j::Value(true)},
            {"dabs", j::Value(8)},
        }));
        JAGE_CHECK(drag_res.ok);
        const j::Value* rel = drag_res.value.find("release_ms");
        const double rel_all = rel != nullptr && rel->find("all") != nullptr ? rel->find("all")->as_double() : 999.0;
        const double rel_cmd = rel != nullptr && rel->find("command") != nullptr ? rel->find("command")->as_double() : 999.0;
        char buf[96];
        std::snprintf(buf, sizeof(buf), "all=%.2f ms, command=%.2f ms", rel_all, rel_cmd);
        return jage::test::TimingMeasure{rel_all < 100.0 && rel_cmd < 100.0, buf};
    });

    // 2. Apply of a drawn region does not wait for disk.
    std::atomic<bool> held{true};
    kept->before_files = [&](std::string&) { while (held.load()) p::sleep_ns(200000); return true; };
    const std::string before_region = terrain_files(tmp.path());
    jage::test::timing_bound("terrain.outline.apply with held disk", jage::test::Bound::Below, 100.0, "ms", [&] {
        held = true;
        JAGE_CHECK(s.run("terrain.outline", obj({{"outline", json("[[10,10],[18,10],[18,18],[10,18]]")}})).ok);
        const std::int64_t t_apply = p::monotonic_ns();
        JAGE_CHECK(s.run("terrain.outline.apply").ok);
        return static_cast<double>(p::monotonic_ns() - t_apply) / 1e6;
    });
    JAGE_CHECK(terrain_files(tmp.path()) == before_region && !kept->idle("world"));
    held = false;
    tool->settle();
    JAGE_CHECK(terrain_files(tmp.path()) != before_region);

    // 3. Stale hole after undo with the write held back.
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("hole")}, {"radius", j::Value(6.0)}, {"strength", j::Value(1.0)}})).ok);
    float y = 0;
    JAGE_CHECK(tool->ground_height(64.2f, 64.2f, y));
    const std::string before_hole = terrain_files(tmp.path());
    held = true;
    mouse.send(p::EventType::MouseDown, 0.48f, 0.5f);
    mouse.send(p::EventType::MouseMove, 0.5f, 0.5f);
    mouse.send(p::EventType::MouseUp, 0.5f, 0.5f);
    for (int i = 0; i < 6; ++i) JAGE_CHECK(app.frame(0.016f));
    std::size_t compared = 0, stale = stale_packages(s, compared);
    JAGE_CHECK(terrain_files(tmp.path()) == before_hole && !tool->ground_height(64.2f, 64.2f, y) && stale == 0);
    // Second stroke queued on same chunk while first is held, then undo the second while held, then release and undo the first.
    const std::uint64_t edits_before_second = s.edit_count();
    mouse.send(p::EventType::MouseDown, 0.56f, 0.5f);
    mouse.send(p::EventType::MouseMove, 0.58f, 0.5f);
    mouse.send(p::EventType::MouseUp, 0.58f, 0.5f);
    JAGE_CHECK(s.edit_count() == edits_before_second + 1 && s.undo().ok && s.edit_count() == edits_before_second + 2);
    held = false;
    tool->settle();
    JAGE_CHECK(s.undo().ok && ed::scene_view(s).render_now(error));
    tool->settle();
    stale = stale_packages(s, compared);
    JAGE_CHECK(terrain_files(tmp.path()) == before_hole && tool->ground_height(64.2f, 64.2f, y) && stale == 0);

    // 4. Play with mouse button down and autosave off settles the release before packing.
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(8.0)}, {"strength", j::Value(2.0)}})).ok);
    const std::string before_play = terrain_files(tmp.path());
    kept->before_files = [](std::string&) { p::sleep_ns(60000000); return true; };
    mouse.send(p::EventType::MouseDown, 0.5f, 0.5f);
    mouse.send(p::EventType::MouseMove, 0.52f, 0.5f);
    JAGE_CHECK(tool->dragging());
    JAGE_CHECK(s.play(error) && !tool->dragging() && terrain_files(tmp.path()) != before_play);
    s.stop();

    // 5. Failed write on 000_000 refuses Play and new drags on 000_000, while a drag from 001_000 crossing into 000_000 keeps 001_000.
    std::atomic<bool> fail_chunk0{true};
    kept->before_files = nullptr;
    kept->before_files_paths = [&](std::span<const std::string> paths, std::string& why) {
        if (fail_chunk0.load() && std::any_of(paths.begin(), paths.end(), [](const std::string& path) { return path.find("000_000") != std::string::npos; })) {
            why = "disk full";
            return false;
        }
        return true;
    };
    ed::TerrainPoint on_c0{}, on_c1{};
    JAGE_CHECK(tool->point_at(0.35f * mouse.canvas.width, 0.35f * mouse.canvas.height, mouse.canvas.width, mouse.canvas.height, on_c0));
    JAGE_CHECK(tool->point_at(0.68f * mouse.canvas.width, 0.35f * mouse.canvas.height, mouse.canvas.width, mouse.canvas.height, on_c1));
    JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(6.0)}, {"strength", j::Value(2.0)}})).ok);
    JAGE_CHECK(tool->begin_drag(on_c0, false, error));
    tool->advance(1);
    JAGE_CHECK(tool->end_drag().ok);
    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1);
    JAGE_CHECK(!tool->begin_drag(on_c0, false, error) && error.find("disk full") != std::string::npos);

    // Drag starting on healthy chunk 001_000 and crossing into failed chunk 000_000 must commit 001_000 instead of losing the drag.
    const std::string before_cross = terrain_files(tmp.path());
    JAGE_CHECK(tool->begin_drag(on_c1, false, error));
    tool->aim(on_c0);
    tool->advance(4);
    const ed::CommandResult cross_res = tool->end_drag();
    JAGE_CHECK(cross_res.ok);
    for (const jage::test::HangDeadline wait(10); wait.open() && terrain_files(tmp.path()) == before_cross;) p::sleep_ns(1000000);
    JAGE_CHECK(terrain_files(tmp.path()) != before_cross && kept->failures("world").size() == 1);

    JAGE_CHECK(!s.play(error) && error.find("disk full") != std::string::npos);
    JAGE_CHECK(s.undo().ok && s.undo().ok && kept->failures("world").empty());
    fail_chunk0 = false;
    JAGE_CHECK(s.play(error));
    s.stop();
}

JAGE_TEST(terrain_tool, save_world_flushes_deferred_rehome_and_pending_terrain_writes_in_order) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-rehome-save", false);
    (void)make_terrain_world(tmp.path());
    const jage::jobs::ScopedStart jobs(2);
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(64.0)}, {"y", j::Value(140.0)}, {"z", j::Value(64.5)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-1.57)}, {"fov", j::Value(60.0)}})).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);

    // Place a mover entity inside chunk 000_000 and save cleanly before testing the concurrent flush.
    JAGE_CHECK(s.open_scene("world/000_000", error));
    s.set_active("world/000_000");
    const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("TerrainMover")}}));
    JAGE_CHECK(made.ok && made.value.find("created") != nullptr);
    if (!made.ok || made.value.find("created") == nullptr) return;
    const sc::LocalId mover = sc::LocalId::parse(made.value.find("created")->as_string());
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Transform")}})).ok);
    const sc::Entity* mover_ent = s.active() != nullptr && s.active()->doc != nullptr ? s.active()->doc->find(mover) : nullptr;
    JAGE_CHECK(mover_ent != nullptr);
    if (mover_ent == nullptr) return;
    const std::uint64_t stable = mover_ent->stable;
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(mover.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[48.0, 0.0, 32.0]")}})).ok);
    JAGE_CHECK(s.save_world(nullptr, error));

    // Queue a held terrain write on chunk 000_000 via terrain.outline.apply.
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    if (kept == nullptr) return;
    JAGE_CHECK(s.run("tool.terrain").ok && s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(8.0)}, {"strength", j::Value(2.0)}, {"falloff", j::Value("constant")}})).ok);
    std::atomic<bool> release_disk{false};
    std::atomic<bool> worker_entered{false};
    kept->before_files = [&](std::string&) {
        worker_entered.store(true, std::memory_order_release);
        for (const jage::test::HangDeadline w(10); w.open() && !release_disk.load(std::memory_order_acquire);) p::sleep_ns(1000000);
        return true;
    };
    const std::string before_terrain = terrain_files(tmp.path());
    JAGE_CHECK(s.run("terrain.outline", obj({{"outline", json("[[10,10],[18,10],[18,18],[10,18]]")}})).ok);
    JAGE_CHECK(s.run("terrain.outline.apply").ok);
    for (const jage::test::HangDeadline w(5); w.open() && !worker_entered.load(std::memory_order_acquire);) p::sleep_ns(1000000);
    JAGE_CHECK(worker_entered.load(std::memory_order_acquire) && !kept->idle("world"));

    // Start a live gizmo drag across the chunk boundary into 001_000 while the terrain write is still held.
    JAGE_CHECK(s.run("tool.move").ok);
    s.set_active("world/000_000");
    s.select({mover}, mover);
    const float from[3] = {48.0f, 0.0f, 32.0f}, to[3] = {96.0f, 0.0f, 32.0f};
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, depth = 0;
    JAGE_CHECK(ed::world_to_view(s.camera, 1280.0f, 800.0f, from, x0, y0, depth) &&
               ed::world_to_view(s.camera, 1280.0f, 800.0f, to, x1, y1, depth));
    ed::CommandResult drag;
    jage::test::timing_bound("gizmo.drag with held terrain write", jage::test::Bound::Below, 50.0, "ms", [&] {
        const std::int64_t drag_t0 = p::monotonic_ns();
        drag = s.run("gizmo.drag", obj({{"handle", j::Value("move-x")},
            {"x0", j::Value(static_cast<double>(x0))}, {"y0", j::Value(static_cast<double>(y0))},
            {"x", j::Value(static_cast<double>(x1))}, {"y", j::Value(static_cast<double>(y1))},
            {"width", j::Value(1280.0)}, {"height", j::Value(800.0)}, {"live", j::Value(true)}}));
        return static_cast<double>(p::monotonic_ns() - drag_t0) / 1e6;
    });
    JAGE_CHECK(drag.ok && s.has_deferred_world_rehome());
    JAGE_CHECK(s.document("world/000_000") != nullptr && s.document("world/000_000")->doc->find(mover) != nullptr);

    // Release the held disk write shortly after save_world begins; save_world flushes the deferred re-home first and then settles terrain writes.
    std::thread releaser([&] {
        p::sleep_ns(30000000);
        release_disk.store(true, std::memory_order_release);
    });
    const bool saved = s.save_world(nullptr, error);
    releaser.join();
    kept->before_files = nullptr;
    JAGE_CHECK(saved && !s.has_deferred_world_rehome() && !s.has_unsaved_changes());
    JAGE_CHECK(kept->idle("world") && kept->count("world") == 0 && terrain_files(tmp.path()) != before_terrain);
    const auto has_stable = [&](std::string_view doc_name) {
        const ed::OpenDocument* d = s.document(doc_name);
        if (d == nullptr || d->doc == nullptr) return false;
        for (const sc::LocalId id : d->doc->all()) if (d->doc->find(id)->stable == stable) return true;
        return false;
    };
    JAGE_CHECK(!has_stable("world/000_000") && has_stable("world/001_000"));
}

// Bug: in a streamed world the undo of a project setting activated its scene and cleared the selection.
JAGE_TEST(world, undo_of_a_project_setting_leaves_the_selection_of_a_world_alone) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-setting");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0).ok);
    ed::scene_view(s).set_size(kW, kH);
    look(s, 32);
    settle(s);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Silent Future")}})).ok);
    select_stable(s, "w/004_000", f.stables[8]);
    JAGE_CHECK(s.run("edit.undo").ok && s.project()->settings().find("player") == nullptr);
    JAGE_CHECK(s.active()->name == "w/004_000" && selected_stable(s) == f.stables[8]);
    JAGE_CHECK(s.run("edit.redo").ok && s.project()->settings().find("player") != nullptr && s.active()->name == "w/004_000" && selected_stable(s) == f.stables[8]);
}

// Bug: past 4096 selected objects the rest had no outline and the centre left them out, without a word.
JAGE_TEST(world, a_selection_of_ten_thousand_is_marked_whole_and_stands_at_its_middle) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    constexpr int kMany = 10000;
    const WorldFixture f = make_world("editor-world-many", [](sc::Document& doc, WorldFixture&) {
        for (int i = 0; i < kMany; ++i) {
            sc::Entity& e = doc.create("Dot", {});
            e.components["Transform"] = json(R"({"position": [10.0, 2.0, 10.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
            e.components["MeshRenderer"] = json("{}");  // draws nothing; without a component of the picture the client's package holds no entity for it
        }
    });
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    look(s, 32);
    settle(s);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(view.render_now(error));
    std::vector<sc::LocalId> all = {id_of(*s.active()->doc, f.stables[0]), id_of(*s.active()->doc, f.stables[1])};
    for (const sc::LocalId id : s.active()->doc->all()) if (id != all[0] && id != all[1]) all.push_back(id);
    JAGE_CHECK(all.size() >= kMany + 2);
    s.select(all, all.front());
    const std::int64_t start = p::monotonic_ns();
    float lo[3], hi[3];
    JAGE_CHECK(view.selection_bounds(lo, hi));
    const double ms = static_cast<double>(p::monotonic_ns() - start) / 1e6;
    const std::size_t marked = view.outlined().size();
    std::printf("    %zu selected, %zu marked in %.2f ms, middle %.2f\n", all.size(), marked, ms, static_cast<double>(lo[0] + hi[0]) / 2);
    JAGE_CHECK(marked >= all.size() && std::fabs((lo[0] + hi[0]) / 2 - 32) < 0.1f);
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// A collider query of the Scene view's systems on a streamed world: an object moved in place is met at its new place and no more at the old.
JAGE_TEST(edit_systems, a_ray_in_a_streamed_world_follows_a_moved_object) {
    if (!jage::test::require_native_backend("edit systems on a streamed world")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const WorldFixture f = make_world("editor-edit-systems-world", [](sc::Document& doc, WorldFixture&) {
        for (const sc::LocalId id : doc.all()) if (sc::Entity* e = doc.find(id); e->components.contains("MeshRenderer")) e->components["Collider"] = json("{}");
    });
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"),
        "using Jage;\n[assembly: Jage.Game(typeof(WorldLook.Game))]\n[assembly: Jage.EditModeSetup(typeof(WorldLook.Look))]\nnamespace WorldLook {\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n"
        "public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new Rays()); }\n"
        "public sealed class Rays : ISystem {\n"
        "    private int _left = -2, _right = -2;\n"
        "    public void Declare(SystemBuilder b) => b.Name(\"world-rays\").Group(SystemGroup.LateSimulation);\n"
        "    private static int At(World w, float x) => Physics.Raycast(w, new Vec3(x, 50, 32), new Vec3(0, -1, 0), 80, out var hit) ? (int)(hit.Point.y * 10 + 0.5f) : -1;\n"
        "    public void OnUpdate(ref SystemContext ctx) {\n"
        "        int left = At(ctx.World, 24), right = At(ctx.World, 32);\n"
        "        if (left == _left && right == _right) return;\n"
        "        _left = left; _right = right;\n"
        "        if (ctx.CollidersRevision == 0) Log.Info(\"look\", \"rays without a revision\");\n"
        "        else if (left >= 0 && right >= 0) Log.Info(\"look\", $\"rays {left} {right}\");\n"
        "        else if (left >= 0) Log.Info(\"look\", $\"rays {left} none\");\n"
        "        else if (right >= 0) Log.Info(\"look\", $\"rays none {right}\");\n"
        "        else Log.Info(\"look\", \"rays none none\");\n"
        "    }\n}\n}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
    look(s, 32);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    settle(s);
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    JAGE_CHECK(loaded.ok);
    const auto last = [&] {
        for (auto it = s.console().rbegin(); it != s.console().rend(); ++it) if (it->message.find("rays ") != std::string::npos) return it->message.substr(it->message.find("rays "));
        return std::string();
    };
    const auto becomes = [&](std::string_view want) {
        const jage::test::HangDeadline deadline(120);
        while (last() != want && deadline.open()) {
            ed::edit_systems(s).wait_checked();
            if (view.stale()) JAGE_CHECK(view.render_now(error));
            std::this_thread::yield();
        }
        std::printf("    %s\n", last().c_str());
        return last() == want;
    };
    JAGE_CHECK(becomes("rays 40 none"));
    const std::map<std::string, std::string> files = world_files(f.dir);
    select_stable(s, "w/000_000", f.stables[0]);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(s.primary().str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[32.0, 3.0, 32.0]")}})).ok);
    JAGE_CHECK(becomes("rays none 50") && world_files(f.dir) == files);
    JAGE_CHECK(s.run("edit.undo").ok && becomes("rays 40 none"));

    // colliders built for a place the object has left since are not taken
    const auto met = [&] { return std::count_if(s.console().begin(), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.find("rays none 50") != std::string::npos; }); };
    const auto rests = [&] {
        const jage::test::HangDeadline deadline(60);
        while (view.stale() && deadline.open()) JAGE_CHECK(view.render_now(error));
        return !view.stale();
    };
    const auto put = [&](const char* place) { return s.run("property.set", obj({{"id", j::Value(s.primary().str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json(place)}})).ok && view.render_now(error); };
    const auto seen = met();
    JAGE_CHECK(rests() && put("[32.0, 3.0, 32.0]") && s.run("edit.undo").ok);
    const jage::test::HangDeadline later(3);
    while (later.open()) { if (view.stale()) JAGE_CHECK(view.render_now(error)); else std::this_thread::yield(); }
    JAGE_CHECK(met() == seen && last() == "rays 40 none");

    // and nobody waits for them once no system asks
    JAGE_CHECK(put("[32.0, 3.0, 32.0]") && s.run("view.systems", obj({{"on", j::Value(false)}})).ok);
    const jage::test::HangDeadline built(3);
    while (built.open()) { if (view.stale()) JAGE_CHECK(view.render_now(error)); else std::this_thread::yield(); }
    JAGE_CHECK(!view.stale());
    s.shutdown();
}

// Bug: a window that loads the script types beside the frame packed the world without them and named every component of the project; an open
// one left the view with each build that changed a component.
JAGE_TEST(edit_systems, a_world_with_the_projects_components_opens_once_the_script_types_are_loaded) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const auto run = [&](const std::string& type, bool built) {
        const WorldFixture f = make_world("editor-world-types-" + type);
        const auto source = [&](const char* more, const char* rate = "float rate = 3f;") {
            return "using Jage;\n[assembly: Jage.Game(typeof(" + type + "Game.Game))]\nnamespace " + type + "Game {\n[Component(\"" + type + "\")] public partial struct " + type + " { public " + rate + " " + more +
                   " public " + type + "() {} }\npublic sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n";
        };
        JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), source("")));
        if (built) {
            const std::vector<std::string_view> args{"script", "build", f.dir};
            p::ProcessResult r;
            JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r));
        }
        {
            sc::Document doc;
            std::vector<sc::Issue> issues;
            const std::string dir = p::join(f.dir, "scenes/w/chunks/000_000");
            JAGE_CHECK(doc.load(dir, issues));
            doc.find(id_of(doc, f.stables[0]))->components[type] = obj({{"rate", j::Value(5.0)}});
            JAGE_CHECK(doc.save(dir, issues));
        }
        std::vector<std::uint64_t> always;  // two objects of the world document itself
        {
            sc::Document doc;
            std::vector<sc::Issue> issues;
            const std::string dir = p::join(f.dir, "scenes/w");
            JAGE_CHECK(doc.load(dir, issues));
            for (const double rate : {5.0, 7.0}) {
                sc::Entity& e = doc.create("Always " + std::to_string(always.size()), {});
                e.components["Transform"] = json(R"({"position": [8.0, 0.0, 32.0]})");
                e.components[type] = obj({{"rate", j::Value(rate)}});
                always.push_back(e.stable);
            }
            JAGE_CHECK(doc.save(dir, issues));
        }
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        s.install_console_sink();
        s.frame_loop = s.watch_in_background = s.open_world_in_background = true;  // as in the app's window, whose frames take in the imports that ended
        JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("w", error) != nullptr && jage::schema::find_type(type) == nullptr);
        s.set_active("w");
        look(s, 32);
        s.stream_active_world(false);
        const auto said = [&](std::string_view text) { return std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message.find(text) != std::string::npos; }); };
        const jage::test::HangDeadline wait(180);
        const auto opens = [&] { while (s.world_editing() == nullptr && wait.open()) { s.tick(0.016f); p::sleep_ns(5'000'000); } return s.world_editing() != nullptr; };
        if (built) JAGE_CHECK(s.schema_work() != 0 && s.world_checking());
        JAGE_CHECK(opens() && !said("is not open"));
        ed::SceneView& view = ed::scene_view(s);
        view.set_size(kW, kH);
        settle(s);
        // another process compiles, the types load inside the command: the open world meets them before the next frame
        const auto builds = [&](const std::string& text) {
            const std::vector<std::string_view> args{"script", "build", f.dir};
            p::ProcessResult compiled;
            const bool built = p::write_text(p::join(f.dir, "source/Game.cs"), text) && jage::test::run_process(JAGE_CLI_BINARY, args, compiled) && compiled.exit_code == 0;
            return built && s.run("script.schemas", obj({{"compile", j::Value(false)}})).ok && s.schema_error().empty();
        };
        const auto step = [&] { s.tick(0.016f); JAGE_CHECK(view.render_now(error)); p::sleep_ns(5'000'000); };
        // whether the frames after a build show the world that was open before it
        const auto stays = [&] {
            const std::uint64_t tick = view.streamed() != nullptr ? view.streamed()->tick : 0;
            for (int i = 0; i < 5; ++i) step();
            const std::uint64_t now = view.streamed() != nullptr ? view.streamed()->tick : 0;
            const bool stood = tick != 0 && now >= tick && s.world_editing() != nullptr && !s.world_checking();
            if (!stood) std::printf("    the world did not stay: tick %llu, then %llu, open %d, checked again %d\n", static_cast<unsigned long long>(tick), static_cast<unsigned long long>(now), s.world_editing() != nullptr ? 1 : 0, s.world_checking() ? 1 : 0);
            return stood;
        };
        const auto streams = [&] {  // the view's renderer starts beside the frames
            const jage::test::HangDeadline deadline(60);
            while ((view.streamed() == nullptr || view.streamed()->tick == 0) && deadline.open()) step();
            return view.streamed() != nullptr;
        };
        const bool shown = streams() && (built || (jage::schema::find_type(type) == nullptr && builds(source("")))) && stays() && !s.has_unsaved_changes();
        JAGE_CHECK(shown);
        if (!shown) return;  // the rows below are the shown world's
        if (!built) { s.shutdown(); return; }
        // a number of the component as the rows of the world document's objects hold it
        const auto rows = [&](std::string_view field) {
            std::vector<float> out;
            const jage::schema::Type* t = jage::schema::find_type(type);
            const auto at = std::find_if(t->fields.begin(), t->fields.end(), [&](const jage::schema::Field& x) { return x.name == field; });
            for (const std::uint64_t stable : always) {
                const void* row = at != t->fields.end() ? view.shown_world()->get_read(jage::ecs::find_stable(*view.shown_world(), stable), t->hash) : nullptr;
                if (row != nullptr) std::memcpy(&out.emplace_back(), static_cast<const std::uint8_t*>(row) + at->offset, sizeof(float));
            }
            return out;
        };
        const std::vector<float> rates{5, 7}, phases{1, 1};
        JAGE_CHECK(rows("rate") == rates);
        // a build that changes a component leaves the open world in view, also one whose field the chunk's value does not fit
        JAGE_CHECK(builds(source("public float phase = 1f;")) && rows("phase") == phases && rows("rate") == rates && stays() && rows("phase") == phases && rows("rate") == rates && builds(source("", "Vec3 rate;")) && stays());
        // a drawn model saved again: its boxes show the new import, and the open world stays in view on its renderer the whole time
        const auto scale_on_disk = [&] { std::string text; return p::read_text(p::join(f.dir, "assets.manifest.json"), text) && text.find("\"scale_factor\"") != std::string::npos; };
        const auto drawn_height = [&] {  // of a 4 m box of the chunk, in metres
            const jage::ecs::Entity box = view.shown_world() != nullptr ? jage::ecs::find_stable(*view.shown_world(), f.stables[1]) : jage::ecs::Entity{};
            const std::uint64_t ids[] = {box.id()};
            float lo[3], hi[3];
            return box.valid() && view.drawn_bounds(ids, lo, hi, true) ? hi[1] - lo[1] : 0.0f;
        };
        const auto drawn_at = [&](float metres) { return std::fabs(drawn_height() - metres) < 0.01f; };
        JAGE_CHECK(!scale_on_disk() && view.streamed() != nullptr && drawn_at(4));
        const jage::renderer::Renderer* const renderer = view.renderer();
        std::uint64_t tick = view.streamed() != nullptr ? view.streamed()->tick : 0;
        const ed::CommandResult scaled = s.run("asset.settings.set", obj({{"path", j::Value("models/box.glb")}, {"field", j::Value("scale_factor")}, {"value", j::Value(1.5)}}));
        if (!scaled.ok) std::printf("    asset.settings.set: %s\n", scaled.error.c_str());
        JAGE_CHECK(scaled.ok);
        const jage::test::HangDeadline again(120);
        bool stayed = true, shows = false;
        while (stayed && !shows && again.open()) {
            step();
            const std::uint64_t now = view.streamed() != nullptr ? view.streamed()->tick : 0;
            stayed = s.world_editing() != nullptr && !s.world_checking() && view.renderer() == renderer && now >= tick;
            tick = now;
            shows = drawn_at(6) && !view.stale();
        }
        if (!stayed || !shows) std::printf("    the saved model does not show in the open world: stayed %d, open %d, renderer %s, drawn %.2f m high\n", stayed ? 1 : 0, s.world_editing() != nullptr ? 1 : 0, view.renderer() == renderer ? "kept" : "replaced", static_cast<double>(drawn_height()));
        JAGE_CHECK(stayed && shows && stays() && drawn_at(6) && !said("is not open") && scale_on_disk());
        // a build during the check of a world ends that check, which starts again with the new types
        JAGE_CHECK(s.run("world.close").ok && s.prepare_world_open("w", obj({{"world", j::Value("w")}, {"x", j::Value(32.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}}), error) && s.world_checking());
        JAGE_CHECK(view.streamed() == nullptr && builds(source("")) && s.world_checking());
        JAGE_CHECK(streams() && stays() && !said("is not open") && rows("rate") == rates);
        s.shutdown();
    };
    run("WorldSpin", true);
    run("WorldTurn", false);
}

// Bug: without a window the script types loaded on a job and the world was packed without them, each component of the project named as unknown.
JAGE_TEST(edit_systems, a_start_opens_the_world_of_a_project_with_its_own_components_by_itself) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const auto run = [&](const std::string& type, bool built, bool window) {
        const WorldFixture f = make_world(std::string("editor-world-start-") + (built ? "built-" : "late-") + (window ? "window" : "bare"));
        JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"),
            "using Jage;\n[assembly: Jage.Game(typeof(StartGame.Game))]\nnamespace StartGame {\n[Component(\"" + type + "\")] public partial struct Mark { public float rate = 3f; public Mark() {} }\n"
            "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n"));
        if (built) {  // by another process, so this one meets the type for the first time
            const std::vector<std::string_view> args{"script", "build", f.dir};
            p::ProcessResult r;
            JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r));
        }
        {
            sc::Document doc;
            std::vector<sc::Issue> issues;
            const std::string dir = p::join(f.dir, "scenes/w/chunks/000_000");
            JAGE_CHECK(doc.load(dir, issues));
            doc.find(id_of(doc, f.stables[0]))->components[type] = obj({{"rate", j::Value(5.0)}});
            JAGE_CHECK(doc.save(dir, issues));
        }
        // the project was closed with its world open
        sc::Project project;
        JAGE_CHECK(project.open(f.dir, error));
        const std::string preferences = ed::Session::preferences_file(project);
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(preferences))) && p::write_text(preferences, R"({"world": "w"})"));
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        s.install_console_sink();
        s.open_world_in_background = window;
        const auto said = [&](std::string_view text) { return std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.find(text) != std::string::npos; }); };
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && jage::schema::find_type(type) == nullptr && app.open_project(f.dir, error));
        // a headless editor paints no window, and a view takes its world with the picture it draws
        const auto frame = [&] { JAGE_CHECK(app.frame(0.016f) && (s.world_editing() == nullptr || ed::scene_view(s).render_now(error))); p::sleep_ns(5'000'000); };
        const jage::test::HangDeadline wait(180);
        const auto opens = [&] {
            while ((s.world_editing() == nullptr || ed::scene_view(s).streamed() == nullptr) && wait.open()) frame();
            return s.world_editing() != nullptr && ed::scene_view(s).streamed() != nullptr;
        };
        if (built && window) {  // the window stands and names what it waits for
            const auto rows = jage::core::running_work();
            JAGE_CHECK(s.world_editing() == nullptr && std::ranges::any_of(rows, [](const auto& r) { return r.title == "Open w" && r.step == "Waiting for the project's script types"; }));
        } else if (built) {
            JAGE_CHECK(s.world_editing() != nullptr && jage::schema::find_type(type) != nullptr);
        } else {
            opens();
            JAGE_CHECK(said(type) && s.run("script.build").ok);
            while (jage::schema::find_type(type) == nullptr && wait.open()) frame();  // the compile and the load of the types end beside the frames
        }
        JAGE_CHECK(opens());
        JAGE_CHECK(jage::schema::find_type(type) != nullptr && !said("is not open") && said(type) != built);
        for (const ed::ConsoleEntry& e : s.console()) if (e.severity != jage::core::Severity::Info) std::printf("    %s: %.200s\n", type.c_str(), e.message.c_str());
        s.shutdown();
        (void)p::remove_file(preferences);
    };
    run("MarkAtOnce", true, false);
    run("MarkInWindow", true, true);
    run("MarkBuiltLater", false, false);
    run("MarkBuiltLaterInWindow", false, true);
}

// A mask on a streamed world: a chunk that leaves and comes back is hidden again, a reload and the switch give the authored masks back.
JAGE_TEST(edit_systems, a_mask_follows_the_chunks_of_a_streamed_world) {
    if (!jage::test::require_native_backend("edit systems on a streamed world")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const WorldFixture f = make_world("editor-edit-systems-mask");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), R"cs(using Jage;
using Jage.Components;
[assembly: Jage.Game(typeof(WorldMask.Game))]
[assembly: Jage.EditModeSetup(typeof(WorldMask.Look))]
namespace WorldMask {
public sealed class Game : IGame { public void Setup(GameSetup game) {} }
public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new Hide()); }
public sealed class Hide : ISystem {
    private Query _boxes;
    private long _count = -1;
    public void Declare(SystemBuilder b) => b.Name("world-hide").Group(SystemGroup.LateSimulation).Read<Transform>().Write<MeshRenderer>();
    public void OnCreate(World world) => _boxes = world.Query<MeshRenderer, Transform>();
    public void OnDestroy() => _boxes.Dispose();
    public void OnUpdate(ref SystemContext ctx) {
        if (_boxes.EntityCount == _count) return;
        _count = _boxes.EntityCount;
        foreach (var chunk in _boxes.Chunks)
            for (int i = 0; i < chunk.Count; ++i)
                if ((int)chunk.Read<Transform>()[i].position.x % 64 == 24 && chunk.Read<MeshRenderer>()[i].layers != 0) chunk.Get<MeshRenderer>()[i].layers = 0;
    }
}
}
)cs"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32, 0, 0, 0).ok);  // the chunk leaves with the camera
    look(s, 32);
    ed::scene_view(s).set_size(kW, kH);
    settle(s);
    const std::map<std::string, std::string> files = world_files(f.dir);
    const auto rests = [&] { ed::edit_systems(s).wait_checked(); settle(s); };
    // the grey of a box's front against the background above it
    const auto drawn = [&](float x) {
        rests();
        const float at[3] = {x, 2.0f, 34.0f};
        float sx = 0, sy = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, at, sx, sy, depth));
        std::vector<std::uint8_t> with;
        JAGE_CHECK(ed::scene_view(s).read_display(with, error));
        const std::size_t to = (static_cast<std::size_t>(sy) * kW + static_cast<std::size_t>(sx)) * 4, off = (static_cast<std::size_t>(sy) * kW + static_cast<std::size_t>(kWf / 2)) * 4;
        int difference = 0;
        for (std::size_t c = 0; c < 3; ++c) difference += std::abs(int{with[to + c]} - int{with[off + c]});
        std::printf("    box at %g: %d from the gap beside it\n", static_cast<double>(x), difference);
        return difference > 100;  // what lies behind a hidden box differs a little too
    };
    JAGE_CHECK(drawn(24) && drawn(40));
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    JAGE_CHECK(loaded.ok && !drawn(24) && drawn(40));
    look(s, 290);
    rests();
    JAGE_CHECK(!resident(s, "000_000"));
    look(s, 32);
    rests();
    JAGE_CHECK(resident(s, "000_000") && !drawn(24) && drawn(40));
    JAGE_CHECK(run_compile(s, "script.schemas").ok && !drawn(24) && drawn(40));
    JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(false)}})).ok && drawn(24) && drawn(40));
    JAGE_CHECK(!s.has_unsaved_changes() && world_files(f.dir) == files);
    s.shutdown();
}

namespace {
// Holds the end of one bake job while closed; the jobs after it pass.
struct HeldBake {
    static inline std::atomic<bool> closed{false};
    static inline std::atomic<int> waiting{0}, ended{0};
    HeldBake() {
        closed = true;
        waiting = ended = 0;
        ed::StreamedWorld::bake_ends = [](std::uint32_t) {
            if (waiting.fetch_add(1) == 0) while (closed.load()) p::sleep_ns(200'000);
            ++ended;
        };
    }
    ~HeldBake() { closed = false; ed::StreamedWorld::bake_ends = nullptr; }
};
}  // namespace

// What a killed save or conversion left is repaired before the window's background check reads the world, which refuses it else.
JAGE_TEST(world, a_window_repairs_an_interrupted_swap_and_an_interrupted_save_before_it_reads_the_world) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-window-recover");
    std::string error;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 64).ok);
        ed::scene_view(s).set_size(kW, kH);
        select_stable(s, "w/000_000", f.stables[1]);
        JAGE_CHECK(s.run("transform.move", obj({{"x", j::Value(32.0)}})).ok && holds(s, "w/001_000", f.stables[1]));
        int writes = 0;
        ed::set_file_fault([&writes](std::string_view at) { return at.starts_with("write ") && ++writes > 1 ? ed::FileFault::Crash : ed::FileFault::None; });
        JAGE_CHECK(!s.run("world.save").ok);
        ed::set_file_fault({});
        JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    }
    JAGE_CHECK(p::rename(p::join(f.dir, "scenes/w"), p::join(f.dir, "scenes/w.replaced")));
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = s.frame_loop = true;
    JAGE_CHECK(s.open_project(f.dir, error));
    const ed::CommandResult asked = open_at(s, 64);
    if (!asked.ok) std::printf("    %s\n", asked.error.c_str());
    JAGE_CHECK(asked.ok);
    ed::scene_view(s).set_size(kW, kH);
    WindowFrames w{s};
    const jage::test::HangDeadline deadline(120.0);
    while (asked.ok && s.world_editing() == nullptr && deadline.open()) w.one();
    JAGE_CHECK(s.world_editing() != nullptr && p::exists(p::join(f.dir, "scenes/w/scene.json")) && !p::exists(p::join(f.dir, "scenes/w.replaced")));
    JAGE_CHECK(saved_copies(f, f.stables[1]) == 1 && saved_in(f, "000_000", f.stables[1]));  // the save that was cut short is taken back whole
    s.shutdown();
}

// A click in a chunk whose document is still closed takes the old selection away at once, and a selection made while it waits stays.
JAGE_TEST(world, a_click_in_a_closed_chunk_leaves_nothing_selected_and_yields_to_a_later_selection) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-closed-click");
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = s.frame_loop = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    WindowFrames w{s};
    const jage::test::HangDeadline deadline(120.0);
    while ((s.world_editing() == nullptr || v.stale()) && deadline.open()) w.one();
    look(s, 32);
    do w.one(); while (v.stale() && deadline.open());
    JAGE_CHECK(s.load_scene("w/001_000", false, error) != nullptr && s.document("w/000_000") == nullptr);
    select_stable(s, "w/001_000", f.stables[2]);
    const sc::LocalId old = s.primary();
    const ed::CommandResult picked = pick_at(s, 24, 2, 34);
    if (!picked.ok) std::printf("    %s\n", picked.error.c_str());
    JAGE_CHECK(picked.ok && picked.value.find("opening") != nullptr && s.selection().empty() && !s.primary().valid());
    JAGE_CHECK(!s.run("entity.delete").ok || holds(s, "w/001_000", f.stables[2]));
    s.set_active("w/001_000");
    s.select({old}, old);
    while (v.pick_waits() && deadline.open()) { w.one(); v.finish_pick(); }
    JAGE_CHECK(s.active()->name == "w/001_000" && s.primary() == old);
    if (s.document("w/000_000") != nullptr) s.close_scene("w/000_000");
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok);
    while (v.pick_waits() && deadline.open()) { w.one(); v.finish_pick(); }
    JAGE_CHECK(s.active()->name == "w/000_000" && selected_stable(s) == f.stables[0]);
    s.shutdown();
}

// A pick that only asks (the right button's menu, a client) leaves a click that waits for its chunk as it was asked.
JAGE_TEST(world, a_pick_that_only_asks_leaves_the_click_that_waits) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = make_world("editor-world-asking-pick");
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = s.frame_loop = true;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 32).ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(kW, kH);
    WindowFrames w{s};
    const jage::test::HangDeadline deadline(120.0);
    while ((s.world_editing() == nullptr || v.stale()) && deadline.open()) w.one();
    look(s, 32);
    do w.one(); while (v.stale() && deadline.open());
    JAGE_CHECK(s.load_scene("w/001_000", false, error) != nullptr && s.document("w/000_000") == nullptr);
    s.set_active("w/001_000");
    JAGE_CHECK(pick_at(s, 24, 2, 34).ok && v.pick_waits() && pick_at(s, 24, 2, 34, "none").ok);
    while (v.pick_waits() && deadline.open()) { w.one(); v.finish_pick(); }
    JAGE_CHECK(s.active()->name == "w/000_000" && selected_stable(s) == f.stables[0]);
    s.shutdown();
}

// An open chunk's bake that began before a terrain stroke ended does not bring back the ground from before it.
JAGE_TEST(terrain_tool, a_bake_from_before_a_strokes_end_keeps_the_stroke) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-late-bake", false);
    (void)make_terrain_world(tmp.path());
    const jage::jobs::ScopedStart jobs(2);
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    ed::StreamedWorld* w = ed::scene_view(s).streamed();
    JAGE_CHECK(w != nullptr && s.load_scene("world/000_000", false, error) != nullptr);
    if (w == nullptr) return;
    s.set_active("world/000_000");
    s.open_world_in_background = true;
    const std::uint32_t unit = w->index.find_unit("000_000");
    const auto package = [&] { const std::lock_guard lock(w->mutex); const auto it = w->rebaked.find(unit); return it != w->rebaked.end() ? it->second : std::vector<std::uint8_t>{}; };
    const jage::test::HangDeadline deadline(120.0);
    const auto one = [&] { JAGE_CHECK(app.frame(0.016f) && ed::scene_view(s).render_now(error, false)); };
    one();  // the opened document is seen before its edit
    {
        const HeldBake held;
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Note")}})).ok);
        while (HeldBake::waiting.load() == 0 && deadline.open()) one();
        JAGE_CHECK(HeldBake::waiting.load() == 1);
        JAGE_CHECK(s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(6.0)}, {"strength", j::Value(2.0)}})).ok);
        JAGE_CHECK(s.run("terrain.outline", obj({{"outline", json("[[10,10],[18,10],[18,18],[10,18]]")}})).ok && s.run("terrain.outline.apply").ok);
        for (int i = 0; i < 3; ++i) one();
        JAGE_CHECK(!package().empty());  // the stroke's
        HeldBake::closed = false;
        while ((!w->settled() || HeldBake::ended.load() < 2) && deadline.open()) one();
    }
    const std::vector<std::uint8_t> shown = package();
    JAGE_CHECK(!shown.empty() && w->rebake_chunk(unit, error) && package() == shown);
    s.shutdown();
}

// A stroke whose files cannot be written stays shown, and every chunk goes on baking: a deleted object is gone in its chunk and in another.
JAGE_TEST(terrain_tool, a_stroke_that_cannot_be_written_holds_no_chunks_bake) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-terrain-failed-bake", false);
    (void)make_terrain_world(tmp.path());
    const jage::jobs::ScopedStart jobs(2);
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
    app.set_size(1280, 800);
    JAGE_CHECK(app.frame(0.016f) && open_terrain(s).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(64.0)}, {"y", j::Value(140.0)}, {"z", j::Value(64.5)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-1.57)}, {"fov", j::Value(60.0)}})).ok);
    JAGE_CHECK(s.run("tool.terrain").ok && s.run("terrain.brush", obj({{"brush", j::Value("raise")}, {"radius", j::Value(6.0)}, {"strength", j::Value(2.0)}, {"falloff", j::Value("constant")}})).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
    settle(s);
    const jage::ui::Element* canvas = app.main_window().doc->root().find("viewport-canvas");
    ed::StreamedWorld* w = ed::scene_view(s).streamed();
    ed::TerrainEditing* tool = ed::scene_view(s).terrain_editing();
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(canvas != nullptr && w != nullptr && tool != nullptr && kept != nullptr);
    if (canvas == nullptr || w == nullptr || tool == nullptr || kept == nullptr) return;
    const Mouse mouse{app, canvas->box().world};
    const char* const documents[] = {"world/000_000", "world/001_000"};
    for (const char* name : documents) JAGE_CHECK(s.load_scene(name, false, error) != nullptr);
    s.open_world_in_background = true;
    const auto one = [&] { JAGE_CHECK(app.frame(0.016f) && ed::scene_view(s).render_now(error, false)); };
    one();
    const auto package = [&](std::uint32_t unit) {
        const std::lock_guard lock(w->mutex);
        const auto it = w->rebaked.find(unit);
        return it != w->rebaked.end() ? it->second : std::vector<std::uint8_t>{};
    };

    kept->before_files = [](std::string& why) { why = "disk full"; return false; };
    ed::TerrainPoint on{};
    float before = 0, after = 0, later = 0;
    JAGE_CHECK(tool->point_at(0.35f * mouse.canvas.width, 0.35f * mouse.canvas.height, mouse.canvas.width, mouse.canvas.height, on) && tool->ground_height(on.x, on.z, before));
    JAGE_CHECK(tool->begin_drag(on, false, error));
    tool->advance(1);
    JAGE_CHECK(tool->end_drag().ok);
    const jage::test::HangDeadline deadline(60.0);
    while (kept->failures("world").empty() && deadline.open()) p::sleep_ns(1'000'000);
    do one(); while ((!tool->ground_height(on.x, on.z, after) || after <= before + 0.1f) && deadline.open());  // the colliders follow a stroke some frames later
    JAGE_CHECK(kept->failures("world").size() == 1 && after > before + 0.1f);

    for (const char* name : documents) {
        ed::OpenDocument* d = s.document(name);
        JAGE_CHECK(d != nullptr && !d->doc->roots().empty());
        if (d == nullptr || d->doc->roots().empty()) return;
        const sc::LocalId gone = d->doc->roots().front();
        s.set_active(name);
        s.select({gone}, gone);
        const std::uint64_t rebakes = w->rebakes;
        JAGE_CHECK(s.run("entity.delete").ok && d->doc->find(gone) == nullptr);
        const jage::test::HangDeadline bakes(20.0);
        do one(); while (w->edits_waiting() && bakes.open());
        JAGE_CHECK(!w->edits_waiting() && w->rebakes > rebakes);
        const std::uint32_t unit = w->index.find_unit(std::string_view(name).substr(6));
        const std::vector<std::uint8_t> shown = package(unit);
        JAGE_CHECK(!shown.empty() && w->rebake_chunk(unit, error) && package(unit) == shown);  // as its document is now
    }
    std::size_t compared = 0;
    JAGE_CHECK(stale_packages(s, compared) == 0 && compared >= 2);
    JAGE_CHECK(kept->failures("world").size() == 1 && tool->ground_height(on.x, on.z, later) && later == after);
    kept->before_files = nullptr;
    s.shutdown();
}

namespace {
// Uncompressed geometry of about `megabytes`: wavy grids of 230 by 230 points, each its own mesh and node.
std::vector<std::uint8_t> heavy_glb(std::size_t megabytes) {
    constexpr std::uint32_t kSide = 230;
    a::Model m;
    a::MaterialData grey;
    grey.name = "Grey";
    m.materials = {grey};
    const std::size_t bytes_each = static_cast<std::size_t>(kSide) * kSide * 32 + static_cast<std::size_t>(kSide - 1) * (kSide - 1) * 24;
    const std::size_t meshes = megabytes * 1'000'000 / bytes_each + 1;
    for (std::size_t n = 0; n < meshes; ++n) {
        a::MeshPrimitive q;
        q.name = "Grid" + std::to_string(n);
        q.material = 0;
        for (std::uint32_t z = 0; z < kSide; ++z)
            for (std::uint32_t x = 0; x < kSide; ++x) {
                const float fx = static_cast<float>(x) / (kSide - 1), fz = static_cast<float>(z) / (kSide - 1);
                q.positions.push_back({fx, 0.1f * std::sin(fx * 20 + static_cast<float>(n)) * std::cos(fz * 20), fz});
                q.normals.push_back({0, 1, 0});
                q.uv0.push_back({fx, fz});
            }
        for (std::uint32_t z = 0; z + 1 < kSide; ++z)
            for (std::uint32_t x = 0; x + 1 < kSide; ++x) {
                const std::uint32_t at = z * kSide + x;
                q.indices.insert(q.indices.end(), {at, at + kSide, at + 1, at + 1, at + kSide, at + kSide + 1});
            }
        q.bounds_min = {0, -0.1f, 0};
        q.bounds_max = {1, 0.1f, 1};
        m.meshes.push_back({"Grid" + std::to_string(n), {std::move(q)}});
        a::NodeData node;
        node.name = "Part" + std::to_string(n);
        node.mesh = static_cast<int>(n);
        node.translation = {static_cast<float>(n % 5), 0, static_cast<float>(n / 5)};
        m.nodes.push_back(std::move(node));
        m.roots.push_back(static_cast<int>(n));
    }
    a::ExportOptions plain;
    plain.tangents = false;
    return a::save_glb(m, plain);
}

struct Flight {
    std::int64_t longest_ns = 0, longest_person_ns = 0, longest_client_ns = 0;  // the client's in processor time, so a busy machine does not count
    std::size_t frames = 0, over = 0, answered = 0, refused = 0;
    std::string where, client;
};

// The person flies, moves boxes and undoes while a client places, imports, saves on a disk that needs a second per flush, and renders.
Flight fly_beside_a_client() {
    const WorldFixture f = make_world("editor-world-flight", [](sc::Document& doc, WorldFixture& fx) {
        const auto like = doc.find(id_of(doc, fx.stables[0]))->components;
        for (int i = 0; i < 3000; ++i) {
            sc::Entity& e = doc.create("Heavy " + std::to_string(i), {});
            e.components = like;
            char buf[160];
            std::snprintf(buf, sizeof buf, R"({"position": [%d.5, 1.0, %d.5], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [0.5, 0.5, 0.5]})", i % 318 + 1, i / 318 * 6 + 1);
            e.components["Transform"] = json(buf);
        }
    });
    const std::string model = p::join(f.dir, "incoming/heavy.glb");
    const std::vector<std::uint8_t> bytes = heavy_glb(70);
    JAGE_CHECK(p::create_directories(p::join(f.dir, "incoming")) && p::write_file(model, bytes));
    std::printf("    %zu MB of model, 3010 objects\n", bytes.size() / 1'000'000);
    Flight out;
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error));
    s.frame_loop = s.watch_in_background = s.open_world_in_background = true;  // a window's, from the world's opening on
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    (void)open_at(s, 64, 8, 8);
    const auto open_frame = [&] { s.tick(0.016f); JAGE_CHECK(view.render_now(error)); p::sleep_ns(1'000'000); };
    for (const jage::test::HangDeadline opening(300); view.streamed() == nullptr && opening.open();) open_frame();
    look(s, 64);
    for (const jage::test::HangDeadline settling(300); view.stale() && settling.open();) open_frame();
    JAGE_CHECK(view.streamed() != nullptr && !view.stale());
    select_stable(s, "w/000_000", f.stables[0]);
    {
        const Flushes flushes(1'000'000'000);
        ed::McpServer mcp(s);
        mcp.take_seat(1);
        std::vector<std::pair<std::string, j::Value>> calls;
        for (int i = 0; i < 50; ++i)
            calls.emplace_back("model.place", obj({{"path", j::Value("models/box.glb")}, {"position", j::Value(j::Array{j::Value(4.0 + i), j::Value(8.0), j::Value(50.0)})}}));
        calls.emplace_back("model.import", obj({{"file", j::Value(model)}, {"position", j::Value(j::Array{j::Value(20.0), j::Value(10.0), j::Value(20.0)})}}));
        calls.emplace_back("entity.copy", obj({}));
        calls.emplace_back("entity.paste", obj({}));
        calls.emplace_back("world.save", obj({}));
        calls.emplace_back("viewport.pick", obj({{"x", j::Value(100.0)}, {"y", j::Value(90.0)}, {"width", j::Value(320.0)}, {"height", j::Value(180.0)}}));
        calls.emplace_back("viewport.render", obj({{"width", j::Value(320.0)}, {"height", j::Value(180.0)}, {"out", j::Value("client.png")}}));
        std::size_t next = 0;
        jage::core::FrameBudget budget(ed::EditorApp::kWaitingWorkMs);
        const auto hear = [&](const std::string& line) {
            if (line.empty()) return;
            ++out.answered;
            if (line.find("\"isError\":false") == std::string::npos) { ++out.refused; std::printf("    %.300s\n", line.c_str()); }
        };
        const jage::test::HangDeadline wait(600);
        double height = 0;
        while (out.answered < calls.size() && wait.open()) {
            const std::int64_t began = p::monotonic_ns();
            budget.begin_frame();
            s.frame_budget = &budget;
            s.tick(0.016f);
            if (out.frames % 60 == 0) s.poll_assets_in_background();
            const std::int64_t ticked = p::monotonic_ns();
            // the person: the camera every frame, an edit and its undo every tenth
            look(s, 64 + 60 * std::sin(static_cast<double>(out.frames) * 0.01));
            if (out.frames % 10 == 0) {
                const std::int64_t asked = p::monotonic_ns();
                JAGE_CHECK(raise_box(s, "w/000_000", f.stables[0], 1) && s.run("edit.undo").ok);
                out.longest_person_ns = std::max(out.longest_person_ns, p::monotonic_ns() - asked);
            }
            const std::int64_t edited = p::monotonic_ns(), drawing = p::thread_cpu_ns();
            JAGE_CHECK(view.render_now(error));
            const std::int64_t drawn = p::monotonic_ns();
            const std::int64_t busy = p::thread_cpu_ns();
            const std::string waits = calls[std::min(out.answered, calls.size() - 1)].first;
            std::string ran;
            while (next < calls.size() && !budget.spent()) {
                const jage::core::FrameBudget::Use use(budget);
                ran = calls[next].first;
                hear(mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(static_cast<std::int64_t>(next))}, {"method", j::Value("tools/call")},
                                              {"params", obj({{"name", j::Value(calls[next].first)}, {"arguments", calls[next].second}})}}))));
                ++next;
            }
            if (!budget.spent()) {
                const jage::core::FrameBudget::Use use(budget);
                for (const std::string& line : mcp.poll()) hear(line);
            }
            // the picture counts by its processor time: its wait for a GPU other programs use is not the client's
            const std::int64_t took = p::monotonic_ns() - began - (drawn - edited) + (busy - drawing), worked = p::thread_cpu_ns() - busy;
            ++out.frames;
            if (worked > out.longest_client_ns) { out.longest_client_ns = worked; out.client = waits; }
            out.over += took > 50'000'000 ? 1 : 0;
            if (took > out.longest_ns) {
                out.longest_ns = took;
                char buf[240];
                std::snprintf(buf, sizeof buf, "frame %zu: tick %.1f, person %.1f, picture %.1f, client %.1f ms (%s; %.1f of processor, waiting for %s), %zu answers", out.frames, static_cast<double>(ticked - began) / 1e6,
                              static_cast<double>(edited - ticked) / 1e6, static_cast<double>(drawn - edited) / 1e6, static_cast<double>(took - (edited - began) - (busy - drawing)) / 1e6, ran.empty() ? "poll" : ran.c_str(),
                              static_cast<double>(worked) / 1e6, waits.c_str(), out.answered);
                out.where = buf;
                std::printf("    %s\n", buf);
            }
            if (took < 8'000'000) p::sleep_ns(8'000'000 - took);
        }
        JAGE_CHECK(out.answered == calls.size() && out.refused == 0 && flushes.by_caller == 0);
        const sc::Entity* box = s.document("w/000_000")->doc->find(id_of(*s.document("w/000_000")->doc, f.stables[0]));
        height = box != nullptr ? box->components.at("Transform").find("position")->as_array()[1].as_double() : -1;
        JAGE_CHECK(std::fabs(height - 2) < 1e-3 && p::exists(p::join(f.dir, "client.png")));
    }
    s.frame_loop = s.open_world_in_background = false;
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    return out;
}
}  // namespace

JAGE_TEST(world_flight, the_persons_frames_stay_short_while_a_client_places_imports_saves_and_renders) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    jage::test::timing_bound("longest frame of the person beside a working client", jage::test::Bound::AtMost, 50.0, "ms", [] {
        const Flight f = fly_beside_a_client();
        std::printf("    %zu frames, %zu over 50 ms, longest edit with its undo %.1f ms, longest client work in a frame %.1f ms of processor (%s); longest %s\n", f.frames, f.over,
                    static_cast<double>(f.longest_person_ns) / 1e6, static_cast<double>(f.longest_client_ns) / 1e6, f.client.c_str(), f.where.c_str());
        return static_cast<double>(f.longest_ns) / 1e6;
    });
    if (!started) jage::jobs::stop();
}

// Play of a streamed world in an editor with windows says each step before it runs, and Cancel ends it there; the first step waits for the
// ground around the start alone, while the rest of the rings still loads.
JAGE_TEST(play_start, play_names_each_step_cancel_ends_it_there_and_the_game_starts_on_the_ground_around_it) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-play-start", false);
    (void)make_terrain_world(tmp.path());
    {
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 4, "load_radius": 6})");
        // two bodies of the world document: the first step needs the ground of the one in the ring too, and none waits for the other's
        for (const char* at : {"288.0", "352.0"}) {
            sc::Entity& crate = w.create("Crate", {});
            crate.components["Transform"] = json(std::string(R"({"position": [)") + at + R"(, 40.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
            crate.components["RigidBody"] = json(R"({"motion": "Dynamic"})");
        }
        JAGE_CHECK(w.save(issues));
    }
    using ReadFault = jage::streaming::Residency::ReadFault;
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error));
    JAGE_CHECK(s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const auto toolbar = [&](std::string_view name) { return app.main_window().doc->root().find(name); };
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    // how: 0 play.stop, 1 the toolbar's Cancel, 2 the status bar's
    int how = 0;
    const auto stepped = [&] { return s.simulation() != nullptr && s.simulation()->step() > 0; };
    for (const std::string_view at : {"opening the world", "loading the game's textures", "checking the world's files", "opening the streamed world", "waiting for the ground", "running the game's first step"}) {
        ed::release_game_view(s);  // each start makes its renderer
        jage::streaming::Residency::fault_reads(at == "waiting for the ground" ? ReadFault::Held : ReadFault::None);  // nothing to wait for else
        JAGE_CHECK(s.run("play.start").ok && s.play_starting() && !s.run("play.start").ok);
        JAGE_CHECK(app.frame(1.0f / 60.0f));
        jage::ui::Element* line = toolbar("play-starting");
        JAGE_CHECK(line != nullptr && line->text() == s.play_note() && line->text().starts_with("Play starts: "));
        while (s.play_starting() && s.play_note().find(at) == std::string::npos && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        // both can be over before a frame shows their names: the files are read beside the frames
        JAGE_CHECK((s.play_starting() && !stepped()) || at == "checking the world's files" || at == "opening the streamed world");
        if (!s.play_starting()) { s.stop(); jage::streaming::Residency::fault_reads(ReadFault::None); continue; }
        if (how == 0) JAGE_CHECK(s.run("play.stop").ok);
        else if (how == 1) { jage::ui::Element* cancel = toolbar("play-starting-cancel"); JAGE_CHECK(cancel != nullptr); if (cancel != nullptr) cancel->on_click(*cancel); }
        else {
            for (const ed::Session::RunningWork& w : s.running_work()) if (w.title == "Play") JAGE_CHECK(s.cancel_work(w.id, error));
            JAGE_CHECK(app.frame(1.0f / 60.0f));
        }
        how = (how + 1) % 3;
        jage::streaming::Residency::fault_reads(ReadFault::None);
        JAGE_CHECK(!s.playing() && !s.play_starting());
        JAGE_CHECK(app.frame(1.0f / 60.0f) && toolbar("play-starting") == nullptr);
    }
    // a start that is cancelled from the button says so where the user looks
    JAGE_CHECK(s.run("play.start").ok && s.cancel_play_start() && s.play_note() == "Play was cancelled: opening the world");
    std::string refused;
    JAGE_CHECK(!s.start_anyway(refused) && !refused.empty());
    ed::release_game_view(s);
    JAGE_CHECK(s.run("play.start").ok);
    while (!stepped() && s.play_refusal().empty() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    // the first picture can come in the frame of the first step and end the start there
    JAGE_CHECK(s.playing() && stepped() && (!s.play_starting() || s.play_start_step() == ed::Session::kFirstPicture));
    while (s.play_starting() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.playing() && s.play_note().empty());
    const jage::player::Host* host = ed::game_view(s).host();
    JAGE_CHECK(host != nullptr && host->stream_start().stage == jage::player::StreamStage::Running && host->stream_start().needed == 2 && host->stream_start().active == 2);
    const auto said = [&](std::string_view text) { return std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message.find(text) != std::string::npos; }); };
    JAGE_CHECK(said("start of Play: opening the world, ") && said("start of Play: running the game's first step, ") && said("start of Play: drawing the first picture, "));
    while (!host->streaming_settled() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(host->streaming_settled() && s.playing());
    s.stop();
    // a chunk that cannot be read refuses Play in the views; one that never comes holds the start, named, until the game may start without it
    struct Reads { explicit Reads(ReadFault f) { jage::streaming::Residency::fault_reads(f); } ~Reads() { jage::streaming::Residency::fault_reads(ReadFault::None); } };
    const auto start_with = [&] {
        ed::release_game_view(s);
        JAGE_CHECK(s.run("play.start").ok);
        while (!s.play_start_is_stuck() && s.play_starting() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        JAGE_CHECK(app.frame(1.0f / 60.0f));
        std::printf("    %s\n", s.play_note().c_str());
    };
    {
        const Reads refused_reads(ReadFault::Failed);
        start_with();
        JAGE_CHECK(!s.playing() && s.play_note().find("chunk 000_000 did not load: a test refuses the read") != std::string::npos);
    }
    {
        const Reads held_reads(ReadFault::Held);
        start_with();
        JAGE_CHECK(s.play_start_is_stuck() && !stepped() && s.play_note().find("000_000") != std::string::npos && toolbar("play-start-anyway") != nullptr);
        JAGE_CHECK(!s.run("sim.step").ok && !s.run("sim.run", obj({{"steps", j::Value(1.0)}})).ok && !stepped());  // no command steps the game without its ground
        JAGE_CHECK(s.run("play.start_anyway").ok);
        while ((s.playing() || s.play_starting()) && !stepped() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        JAGE_CHECK(s.playing() && stepped());
    }
    s.stop();
    // a networked play's shared clock stands as well until the ground of the server's world is in
    {
        ed::release_game_view(s);
        const Reads held_reads(ReadFault::Held);
        {
            JAGE_CHECK(s.run("net.play", obj({{"clients", j::Value(1.0)}})).ok);
            while ((s.simulation() == nullptr || !s.simulation()->held()) && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
            while (s.play_start_step() != "waiting for the ground" && s.play_starting() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
            for (int i = 0; i < 30; ++i) JAGE_CHECK(app.frame(1.0f / 60.0f));
            // its start is one like a plain play's: named, with Cancel, and with Start anyway once nothing moves
            JAGE_CHECK(s.playing() && s.play_frames() == 0 && !stepped() && s.play_start_step() == "waiting for the ground" && toolbar("play-starting-cancel") != nullptr);
        }
        // chunk 005_000 alone stays unread: a world shown later finds the others in memory
        jage::streaming::Residency::fault_reads(ReadFault::Held, [](std::uint32_t unit) { return unit != 5; });
        const auto look_from_it = [&] {
            for (const auto& eye : jage::renderer::cameras_in_render_order(*s.world())) s.world()->get<sc::Transform>(eye.entity)->position.x = 352;
        };
        while (!stepped() && s.playing() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        JAGE_CHECK(s.playing() && stepped());
        while (s.play_starting() && s.playing() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        JAGE_CHECK(s.playing() && s.play_note().empty());
        // Bug: a client's view said nothing of the ground it waits for. The play goes on, so its clock runs and there is no Cancel, and
        // Start anyway comes where the ground never does.
        {
            JAGE_CHECK(s.run("net.view", obj({{"world", j::Value(0.0)}})).ok && s.play_note() == "The viewed world opens: opening the viewed world");
            look_from_it();
            JAGE_CHECK(app.frame(1.0f / 60.0f) && toolbar("play-starting") != nullptr && toolbar("play-starting-cancel") == nullptr);
            const auto before = s.simulation()->step();
            JAGE_CHECK(!s.start_anyway(refused) && refused.find("it still moves") != std::string::npos);
            bool named = false;
            while (!s.play_start_is_stuck() && s.play_starting() && deadline.open()) {
                JAGE_CHECK(app.frame(1.0f / 60.0f));
                named = named || s.play_note().starts_with("The viewed world opens: waiting for the ground, ");
            }
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            std::printf("    %s\n", s.play_note().c_str());
            JAGE_CHECK(named && s.play_start_is_stuck() && s.playing() && s.simulation()->step() > before && toolbar("play-start-anyway") != nullptr);
            JAGE_CHECK(s.step_waits_for().empty() && s.play_note().find("005_000") != std::string::npos);
            JAGE_CHECK(s.run("play.start_anyway").ok);
        }
        while (s.play_starting() && s.playing() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        JAGE_CHECK(s.playing() && s.play_note().empty() && toolbar("play-starting") == nullptr);
        JAGE_CHECK(said("change of the viewed world: waiting for the ground, "));
        // the server's clock is its own: it stands until the ground of its view is in
        JAGE_CHECK(s.run("net.view", obj({{"world", j::Value("server")}})).ok);
        look_from_it();
        while (s.play_start_step() != "waiting for the ground" && s.play_starting() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        const auto stands = s.simulation()->step();
        for (int i = 0; i < 10; ++i) JAGE_CHECK(app.frame(1.0f / 60.0f));
        JAGE_CHECK(s.playing() && s.simulation()->step() == stands && s.play_starting() && s.step_waits_for() == s.play_note());
        jage::streaming::Residency::fault_reads(ReadFault::None);
        while (s.play_starting() && s.playing() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        while (s.playing() && s.simulation()->step() == stands && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));  // a base step can take more than one frame
        JAGE_CHECK(s.playing() && s.simulation()->step() > stands && s.step_waits_for().empty());
        s.stop();
    }
    s.shutdown();
    p::set_batch_mode(batch);
}

// The start of a play and its end take the project's fonts from the asset database: the window's thread reads no folder for them.
JAGE_TEST(play_start, no_folder_of_the_project_is_read_at_the_press_of_play_or_at_the_stop) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-play-folders", false);
    (void)make_terrain_world(tmp.path());
    std::vector<std::uint8_t> ttf;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), ttf));
    for (int i = 0; i < 60; ++i) JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/things/" + std::to_string(i))));
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/fonts")) && p::write_file(p::join(tmp.path(), "assets/fonts/PlayFolders.ttf"), ttf));
    {
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 4, "load_radius": 6})");
        JAGE_CHECK(w.save(issues));
    }
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { p::set_batch_mode(batch); } } const windowed;
    // the open of a window starts the job pool; without it the watcher lists the project on the frames
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own) jage::jobs::stop(); } } const pool;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = s.watch_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while ((!ed::scene_view(s).shaders_ready() || !s.assets()->listed()) && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    // the folder lists of this thread while `work` runs, and those a lookup of the fonts' names made
    struct Read { std::size_t lists = 0, for_fonts = 0, lookups = 0; };
    const auto reads = [](const auto& work) {
        jage::core::reset();
        { JAGE_PROFILE_ZONE("test.reads", "test"); work(); }
        Read out;
        const auto shot = jage::core::capture();
        const auto within = [](const auto& z, const auto& o) { return z.thread == o.thread && z.start >= o.start && z.end <= o.end; };
        for (const auto& t : shot.zones) if (t.name == "test.reads") for (const auto& z : shot.zones) {
            if (!within(z, t)) continue;
            if (z.name == "ui.project_fonts") ++out.lookups;
            if (z.name != "file.list") continue;
            ++out.lists;
            if (std::ranges::any_of(shot.zones, [&](const auto& f) { return f.name == "ui.project_fonts" && within(z, f); })) ++out.for_fonts;
        }
        return out;
    };
    for (const char* play : {"first", "second"}) {
        JAGE_CHECK(s.run("play.start").ok);
        Read all, press;
        while ((s.play_starting() || s.play_frames() == 0) && s.play_refusal().empty() && deadline.open()) {
            const bool before = s.playing();
            const Read r = reads([&] { JAGE_CHECK(app.frame(1.0f / 60.0f)); });
            if (!before && s.playing()) press = r;
            all.lists += r.lists;
            all.for_fonts += r.for_fonts;
            all.lookups += r.lookups;
        }
        if (!s.play_refusal().empty()) std::printf("    %s\n", s.play_refusal().c_str());
        JAGE_CHECK(s.playing());
        const Read stop = reads([&] { s.stop(); });
        std::printf("    %s play: %zu folders read at the press, %zu until it runs (%zu for fonts in %zu lookups), %zu at the stop\n", play, press.lists, all.lists, all.for_fonts, all.lookups, stop.lists);
        // left: at the Stop the marks of an unfinished file step and the folder of the game's code
        JAGE_CHECK(press.lists == 0 && all.lookups > 0 && all.for_fonts == 0 && stop.lists <= 2 && stop.lookups == 0);
    }
    s.shutdown();
}

// Bug: a play without a number of its own had the number that marks a refused stream, so its world did not stream.
JAGE_TEST(play_start, the_first_play_of_an_editor_streams_its_world_when_it_is_a_networked_one) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-net-first", false);
    (void)make_terrain_world(tmp.path());
    {
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 4, "load_radius": 6})");
        JAGE_CHECK(w.save(issues));
    }
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { jage::streaming::Residency::fault_reads(jage::streaming::Residency::ReadFault::None); p::set_batch_mode(batch); } } const windowed;
    ed::Session s;
    s.autosave_enabled = false;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    const auto steps = [&] { return s.simulation() != nullptr ? s.simulation()->step() : 0; };
    jage::streaming::Residency::fault_reads(jage::streaming::Residency::ReadFault::Held);
    JAGE_CHECK(s.run("net.play", obj({{"clients", j::Value(1.0)}})).ok);
    while ((s.simulation() == nullptr || !s.simulation()->held()) && steps() == 0 && (s.playing() || s.play_starting()) && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.playing() && s.simulation()->held() && steps() == 0);
    // the server keeps its hold only while it is the viewed world: its clock runs every client's game
    JAGE_CHECK(s.run("net.view", obj({{"world", j::Value(0.0)}})).ok && s.run("net.view", obj({{"world", j::Value("server")}})).ok && !s.simulation()->held());
    jage::streaming::Residency::fault_reads(jage::streaming::Residency::ReadFault::None);
    while (steps() == 0 && s.playing() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.playing() && steps() > 0);
    // Bug: a view changed before the first picture made the start go back and forth between two steps, a line each time
    const auto lines = [&] { return std::ranges::count_if(s.console(), [](const ed::ConsoleEntry& e) { return e.message.starts_with("start of Play: "); }); };
    const auto told = lines();
    jage::streaming::Residency::fault_reads(jage::streaming::Residency::ReadFault::Held);
    JAGE_CHECK(s.run("net.view", obj({{"world", j::Value(0.0)}})).ok);
    for (int i = 0; i < 30; ++i) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.playing() && lines() < told + 5);
    jage::streaming::Residency::fault_reads(jage::streaming::Residency::ReadFault::None);
    s.stop();
}

// Bug: a networked play of a streamed world ended when a world was shown a second time ("the static blocks of this world are reserved already").
JAGE_TEST(play_start, a_networked_play_shows_its_worlds_again_in_any_order_and_a_fault_ends_the_view_alone) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-net-again", false);
    const std::string drawn = make_terrain_world(tmp.path());
    {
        sc::Document w, chunk;
        std::vector<sc::Issue> issues;
        // the generated chunks hold colliders alone, of which a client keeps no row
        const std::string first = p::join(tmp.path(), "scenes/world/chunks/000_000");
        JAGE_CHECK(chunk.load(first, issues));
        sc::Entity& crate = chunk.create("Crate", {});
        crate.components["Transform"] = json(R"({"position": [40.0, 60.0, 40.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        crate.components["MeshRenderer"] = json(drawn);
        JAGE_CHECK(chunk.save(first, issues));
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 4, "load_radius": 6})");
        JAGE_CHECK(w.save(issues));
    }
    using ReadFault = jage::streaming::Residency::ReadFault;
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { jage::streaming::Residency::fault_reads(ReadFault::None); p::set_batch_mode(batch); } } const windowed;
    ed::Session s;
    s.autosave_enabled = false;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    const auto frame = [&] { JAGE_CHECK(app.frame(1.0f / 60.0f)); };
    const auto step = [&] { return s.simulation() != nullptr ? s.simulation()->step() : 0; };
    const auto show = [&](const char* world) { return s.run("net.view", obj({{"world", j::Value(world)}})).ok; };
    const auto ground = [&] { jage::physics::Hit h; return jage::physics::raycast(*s.world(), {32, 200, 32}, {0, -1, 0}, 400, h); };
    const auto runs = [&] {  // the clock went on and the shown world has its chunks
        const auto from = step();
        const auto settled = [&] { const jage::player::Host* h = ed::game_view(s).host(); return h != nullptr && h->streaming_settled(); };
        while (s.playing() && (step() < from + 5 || s.play_starting() || !settled() || !ground()) && deadline.open()) frame();
        return s.playing() && step() >= from + 5;
    };
    const auto rows = [&] {
        std::size_t n = 0;
        jage::ecs::Query q(*s.world(), jage::ecs::QueryDesc{.all = {jage::ecs::type_id<sc::SceneOwner>()}, .include_disabled = true});
        for (jage::ecs::ChunkView& v : q.chunks()) for (const sc::SceneOwner& o : v.get_read<sc::SceneOwner>()) n += o.scene >= sc::kChunkOwnerBase ? 1u : 0u;
        return n;
    };
    const auto told = [&] { std::size_t n = 0; for (const ed::ConsoleEntry& e : s.console()) n += e.message.find("is shown without its streamed chunks: ") != std::string::npos ? e.count : 0; return n; };
    JAGE_CHECK(s.run("net.play", obj({{"clients", j::Value(2.0)}})).ok);
    while (!s.playing() && s.play_starting() && deadline.open()) frame();
    // back and forth while it starts
    for (const char* world : {"0", "server", "0", "1", "server"}) {
        JAGE_CHECK(s.playing() && show(world));
        for (int i = 0; i < 4; ++i) frame();
    }
    JAGE_CHECK(runs());
    std::map<std::string, std::size_t> first;
    for (const char* world : {"server", "0", "server", "0", "1", "server", "1", "0"}) {
        const bool plays = s.playing() && show(world) && runs();
        JAGE_CHECK(plays);
        if (!plays) { std::printf("    ended at %s: %s\n", world, s.play_refusal().c_str()); return; }
        const std::size_t n = rows();
        const auto [seen, made] = first.emplace(world, n);
        if (seen->second != n || made) std::printf("    %s: %zu rows of chunks\n", world, n);
        JAGE_CHECK(n > 0 && seen->second == n && ground());
    }
    JAGE_CHECK(told() == 0);
    // a fault while a world is shown: that world stays as it was, the play goes on, and the next showing streams again
    jage::streaming::Residency::fault_reads(ReadFault::Failed);
    JAGE_CHECK(show("server"));
    while (s.playing() && told() == 0 && deadline.open()) frame();
    const auto from = step();
    for (int i = 0; i < 30; ++i) frame();
    JAGE_CHECK(s.playing() && told() == 1 && step() > from && ground());
    jage::streaming::Residency::fault_reads(ReadFault::None);
    for (const char* world : {"0", "server"}) JAGE_CHECK(show(world) && runs() && rows() == first[world] && ground());
    JAGE_CHECK(told() == 1 && !show("7") && !show("left"));
    s.stop();
    s.shutdown();
}

namespace {
// a project whose scene "main" holds 4,000 prefabs of five entities, every fortieth a ghost
bool make_crates(const std::string& folder, std::string& error) {
    if (!sc::Project::create(folder, "slices", error)) return false;
    const auto place = [](sc::Entity& e, int x) { e.components["Transform"] = json(("{\"position\": [" + std::to_string(x) + ".5, 1.0, 2.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [1.0, 1.0, 1.0]}").c_str()); };
    std::vector<sc::Issue> issues;
    sc::Document crate, scene;
    crate.set_prefab(true);
    sc::Entity& lid = crate.create("Lid", {});
    place(lid, 0);
    const sc::LocalId under = lid.id;
    for (int i = 0; i < 4; ++i) place(crate.create("Plank" + std::to_string(i), under), i);
    for (int i = 0; i < 4000; ++i) {
        sc::Entity& e = scene.create("Crate" + std::to_string(i), {});
        place(e, i);
        if (i % 40 == 0) e.components["NetGhost"] = json("{}");
        e.prefab = std::make_unique<sc::PrefabInstance>();
        e.prefab->path = "prefabs/crate";
    }
    return crate.save(p::join(folder, "prefabs/crate"), issues, false) && scene.save(p::join(folder, "scenes/main"), issues, false);
}
}  // namespace

// Bug: a Play expanded its scene and filled its world in one frame of the window (50 to 100 ms with 10,000 entities).
JAGE_TEST(play_start, the_world_of_a_play_fills_over_frames_and_is_the_one_filled_at_once) {
    const jage::test::TempDir tmp("editor-play-slices", false);
    std::string error;
    JAGE_CHECK(make_crates(tmp.path(), error));
    const auto open = [&](ed::Session& s) {
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr);
    };
    std::uint64_t whole = 0;
    std::size_t entities = 0;
    {
        ed::Session s;
        open(s);
        JAGE_CHECK(s.run("play.start").ok && s.playing());
        if (!s.playing()) return;
        whole = jage::ecs::world_hash(*s.world());
        entities = s.world()->entity_count();
        s.stop();
    }
    ed::Session s;
    s.frame_loop = s.open_world_in_background = true;
    open(s);
    const jage::test::HangDeadline deadline(300.0);
    int filling = 0;
    // up to `frames` frames of the start, all of it without a number; the frames it filled in are counted by what the start says
    const auto start = [&](int frames) {
        for (int i = 0; i < frames && !s.playing() && s.play_starting() && deadline.open(); ++i) {
            s.tick(1.0f / 60.0f);
            (void)s.start_ready_play();
            if (s.play_note().ends_with(" of 4000")) ++filling;
        }
    };
    constexpr int kAll = 1 << 30;
    JAGE_CHECK(s.run("play.start").ok && !s.playing() && s.play_starting());
    start(kAll);
    std::printf("    %d frames named how far the world was\n", filling);
    JAGE_CHECK(s.playing() && filling > 1 && s.world()->entity_count() == entities && jage::ecs::world_hash(*s.world()) == whole);
    s.stop();
    // a stop takes the half-filled world back, an edit while it fills is in the world that plays
    JAGE_CHECK(s.run("play.start").ok);
    for (filling = 0; filling == 0 && s.play_starting() && !s.playing() && deadline.open();) start(1);
    JAGE_CHECK(!s.playing() && s.run("play.stop").ok && !s.play_starting());
    for (int i = 0; i < 5; ++i) { s.tick(1.0f / 60.0f); (void)s.start_ready_play(); }
    JAGE_CHECK(!s.playing());
    JAGE_CHECK(s.run("play.start").ok);
    for (filling = 0; filling == 0 && s.play_starting() && !s.playing() && deadline.open();) start(1);
    JAGE_CHECK(!s.playing() && s.run("entity.create", obj({{"name", j::Value("Late")}})).ok);
    start(kAll);
    JAGE_CHECK(s.playing() && s.world()->entity_count() == entities + 1);
    s.stop();
}

// Bug: a networked play expanded its scene and filled every world of its host in the frame of the press.
JAGE_TEST(play_start, the_worlds_of_a_networked_play_fill_over_frames_and_are_the_ones_filled_at_once) {
    const jage::test::TempDir tmp("editor-net-slices", false);
    std::string error;
    JAGE_CHECK(make_crates(tmp.path(), error));
    const auto open = [&](ed::Session& s) {
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr);
    };
    const auto hashes = [](ed::Session& s) {
        std::vector<std::uint64_t> out;
        for (const char* view : {"server", "0", "1"}) {
            JAGE_CHECK(s.run("net.view", obj({{"world", view[0] == 's' ? j::Value("server") : j::Value(static_cast<double>(view[0] - '0'))}})).ok);
            out.push_back(jage::ecs::world_hash(*s.world()));
            out.push_back(s.world()->entity_count());
        }
        return out;
    };
    std::vector<std::uint64_t> whole;
    {
        ed::Session s;
        open(s);
        JAGE_CHECK(s.run("net.play").ok);  // the process's first host registers events its version, read before, does not have
        s.stop();
        JAGE_CHECK(s.run("net.play").ok && s.playing());
        if (s.net_play() == nullptr) return;
        whole = hashes(s);
        s.stop();
    }
    ed::Session s;
    s.frame_loop = s.open_world_in_background = true;
    open(s);
    int slices = 0;
    std::int64_t longest = 0;
    const jage::test::HangDeadline deadline(300.0);
    const auto until_it_plays = [&] {
        slices = 0;
        while (!s.playing() && s.play_starting() && deadline.open()) {
            const std::int64_t t0 = p::monotonic_ns();
            s.tick(1.0f / 60.0f);
            longest = std::max(longest, p::monotonic_ns() - t0);
            ++slices;
        }
    };
    JAGE_CHECK(s.run("net.play").ok && !s.playing() && s.play_starting() && !s.run("net.play").ok && !s.run("play.start").ok);
    until_it_plays();
    std::printf("    %d ticks, the longest %.1f ms\n", slices, static_cast<double>(longest) / 1e6);
    JAGE_CHECK(s.net_play() != nullptr && slices > 3 && hashes(s) == whole);
    s.stop();
    // a stop takes the start back, an edit while the scene is expanded is in the worlds
    JAGE_CHECK(s.run("net.play").ok);
    s.tick(1.0f / 60.0f);
    JAGE_CHECK(s.run("play.stop").ok && !s.play_starting() && !s.playing());
    for (int i = 0; i < 5; ++i) s.tick(1.0f / 60.0f);
    JAGE_CHECK(!s.playing());
    JAGE_CHECK(s.run("net.play").ok);
    s.tick(1.0f / 60.0f);
    const bool expanding = s.play_start_step() == "expanding the scene's prefabs";
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Late")}})).ok);
    until_it_plays();
    JAGE_CHECK(s.net_play() != nullptr && s.world() != nullptr && s.world()->entity_count() == whole[1] + (expanding ? 1u : 0u));
    s.stop();
}

namespace {
// 49 by 49 cells of terrain and an always-loaded document of 10,000 entities over 70 textured models.
void make_large_world(const std::string& dir) {
    const std::string box_ids = make_terrain_world(dir, nullptr, 49, 49, 33);
    auto noise = 0x9e3779b9u;
    for (int i = 0; i < 70; ++i) {
        const std::string name = "large" + std::to_string(i);
        a::Image img;
        img.width = img.height = 512;
        img.pixels.resize(512u * 512u * 4);
        for (std::uint8_t& b : img.pixels) { noise ^= noise << 13; noise ^= noise >> 17; noise ^= noise << 5; b = static_cast<std::uint8_t>(noise >> 24); }
        for (std::size_t at = 3; at < img.pixels.size(); at += 4) img.pixels[at] = 255;
        a::Model model;
        model.meshes = {box()};
        model.meshes[0].name = name;
        a::MaterialData m;
        m.name = name;
        m.base_color_texture.image = name + ".png";
        model.materials = {m};
        model.images = {name + ".png"};
        JAGE_CHECK(p::write_file(p::join(dir, "assets/models/" + name + ".png"), a::encode_png(img)) && p::write_file(p::join(dir, "assets/models/" + name + ".glb"), a::save_glb(model)));
    }
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    JAGE_CHECK(add_cells(dir, box_ids));
    std::vector<std::string> renderers;
    for (int i = 0; i < 70; ++i) {
        const std::string name = "large" + std::to_string(i);
        renderers.push_back("{\"mesh\": \"" + sub_id(db, "mesh:" + name) + "\", \"material\": \"" + sub_id(db, "material:" + name) + "\"}");
    }
    std::string error;
    sc::Document w;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.load(p::join(dir, "scenes/world"), issues));
    for (int i = 0; i < 10000; ++i) {
        sc::Entity& e = w.create("far " + std::to_string(i), {});
        char at[200];
        std::snprintf(at, sizeof at, R"({"position": [%d.0, 40.0, %d.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})", (i % 100) * 31, (i / 100) * 31);
        e.components["Transform"] = json(at);
        e.components["MeshRenderer"] = json(renderers[static_cast<std::size_t>(i) % renderers.size()]);
    }
    sc::Entity& eye = w.create("Eye", {});
    eye.components["Transform"] = json(R"({"position": [1500.0, 80.0, 1500.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    eye.components["Camera"] = json("{}");
    eye.components["StreamingSource"] = json(R"({"activate_radius": 3, "load_radius": 4})");
    JAGE_CHECK(w.save(issues));
    sc::Project project;
    jage::streaming::BuildResult built;
    JAGE_CHECK(project.open(dir, error) && jage::streaming::build_world_index(project, "world", {}, built, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
}
}  // namespace

namespace {
// The ground of the world in `dir` draws with a lit shader graph, and its cut chunks with that graph's holes form.
void ground_with_a_graph(const std::string& dir) {
    constexpr std::string_view kGraph = R"({"format": "jage-shadergraph", "version": 1, "name": "Ground", "kind": "shader",
  "target": {"material": "lit", "surface": "opaque", "alpha_clip": false}, "fragment_blocks": ["b1", "b2", "b3"],
  "nodes": [{"id": "b1", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.BaseColor"}}, {"id": "b2", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.NormalWS"}},
            {"id": "b3", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.Smoothness"}}, {"id": "n1", "kind": "TerrainSurface"}],
  "edges": [{"from": ["n1", 0], "to": ["b1", 0]}, {"from": ["n1", 1], "to": ["b2", 0]}, {"from": ["n1", 5], "to": ["b3", 0]}]})";
    std::string error;
    JAGE_CHECK(p::write_text(p::join(dir, "assets/terrain_layers/ground.shadergraph.json"), kGraph));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/terrain_layers/ground.material.json"), R"({"shader": "ShaderGraph", "graph": "terrain_layers/ground.shadergraph.json", "properties": {}})"));
    sc::Project project;
    JAGE_CHECK(project.open(dir, error));
    for (auto& [name, streaming] : project.settings().as_object()) if (name == "streaming") for (auto& [key, client] : streaming.as_object()) if (key == "client") client.as_object().emplace_back("terrain_surface_material", j::Value("terrain_layers/ground.material.json"));
    JAGE_CHECK(project.save(error));
}
}  // namespace

// Bug: the frame that started a world's terrain read its ground's textures, 19 MB of them in one frame
JAGE_TEST(world, a_grounds_textures_are_read_off_the_frame_and_go_in_one_a_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("editor-ground-textures", true);
    if (!jage::test::require_graphics_device(dev, "the ground's textures")) return;
    const jage::test::TempDir tmp("editor-ground-textures", false);
    const std::string& dir = tmp.path();
    (void)make_terrain_world(dir);
    ground_with_a_graph(dir);
    constexpr std::string_view kGraph = R"({"format": "jage-shadergraph", "version": 1, "name": "Ground", "kind": "shader",
  "target": {"material": "lit", "surface": "opaque", "alpha_clip": false}, "fragment_blocks": ["b1", "b2"],
  "properties": [{"id": "p0", "name": "Detail0", "reference": "_Detail0", "type": "texture2d", "exposed": true}, {"id": "p1", "name": "Detail1", "reference": "_Detail1", "type": "texture2d", "exposed": true}],
  "nodes": [{"id": "b1", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.BaseColor"}}, {"id": "b2", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.Smoothness"}},
            {"id": "n1", "kind": "TerrainSurface"}, {"id": "t0", "kind": "Property", "settings": {"property": "p0"}}, {"id": "t1", "kind": "Property", "settings": {"property": "p1"}},
            {"id": "s0", "kind": "SampleTexture2D", "settings": {}}, {"id": "s1", "kind": "SampleTexture2D", "settings": {}}],
  "edges": [{"from": ["t0", 0], "to": ["s0", 1]}, {"from": ["n1", 7], "to": ["s0", 2]}, {"from": ["s0", 0], "to": ["b1", 0]},
            {"from": ["t1", 0], "to": ["s1", 1]}, {"from": ["n1", 7], "to": ["s1", 2]}, {"from": ["s1", 4], "to": ["b2", 0]}]})";
    const std::string folder = p::join(dir, "assets/terrain_layers");
    JAGE_CHECK(p::write_text(p::join(folder, "ground.shadergraph.json"), kGraph));
    JAGE_CHECK(p::write_text(p::join(folder, "ground.material.json"),
                             R"({"shader": "ShaderGraph", "graph": "terrain_layers/ground.shadergraph.json", "properties": {}, "textures": {"_Detail0": "terrain_layers/detail0.png", "_Detail1": "terrain_layers/detail1.png"}})"));
    for (int i = 0; i < 2; ++i) {
        a::Image img;
        img.width = img.height = 64;
        img.format = a::PixelFormat::RGBA8;
        for (int t = 0; t < 64 * 64; ++t) img.pixels.insert(img.pixels.end(), {static_cast<std::uint8_t>(t + 80 * i), 120, 60, 255});
        JAGE_CHECK(p::write_file(p::join(folder, "detail" + std::to_string(i) + ".png"), a::encode_png(img)));
    }
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        // a normal map holds two channels: the graph takes it under a name of its own
        const a::ManifestEntry* known = db.manifest().find_path("terrain_layers/detail1.png");
        a::ManifestEntry* bumps = known != nullptr ? db.manifest().find(known->id) : nullptr;
        JAGE_CHECK(bumps != nullptr);
        if (bumps != nullptr) bumps->settings = json(R"({"role": "normal"})");
        JAGE_CHECK(db.save());
    }
    if (!jage::jobs::started()) jage::jobs::start();
    {
        std::string error;
        sc::Project project;
        JAGE_CHECK(project.open(dir, error));
        jage::renderer::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        jage::player::PreparedWorld made;
        const bool ready = jage::player::prepare_world(jage::player::WorldStartDesc{.project = &project, .world = "world"}, made, error);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ready && made.terrain.present && made.terrain.surface_textures.size() == 2);
        jage::renderer::TextureStore& textures = renderer.textures();
        const auto bound = [&] { return (textures.find("terrain_layers/detail0.png") != 0 ? 1 : 0) + (textures.find("terrain_layers/detail1.png") != 0 ? 1 : 0); };
        jage::player::stage_world_terrain(renderer, project, {}, made.terrain, 2, 1);
        const jage::test::HangDeadline deadline(120.0);
        int most = 0;
        for (bool done = false; !done && deadline.open(); p::sleep_ns(1'000'000)) {
            const int before = bound();
            done = jage::player::step_world_terrain(renderer, made.terrain);
            most = std::max(most, bound() - before);
        }
        JAGE_CHECK(bound() == 2 && most == 1);
        const std::uint32_t reads = textures.derived_stats().cache_hits, derived = textures.derived_stats().derived;
        for (const char* f : {"ground.shadergraph.json", "ground.material.json", "detail0.png", "detail1.png"}) JAGE_CHECK(p::remove_file(p::join(folder, f)));
        jage::player::WorldTerrain out;
        const bool started = jage::player::start_world_terrain(renderer, project, {}, std::move(made.terrain), 2, 1, out, error);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(started && out.terrain != nullptr && textures.derived_stats().cache_hits == reads && textures.derived_stats().derived == derived);
        out.terrain.reset();
        dev->wait_idle();
    }
    jage::jobs::stop();
}

// Bug: with an empty shader cache the first step ran, and the tab showed its picture, over ground whose shaders were still being compiled.
JAGE_TEST(play_cold, the_first_play_on_an_empty_shader_cache_begins_once_its_ground_can_be_drawn) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-play-cold", false);
    (void)make_terrain_world(tmp.path());
    ground_with_a_graph(tmp.path());
    {
        // two boxes with a graph each beside the ground's: several requests wait at one time
        JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/things")));
        for (const std::string name : {"red", "blue"}) {
            const std::string file = p::join(tmp.path(), "assets/things/" + name), color = name == "red" ? R"({"1": {"value": [0.75]}, "3": {"value": [0.1]}})" : R"({"1": {"value": [0.1]}, "3": {"value": [0.75]}})";
            JAGE_CHECK(p::write_text(file + ".shadergraph.json", R"({"format": "jage-shadergraph", "version": 1, "name": ")" + name + R"(", "kind": "shader",
  "target": {"material": "lit", "surface": "opaque", "alpha_clip": false}, "fragment_blocks": ["b1"],
  "nodes": [{"id": "b1", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.BaseColor"}}, {"id": "n1", "kind": "Vector3", "inputs": )" + color + R"(}],
  "edges": [{"from": ["n1", 0], "to": ["b1", 0]}]})"));
            JAGE_CHECK(p::write_text(file + ".material.json", R"({"shader": "ShaderGraph", "graph": "things/)" + name + R"(.shadergraph.json", "properties": {}})"));
        }
        a::Database db(tmp.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        int boxes = 0;
        for (const a::AssetRecord& r : db.records()) {
            if (!r.path.starts_with("things/") || !r.path.ends_with(".material.json")) continue;
            sc::Entity& e = w.create("Box" + std::to_string(boxes), {});
            e.components["Transform"] = json("{\"position\": [" + std::to_string(31 + 2 * boxes) + ".0, 38.5, 29.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [1.0, 1.0, 1.0]}");
            e.components["MeshRenderer"] = json("{\"mesh\": \"" + sub_id(db, "mesh:Box") + "\", \"material\": \"" + r.id.str() + "\"}");
            ++boxes;
        }
        JAGE_CHECK(boxes == 2);
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 40.0, 32.0], "rotation": [-0.35, 0.0, 0.0, 0.94], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 4, "load_radius": 6})");
        JAGE_CHECK(w.save(issues));
    }
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { p::set_batch_mode(batch); } } const windowed;
    struct CacheBack { std::string dir = jage::shaders::cache_directory(); ~CacheBack() { jage::shaders::set_cache_directory(dir); } } const cache_back;
    jage::shaders::set_cache_directory(p::join(tmp.path(), "no-shaders"));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    ed::GameView& v = ed::game_view(s);
    const auto stepped = [&] { return s.simulation() != nullptr && s.simulation()->step() > 0; };
    JAGE_CHECK(s.run("play.start").ok);
    // the player takes what it finds before it draws and ends its journal once, so what is left after a frame was made by its drawing
    std::vector<jage::rhi::NotedObject> made_objects;
    const auto collect = [&] { for (jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) made_objects.push_back(std::move(o)); };
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    std::uint32_t lacked = 0, hidden = 0;
    bool began_whole = false;
    double longest = 0;
    while ((!stepped() || s.play_starting()) && s.play_refusal().empty() && deadline.open()) {
        const bool lacks = v.host() == nullptr || v.shader_wait().waiting(), before = !stepped();
        const std::int64_t from = p::monotonic_ns();
        JAGE_CHECK(app.frame(1.0f / 60.0f));
        longest = std::max(longest, static_cast<double>(p::monotonic_ns() - from) / 1e6);
        collect();
        jage::rhi::note_objects(true);
        lacked += before && lacks && v.host() != nullptr ? 1 : 0;
        hidden += v.picture_hidden() ? 1 : 0;
        if (before && stepped()) began_whole = !lacks;
    }
    if (!s.play_refusal().empty()) std::printf("    %s\n", s.play_refusal().c_str());
    std::size_t graph_stages = 0, on_window = 0;
    collect();
    for (const jage::rhi::NotedObject& o : made_objects)
        if (o.kind == "shader" && o.name.find("sg_") != std::string::npos) { ++graph_stages; on_window += o.thread == p::current_thread_id() ? 1 : 0; }
    jage::rhi::note_objects(false);
    std::printf("    %u frames before the first step lacked a draw, %u showed no picture, the longest %.1f ms; %zu stages of the ground's graph seen, %zu of them made on the window's thread\n", lacked, hidden, longest, graph_stages, on_window);
    JAGE_CHECK(s.playing() && stepped() && deadline.open());
    JAGE_CHECK(lacked > 0 && hidden > 0 && began_whole);
    std::vector<p::FileInfo> generated;
    JAGE_CHECK(p::list_directory(p::join(jage::shaders::cache_directory(), "shadergraph"), generated) && !generated.empty());  // the ground did draw with its graph
    JAGE_CHECK(on_window == 0);
    JAGE_CHECK(!v.picture_hidden() && !v.shader_wait().waiting());
    // Bug: one thread compiled them all while the picture waited (8.1 s); a request keeps one lane, so three materials ask here
    const std::uint32_t at_once = v.host()->renderer()->threaded_most_at_once();
    std::printf("    at most %u stages and pipelines in the making at one time\n", at_once);
    JAGE_CHECK(at_once >= 2 || p::hardware_threads() < 4);
    s.stop();
}

// Bug: assets were read in the order their entities stand in the world, eight a frame: the player's body came 1.5 s after a play's first
// picture, behind 10,141 others, and the world filled in for more than 20 s.
static double body_behind_ten_thousand_assets(bool plays) {
    const jage::test::TempDir tmp("editor-play-behind", false);
    (void)make_terrain_world(tmp.path());
    ground_with_a_graph(tmp.path());
    constexpr int kThings = 10138, kSide = 101;  // with the box and the body's mesh and material 10,141 assets
    std::uint64_t body_mesh = 0;
    {
        a::Model model;
        model.meshes = {box()};
        model.meshes.front().name = "Body";
        a::MaterialData skin;
        skin.name = "Skin";
        model.materials = {skin};
        JAGE_CHECK(p::write_file(p::join(tmp.path(), "assets/models/body.glb"), a::save_glb(model)) && p::create_directories(p::join(tmp.path(), "assets/things")));
        for (int i = 0; i < kThings; ++i) {
            const std::string name = "thing" + std::to_string(i);
            JAGE_CHECK(p::write_text(p::join(tmp.path(), "assets/things/" + name + ".material.json"), R"({"format": "jage-material", "version": 2, "name": ")" + name + R"(", "shader": "Lit", "properties": {}})"));
        }
        a::Database db(tmp.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        std::vector<std::string> things;
        for (const a::AssetRecord& r : db.records()) if (r.path.starts_with("things/")) things.push_back(r.id.str());
        JAGE_CHECK(things.size() == static_cast<std::size_t>(kThings));
        const std::string cube = sub_id(db, "mesh:Box"), body = sub_id(db, "mesh:Body");
        body_mesh = std::strtoull(body.c_str(), nullptr, 16);
        JAGE_CHECK(body_mesh != 0 && !cube.empty());
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        const auto place = [](sc::Entity& e, double x, double y, double z) {
            e.components["Transform"] = json(("{\"position\": [" + std::to_string(x) + ", " + std::to_string(y) + ", " + std::to_string(z) + "], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [1.0, 1.0, 1.0]}").c_str());
        };
        for (std::size_t i = 0; i < things.size(); ++i) {
            sc::Entity& e = w.create("Thing" + std::to_string(i), {});
            place(e, 32.0 + (static_cast<int>(i) % kSide - kSide / 2) * 5.0, 12.0, 32.0 + (static_cast<int>(i) / kSide - kSide / 2) * 5.0);
            e.components["MeshRenderer"] = json(("{\"mesh\": \"" + cube + "\", \"material\": \"" + things[i] + "\"}").c_str());
        }
        sc::Entity& player = w.create("Body", {});
        place(player, 32.0, 38.5, 30.0);
        player.components["MeshRenderer"] = json(("{\"mesh\": \"" + body + "\", \"material\": \"" + sub_id(db, "material:Skin") + "\"}").c_str());
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 40.0, 32.0], "rotation": [-0.35, 0.0, 0.0, 0.94], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 64, "load_radius": 128})");
        JAGE_CHECK(w.save(issues));
    }
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { p::set_batch_mode(batch); } } const windowed;
    struct CacheBack { std::string dir = jage::shaders::cache_directory(); ~CacheBack() { jage::shaders::set_cache_directory(dir); } } const cache_back;
    jage::shaders::set_cache_directory(p::join(tmp.path(), "no-shaders"));  // the first play makes its shaders, the second finds them
    // the open of a window starts the job pool before the first frame; without it the watcher's first pass stays on that frame
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own) jage::jobs::stop(); } } const pool;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    if (!app.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return 0.0; }
    s.open_world_in_background = s.watch_in_background = true;  // a headless editor walks and reads the project on its frames, a window on a job
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    ed::scene_view(s).set_in_window(true);
    const jage::test::HangDeadline deadline(300.0);
    // at a display's pace, as a window draws: what a frame leaves of it is the display's
    LongestStep opening;
    bool opens = true;
    const auto frame = [&] {
        const auto draw = [&] { const bool drawn = app.frame(1.0f / 60.0f); JAGE_CHECK(drawn); return drawn; };
        const std::int64_t from = p::monotonic_ns();
        (void)(opens ? opening.timed("a frame of the opening", draw) : draw());
        const std::int64_t took = p::monotonic_ns() - from;
        if (took < 16'666'667) p::sleep_ns(16'666'667 - took);
        return static_cast<double>(took) / 1e6;
    };
    // the watcher's first passes: 10,141 sources are listed and compared with the index, those whose stamps have not settled are read
    while ((!ed::scene_view(s).shaders_ready() || s.assets()->unsure_pending().count > 0) && deadline.open()) (void)frame();
    opens = false;
    opening.print();
    JAGE_CHECK(s.assets()->unsure_pending().count == 0);
    if (!plays) { s.shutdown(); return opening.ms; }
    const auto say = [](const char* what, std::vector<double> ms) {
        if (ms.empty()) return;
        std::ranges::sort(ms);
        std::printf("    %s: %zu frames, median %.2f ms, 95th %.2f, 99th %.2f, longest %.2f\n", what, ms.size(), ms[ms.size() / 2], ms[ms.size() * 95 / 100], ms[ms.size() * 99 / 100], ms.back());
    };
    for (const char* cache : {"empty", "kept"}) {
        ed::GameView& v = ed::game_view(s);
        const auto drawing = [&] { return v.host() != nullptr ? v.host()->renderer() : nullptr; };
        const auto waits = [&] { return drawing() != nullptr ? drawing()->await_counts().pending : std::size_t{0}; };
        const auto there = [&] { return drawing() != nullptr && std::ranges::any_of(drawing()->extracted(), [&](const auto& x) { return x.mesh_key == body_mesh; }); };
        std::vector<double> starting, filling, full;
        const std::int64_t pressed = p::monotonic_ns();
        const auto since = [&] { return static_cast<double>(p::monotonic_ns() - pressed) / 1e9; };
        JAGE_CHECK(s.run("play.start").ok);
        std::size_t most = 0;
        while ((s.play_frames() == 0 || s.play_starting() || v.host() == nullptr) && s.play_refusal().empty() && deadline.open()) {
            starting.push_back(frame());
            most = std::max(most, waits());
        }
        if (!s.play_refusal().empty()) std::printf("    %s\n", s.play_refusal().c_str());
        const double ground = since();
        JAGE_CHECK(s.playing() && drawing() != nullptr);
        if (drawing() == nullptr) return opening.ms;
        JAGE_CHECK(v.host()->start_drawn());  // the chunks around the start are drawn, not only their colliders
        const std::size_t left = waits();
        const bool first = there();
        double body = first ? ground : 0;
        while ((waits() > 0 || body == 0) && deadline.open()) {
            filling.push_back(frame());
            if (body == 0 && there()) body = since();
        }
        const double all = since();
        for (int i = 0; i < 200; ++i) full.push_back(frame());
        std::printf("    %s shader cache, after the press: the ground %.2f s, the body %.2f s, all %.2f s; %zu of %zu assets were still to come at the first picture\n", cache, ground, body, all, left, most);
        say("while the play starts", starting);
        say("while the rest comes", filling);
        say("once all is there", full);
        JAGE_CHECK(most >= 10'000 && first && deadline.open());
        s.stop();
        ed::release_game_view(s);
    }
    s.shutdown();
    return opening.ms;
}

JAGE_TEST(play_cold, a_body_behind_ten_thousand_assets_is_in_the_first_picture) {
    if (!jage::test::require_native_backend("play")) return;
    bool plays = true;  // once: a second measurement is of the opening alone
    jage::test::timing_bound("editor.play_cold the longest frame while a window takes in a project of 10,141 assets", jage::test::Bound::Below, 100.0, "ms", [&] { return body_behind_ten_thousand_assets(std::exchange(plays, false)); });
}

// Bug: the first step waits for the colliders of the ground alone, and the first picture showed the player over ground that was not drawn yet.
JAGE_TEST(play_cold, the_first_picture_waits_for_a_chunk_that_is_drawn_later_than_its_colliders) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-play-drawn", false);
    const std::string model = make_terrain_world(tmp.path());
    std::uint64_t mesh = 0;
    {
        a::Database db(tmp.path());
        JAGE_CHECK(db.open());
        mesh = std::strtoull(sub_id(db, "mesh:Box").c_str(), nullptr, 16);
        std::vector<sc::Issue> issues;
        sc::Document chunk;
        const std::string folder = p::join(tmp.path(), "scenes/world/chunks/000_000");
        JAGE_CHECK(chunk.load(folder, issues));
        sc::Entity& stone = chunk.create("Stone", {});
        stone.components["Transform"] = json(R"({"position": [32.0, 38.0, 24.0]})");
        stone.components["MeshRenderer"] = json(model.c_str());
        JAGE_CHECK(chunk.save(folder, issues));
        sc::Document w;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 40.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 4, "load_radius": 6})");
        JAGE_CHECK(w.save(issues));
    }
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { p::set_batch_mode(batch); } } const windowed;
    struct Held { Held() { jage::renderer::StreamedAssets::hold_reads(true); } ~Held() { jage::renderer::StreamedAssets::hold_reads(false); } };
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    std::optional<Held> held(std::in_place);  // meshes and textures of the chunks stay unread, their colliders come
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    ed::GameView& v = ed::game_view(s);
    JAGE_CHECK(s.run("play.start").ok);
    while (s.play_frames() == 0 && s.play_refusal().empty() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.playing() && s.play_frames() > 0 && v.host() != nullptr && !v.host()->start_drawn());
    // the start goes on without ground that stands still for 20 s, which a software device needs for 60 frames
    const std::int64_t enough = p::monotonic_ns() + 8'000'000'000;
    for (int seen = 0; s.playing() && seen < 60 && (seen < 3 || p::monotonic_ns() < enough) && deadline.open(); seen += v.shader_wait().waiting() ? 0 : 1) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.play_starting());  // nothing but the chunk is missing, and no picture is shown
    held.reset();
    while (s.play_starting() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.playing() && v.host() != nullptr && v.host()->start_drawn() && v.host()->renderer() != nullptr);
    if (v.host() == nullptr || v.host()->renderer() == nullptr) return;
    JAGE_CHECK(std::ranges::any_of(v.host()->renderer()->extracted(), [&](const auto& x) { return x.mesh_key == mesh; }));
    s.stop();
    s.shutdown();
}

// Bug: a Play read every sound document of the project and the clips they name in one frame of the window (7.3 s on an external drive).
JAGE_TEST(play_start, the_sounds_are_read_beside_the_window_and_are_there_before_the_games_first_step) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-play-sounds", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(tmp.path(), "sounds", error) && p::create_directories(p::join(tmp.path(), "assets/audio/steps")));
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "assets/audio/game.mixer.json"), R"({"buses": [{"id": "voices"}]})"));
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "assets/audio/steps/stone.soundgroup.json"), R"({"id": "stone", "bus": "voices", "variations": [{"clip": "00000000000000a1"}]})"));
    a::AudioClip tone;
    tone.sample_rate = 48000;
    tone.channels = 1;
    for (int i = 0; i < 4800; ++i) tone.samples.push_back(static_cast<float>(i % 96) / 96.0f - 0.5f);
    JAGE_CHECK(p::write_file(p::join(tmp.path(), "assets/tone.wav"), a::encode_wav(tone)));
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}}]})"));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr);
    jage::audio::Engine& audio = jage::audio::engine();
    const auto there = [&] { return audio.find_bus("voices") != 0xFFFFFFFFu && audio.find_group("stone") != 0; };
    const auto sounds = [&] { const jage::audio::SoundGroupDesc* g = audio.group(audio.find_group("stone")); return g != nullptr && g->variations.size() == 1 && g->variations[0].clip != nullptr; };
    const jage::test::HangDeadline deadline(300.0);
    std::atomic<int> frames{0};
    const auto frame = [&] { JAGE_CHECK(app.frame(1.0f / 60.0f)); ++frames; };
    const auto until = [&](const auto& done) { while (!done() && deadline.open()) frame(); };
    // a read on the window's thread would stand here until it is let go: no frame ends for 40 s
    std::atomic<bool> read{false}, stood{false};
    jage::audio::hold_project_audio_reads(true);
    std::thread late([&] {
        for (int i = 0, last = -1; i < 4000 && !read.load(); ++i, p::sleep_ns(10'000'000)) if (const int now = frames.load(); now != std::exchange(last, now)) i = 0;
        if (!read.exchange(true)) { stood.store(true); jage::audio::hold_project_audio_reads(false); }
    });
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.play_start_step() == "reading the sounds" || stood.load(); });
    for (int i = 0; i < 30; ++i) frame();
    JAGE_CHECK(!stood.load() && s.playing() && s.sounds_loading() && s.simulation()->step() == 0 && !there());
    // a Play stopped meanwhile leaves none of them behind
    JAGE_CHECK(s.run("play.stop").ok);
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.play_start_step() == "reading the sounds"; });
    read.store(true);
    jage::audio::hold_project_audio_reads(false);
    late.join();
    until([&] { return s.simulation() != nullptr && s.simulation()->step() > 0; });
    JAGE_CHECK(!s.sounds_loading() && there() && sounds() && (audio.running() || audio.opening()));
    JAGE_CHECK(s.run("play.stop").ok && !there());
    s.shutdown();
    p::set_batch_mode(batch);
}

// The world document's own meshes and materials wait for the world's streamer: making the Game view's renderer reads none of their files.
JAGE_TEST(play_start, the_game_view_starts_while_the_world_documents_models_are_unread_and_they_draw_later) {
    if (!jage::test::require_native_backend("play")) return;
    const jage::test::TempDir tmp("editor-play-start-assets", false);
    const std::string drawn = make_terrain_world(tmp.path());
    {
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 5, "load_radius": 6})");
        sc::Entity& statue = w.create("Statue", {});
        statue.components["Transform"] = json(R"({"position": [32.0, 60.0, 24.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        statue.components["MeshRenderer"] = json(drawn);
        JAGE_CHECK(w.save(issues));
    }
    const std::uint64_t mesh = std::strtoull(json(drawn).find("mesh")->as_string().c_str(), nullptr, 16);
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    ed::release_game_view(s);
    JAGE_CHECK(s.run("play.start").ok);
    const auto view = [&]() -> const jage::renderer::Renderer* { jage::player::Host* h = ed::game_view(s).host(); return h != nullptr ? h->renderer() : nullptr; };
    while (view() == nullptr && s.play_starting() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    // its frames may run for a loading screen, its clock waits for the world
    const auto steps = [&] { return s.simulation() != nullptr ? s.simulation()->step() : 0; };
    JAGE_CHECK(mesh != 0 && view() != nullptr && s.play_starting() && steps() == 0);
    if (view() != nullptr) JAGE_CHECK(!view()->mesh_parts_bound(mesh) && view()->awaiting_assets());
    while (view() != nullptr && (!view()->mesh_parts_bound(mesh) || steps() == 0) && s.play_refusal().empty() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(s.playing() && steps() > 0 && view() != nullptr && view()->mesh_parts_bound(mesh));
    s.stop();
    s.shutdown();
    p::set_batch_mode(batch);
}

// Bug: a second Play bound every material the game takes in its Setup on the window's thread. They come with the world's streamer, and the first
// picture of each Play has them.
JAGE_TEST(play_start, a_second_play_binds_what_the_games_setup_takes_beside_the_window) {
    if (!jage::test::require_native_backend("play")) return;
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir tmp("editor-play-start-setup", false);
    const std::string drawn = make_terrain_world(tmp.path());
    constexpr int kMaterials = 50;
    const std::string art = p::join(tmp.path(), "assets/setup");
    a::Image green;
    green.width = green.height = 16;
    green.format = a::PixelFormat::RGBA8;
    for (int i = 0; i < 16 * 16; ++i) green.pixels.insert(green.pixels.end(), {0, 255, 0, 255});
    JAGE_CHECK(p::create_directories(art) && p::write_file(p::join(art, "green.png"), a::encode_png(green)));
    for (int i = 0; i < kMaterials; ++i)
        JAGE_CHECK(p::write_text(p::join(art, "m" + std::to_string(i) + ".material.json"), R"({"format": "jage-material", "version": 2, "name": "m)" + std::to_string(i) +
                                 R"(", "shader": "Unlit", "textures": {"_BaseMap": "setup/green.png"}})"));
    std::vector<std::uint64_t> ids;
    {
        a::Database db(tmp.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        for (int i = 0; i < kMaterials; ++i) if (const auto rec = db.find_path("setup/m" + std::to_string(i) + ".material.json"); rec != nullptr) ids.push_back(rec->id.value);
    }
    JAGE_CHECK(ids.size() == static_cast<std::size_t>(kMaterials));
    if (ids.size() != static_cast<std::size_t>(kMaterials)) return;
    std::string list;
    for (const std::uint64_t id : ids) list += "0x" + a::AssetId{id}.str() + "ul, ";
    // half as materials, half as a group; the statue in the picture is drawn with the first
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "source")) && p::write_text(p::join(tmp.path(), "source/Game.cs"), "using Jage;\nusing Jage.Rendering;\n"
        "[assembly: Jage.Game(typeof(Takes.Game))]\nnamespace Takes {\npublic sealed class Game : IGame {\n"
        " public static readonly ulong[] Ids = { " + list + "};\n"
        " public static AssetBind? Group;\n"
        " public void Setup(GameSetup game) {\n"
        "  for (int i = 0; i < Ids.Length / 2; ++i) Material.FromAsset(new AssetRef { id = Ids[i] });\n"
        "  var rest = new AssetRef[Ids.Length - Ids.Length / 2];\n"
        "  for (int i = 0; i < rest.Length; ++i) rest[i] = new AssetRef { id = Ids[Ids.Length / 2 + i] };\n"
        "  Group = Assets.Bind(rest);\n"
        "  Log.Info(\"takes\", $\"assets taken: {Ids.Length}\"); } }\n}\n"));
    {
        sc::Document w;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.load(p::join(tmp.path(), "scenes/world"), issues));
        sc::Entity& eye = w.create("Eye", {});
        eye.components["Transform"] = json(R"({"position": [32.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        eye.components["Camera"] = json("{}");
        eye.components["StreamingSource"] = json(R"({"activate_radius": 5, "load_radius": 6})");
        sc::Entity& statue = w.create("Statue", {});
        statue.components["Transform"] = json(R"({"position": [32.0, 60.0, 28.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        statue.components["MeshRenderer"] = obj({{"mesh", j::Value(std::string(json(drawn).find("mesh")->as_string()))}, {"material", j::Value(a::AssetId{ids[0]}.str())}});
        JAGE_CHECK(w.save(issues));
    }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    const auto took = [&] { std::size_t n = 0; for (const ed::ConsoleEntry& e : s.console()) n += e.message.find("assets taken: ") != std::string::npos ? e.count : 0; return n; };
    for (int play = 0; play < 2; ++play) {
        jage::core::reset_frame_load_waits();
        std::size_t binds = 0, frames = 0;
        JAGE_CHECK(s.run("play.start").ok);
        while ((!s.playing() || s.play_starting()) && s.play_refusal().empty() && deadline.open()) {
            const std::int64_t from = jage::core::now();
            { JAGE_PROFILE_ZONE("test.setup.frame", "test"); JAGE_CHECK(app.frame(1.0f / 60.0f)); }
            ++frames;
            const auto zones = jage::core::capture().zones;
            const auto mine = std::find_if(zones.begin(), zones.end(), [&](const jage::core::Zone& z) { return z.name == "test.setup.frame" && z.start >= from; });
            JAGE_CHECK(mine != zones.end());
            if (mine != zones.end()) for (const jage::core::Zone& z : zones) binds += z.thread == mine->thread && z.start >= from && z.name == "bind-project-assets" ? 1 : 0;
        }
        const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
        if (!s.playing()) std::printf("    %s\n", s.play_refusal().substr(0, 600).c_str());
        JAGE_CHECK(s.playing());
        if (!s.playing()) break;
        std::vector<std::uint8_t> px;
        std::uint32_t w = 0, h = 0;
        JAGE_CHECK(ed::game_view(s).render_now(error, &px, &w, &h) && px.size() == std::size_t{w} * h * 4 && !px.empty());
        const std::size_t middle = px.empty() ? 0 : (std::size_t{h / 2} * w + w / 2) * 4;
        const bool textured = !px.empty() && px[middle + 1] > 100 && px[middle] < 60 && px[middle + 2] < 60;
        const auto unbound = [&] {
            jage::player::Host* host = ed::game_view(s).host();
            const jage::renderer::Renderer* r = host != nullptr ? host->renderer() : nullptr;
            return r == nullptr ? ids.size() : static_cast<std::size_t>(std::count_if(ids.begin(), ids.end(), [&](std::uint64_t id) { return !r->asset_bound_now(id); }));
        };
        std::printf("    play %d: %zu frames to the first picture, %zu binds on the window's thread, %llu loading waits %s, the statue has its texture: %d\n", play + 1, frames, binds,
                    static_cast<unsigned long long>(waits.count), waits.longest.c_str(), textured ? 1 : 0);
        for (const std::string& cause : waits.causes) std::printf("      waited: %s\n", cause.c_str());
        while (unbound() != 0 && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
        JAGE_CHECK(took() == static_cast<std::size_t>(play + 1) && textured && unbound() == 0);
        if (play == 1) JAGE_CHECK(binds == 0 && waits.count == 0);
        JAGE_CHECK(s.run("play.stop").ok);
    }
    s.shutdown();
    p::set_batch_mode(batch);
}

namespace {
// An unlit graph's material in the project's assets: the kind an indirect draw takes. Its id, empty with the reason in `error`.
std::string graph_material(const std::string& dir, std::string& error) {
    namespace sg = jage::shadergraph;
    sg::Graph g = sg::new_graph("cover", sg::TargetMaterial::Unlit);
    if (!sg::set_target(g, "render_face", j::Value("both"), error) || !sg::save_graph(p::join(dir, "assets/cover.shadergraph.json"), g, error)) return {};
    if (!p::write_text(p::join(dir, "assets/cover.material.json"), R"({"format": "jage-material", "version": 1, "name": "cover", "shader": "ShaderGraph", "graph": "cover.shadergraph.json"})")) { error = "no material"; return {}; }
    a::Database db(dir);
    if (!db.open()) { error = "no database"; return {}; }
    db.scan();
    if (!db.save()) { error = "the index is not saved"; return {}; }
    for (const a::AssetRecord& r : db.records()) if (r.path == "cover.material.json") return r.id.str();
    error = "the material did not import";
    return {};
}
// A game as a ground cover is made: its system asks for a mesh and a material and makes its instance buffer in OnCreate, and draws once it has all three.
std::string cover_game(std::string_view mesh, std::string_view material) {
    return "using Jage;\nusing Jage.Components;\nusing Jage.Rendering;\n[assembly: Jage.Game(typeof(Cover.CoverGame))]\nnamespace Cover {\n"
           "public sealed class CoverGame : IGame { public void Setup(GameSetup game) => game.Add(new Ground()); }\n"
           "public sealed class Ground : ISystem {\n"
           " private static readonly AssetRef MeshId = new() { id = 0x" + std::string(mesh) + "ul }, MaterialId = new() { id = 0x" + std::string(material) + "ul };\n"
           " private AssetBind _bind = null!; private GraphicsBuffer _buffer = null!; private int _said = -1;\n"
           " private static string Word(bool there) => there ? \"there\" : \"missing\";\n"
           " public void Declare(SystemBuilder b) => b.Name(\"Cover.ground\").Group(SystemGroup.Presentation).Doc(\"draws what OnCreate asked for\");\n"
           " public void OnCreate(World world) { _bind = Assets.Bind(new[] { MeshId, MaterialId }); _buffer = new GraphicsBuffer(64, 16, \"cover\"); Log.Info(\"cover\", $\"after OnCreate: buffer {Word(_buffer.IsValid)}\"); }\n"
           " public void OnDestroy() { _bind.Dispose(); _buffer.Dispose(); }\n"
           " public void OnUpdate(ref SystemContext ctx) {\n"
           "  bool mesh = Assets.IsBound(MeshId), material = Assets.IsBound(MaterialId);\n"
           "  int now = (mesh ? 1 : 0) + (material ? 2 : 0) + (_buffer.IsValid ? 4 : 0);\n"
           "  if (now != _said) { _said = now; Log.Info(\"cover\", $\"cover: bound mesh {Word(mesh)}, bound material {Word(material)}, buffer {Word(_buffer.IsValid)}\"); }\n"
           "  if (!mesh || !material || !_buffer.IsValid) return;\n"
           "  var draw = new DrawParams(Material.FromAsset(MaterialId)) { Bounds = new Bounds(new Vec3(32, 60, 22), new Vec3(8, 8, 8)) };\n"
           "  System.Span<IndirectCommand> one = stackalloc IndirectCommand[1]; one[0] = new IndirectCommand { InstanceCount = 64 };\n"
           "  Graphics.DrawMeshIndirect(draw, Mesh.FromAsset(MeshId), 0, _buffer, one, Mat4.Translation(new Vec3(32, 60, 22)));\n"
           " }\n}\n}\n";
}
// A streamed world seen by one camera, with that game as its source.
bool cover_project(const std::string& dir, std::string& error) {
    const std::string mesh = json(make_terrain_world(dir)).find("mesh")->as_string(), material = graph_material(dir, error);
    sc::Document w;
    std::vector<sc::Issue> issues;
    if (material.empty() || !w.load(p::join(dir, "scenes/world"), issues)) return false;
    sc::Entity& eye = w.create("Eye", {});
    eye.components["Transform"] = json(R"({"position": [32.0, 60.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    eye.components["Camera"] = json("{}");
    eye.components["StreamingSource"] = json(R"({"activate_radius": 1, "load_radius": 1})");
    return w.save(issues) && p::create_directories(p::join(dir, "source")) && p::write_text(p::join(dir, "source/Game.cs"), cover_game(mesh, material));
}
constexpr std::string_view kCoverAll = "cover: bound mesh there, bound material there, buffer there";
}  // namespace

// Bug: the first Play of an editor session loaded the game's code before the Game view had a renderer, so the assets it bound and the buffer it made in
// OnCreate were lost to that whole Play: a game's ground cover was missing in it and there in the second one.
JAGE_TEST(play_code, the_first_play_draws_what_the_games_code_makes_as_it_loads_like_every_later_one) {
    if (!jage::test::require_native_backend("play")) return;
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir tmp("editor-first-play", false);
    const bool made = cover_project(tmp.path(), error);
    JAGE_CHECK(made);
    if (!made) { std::printf("    %s\n", error.c_str()); return; }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    const auto last_line = [&](std::string_view text) {
        for (auto it = s.console().rbegin(); it != s.console().rend(); ++it) if (it->message.find(text) != std::string::npos) return it->message;
        return std::string();
    };
    struct Drawn {
        std::string cover;
        std::uint32_t draws = 0, indirect = 0, shadows = 0, late = 0;
        std::uint64_t triangles = 0;
        jage::renderer::Renderer::AssetCounts live;
        jage::core::FrameLoadWaits waits;
    };
    const auto play = [&](const char* how, const char* name) {
        Drawn out;
        jage::player::Host* host = ed::game_view(s).host();
        const std::uint32_t late = host != nullptr ? host->renderer()->late_pipelines() : 0;
        JAGE_CHECK(s.run(how).ok);
        while (!s.playing() && s.play_starting() && deadline.open()) { JAGE_CHECK(app.frame(1.0f / 60.0f)); p::sleep_ns(1'000'000); }
        // from here on the start itself: what the window's thread waited for and made in its frames
        jage::core::reset_frame_load_waits();
        std::int64_t longest = 0, all = 0;
        while (s.playing() && s.play_starting() && deadline.open()) {
            const std::int64_t t0 = p::monotonic_ns();
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            const std::int64_t took = p::monotonic_ns() - t0;
            longest = std::max(longest, took);
            all += took;
            p::sleep_ns(1'000'000);
        }
        out.waits = jage::core::frame_load_waits();
        host = ed::game_view(s).host();
        if (!s.playing() && !s.console().empty()) std::printf("    %s did not start: %s\n", name, s.console().back().message.c_str());
        JAGE_CHECK(s.playing() && host != nullptr);
        if (!s.playing() || host == nullptr) return out;
        // the bound mesh and material come beside the frames
        for (const jage::test::HangDeadline cover(20.0); host->renderer()->stats().indirect_draws == 0 && cover.open();) JAGE_CHECK(app.frame(1.0f / 60.0f));
        for (int still = 0; still < 60 && deadline.open(); still = host->streaming_settled() && host->renderer()->await_counts().pending == 0 ? still + 1 : 0) JAGE_CHECK(app.frame(1.0f / 60.0f));
        const jage::renderer::RenderStats& st = host->renderer()->stats();
        out.late = host->renderer()->late_pipelines() - late;
        out.cover = last_line("cover: bound");
        out.draws = st.draws;
        out.indirect = st.indirect_draws;
        out.shadows = st.indirect_shadow_draws;
        out.triangles = st.triangles;
        out.live = host->renderer()->asset_counts();
        std::printf("    %s: %s; %s\n", name, last_line("after OnCreate").c_str(), out.cover.c_str());
        std::printf("      %u draws, of them %u indirect, %u indirect shadow draws, %llu triangles; live %zu meshes, %zu materials, %zu textures\n", out.draws, out.indirect, out.shadows,
                    static_cast<unsigned long long>(out.triangles), static_cast<std::size_t>(out.live.meshes), static_cast<std::size_t>(out.live.materials), static_cast<std::size_t>(out.live.textures));
        std::printf("      on the window's thread from the code's compile to the first picture: %llu waits for loading, %u pipelines, longest frame %.1f ms of %.1f ms in all\n",
                    static_cast<unsigned long long>(out.waits.count), out.late, static_cast<double>(longest) / 1e6, static_cast<double>(all) / 1e6);
        for (const std::string& cause : out.waits.causes) std::printf("        waited for %s\n", cause.c_str());
        JAGE_CHECK(s.run("play.stop").ok);
        for (int i = 0; i < 10; ++i) JAGE_CHECK(app.frame(1.0f / 60.0f));
        return out;
    };
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(32.0)}, {"y", j::Value(60.0)}, {"z", j::Value(32.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok);
    const Drawn first = play("play.start", "first Play"), second = play("play.start", "second Play"), here = play("play.from_view", "Play from here");
    JAGE_CHECK(first.cover == kCoverAll && second.cover == kCoverAll && here.cover == kCoverAll);
    JAGE_CHECK(first.indirect == 1 && second.indirect == 1 && here.indirect == 1);
    JAGE_CHECK(first.draws == second.draws && first.triangles == second.triangles && first.shadows == second.shadows);
    JAGE_CHECK(first.live.meshes == second.live.meshes && first.live.materials == second.live.materials && first.live.textures == second.live.textures);
    JAGE_CHECK(first.waits.count == 0 && second.waits.count == 0 && here.waits.count == 0);
    s.shutdown();
    p::set_batch_mode(batch);
}

// Bug: a playback loaded the game's code in the call that began it, also while the Game view's renderer was still made: what the game made in OnCreate was missing.
JAGE_TEST(play_code, a_playback_draws_what_the_games_code_makes_as_it_loads) {
    if (!jage::test::require_native_backend("play")) return;
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir tmp("editor-playback", false);
    const bool made = cover_project(tmp.path(), error);
    JAGE_CHECK(made);
    if (!made) { std::printf("    %s\n", error.c_str()); return; }
    const std::string run = p::join(tmp.path(), "run");
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
        s.set_active("world");
        JAGE_CHECK(s.run("play.start").ok && s.run("run.record").ok && s.run("sim.step", obj({{"count", j::Value(3.0)}})).ok);
        JAGE_CHECK(s.run("run.finish", obj({{"out", j::Value(run)}})).ok && s.run("play.stop").ok);
    }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.load_scene("world", false, error) != nullptr);
    s.set_active("world");
    const jage::test::HangDeadline deadline(300.0);
    while (!ed::scene_view(s).shaders_ready() && deadline.open()) JAGE_CHECK(app.frame(1.0f / 60.0f));
    JAGE_CHECK(ed::game_view(s).host() == nullptr);
    jage::core::reset_frame_load_waits();
    ed::CommandResult r = s.run("run.replay", obj({{"dir", j::Value(run)}, {"play", j::Value(true)}}));
    const std::uint64_t in_the_call = jage::core::frame_load_waits().count;
    JAGE_CHECK(r.ok);
    while (!s.playing() && s.play_starting() && deadline.open()) { JAGE_CHECK(app.frame(1.0f / 60.0f)); p::sleep_ns(1'000'000); }
    jage::core::reset_frame_load_waits();
    while (r.later && deadline.open()) {
        if (ed::CommandResult out; r.later(s, out)) { r = std::move(out); break; }
        JAGE_CHECK(app.frame(1.0f / 60.0f));
        p::sleep_ns(1'000'000);
    }
    const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && s.replay() != nullptr && s.paused());
    const auto indirect = [&] { jage::player::Host* host = ed::game_view(s).host(); return host != nullptr ? host->renderer()->stats().indirect_draws : 0u; };
    for (const jage::test::HangDeadline cover(20.0); s.playing() && indirect() == 0 && cover.open();) JAGE_CHECK(app.frame(1.0f / 60.0f));
    std::string cover;
    for (const ed::ConsoleEntry& e : s.console()) if (e.message.find("cover: bound") != std::string::npos) cover = e.message;
    std::printf("    the playback: %s, %u indirect draws; waits for loading on the window's thread: %llu in the call, %llu after it\n", cover.c_str(), indirect(),
                static_cast<unsigned long long>(in_the_call), static_cast<unsigned long long>(waits.count));
    for (const std::string& cause : waits.causes) std::printf("      waited for %s\n", cause.c_str());
    JAGE_CHECK(cover == kCoverAll && indirect() == 1 && in_the_call == 0 && waits.count == 0);
    // Bug: the draws of frames without a picture piled up, behind a hidden Game tab without end, and the next picture drew them all.
    const auto queued = [&] { jage::player::Host* host = ed::game_view(s).host(); return host != nullptr ? host->renderer()->queued_draws() : std::size_t{0}; };
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
    for (int i = 0; i < 30; ++i) JAGE_CHECK(app.frame(1.0f / 60.0f));
    std::printf("    30 frames behind the Scene tab: %zu draws queued\n", queued());
    JAGE_CHECK(queued() == 1);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok);
    for (int i = 0; i < 5; ++i) { JAGE_CHECK(app.frame(1.0f / 60.0f)); if (queued() == 0) break; }
    JAGE_CHECK(queued() == 0 && indirect() == 1);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
    p::set_batch_mode(batch);
}

// A play nothing draws says which of the game's calls got nothing, and in which system: once a play and call.
JAGE_TEST(play_code, a_call_that_finds_no_renderer_names_itself_and_its_system_once_a_play) {
    const jage::test::TempDir tmp("editor-no-renderer", false);
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    JAGE_CHECK(sc::Project::create(tmp.path(), "NoRenderer", error) && p::create_directories(p::join(tmp.path(), "source")) &&
               p::write_text(p::join(tmp.path(), "source/Game.cs"), cover_game("1", "2")));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr);
    const auto said = [&](std::string_view text) {
        std::size_t n = 0;
        for (const ed::ConsoleEntry& e : s.console()) if (e.message.find(text) != std::string::npos) n += e.count;
        return n;
    };
    for (std::size_t round = 1; round <= 2; ++round) {
        JAGE_CHECK(s.run("play.start").ok);
        for (int i = 0; i < 5; ++i) s.tick(1.0f / 60.0f);
        const std::size_t bind = said("Assets.Bind in OnCreate of Cover.ground binds nothing"), buffer = said("new GraphicsBuffer in OnCreate of Cover.ground makes no buffer");
        std::printf("    play %zu: Assets.Bind said %zu times, new GraphicsBuffer %zu times\n", round, bind, buffer);
        JAGE_CHECK(bind == round && buffer == round && s.run("play.stop").ok);
    }
    s.shutdown();
}

// JAGE_LARGE_WORLD: the folder of the large world, made when it is missing. Two starts of Play beside a client that calls all the time: each
// frame over 20 ms, the start's own lines, the longest frame from the press to the first picture and from there on.
JAGE_TEST(play_start, measure_the_start_of_play_in_a_large_world) {
    const char* there = std::getenv("JAGE_LARGE_WORLD");
    if (there == nullptr || !jage::test::require_native_backend("play")) return;
    const std::string dir = there;
    if (!p::exists(p::join(dir, "project.json"))) make_large_world(dir);
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(dir, error));
    app.set_size(1440, 900);
    ed::McpServer mcp(s);
    mcp.take_seat(1);
    const std::int64_t zero = p::monotonic_ns();
    const auto since = [&] { return static_cast<double>(p::monotonic_ns() - zero) / 1e9; };
    std::int64_t longest = 0;
    std::size_t asked = 0, answered = 0;
    jage::core::FrameBudget budget(ed::EditorApp::kWaitingWorkMs);
    const auto frame = [&](bool client) {
        const std::int64_t t0 = p::monotonic_ns();
        JAGE_CHECK(app.frame(1.0f / 60.0f));
        const std::int64_t ticked = p::monotonic_ns();
        std::string view_error;
        if (s.playing() && ed::game_view(s).stale()) JAGE_CHECK(ed::game_view(s).render_now(view_error));
        else if (ed::SceneView& v = ed::scene_view(s); v.shaders_ready() && !s.playing() && v.stale()) JAGE_CHECK(v.render_now(view_error, false));
        const std::int64_t drawn = p::monotonic_ns();
        if (client) {
            budget.begin_frame();
            const jage::core::FrameBudget::Use use(budget);
            const char* call = asked % 2 == 0 ? "play.status" : "world.status";
            answered += mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(static_cast<std::int64_t>(asked++))}, {"method", j::Value("tools/call")},
                                                 {"params", obj({{"name", j::Value(call)}, {"arguments", obj({})}})}}))).empty() ? 0 : 1;
            answered += mcp.poll().size();
        }
        const std::int64_t t1 = p::monotonic_ns();
        if (t1 - t0 > 20'000'000)
            std::printf("  %8.3f frame %.1f ms (tick %.1f, picture %.1f, client %.1f) %s\n", since(), static_cast<double>(t1 - t0) / 1e6, static_cast<double>(ticked - t0) / 1e6,
                        static_cast<double>(drawn - ticked) / 1e6, static_cast<double>(t1 - drawn) / 1e6, s.play_note().c_str());
        longest = std::max(longest, t1 - t0);
        p::sleep_ns(2'000'000);
    };
    ed::scene_view(s).set_size(1280, 720);
    ed::scene_view(s).set_in_window(true);
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("world")}, {"x", j::Value(1500.0)}, {"y", j::Value(120.0)}, {"z", j::Value(1500.0)}, {"activate", j::Value(3.0)}, {"load", j::Value(4.0)}})).ok);
    while (s.world_editing() == nullptr && since() < 600) frame(false);
    JAGE_CHECK(s.world_editing() != nullptr);
    if (s.world_editing() == nullptr) return;
    for (int i = 0; i < 120 || (ed::scene_view(s).stale() && since() < 900); ++i) frame(false);
    std::size_t told = s.console().size();
    for (int round = 0; round < 2; ++round) {
        std::printf("  %8.3f start %d, longest frame before it %.1f ms\n", since(), round, static_cast<double>(longest) / 1e6);
        longest = 0;
        ed::game_view(s).set_visible(true);
        const double pressed = since();
        JAGE_CHECK(s.run("play.start").ok);
        double step = 0, picture = 0;
        while (since() < pressed + 120 && (picture == 0 || since() < picture + 5)) {
            frame(true);
            for (; told < s.console().size(); ++told) std::printf("  %8.3f %s: %s\n", since(), s.console()[told].subsystem.c_str(), s.console()[told].message.substr(0, 240).c_str());
            if (step == 0 && s.playing() && s.play_frames() > 0) step = since();
            if (picture == 0 && step != 0 && !s.play_starting()) {
                picture = since();
                std::printf("  %8.3f first step %.3f s and first picture %.3f s after the press, longest frame %.1f ms\n", since(), step - pressed, picture - pressed, static_cast<double>(longest) / 1e6);
                longest = 0;
            }
        }
        std::printf("  %8.3f longest frame after the first picture %.1f ms, %zu of %zu calls answered\n", since(), static_cast<double>(longest) / 1e6, answered, asked);
        JAGE_CHECK(picture != 0);
        s.stop();
        longest = 0;
        for (int i = 0; i < 60; ++i) frame(false);
    }
    s.shutdown();
    p::set_batch_mode(batch);
}


namespace {
// A project of `chunks` x `chunks` world cells and `assets` files, its manifest and index as an earlier session left them: every asset imported.
bool make_large_project(const std::string& dir, std::uint32_t chunks, int assets) {
    std::string error;
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = chunks;
    spec.cell = 64;
    const std::uint64_t cells = std::uint64_t{chunks} * chunks;
    spec.entities = sc::Distribution{8, 8, 8, 8, 6 * cells};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 3 * cells};
    sc::WorldReport made;
    sc::Project project;
    if (!sc::generate_synthetic_world(dir, spec, made, error) || !project.open(dir, error)) { std::printf("    %s\n", error.c_str()); return false; }
    j::Value& settings = project.settings();
    if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
    settings.as_object().emplace_back("streaming", obj({{"client", obj({{"world", j::Value("world")}})}}));
    if (!project.save(error)) return false;
    a::Model model;
    model.meshes = {box()};
    a::MaterialData grey;
    grey.name = "Grey";
    model.materials = {grey};
    const std::vector<std::uint8_t> glb = a::save_glb(model);
    if (!p::create_directories(p::join(dir, "assets/kit0")) || !p::write_file(p::join(dir, "assets/kit0/part0.glb"), glb)) return false;
    {
        a::Database db(dir);
        if (!db.open()) return false;
        db.scan();
        if (!db.save()) return false;
    }
    const std::string manifest_file = p::join(dir, "assets.manifest.json"), index_file = p::join(dir, "cache/index.json");
    std::string text;
    if (!p::read_text(manifest_file, text)) return false;
    j::Value manifest = json(text);
    if (!p::read_text(index_file, text)) return false;
    j::Value index = json(text);
    j::Array& entries = manifest.find("entries")->as_array();
    j::Array& records = index.find("records")->as_array();
    if (entries.size() != 1 || records.size() != 1) return false;
    const j::Value entry = entries.front(), record = records.front();
    entries.reserve(static_cast<std::size_t>(assets));
    records.reserve(static_cast<std::size_t>(assets));
    for (int i = 1; i < assets; ++i) {
        const std::string folder = "kit" + std::to_string(i / 100), path = folder + "/part" + std::to_string(i) + ".glb", file = p::join(dir, "assets/" + path);
        if (i % 100 == 0 && !p::create_directories(p::join(dir, "assets/" + folder))) return false;
        p::FileInfo there;
        if (!p::write_file(file, glb) || !p::stat(file, there)) return false;
        const std::string id = a::AssetId::random().str();
        j::Value e = entry, r = record;
        e.set("id", j::Value(id));
        e.set("path", j::Value(path));
        for (j::Value& sub : e.find("subassets")->as_array()) sub.set("id", j::Value(a::AssetId::random().str()));
        r.set("id", j::Value(id));
        r.set("path", j::Value(path));
        r.set("modified", j::Value(there.modified_ns));
        r.set("settled", j::Value(true));
        entries.push_back(std::move(e));
        records.push_back(std::move(r));
    }
    return p::write_text(manifest_file, j::write(manifest)) && p::write_text(index_file, j::write(index));
}
}  // namespace

// JAGE_PROJECT_CHUNKS sets the size, JAGE_PROJECT_THERE a folder that stays.
// Bug: the first picture of a large world held the window for 2.4 s, and its shaders and pipelines were made on the window's thread
static double first_pictures_of_a_large_world() {
    const jage::test::TempDir tmp("editor-large-world", false);
    const char* own = std::getenv("JAGE_PROJECT_THERE");
    const std::string dir = own != nullptr ? std::string(own) : std::string(tmp.path());
    if (!p::exists(p::join(dir, "project.json"))) {
        const bool made = make_large_project(dir, static_cast<std::uint32_t>(from_environment("JAGE_PROJECT_CHUNKS", 24)), 10);
        JAGE_CHECK(made);
        if (!made) return 0.0;
    }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    double longest_ms = 0;
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        std::string error;
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = s.watch_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(dir, error));
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.set_size(1280, 720);
        const jage::test::HangDeadline deadline(240);
        std::int64_t longest = 0, frames = 0;
        int on_frame = 0, beside = 0;
        const auto frame = [&] {
            const std::int64_t t0 = p::monotonic_ns(), z0 = jage::core::now();
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            const jage::core::FrameThread paint("the editor's paint");
            std::string why;
            if (v.shaders_ready() && !s.playing() && v.stale()) JAGE_CHECK(v.render_now(why, false, false));
            const std::int64_t took = p::monotonic_ns() - t0;
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
                if (o.kind != "shader" && !o.kind.ends_with("pipeline")) continue;
                const bool here = o.thread == p::current_thread_id();
                ++(here ? on_frame : beside);
                if (here) std::printf("    on a frame: %s %s\n", o.kind.c_str(), o.name.c_str());
            }
            longest = std::max(longest, took);
            ++frames;
            if (took > 16'000'000) {
                std::printf("    frame %lld: %.1f ms\n", static_cast<long long>(frames), static_cast<double>(took) / 1e6);
                for (const auto capture = jage::core::capture(); const jage::core::Zone& z : capture.zones) if (z.end >= z0 && z.end - z.start > 4'000'000) std::printf("      thread %u %.*s %.1f ms\n", z.thread, static_cast<int>(z.name.size()), z.name.data(), static_cast<double>(z.end - z.start) / 1e6);
            }
            p::sleep_ns(2'000'000);
        };
        frame();
        longest = on_frame = beside = 0;  // the project's opening has a test of its own
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("world")}, {"x", j::Value(600)}, {"y", j::Value(80)}, {"z", j::Value(600)}, {"activate", j::Value(4.0)}, {"load", j::Value(5.0)}})).ok);
        while (s.world_editing() == nullptr && deadline.open()) frame();
        JAGE_CHECK(s.world_editing() != nullptr);
        for (int i = 0; i < 60 || ((!v.shaders_ready() || v.stale()) && deadline.open()); ++i) frame();  // the ready answer makes the view stale
        JAGE_CHECK(!v.stale() && v.stats().renders > 0);
        // a selection and another size: what the view draws for a person's first steps
        JAGE_CHECK(s.active() != nullptr && !s.active()->doc->all().empty());
        if (s.active() != nullptr && !s.active()->doc->all().empty()) s.select({*s.active()->doc->all().begin()});
        v.set_size(1200, 700);
        for (int i = 0; i < 30 || (v.stale() && deadline.open()); ++i) frame();
        jage::rhi::note_objects(false);
        std::printf("    %lld frames, the longest %.1f ms; shaders and pipelines made on a frame %d, beside them %d\n", static_cast<long long>(frames), static_cast<double>(longest) / 1e6, on_frame, beside);
        JAGE_CHECK(on_frame == 0);
        longest_ms = static_cast<double>(longest) / 1e6;
        s.shutdown();
    }
    p::set_batch_mode(batch);
    return longest_ms;
}

JAGE_TEST(world, a_large_world_shows_its_first_pictures_without_a_long_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    jage::test::timing_bound("longest frame of a large world's first pictures", jage::test::Bound::AtMost, 50, "ms", first_pictures_of_a_large_world);
}

// JAGE_PROJECT_CHUNKS and JAGE_PROJECT_ASSETS set the size, JAGE_PROJECT_THERE a folder that stays, JAGE_PROJECT_LIMIT_MS the longest frame.
static double opening_of_a_large_project() {
    const jage::test::TempDir tmp("editor-large-project", false), other("editor-other-project", false);
    std::string error;
    const char* own = std::getenv("JAGE_PROJECT_THERE");
    const std::string dir = own != nullptr ? std::string(own) : std::string(tmp.path());
    if (!p::exists(p::join(dir, "project.json"))) {
        const bool made = make_large_project(dir, static_cast<std::uint32_t>(from_environment("JAGE_PROJECT_CHUNKS", 8)), from_environment("JAGE_PROJECT_ASSETS", 300));
        JAGE_CHECK(made);
        if (!made) return 0.0;
    }
    if (const std::string file = p::join(dir, "assets/ice.physicsmaterial.json"); !p::exists(file)) {
        JAGE_CHECK(p::write_text(file, R"({"format": "jage-physics-material", "version": 1, "friction": 0.1})"));
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(sc::Project::create(other.path(), "Other", error));
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    double longest_ms = 0;
    const bool started = jage::jobs::started();
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = s.watch_in_background = true;
        JAGE_CHECK(s.in_window());
        app.set_size(1280, 720);
        const jage::test::HangDeadline deadline(240);
        // the steps that read or write the whole project: on a frame, and beside the frames
        const std::set<std::string> whole{"assets/open", "assets/write-closed", "physics/material-check", "physics/read-material"};
        std::map<std::string, std::array<int, 2>> runs;
        std::map<std::string, std::int64_t> steps;
        std::int64_t longest = 0, seen = jage::core::now();
        const auto timed = [&](const char* what, auto&& work) {
            const std::int64_t t0 = p::monotonic_ns();
            work();
            const std::int64_t took = p::monotonic_ns() - t0;
            longest = std::max(longest, took);
            { const jage::core::ScopedZone mark("end-of-a-test-frame", "editor"); }
            const std::int64_t now = jage::core::now();
            const auto zones = jage::core::capture().zones;
            std::uint32_t here = ~std::uint32_t{0};
            for (const jage::core::Zone& z : zones) if (z.end >= seen && z.name == "end-of-a-test-frame") here = z.thread;
            for (const jage::core::Zone& z : zones) {
                if (z.end < seen || z.end >= now) continue;
                const std::string name = std::string(z.subsystem) + "/" + std::string(z.name);
                if (whole.contains(name)) ++runs[name][z.thread == here ? 0 : 1];
                if (z.thread == here && took > 8'000'000 && z.end - z.start > 1'000'000) steps[name] += z.end - z.start;
            }
            seen = now;
            if (took > 8'000'000) std::printf("    %s: %.1f ms\n", what, static_cast<double>(took) / 1e6);
        };
        const auto frame = [&](const char* what) { timed(what, [&] { JAGE_CHECK(app.frame(1.0f / 60.0f)); }); p::sleep_ns(2'000'000); };
        const auto open = [&](const std::string& folder) {
            ed::CommandResult r;
            timed("the command", [&] { r = s.run("project.open", obj({{"folder", j::Value(folder)}})); });
            JAGE_CHECK(r.ok && !s.has_project() && s.project_opening() != nullptr);
            const j::Value* said = r.value.find("opening");
            JAGE_CHECK(said != nullptr && said->as_bool() && r.later != nullptr);
            JAGE_CHECK(s.run("asset.scan").error.find("is still opening") != std::string::npos);
            return r;
        };
        const auto arrive = [&](const char* what) {
            const std::int64_t t0 = p::monotonic_ns();
            int frames = 0;
            while (s.project_opening() != nullptr && deadline.open()) { frame(what); ++frames; }
            std::printf("    %s: there after %d frames, %.2f s\n", what, frames, static_cast<double>(p::monotonic_ns() - t0) / 1e9);
            JAGE_CHECK(s.has_project());
        };
        for (int i = 0; i < 5; ++i) frame("before");
        steps.clear();
        longest = 0;
        ed::CommandResult r = open(dir);
        const auto answered = [&] { return r.later != nullptr && r.later(s, r); };
        JAGE_CHECK(!answered());
        arrive("the opening");
        JAGE_CHECK(answered() && r.ok && r.value.find("name") != nullptr && r.value.find("opening") == nullptr);
        JAGE_CHECK(s.assets() != nullptr && s.active() != nullptr);
        // the watcher's passes, the check of the materials and the views' first frames
        const std::int64_t began = p::monotonic_ns();
        while (deadline.open() && (p::monotonic_ns() - began < 4'000'000'000 || !s.background().empty() || runs["physics/material-check"] == std::array<int, 2>{})) frame("the open project");
        // the same folder again, while its close still writes; then one that nobody waits for any more
        (void)open(dir);
        arrive("the same folder");
        (void)open(dir);
        (void)open(std::string(other.path()));
        arrive("the other project");
        JAGE_CHECK(p::normalize(s.project_folder()) == p::normalize(other.path()));
        for (int i = 0; i < 30; ++i) frame("the other project");
        for (const auto& [name, count] : runs) std::printf("    %s: %d on a frame, %d beside them\n", name.c_str(), count[0], count[1]);
        for (const std::string& name : whole) JAGE_CHECK(runs[name][0] == 0 && runs[name][1] > 0);
        std::vector<std::pair<std::string, std::int64_t>> sorted(steps.begin(), steps.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
        std::printf("    the longest frame %.1f ms\n", static_cast<double>(longest) / 1e6);
        for (std::size_t i = 0; i < std::min<std::size_t>(sorted.size(), 24); ++i) std::printf("      %-60s %8.1f ms\n", sorted[i].first.c_str(), static_cast<double>(sorted[i].second) / 1e6);
        longest_ms = static_cast<double>(longest) / 1e6;
        // an editor that closes while a project opens
        (void)open(dir);
        s.shutdown();
        JAGE_CHECK(!s.has_project() && s.project_opening() == nullptr);
    }
    JAGE_CHECK(jage::jobs::started() == started);
    p::set_batch_mode(batch);
    return longest_ms;
}

JAGE_TEST(world, a_large_project_opens_without_a_long_frame) {
    if (const int limit = from_environment("JAGE_PROJECT_LIMIT_MS", 0); limit > 0)
        jage::test::timing_bound("longest frame of a large project's opening", jage::test::Bound::AtMost, limit, "ms", opening_of_a_large_project);
    else (void)opening_of_a_large_project();
}

// Bug: a frame of a world's opening waited for the asset reader's lock while that opened the index of 10,013 assets again.
// The longest frame of two openings, each index opening 300 ms longer: the world from the list with nothing baked, then with its project.
static double opening_of_a_world_among_ten_thousand_assets() {
    const jage::test::TempDir tmp("editor-world-among", false);
    if (!make_large_project(tmp.path(), 8, 10'013)) { JAGE_CHECK(false); return 0.0; }
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { p::set_batch_mode(batch); } } const windowed;
    LongestStep opening;
    std::size_t documents = 0;  // read on the window's thread
    const auto indexes = [] { return jage::renderer::StreamedAssets::index_opens_held(); };
    const std::uint64_t indexes_before = indexes();
    jage::renderer::StreamedAssets::hold_index_opens(300'000'000);
    for (const char* round : {"from the list", "with its project"}) {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        std::string error;
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = s.watch_in_background = true;
        ed::SceneView& v = ed::scene_view(s);
        v.set_in_window(true);
        v.set_size(1280, 720);
        const jage::test::HangDeadline deadline(240);
        const auto timed = [&](const char* what, const auto& work) { documents += ed::test::thread_reads([&] { JAGE_CHECK(opening.timed(what, work)); }).documents; };
        const auto frame = [&] {
            timed("a frame", [&] {
                std::string why;
                return app.frame(1.0f / 60.0f) && (!s.has_project() || !v.shaders_ready() || !v.stale() || v.render_now(why, false));
            });
            p::sleep_ns(2'000'000);
        };
        const auto opens = [&] { return s.world_editing() != nullptr || s.world_checking(); };
        timed("project.open", [&] { return s.in_window() && s.run("project.open", obj({{"folder", j::Value(tmp.path())}})).ok; });
        while (!s.has_project() && deadline.open()) frame();
        JAGE_CHECK(s.has_project() && s.assets() != nullptr && s.assets()->records().size() >= 10'013);
        std::vector<std::uint64_t> mesh;
        if (const auto part = s.assets()->find_path("kit0/part0.glb"); part != nullptr)
            for (const a::SubAsset& sub : part->subassets) if (sub.name.starts_with("mesh:")) mesh.push_back(sub.id.value);
        JAGE_CHECK(!mesh.empty());
        if (!opens()) timed("world.open", [&] { return s.run("world.open", obj({{"world", j::Value("world")}})).ok; });
        while (v.streamed() == nullptr && deadline.open()) frame();
        JAGE_CHECK(v.streamed() != nullptr);
        if (v.streamed() == nullptr) break;
        // this world reads nothing but its document: the test brings a changed index and a read after it
        const std::uint64_t opened = indexes();
        timed("the changed index", [&] {
            v.streamed()->assets->refresh_beside();
            v.streamed()->assets->want(v.streamed()->index.unit_count(), mesh);  // the number after the chunks' own
            return true;
        });
        while ((indexes() == opened || v.streamed() == nullptr || v.stale() || !jage::core::running_work().empty()) && deadline.open()) frame();
        JAGE_CHECK(indexes() != opened && v.streamed() != nullptr && !v.stale() && jage::core::running_work().empty());
        // takes the reader's lock as every frame does, also where the opening began in the last one
        if (v.streamed() != nullptr) timed("the reader's answer", [&] { (void)v.streamed()->assets->ready(v.streamed()->index.unit_count()); return true; });
        std::printf("    the world opened %s, %zu documents read on the window's thread so far\n", round, documents);
        const std::int64_t closes = p::monotonic_ns();
        timed("project.close", [&] { return s.run("project.close", obj({{"discard", j::Value(true)}})).ok; });
        std::printf("    closed in %.1f ms\n", static_cast<double>(p::monotonic_ns() - closes) / 1e6);
        const jage::test::HangDeadline ends(60);  // its own: the waits before the close may have used up the other
        while (ed::streams_closing() && ends.open()) frame();
        JAGE_CHECK(!ed::streams_closing());
        s.shutdown();
    }
    jage::renderer::StreamedAssets::hold_index_opens(0);
    opening.print();
    std::printf("    %llu times the reader opened a changed index\n", static_cast<unsigned long long>(indexes() - indexes_before));
    JAGE_CHECK(documents == 0);
    return opening.ms;
}

JAGE_TEST(world, a_world_among_ten_thousand_assets_opens_without_a_long_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    jage::test::timing_bound("longest frame while a world among 10,013 assets opens", jage::test::Bound::Below, 100.0, "ms", opening_of_a_world_among_ten_thousand_assets);
}

namespace {
// An editor without a screen whose session runs as a window's does: nothing waits for loading, and the frames bring what is there.
struct WindowedEditor {
    struct Batch { bool before = p::batch_mode(); Batch() { p::set_batch_mode(false); } ~Batch() { p::set_batch_mode(before); } } batch;
    ed::Session s;
    std::optional<ed::EditorApp> app;
    const jage::test::HangDeadline deadline{240.0};
    bool runs = true;

    WindowedEditor() {
        s.autosave_enabled = false;
        app.emplace(s, true);
        std::string error;
        JAGE_CHECK(app->init(error));
        s.open_world_in_background = s.watch_in_background = true;
        JAGE_CHECK(s.in_window());
    }
    ~WindowedEditor() {
        quit();
        app.reset();
    }
    void quit() { if (std::exchange(runs, false)) s.shutdown(); }
    WindowedEditor(const WindowedEditor&) = delete;
    WindowedEditor& operator=(const WindowedEditor&) = delete;

    void frame() {
        JAGE_CHECK(app->frame(1.0f / 60.0f));
        if (s.has_project()) {
            ed::SceneView& v = ed::scene_view(s);
            v.set_in_window(true);
            v.set_size(kW, kH);
            std::string why;
            if (v.shaders_ready() && v.stale()) JAGE_CHECK(v.render_now(why, false));
        }
        p::sleep_ns(2'000'000);
    }
    template <class F> bool frames_until(F&& there) {
        while (!there() && deadline.open()) frame();
        return there();
    }
    [[nodiscard]] bool open(const std::string& folder) {
        return s.run("project.open", obj({{"folder", j::Value(folder)}})).ok;
    }
    void close() {
        const std::int64_t began = p::monotonic_ns();
        JAGE_CHECK(s.run("project.close", obj({{"discard", j::Value(true)}})).ok && !s.has_project());
        std::printf("    closed in %.1f ms\n", static_cast<double>(p::monotonic_ns() - began) / 1e6);
    }
};
}  // namespace

// Bug: the last part of an opening came in after the last frame had looked at its progress, and the status bar went on saying "Open world".
JAGE_TEST(world, the_progress_of_an_opening_ends_before_the_view_rests) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-open-progress", false);
    if (!make_large_project(tmp.path(), 8, 10)) { JAGE_CHECK(false); return; }
    WindowedEditor e;
    ed::Session& s = e.s;
    const auto world = [&] { return s.has_project() ? ed::scene_view(s).streamed() : nullptr; };
    JAGE_CHECK(e.open(tmp.path()) && e.frames_until([&] { return s.has_project(); }));
    if (s.world_editing() == nullptr && !s.world_checking()) JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("world")}})).ok);
    JAGE_CHECK(e.frames_until([&] { return world() != nullptr && !world()->opening() && !ed::scene_view(s).stale(); }));
    if (world() == nullptr) return;
    JAGE_CHECK(world()->settled() && world()->work == nullptr);
    // the same order by hand: all is there, the view rests, and the progress still stands
    world()->work = std::make_unique<jage::core::Work>("Open world", true);
    JAGE_CHECK(world()->settled() && ed::scene_view(s).stale());
    for (int i = 0; i < 10 && world()->work != nullptr; ++i) e.frame();
    JAGE_CHECK(world()->work == nullptr && e.frames_until([&] { return !ed::scene_view(s).stale(); }));
}

// Bug: the close of a project waited on the window's thread for its asset reader, which may just open the index of ten thousand assets.
JAGE_TEST(world, a_close_in_a_window_leaves_the_asset_reader_to_the_next_frames) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    using Assets = jage::renderer::StreamedAssets;
    const jage::test::TempDir tmp("editor-close-beside", false), other("editor-close-beside-other", false);
    std::string error;
    if (!make_large_project(tmp.path(), 8, 10) || !sc::Project::create(other.path(), "Other", error)) { JAGE_CHECK(false); return; }
    struct Held { Held() = default; ~Held() { Assets::hold_index_opens(0); } } held;
    enum class Then { SameFolder, OtherProject, Quit };
    for (const Then then : {Then::SameFolder, Then::OtherProject, Then::Quit}) {
        WindowedEditor e;
        ed::Session& s = e.s;
        const auto world = [&] { return s.has_project() ? ed::scene_view(s).streamed() : nullptr; };
        JAGE_CHECK(e.open(tmp.path()) && e.frames_until([&] { return s.has_project(); }));
        if (s.world_editing() == nullptr && !s.world_checking()) JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("world")}})).ok);
        JAGE_CHECK(e.frames_until([&] { return world() != nullptr && !world()->opening() && !ed::scene_view(s).stale(); }));
        if (world() == nullptr) return;
        std::vector<std::uint64_t> mesh;
        if (const auto part = s.assets()->find_path("kit0/part0.glb"); part != nullptr)
            for (const a::SubAsset& sub : part->subassets) if (sub.name.starts_with("mesh:")) mesh.push_back(sub.id.value);
        JAGE_CHECK(!mesh.empty());
        // the reader stands in the opening of the index until the test lets it go; a close that waits for it finds it gone
        Assets::hold_index_opens(30'000'000'000, true);
        world()->assets->refresh_beside();
        world()->assets->want(world()->index.unit_count(), mesh);
        JAGE_CHECK(e.frames_until([] { return Assets::index_open_waits(); }));
        e.close();
        JAGE_CHECK(Assets::index_open_waits() && ed::streams_closing() && s.writes_closed(tmp.path()));
        if (then == Then::Quit) {
            std::thread lets_go([] { p::sleep_ns(200'000'000); Assets::hold_index_opens(0); });  // the end waits for the reader
            e.quit();
            lets_go.join();
            JAGE_CHECK(!Assets::index_open_waits() && !ed::streams_closing());
            continue;
        }
        JAGE_CHECK(e.open(then == Then::SameFolder ? tmp.path() : other.path()));
        if (then == Then::SameFolder) for (int i = 0; i < 30; ++i) e.frame();
        else JAGE_CHECK(e.frames_until([&] { return s.has_project(); }));
        // the same folder opens once nothing of its last close reads or writes there; another project waits for nothing
        JAGE_CHECK(Assets::index_open_waits() && s.has_project() == (then == Then::OtherProject) && s.writes_closed(tmp.path()));
        Assets::hold_index_opens(0);
        JAGE_CHECK(e.frames_until([&] { return !s.writes_closed(tmp.path()); }) && !Assets::index_open_waits());
        JAGE_CHECK(e.frames_until([&] { return s.has_project(); }) && p::normalize(s.project_folder()) == p::normalize(then == Then::SameFolder ? tmp.path() : other.path()));
        JAGE_CHECK(e.frames_until([] { return !ed::streams_closing(); }));
        if (then != Then::OtherProject) continue;
        const std::string folder(tmp.path()), away = folder + "-away";
        JAGE_CHECK(p::rename(folder, away) && p::rename(away, folder));
    }
}

// Bug: the same close waited for the step of an impostor's capture.
JAGE_TEST(world, a_close_in_a_window_leaves_an_impostor_in_the_making_to_the_next_frames) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    using Impostors = jage::renderer::ImpostorsBeside;
    const WorldFixture f = make_world("editor-close-impostor", [](sc::Document& doc, WorldFixture& fx) {
        doc.find(id_of(doc, fx.stables[0]))->components["Impostor"] = json(R"({"frames": 4, "frame_size": 32, "screen_fraction": 1.0})");
    });
    WindowedEditor e;
    struct Held { Held() { Impostors::hold(true, true); } ~Held() { Impostors::hold(false); } } const held;  // goes before the editor, which waits for it
    ed::Session& s = e.s;
    std::string error;
    JAGE_CHECK(e.open(f.dir) && e.frames_until([&] { return s.has_project(); }) && s.open_scene("main", error) != nullptr);
    // asked for is not begun: the capture stands in its held step once it has counted one
    JAGE_CHECK(e.frames_until([&] { return ed::scene_view(s).impostors_left() == 1 && ed::scene_view(s).renderer()->impostors_beside()->work().steps != 0; }));
    // a close that waits for the capture is let go after a while, and finds no thread of it left
    std::atomic<bool> closed{false};
    std::thread lets_go([&closed] {
        const jage::test::HangDeadline most(20.0);
        while (!closed.load() && most.open()) p::sleep_ns(1'000'000);
        if (!closed.load()) Impostors::hold(false);
    });
    e.close();
    const bool ran = Impostors::threads_run();
    closed.store(true);
    lets_go.join();
    JAGE_CHECK(ran);
    for (int i = 0; i < 10; ++i) e.frame();
    JAGE_CHECK(ed::streams_closing() && s.writes_closed(f.dir));
    Impostors::hold(false);
    JAGE_CHECK(e.frames_until([&] { return !s.writes_closed(f.dir) && !ed::streams_closing(); }) && !Impostors::threads_run());
}

// Bug: objects inside the chunks had none of the project's components in the Scene view, so a system of Edit Mode found them only in Play.
JAGE_TEST(edit_systems, a_system_finds_the_projects_components_on_the_objects_of_a_chunk) {
    if (!jage::test::require_native_backend("edit systems on a streamed world")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const WorldFixture f = make_world("editor-edit-systems-own");
    const auto source = [](const char* more) {
        return std::string("using Jage;\n[assembly: Jage.Game(typeof(ChunkOwn.Game))]\n[assembly: Jage.EditModeSetup(typeof(ChunkOwn.Look))]\nnamespace ChunkOwn {\n"
                           "[Component(\"ChunkSpin\")] public partial struct ChunkSpin { public float rate = 3f; public EntityRef goal; ") + more + R"cs( public ChunkSpin() {} }
public sealed class Game : IGame { public void Setup(GameSetup game) {} }
public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new Sum()); }
public sealed class Sum : ISystem {
    private Query _all;
    private string _last = "";
    public void Declare(SystemBuilder b) => b.Name("chunk-sum").Group(SystemGroup.LateSimulation).Read<ChunkSpin>();
    public void OnCreate(World world) => _all = world.Query<ChunkSpin>();
    public void OnDestroy() => _all.Dispose();
    public void OnUpdate(ref SystemContext ctx) {
        int count = 0, goals = 0;
        float sum = 0;
        foreach (var chunk in _all.Chunks)
            for (int i = 0; i < chunk.Count; ++i) {
                var spin = chunk.Read<ChunkSpin>()[i];
                ++count;
                sum += spin.rate;
                if (ctx.World.Exists(spin.goal)) ++goals;
            }
#pragma warning disable JAGE0001
        string now = $"own {count} {(int)sum} {goals}";
#pragma warning restore JAGE0001
        if (now == _last) return;
        _last = now;
        Log.Info("look", now);
    }
}
}
)cs";
    };
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::write_text(p::join(f.dir, "source/Game.cs"), source("")));
    std::uint64_t spawner = 0, nested = 0, goal = 0, barrel = 0, spare = 0;
    {
        const auto placed = [](double x, double y, double z) { return obj({{"position", j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)})}}); };
        std::vector<sc::Issue> issues;
        sc::Document prefab;
        prefab.set_name("turret");
        prefab.set_prefab(true);
        const sc::LocalId top = prefab.create("Turret", {}).id;
        prefab.find(top)->components["Transform"] = placed(0, 0, 0);
        sc::Entity& part = prefab.create("Barrel", top);
        const std::string barrel_id = part.id.str();
        const std::uint64_t barrel_stable = part.stable;
        part.components["Transform"] = placed(0, 2, 0);
        part.components["ChunkSpin"] = obj({{"rate", j::Value(11.0)}});
        sc::Project project;
        JAGE_CHECK(project.open(f.dir, error) && project.add_document("turret", "prefab") && project.save(error) && prefab.save(p::join(f.dir, "prefabs/turret"), issues));
        sc::Document world;
        JAGE_CHECK(world.load(p::join(f.dir, "scenes/w"), issues));
        const auto always = [&](const char* name) { sc::Entity& e = world.create(name, {}); e.components["Transform"] = placed(10, 0, 32); return e.stable; };
        const std::uint64_t home = always("Home");
        spare = always("Spare");
        JAGE_CHECK(world.save(p::join(f.dir, "scenes/w"), issues));
        sc::Document doc;
        const std::string dir = p::join(f.dir, "scenes/w/chunks/000_000");
        JAGE_CHECK(doc.load(dir, issues));
        doc.find(id_of(doc, f.stables[0]))->components["ChunkSpin"] = obj({{"rate", j::Value(5.0)}, {"goal", j::Value(sc::stable_ref_text(home))}});  // always loaded
        const auto add = [&](const char* name, sc::LocalId parent, j::Value at, j::Value spin) {
            sc::Entity& e = doc.create(name, parent);
            e.components["Transform"] = std::move(at);
            if (!spin.is_null()) e.components["ChunkSpin"] = std::move(spin);
            return std::pair{e.id, e.stable};
        };
        const auto [goal_id, goal_stable] = add("Goal", {}, placed(20, 0, 32), {});
        const auto [spawner_id, spawner_stable] = add("Spawner", {}, placed(16, 0, 32), obj({{"rate", j::Value(7.0)}, {"goal", j::Value(goal_id.str())}}));
        nested = add("Nested", spawner_id, placed(1, 0, 0), obj({{"rate", j::Value(9.0)}})).second;
        const auto [turret_id, turret_stable] = add("Turret", {}, placed(40, 0, 32), {});
        doc.find(turret_id)->prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/turret", {{barrel_id + "/ChunkSpin/rate", j::Value(13.0)}}});
        goal = goal_stable;
        spawner = spawner_stable;
        barrel = sc::instance_stable_id(turret_stable, barrel_stable);
        JAGE_CHECK(doc.save(dir, issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error));
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    const ed::CommandResult opened = open_at(s, 32, 0, 0, 0);  // the chunk leaves with the camera
    if (!opened.ok) std::printf("    %s\n", opened.error.c_str());
    JAGE_CHECK(loaded.ok && opened.ok);
    if (!opened.ok) return;
    look(s, 32);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    settle(s);
    const auto rests = [&] { ed::edit_systems(s).wait_checked(); settle(s); };
    const auto last = [&] {
        for (auto it = s.console().rbegin(); it != s.console().rend(); ++it) if (it->message.find("own ") != std::string::npos) return it->message.substr(it->message.find("own "));
        return std::string();
    };
    const auto lines = [&] { return std::count_if(s.console().begin(), s.console().end(), [](const ed::ConsoleEntry& e) { return e.message.find("own ") != std::string::npos; }); };
    const auto becomes = [&](std::string_view want) { rests(); std::printf("    %s\n", last().c_str()); return last() == want; };
    const auto row = [&](std::uint64_t stable) { return jage::ecs::find_stable(*view.shown_world(), stable); };
    const auto number = [&](std::uint64_t stable, std::string_view field) {
        const jage::schema::Type* t = jage::schema::find_type("ChunkSpin");
        const auto at = std::find_if(t->fields.begin(), t->fields.end(), [&](const jage::schema::Field& x) { return x.name == field; });
        const void* from = at != t->fields.end() ? view.shown_world()->get_read(row(stable), t->hash) : nullptr;
        float out = -1;
        if (from != nullptr) std::memcpy(&out, static_cast<const std::uint8_t*>(from) + at->offset, sizeof out);
        return static_cast<double>(out);
    };
    const auto stands = [&](std::uint64_t stable) { const auto* m = view.shown_world()->get_read<sc::LocalToWorld>(row(stable)); return m != nullptr ? static_cast<double>(m->position().x) : -1.0; };
    JAGE_CHECK(becomes("own 4 34 2") && !s.has_unsaved_changes());
    JAGE_CHECK(number(f.stables[0], "rate") == 5 && number(barrel, "rate") == 13 && row(goal).valid() && stands(nested) == 17 && stands(barrel) == 40);
    const std::map<std::string, std::string> files = world_files(f.dir);

    // the chunk goes and comes back in the editor's own frames, which wait for nothing
    const auto frames = [&](bool in) {
        const jage::test::HangDeadline deadline(120);
        while ((view.stale() || resident(s, "000_000") != in) && deadline.open()) {
            s.tick(0.016f);
            view.device()->begin_frame();
            JAGE_CHECK(view.render_in_frame(error));
            view.device()->end_frame();
            view.device()->wait_idle();
            std::this_thread::yield();
        }
        std::printf("    %s\n", last().c_str());
        return resident(s, "000_000") == in;
    };
    look(s, 290);
    JAGE_CHECK(frames(false) && last() == "own 0 0 0");
    look(s, 32);
    JAGE_CHECK(frames(true) && last() == "own 4 34 2" && stands(nested) == 17);

    // values, a place and an object's end, each with its undo
    select_stable(s, "w/000_000", spawner);
    const j::Value id(s.primary().str());
    const auto put = [&](const char* type, const char* field, const char* value) { return s.run("property.set", obj({{"id", id}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", json(value)}})).ok; };
    JAGE_CHECK(put("ChunkSpin", "rate", "8.0") && becomes("own 4 35 2") && s.run("edit.undo").ok && becomes("own 4 34 2"));
    JAGE_CHECK(put("ChunkSpin", "goal", "\"\"") && becomes("own 4 34 1") && s.run("edit.undo").ok && becomes("own 4 34 2"));
    JAGE_CHECK(put("Transform", "position", "[30.0, 0.0, 32.0]") && becomes("own 4 34 2") && stands(nested) == 31 && s.run("edit.undo").ok && becomes("own 4 34 2") && stands(nested) == 17);
    JAGE_CHECK(s.run("entity.delete", obj({{"ids", j::Value(j::Array{id})}})).ok && becomes("own 2 18 1") && s.run("edit.undo").ok && becomes("own 4 34 2") && stands(nested) == 17);

    // a component taken off and put on, each with its undo, and one taken off while no system runs
    const auto call = [&](const char* command) { return s.run(command, obj({{"id", id}, {"type", j::Value("ChunkSpin")}})).ok; };
    const auto systems = [&](bool on) { return s.run("view.systems", obj({{"on", j::Value(on)}})).ok; };
    JAGE_CHECK(call("component.remove") && becomes("own 3 27 1") && number(spawner, "rate") == -1 && s.run("edit.undo").ok && becomes("own 4 34 2") && number(spawner, "rate") == 7);
    JAGE_CHECK(systems(false) && call("component.remove") && systems(true) && becomes("own 3 27 1") && s.run("edit.undo").ok && becomes("own 4 34 2"));
    select_stable(s, "w/000_000", goal);
    const j::Value goal_id(s.primary().str());
    const auto on_goal = [&](const char* command) { return s.run(command, obj({{"id", goal_id}, {"type", j::Value("ChunkSpin")}})).ok; };
    JAGE_CHECK(on_goal("component.add") && becomes("own 5 37 2") && number(goal, "rate") == 3 && s.run("edit.undo").ok && becomes("own 4 34 2") && number(goal, "rate") == -1);
    // the chunk is read again after the last component of one of its objects went
    JAGE_CHECK(on_goal("component.add") && becomes("own 5 37 2") && on_goal("component.remove") && on_goal("component.add") && on_goal("component.remove") && becomes("own 4 34 2"));
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok && s.run("edit.undo").ok && s.run("edit.undo").ok && becomes("own 4 34 2"));

    // a build that adds a field, and one system switched off, which leaves the chunk's documents unread
    const auto said = lines();
    JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), source("public float phase = 1f;")) && run_compile(s, "script.build").ok && becomes("own 4 34 2") && lines() > said);
    JAGE_CHECK(number(spawner, "phase") == 1 && number(spawner, "rate") == 7 && number(barrel, "phase") == 1);
    const auto objects = [&] { return s.run("world.status").value.find("project_components")->find("objects")->as_double(); };
    JAGE_CHECK(objects() == 4 && s.run("view.systems", obj({{"on", j::Value(false)}})).ok);
    look(s, 290);
    rests();
    look(s, 32);
    rests();
    JAGE_CHECK(resident(s, "000_000") && number(spawner, "rate") == -1 && s.run("view.systems", obj({{"on", j::Value(true)}})).ok && becomes("own 4 34 2"));
    JAGE_CHECK(world_files(f.dir) == files);

    // an edit of the world document makes its rows anew: the goal there is found again
    select_stable(s, "w", spare);
    const j::Value other(s.primary().str());
    JAGE_CHECK(s.run("entity.delete", obj({{"ids", j::Value(j::Array{other})}})).ok && becomes("own 4 34 2") && s.run("edit.undo").ok && becomes("own 4 34 2") && row(spare).valid());
    JAGE_CHECK(world_files(f.dir) == files);
    std::printf("    project_components %s\n", j::write(*s.run("world.status").value.find("project_components")).c_str());
    s.shutdown();
}

// A stroke over an object of a neighbouring part of a streamed world lands in that part with its model, and one undo takes both.
JAGE_TEST(stroke_tools, a_stroke_in_a_streamed_world_lands_in_the_part_it_was_painted_in) {
    if (!jage::test::require_native_backend("scene tools on a streamed world")) return;
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const WorldFixture f = make_world("editor-stroke-world");
    JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::create_directories(p::join(f.dir, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(f.dir, "assets/materials/leaf.material.json"), R"({"format": "jage-material", "version": 2, "name": "Leaf", "shader": "Lit", "schema": "UrpSurfaceMaterial", "properties": {"_BaseColor": [0.9, 0.9, 0.1, 1.0]}, "textures": {}})"));
    JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"),
        "using Jage;\nusing Jage.Components;\n[assembly: Jage.Game(typeof(Covers.Game))]\nnamespace Covers {\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n"
        "[Component(\"CoverSettings\")] public partial struct CoverSettings { public float lift; }\n"
        "[SceneTool(\"Cover\")]\npublic sealed class Cover : SceneTool<CoverSettings> {\n"
        "    public override void Compute(SceneToolWork work, in CoverSettings settings) {\n"
        "        int n = work.Surface.Length;\n        if (n == 0) return;\n"
        "        var at = new Vec3[n * 3]; var up = new Vec3[n * 3]; var indices = new int[n * 3];\n"
        "        for (int i = 0; i < n; ++i) {\n            var t = work.Surface[i];\n"
        "            var side = Vec3.Cross(t.B - t.A, t.C - t.A).Normalized;\n"
        "            at[i * 3] = t.A + side * 0.05f; at[i * 3 + 1] = t.B + side * 0.05f; at[i * 3 + 2] = t.C + side * 0.05f;\n"
        "            for (int k = 0; k < 3; ++k) { up[i * 3 + k] = side; indices[i * 3 + k] = i * 3 + k; }\n        }\n"
        "        var mesh = work.Mesh(); mesh.Positions = at; mesh.Normals = up; mesh.Part(\"materials/leaf.material.json\", indices);\n"
        "    }\n}\n}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.open_project(f.dir, error) && s.run("asset.scan").ok && open_at(s, 32).ok);
    look(s, 88);
    ed::scene_view(s).set_size(kW, kH);
    settle(s);
    const ed::CommandResult loaded = run_compile(s, "script.schemas");
    if (!loaded.ok) std::printf("    %s\n", loaded.error.c_str());
    JAGE_CHECK(loaded.ok);
    select_stable(s, "w/000_000", f.stables[0]);
    settle(s);
    if (!resident(s, "001_000")) std::printf("    its part is not in: %s\n", view_waits(s).c_str());
    JAGE_CHECK(resident(s, "001_000"));
    const std::map<std::string, std::string> files = world_files(f.dir);
    const std::string model = p::join(f.dir, "assets/generated/cover/cover-1.glb");
    const ed::CommandResult made = s.run("tool.stroke", obj({{"tool", j::Value("Cover")}, {"points", json("[[87.0, 4.0, 32.0], [89.0, 4.0, 32.0]]")}, {"radius", j::Value(0.5)}}));
    if (!made.ok) std::printf("    %s\n", made.error.c_str());
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    std::printf("    %s\n", j::write(made.value).c_str());
    JAGE_CHECK(made.value.find("document")->as_string() == "w/001_000" && s.active()->name == "w/001_000" && p::exists(model));
    const sc::Entity* e = s.active()->doc->find(s.primary());
    JAGE_CHECK(e != nullptr && e->name == "Cover" && e->children.size() == 1);
    settle(s);
    JAGE_CHECK(s.run("edit.undo").ok && !p::exists(model) && world_files(f.dir) == files);
    for (const sc::LocalId id : s.document("w/001_000")->doc->all()) JAGE_CHECK(s.document("w/001_000")->doc->find(id)->name != "Cover");
    JAGE_CHECK(s.run("edit.redo").ok && p::exists(model));

    // Bug: what ended the open strokes for a person put a client's into the part the person had in front, whose ids are other objects there
    ed::Seat client;
    client.name = "mcp-1";
    s.frame_loop = true;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    ed::CommandResult later, answer;
    {
        const ed::SeatScope seat(s, &client);
        const ed::Session::Unattended unattended(s);
        s.set_active("w/001_000");
        later = s.run("tool.stroke", obj({{"tool", j::Value("Cover")}, {"points", json("[[87.0, 4.0, 32.0], [89.0, 4.0, 32.0]]")}, {"radius", j::Value(0.4)}}));
    }
    JAGE_CHECK(later.ok && later.later);
    select_stable(s, "w/000_000", f.stables[0]);
    const auto hashes = [&] { return std::pair(s.document("w/000_000")->doc->content_hash(), s.document("w/001_000")->doc->content_hash()); };
    const auto before = hashes();
    const std::vector<sc::LocalId> selected = s.selection();
    ed::scene_tools(s).settle([](const std::string&) { return true; }, 10);
    JAGE_CHECK(s.active()->name == "w/000_000" && hashes() == before && s.selection() == selected && ed::scene_tools(s).growing() == 1);
    bool over = false;
    for (const jage::test::HangDeadline end(180); later.later && !over && end.open(); p::sleep_ns(2'000'000)) {
        s.tick(0.016f);
        const ed::SeatScope seat(s, &client);
        const ed::Session::Unattended unattended(s);
        over = later.later(s, answer);
    }
    if (!answer.ok) std::printf("    %s\n", answer.error.c_str());
    JAGE_CHECK(over && answer.ok && answer.value.find("document")->as_string() == "w/001_000" && hashes().first == before.first && s.active()->name == "w/000_000" && s.selection() == selected);
    s.frame_loop = false;
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    s.shutdown();
    if (!started) jage::jobs::stop();
}

namespace {
// The fixture's world in a window's session, with the longest time its thread spent in one frame or one command.
struct WorldWindow {
    ed::Session s;
    std::string error;
    double longest_ms = 0;

    bool open(const std::string& dir) {
        s.autosave_enabled = false;
        s.install_console_sink();
        s.frame_loop = s.open_world_in_background = true;
        if (!s.open_project(dir, error) || s.open_scene("w", error) == nullptr) return false;
        s.set_active("w");
        look(s, 32);
        s.stream_active_world(false);
        const jage::test::HangDeadline wait(120.0);
        while (s.world_editing() == nullptr && wait.open()) { s.tick(0.016f); p::sleep_ns(2'000'000); }
        if (s.world_editing() == nullptr) return false;
        ed::scene_view(s).set_size(kW, kH);
        frame();
        return ed::scene_view(s).streamed() != nullptr;
    }
    ed::SceneView& view() { return ed::scene_view(s); }
    ed::StreamedWorld& world() { return *view().streamed(); }
    template <class F> auto timed(F&& f) {
        const std::int64_t start = p::monotonic_ns();
        auto out = f();
        longest_ms = std::max(longest_ms, static_cast<double>(p::monotonic_ns() - start) / 1e6);
        return out;
    }
    void frame() {
        JAGE_CHECK(timed([&] {
            s.poll_assets_in_background();
            s.tick(0.016f);
            return view().render_now(error);
        }));
    }
    ed::CommandResult run(const char* command, const j::Value& args = obj({})) { return timed([&] { return s.run(command, args); }); }
    // Frames until `done`; a hang alone reaches the deadline.
    template <class F> bool until(F&& done) {
        const jage::test::HangDeadline deadline(120.0);
        while (!done() && deadline.open()) { frame(); p::sleep_ns(1'000'000); }
        return done();
    }
    bool rests() { return until([&] { return !view().stale(); }); }
    // The collider under a point of the open world: its object's stable id and its height, 0 without one.
    std::pair<std::uint64_t, float> under(float x, float z = 32) {
        jage::physics::Hit hit;
        if (!jage::physics::raycast(*view().shown_world(), {x, 60, z}, {0, -1, 0}, 100, hit)) return {0, 0.0f};
        return {hit.stable_id, hit.point.y};
    }
    bool drawn(std::uint64_t stable) { return jage::ecs::find_stable(*view().shown_world(), stable).valid(); }
    std::ptrdiff_t said(std::string_view text) { return std::ranges::count_if(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.find(text) != std::string::npos; }); }
};

// The box of a model file, `height` times as tall, under the same mesh name.
void write_box(const std::string& file, float height) {
    a::Model model;
    model.meshes = {box()};
    for (a::Vec3& v : model.meshes[0].primitives[0].positions) v.y *= height;
    model.meshes[0].primitives[0].bounds_min.y *= height;
    model.meshes[0].primitives[0].bounds_max.y *= height;
    a::MaterialData m;
    m.name = "Grey";
    m.base_color = {0.6f, 0.6f, 0.6f, 1};
    model.materials = {m};
    JAGE_CHECK(p::write_file(file, a::save_glb(model)));
}
}  // namespace

// Bug: a collider's model saved again under its name, and so under its id, kept its old shape in an open world until the chunk was edited.
JAGE_TEST(world_window, a_colliders_model_changed_under_its_id_bakes_its_chunk_again_beside_the_frames) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::uint64_t wall = 0;
    // a collider alone: what the view draws of a changed model is not this test's
    const WorldFixture f = make_world("editor-window-model", [&](sc::Document& doc, WorldFixture& w) {
        write_box(p::join(w.dir, "assets/models/wall.glb"), 1);
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        std::string mesh;
        for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sub : r.subassets) if (r.path == "models/wall.glb" && sub.name == "mesh:Box") mesh = sub.id.str();
        JAGE_CHECK(!mesh.empty());
        sc::Entity& e = doc.create("Wall", {});
        e.components["Transform"] = json("{\"position\": [10.0, 2.0, 52.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [4.0, 4.0, 4.0]}");
        e.components["Collider"] = obj({{"shape", j::Value("Mesh")}, {"mesh", j::Value(mesh)}});
        wall = e.stable;
    });
    WorldWindow w;
    if (!w.open(f.dir) || !w.rests()) { JAGE_CHECK(false); return; }
    const auto stands = [&](float top) { const auto [stable, y] = w.under(10, 52); return stable == wall && std::fabs(y - top) < 0.01f; };
    JAGE_CHECK(stands(4));
    const std::uint64_t rebakes = w.world().rebakes;
    write_box(p::join(f.dir, "assets/models/wall.glb"), 3);
    int holes = 0;
    JAGE_CHECK(w.until([&] { if (!stands(4) && !stands(8)) ++holes; return stands(8); }) && w.rests() && holes == 0);
    JAGE_CHECK(w.world().rebakes == rebakes + 1 && w.s.document("w/000_000") == nullptr && !w.s.has_unsaved_changes());
    w.s.shutdown();
}

// Several models of one chunk saved again in a row: the chunk is not baked once for each of them.
JAGE_TEST(world_window, several_colliders_models_changed_in_a_row_bake_their_chunk_fewer_times_than_they_are) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    constexpr int kWalls = 4;
    std::uint64_t walls[kWalls] = {};
    const auto file = [](const std::string& dir, int i) { return p::join(dir, "assets/models/wall" + std::to_string(i) + ".glb"); };
    const WorldFixture f = make_world("editor-window-models", [&](sc::Document& doc, WorldFixture& w) {
        for (int i = 0; i < kWalls; ++i) write_box(file(w.dir, i), 1);
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        for (int i = 0; i < kWalls; ++i) {
            std::string mesh;
            for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sub : r.subassets) if (r.path == "models/wall" + std::to_string(i) + ".glb" && sub.name == "mesh:Box") mesh = sub.id.str();
            JAGE_CHECK(!mesh.empty());
            sc::Entity& e = doc.create("Wall" + std::to_string(i), {});
            e.components["Transform"] = json("{\"position\": [" + std::to_string(10 + 10 * i) + ".0, 2.0, 52.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [4.0, 4.0, 4.0]}");
            e.components["Collider"] = obj({{"shape", j::Value("Mesh")}, {"mesh", j::Value(mesh)}});
            walls[i] = e.stable;
        }
    });
    WorldWindow w;
    if (!w.open(f.dir) || !w.rests()) { JAGE_CHECK(false); return; }
    const auto stand = [&](float top) {
        for (int i = 0; i < kWalls; ++i) if (const auto [stable, y] = w.under(static_cast<float>(10 + 10 * i), 52); stable != walls[i] || std::fabs(y - top) >= 0.01f) return false;
        return true;
    };
    JAGE_CHECK(stand(4) && w.until([&] { return w.s.asset_walk_ended(); }));
    const std::uint64_t rebakes = w.world().rebakes;
    for (int i = 0; i < kWalls; ++i) write_box(file(f.dir, i), 3);
    JAGE_CHECK(w.until([&] { return stand(8); }) && w.rests());
    const std::uint64_t bakes = w.world().rebakes - rebakes;
    std::printf("    %d models changed in a row, the chunk baked %llu times\n", kWalls, static_cast<unsigned long long>(bakes));
    JAGE_CHECK(bakes >= 1 && bakes < kWalls && !w.s.has_unsaved_changes());
    w.s.shutdown();
}

// Bug: a world opened before a new model was imported left the colliders of its objects out for as long as it was open, an error for each.
JAGE_TEST(world_window, colliders_left_out_before_their_models_import_come_with_it_and_one_line_says_so) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    std::string before;
    std::vector<std::uint64_t> late;
    const WorldFixture f = make_world("editor-window-late", [&](sc::Document& doc, WorldFixture& w) {
        const std::string index = p::join(w.dir, "cache/index.json");
        JAGE_CHECK(p::read_text(index, before));
        write_box(p::join(w.dir, "assets/models/late.glb"), 1);
        a::Database db(w.dir);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        std::string mesh;
        for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sub : r.subassets) if (r.path == "models/late.glb" && sub.name == "mesh:Box") mesh = sub.id.str();
        JAGE_CHECK(!mesh.empty());
        for (int i = 0; i < 4; ++i) {
            sc::Entity& e = doc.create("Late " + std::to_string(i), {});
            e.components["Transform"] = json("{\"position\": [" + std::to_string(8 + 12 * i) + ".0, 2.0, 52.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [4.0, 4.0, 4.0]}");
            e.components["MeshRenderer"] = obj({{"mesh", j::Value(mesh)}, {"material", *doc.find(id_of(doc, w.stables[0]))->components.at("MeshRenderer").find("material")}});
            e.components["Collider"] = obj({{"shape", j::Value("Mesh")}, {"mesh", j::Value(mesh)}});
            late.push_back(e.stable);
        }
    });
    // the manifest lists the model, the index does not hold it yet: what a pull brings
    JAGE_CHECK(p::write_text(p::join(f.dir, "cache/index.json"), before));
    WorldWindow w;
    if (!w.open(f.dir)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(w.said("wait for the import of their models") == 1 && w.said("its Collider is left out") == 1);
    const auto there = [&] { for (std::size_t i = 0; i < late.size(); ++i) if (w.under(static_cast<float>(8 + 12 * i), 52).first != late[i]) return false; return true; };
    JAGE_CHECK(w.until(there) && w.rests() && there());
    JAGE_CHECK(w.said("wait for the import of their models") == 1 && w.said("its Collider is left out") == 1 && !w.s.has_unsaved_changes());
    w.s.shutdown();
}

namespace {
// The world with a character in its second cell: a box on the bone object "Hip" below it, which its graph's take raises.
WorldFixture lifted_world(const std::string& tag) {
    return make_world(tag, [](sc::Document& doc, WorldFixture& w) {
        const std::string& dir = w.dir;
        a::Model model;
        model.meshes = {box()};
        model.meshes.front().name = "Body";
        a::MeshPrimitive& part = model.meshes.front().primitives.front();
        for (std::size_t i = 0; i < part.positions.size(); ++i) {
            part.joints.insert(part.joints.end(), {0, 0, 0, 0});
            part.weights.insert(part.weights.end(), {1, 0, 0, 0});
        }
        model.materials.resize(1);
        model.materials[0].name = "Coat";
        model.nodes.resize(2);
        model.nodes[0].name = "Body";
        model.nodes[0].mesh = model.nodes[0].skin = 0;
        model.nodes[1].name = "Hip";
        model.roots = {0, 1};
        model.skins.push_back(a::SkinData{"Rig", {1}, {a::Mat4{}}, 1});
        a::AnimationChannel lift;
        lift.node = 1;
        lift.times = {0, 2};
        lift.values = {0, 0, 0, 0, 0.2f, 0};
        model.clips.resize(1);
        model.clips[0].name = "Lift";
        model.clips[0].duration = 2;
        model.clips[0].channels = {lift};
        JAGE_CHECK(p::write_file(p::join(dir, "assets/models/body.glb"), a::save_glb(model)));
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        const std::string mesh = sub_id(db, "mesh:Body"), material = sub_id(db, "material:Coat"), clip = sub_id(db, "clip:Lift");
        JAGE_CHECK(!mesh.empty() && !material.empty() && !clip.empty());
        jage::animation::Graph graph;
        graph.name = "Lift";
        graph.layers.resize(1);
        graph.layers[0].name = "Base";
        graph.layers[0].machines.resize(1);
        graph.layers[0].machines[0].name = graph.layers[0].machines[0].path = "Base";
        graph.layers[0].machines[0].states = {0};
        graph.layers[0].machines[0].default_state = 0;
        graph.layers[0].states.resize(1);
        graph.layers[0].states[0].name = "Lift";
        graph.layers[0].states[0].path = "Base.Lift";
        graph.layers[0].states[0].motion = 0;
        graph.motions.resize(1);
        graph.motions[0].name = "Lift";
        graph.motions[0].clip = clip;
        JAGE_CHECK(p::write_text(p::join(dir, "assets/lift.animgraph.json"), j::write(jage::animation::graph_to_json(graph))));
        db.scan();
        const auto stored = db.find_path("lift.animgraph.json");
        JAGE_CHECK(db.save() && stored != nullptr);
        const sc::LocalId body = id_of(doc, w.stables[2]);
        sc::Entity& hip = doc.create("Hip", body);
        hip.components["Transform"] = json(R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        const std::string bone = hip.id.str();
        auto& parts = doc.find(body)->components;
        parts["MeshRenderer"] = obj({{"mesh", j::Value(mesh)}, {"material", j::Value(material)}});
        parts["SkinnedMesh"] = json("{\"bones\": [\"" + bone + "\"]}");
        if (stored != nullptr) parts["Animator"] = obj({{"graph", j::Value(stored->id.str())}});
    });
}
}  // namespace

// The bones of a chunk's character are objects of the chunk that draw nothing: play keeps them, and the take moves the skin with them.
JAGE_TEST(world, a_character_of_a_chunk_moves_its_bone_objects_in_play) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const WorldFixture f = lifted_world("editor-world-bone-play");
    add_camera(f.dir, "[-0.5, 0.0, 0.0, 0.8660254]", "w");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && open_at(s, 96).ok);
    ed::scene_view(s).set_size(kW, kH);
    ed::game_view(s).set_visible(true);
    settle(s);
    JAGE_CHECK(s.play(error));
    const auto lifted = [&] {
        const jage::ecs::Entity body = s.world() != nullptr ? jage::ecs::find_stable(*s.world(), f.stables[2]) : jage::ecs::Entity{};
        const auto* skin = body.valid() ? s.world()->get_read<jage::renderer::SkinnedMesh>(body) : nullptr;
        const auto* worlds = s.world() != nullptr ? jage::animation::presented(*s.world()).worlds : nullptr;
        if (skin == nullptr || skin->bones.empty() || worlds == nullptr) return -1.0f;
        const auto bone = worlds->find(skin->bones[0].id);
        return bone != worlds->end() ? bone->second.m[13] : -1.0f;
    };
    float first = -1, high = -1;
    for (const jage::test::HangDeadline deadline(120.0); s.playing() && high < first + 0.2f && deadline.open();) {
        s.poll_assets();
        s.tick(1.0f / 60.0f);
        if (!ed::game_view(s).render_now(error)) break;
        high = lifted();
        if (first < 0) first = high;
    }
    std::printf("    the bone object of the chunk's character goes from %.3f m to %.3f m; %s\n", static_cast<double>(first), static_cast<double>(high), error.c_str());
    JAGE_CHECK(first >= 0 && high >= first + 0.2f);
    for (const ed::ConsoleEntry& c : s.console()) JAGE_CHECK(c.message.find("type Animator") == std::string::npos);
    s.stop();
    JAGE_CHECK(s.run("world.close").ok);
}

// Shifting the floating origin during Play keeps editor scene picks, terrain box queries, camera_chunk and chunk outlines on the resident chunks.
JAGE_TEST(world, editor_aids_follow_an_origin_shift_in_play_mode) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const auto vec3_json = [](const jage::core::Vec3d& v) {
        j::Array a;
        a.emplace_back(v.x);
        a.emplace_back(v.y);
        a.emplace_back(v.z);
        return j::Value(std::move(a));
    };
    for (const sc::WorldSpace space : {sc::WorldSpace::Flat, sc::WorldSpace::Geodetic}) {
        const jage::test::TempDir tmp(space == sc::WorldSpace::Flat ? "editor-play-origin-flat" : "editor-play-origin-geo", false);
        const std::string box_mr = make_terrain_world(tmp.path(), nullptr, 3, 2, 33);
        const jage::core::Vec3d authored = space == sc::WorldSpace::Flat ? jage::core::Vec3d{} : jage::core::geo::to_ecef({54.5, 10.5, 0});
        const auto to_world_authored = [&](const jage::core::Vec3d& local) {
            return space == sc::WorldSpace::Flat ? local : jage::core::geo::from_local(jage::core::geo::enu_frame_at(authored), local);
        };
        sc::LocalId play_body_id;
        {
            sc::Document wdoc;
            std::vector<sc::Issue> issues;
            JAGE_CHECK(wdoc.load(p::join(tmp.path(), "scenes/world"), issues));
            wdoc.set_space(space);
            sc::Entity& wo = wdoc.create("Origin", {});
            wo.components["WorldOrigin"] = obj({
                {"ecef", vec3_json(authored)},
                {"frame_ecef", vec3_json(authored)},
                {"shift_distance", j::Value(100000.0)},
                {"space", j::Value(space == sc::WorldSpace::Flat ? "Flat" : "Geodetic")},
            });
            sc::Entity& body = wdoc.create("PlayBody", {});
            body.components["Transform"] = json(R"({"position": [32.0, 26.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [6.0, 6.0, 6.0]})");
            body.components["WorldPosition"] = obj({{"ecef", vec3_json(to_world_authored({32.0, 26.0, 32.0}))}, {"rotation", json("[0.0, 0.0, 0.0, 1.0]")}});
            body.components["MeshRenderer"] = json(box_mr);
            play_body_id = body.id;
            sc::Entity& cam = wdoc.create("PlayCam", {});
            cam.components["Transform"] = json(R"({"position": [32.0, 40.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
            cam.components["WorldPosition"] = obj({{"ecef", vec3_json(to_world_authored({32.0, 40.0, 32.0}))}, {"rotation", json("[0.0, 0.0, 0.0, 1.0]")}});
            cam.components["Camera"] = json("{}");
            JAGE_CHECK(wdoc.save(p::join(tmp.path(), "scenes/world"), issues));
        }
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        std::string error;
        JAGE_CHECK(app.init(error) && app.open_project(tmp.path(), error));
        app.set_size(1280, 800);
        JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("world")}, {"x", j::Value(32.0)}, {"y", j::Value(85.0)}, {"z", j::Value(56.0)},
                                            {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}, {"hold_seconds", j::Value(10.0)}})).ok);
        JAGE_CHECK(s.run("world.overlay", obj({{"show", j::Value(true)}})).ok);
        for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
        settle(s);
        JAGE_CHECK(resident(s, "000_000"));
        JAGE_CHECK(s.run("play.start").ok);
        for (int i = 0; i < 120 && !s.playing(); ++i) JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(s.playing() && s.world() != nullptr && s.origin() != nullptr && s.simulation() != nullptr);
        if (!s.playing() || s.world() == nullptr || s.origin() == nullptr || s.simulation() == nullptr) { s.shutdown(); return; }
        jage::physics::QueryFilter statics;
        statics.kinematics = statics.dynamics = statics.triggers = false;
        const auto has_terrain_at = [&](const jage::schema::Vec3& p) {
            for (const jage::physics::Hit& h : jage::physics::raycast_all(*s.world(), {p.x, p.y + 400.0f, p.z}, {0, -1, 0}, 800.0f, statics))
                if (jage::physics::is_terrain_hit(*s.world(), h)) return true;
            return false;
        };
        for (int i = 0; i < 120 && !has_terrain_at({32.0f, 0.0f, 32.0f}); ++i) JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(has_terrain_at({32.0f, 0.0f, 32.0f}));
        JAGE_CHECK(app.show_panel("viewport"));
        const jage::ecs::Entity body_e = s.play_entity(play_body_id);
        JAGE_CHECK(body_e.valid() && s.world()->alive(body_e));
        const jage::core::Vec3d shift_authored = space == sc::WorldSpace::Flat ? jage::core::Vec3d{600.5, 15.0, -400.5} : jage::core::Vec3d{1000.0, 0.0, -600.0};
        s.origin()->request(to_world_authored(shift_authored));
        s.simulation()->step_once();
        JAGE_CHECK(s.origin()->state().shifts == 1);
        const sc::GridFrame grid(*s.world());
        const jage::schema::Vec3 body_local = s.world()->get_read<sc::Transform>(body_e)->position;
        const jage::schema::Vec3 cam_local = sc::to_local(*s.world(), grid.to_world({32.0, 85.0, 56.0}));
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(static_cast<double>(cam_local.x))}, {"y", j::Value(static_cast<double>(cam_local.y))},
                                             {"z", j::Value(static_cast<double>(cam_local.z))}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-1.2)}, {"fov", j::Value(60.0)}})).ok);
        for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));
        if (const jage::ui::Element* cv = app.main_window().doc->root().find("viewport-canvas"); cv != nullptr && s.paint_scene_aids) {
            const jage::ui::Rect cr = cv->box().world;
            std::vector<std::uint8_t> rgba;
            std::string why;
            const auto pw = static_cast<std::uint32_t>(std::max(1.0f, cr.width));
            const auto ph = static_cast<std::uint32_t>(std::max(1.0f, cr.height));
            JAGE_CHECK(s.paint_scene_aids(pw, ph, 1.0f, rgba, why));
        }
        const ed::CommandResult st = s.run("world.status");
        const std::string cam_chunk = st.value.find("camera_chunk")->as_string();
        ed::SurfaceHit body_hit, ground_hit;
        const bool hit_body = ed::surface_ray(s, {body_local.x, body_local.y + 25.0f, body_local.z}, {0.0f, -1.0f, 0.0f}, 80.0f, {}, body_hit, true);
        const jage::schema::Vec3 ground_probe = sc::to_local(*s.world(), grid.to_world({48.0, 0.0, 32.0}));
        const bool hit_ground = ed::surface_ray(s, {ground_probe.x, ground_probe.y + 300.0f, ground_probe.z}, {0.0f, -1.0f, 0.0f}, 600.0f, {}, ground_hit, true);
        JAGE_CHECK(cam_chunk == "000_000");
        const j::Value* near_part = st.value.find("nearest");
        JAGE_CHECK(near_part != nullptr && near_part->find("chunk")->as_string() == "000_000" && !st.value.find("nothing_here")->as_bool());
        JAGE_CHECK(hit_body && body_hit.entity == body_e.id());
        JAGE_CHECK(hit_ground && ground_hit.entity == 0);
        // terrain_in_box snaps to the authored 2 m terrain grid in local space
        ed::TriangleQuery tq;
        tq.lo = {ground_hit.point.x - 3.0f, ground_hit.point.y - 20.0f, ground_hit.point.z - 3.0f};
        tq.hi = {ground_hit.point.x + 3.0f, ground_hit.point.y + 20.0f, ground_hit.point.z + 3.0f};
        std::vector<ed::SurfaceTriangle> tris(64);
        const ed::TriangleAnswer ta = ed::triangles_in_box(s, tq, tris);
        double max_grid_err = 0.0;
        std::size_t terrain_tris = 0;
        for (std::size_t i = 0; i < ta.written; ++i) {
            if ((tris[i].flags & ed::SurfaceTriangle::kTerrain) == 0) continue;
            ++terrain_tris;
            for (const jage::schema::Vec3* vp : {&tris[i].a, &tris[i].b, &tris[i].c}) {
                const jage::core::Vec3d av = grid.from_local(*vp);
                max_grid_err = std::max(max_grid_err, std::fabs(av.x - std::round(av.x / 2.0) * 2.0));
                max_grid_err = std::max(max_grid_err, std::fabs(av.z - std::round(av.z / 2.0) * 2.0));
            }
        }
        JAGE_CHECK(terrain_tris > 0 && max_grid_err < 0.05);
        // viewport.pick selects PlayBody at its shifted screen pixel
        const jage::ui::Element* canvas = app.main_window().doc->root().find("viewport-canvas");
        JAGE_CHECK(canvas != nullptr);
        if (canvas != nullptr) {
            const jage::ui::Rect r = canvas->box().world;
            ed::SceneView& view = ed::scene_view(s);
            const float scale = static_cast<float>(view.width()) / std::max(1.0f, r.width);
            float sx = 0, sy = 0, sd = 0;
            const float bp[3] = {body_local.x, body_local.y, body_local.z};
            JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, bp, sx, sy, sd));
            const ed::CommandResult picked = s.run("viewport.pick", obj({
                {"x", j::Value(std::floor(static_cast<double>(sx * scale)))},
                {"y", j::Value(std::floor(static_cast<double>(sy * scale)))},
                {"mode", j::Value("none")},
                {"width", j::Value(static_cast<double>(view.width()))},
                {"height", j::Value(static_cast<double>(view.height()))},
            }));
            const j::Value* hits = picked.ok ? picked.value.find("hits") : nullptr;
            bool picked_body = false;
            if (hits != nullptr && hits->type() == j::Type::Array)
                for (const j::Value& h : hits->as_array()) if (h.as_string() == play_body_id.str()) picked_body = true;
            JAGE_CHECK(picked_body);
            // chunk overlay green segments match chunk 000_000's inset corners in shifted local space
            const std::span<const ed::OverlayMark> marks = view.overlay();
            std::vector<std::array<float, 2>> green_pts;
            for (const ed::OverlayMark& m : marks) {
                if (m.color[1] > 0.8f && m.color[0] < 0.5f && m.color[2] < 0.6f) {
                    green_pts.push_back({m.x0, m.y0});
                    green_pts.push_back({m.x1, m.y1});
                }
            }
            const double inset = 64.0 * 0.01;
            const double corners[4][2] = {{inset, inset}, {64.0 - inset, inset}, {64.0 - inset, 64.0 - inset}, {inset, 64.0 - inset}};
            int corners_on_screen = 0, corners_matched = 0;
            float worst_px = 0.0f;
            for (const auto& c : corners) {
                jage::schema::Vec3 cl = sc::to_local(*s.world(), grid.to_world({c[0], 0.0, c[1]}));
                for (const jage::physics::Hit& h : jage::physics::raycast_all(*s.world(), {cl.x, cl.y + 400.0f, cl.z}, {0, -1, 0}, 800.0f, statics))
                    if (jage::physics::is_terrain_hit(*s.world(), h)) { cl.y = h.point.y; break; }
                const float pt[3] = {cl.x, cl.y + 0.3f, cl.z};
                float cx = 0, cy = 0, cd = 0;
                if (!ed::world_to_view(s.camera, r.width, r.height, pt, cx, cy, cd)) continue;
                const float px = cx * scale, py = cy * scale;
                if (px < 0 || py < 0 || px > static_cast<float>(view.width()) || py > static_cast<float>(view.height())) continue;
                ++corners_on_screen;
                float best = 1e9f;
                for (const auto& gp : green_pts) best = std::min(best, std::hypot(gp[0] - px, gp[1] - py));
                worst_px = std::max(worst_px, best);
                if (best <= 4.0f) ++corners_matched;
            }
            std::printf("    space=%d cam_chunk=%s hit_body=%d hit_ground=%d terrain_tris=%zu grid_err=%.4f picked=%d green_pts=%zu corners=%d/%d worst_px=%.2f\n",
                        static_cast<int>(space), cam_chunk.c_str(), hit_body ? 1 : 0, hit_ground ? 1 : 0, terrain_tris, max_grid_err,
                        picked_body ? 1 : 0, green_pts.size(), corners_matched, corners_on_screen, static_cast<double>(worst_px));
            JAGE_CHECK(!green_pts.empty() && corners_on_screen >= 2 && corners_matched == corners_on_screen);
        }
        // the way to a chunk ends over it in the shifted world, at its near side
        JAGE_CHECK(s.run("world.go_to", obj({{"chunk", j::Value("001_000")}})).ok);
        const jage::core::Vec3d over = grid.from_local({s.camera.x, s.camera.y, s.camera.z});
        JAGE_CHECK(over.x >= 64.0 && over.x <= 128.0 && over.z >= 0.0 && over.z <= 64.0 && s.run("world.status").value.find("camera_chunk")->as_string() == "001_000");
        JAGE_CHECK(s.run("play.stop").ok);
        s.shutdown();
    }
}
