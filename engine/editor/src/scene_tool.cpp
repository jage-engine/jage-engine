// The project's scene tools in the Scene view: strokes, the jobs that grow their meshes, the preview and the one step a stroke ends in.
#include "scene_tool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/work.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/pen_width.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using scene::Mat4;
using scene::SceneToolPoint;
using scene::SceneToolRecipe;
using schema::Vec3;
namespace bindings = scripting::bindings;

constexpr std::string_view kTool = "scene:";            // Session::tool of a chosen one: this and its type
constexpr std::uint32_t kOwner = 0x7F000001u;           // the edit stage's objects of the previews
constexpr std::uint64_t kHeld = core::fnv1a64("editor.scene_tool");
constexpr float kCell = 4;                              // metres of the blocks surfaces are read in, twice as wide until a brush spans few of them
constexpr float kReach = 100000;
constexpr std::int64_t kGatherNs = 1'000'000;           // of surfaces a tick, then the next one goes on
constexpr std::int64_t kEndNs = 1'000'000'000;          // a run that was given up has to end
constexpr std::int64_t kHiddenNs = 100'000'000;         // the Scene view has not drawn for so long: no panel does it
constexpr std::int64_t kUndrawnNs = 20'000'000'000;     // a stroke waits for a Scene view that cannot draw
constexpr int kUnasked = 1200;                          // ticks a client's stroke waits for its client
constexpr std::int64_t kRestNs = 250'000'000;           // the settings rest this long before they are written
constexpr std::uint64_t kExact = (std::uint64_t{1} << 53) - 1;  // what every reader of JSON keeps
constexpr std::size_t kMaxPoints = 65536;
constexpr std::size_t kNone = ~std::size_t{0};

constexpr std::string_view kNeverStops = "its Compute does not stop, since it never asks work.Cancelled";
constexpr std::string_view kTriesOnce = "its Compute did not stop the last time: Grow Again tries it once more";

constexpr double wide(float v) noexcept { return static_cast<double>(v); }
Vec3 sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 add(const Vec3& a, const Vec3& b, float s = 1) { return {a.x + b.x * s, a.y + b.y * s, a.z + b.z * s}; }
float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float length(const Vec3& a) { return std::sqrt(dot(a, a)); }
Vec3 unit(const Vec3& a, const Vec3& other) { const float l = length(a); return l > 1e-12f ? Vec3{a.x / l, a.y / l, a.z / l} : other; }
Vec3 cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
// a normal by the inverse of its matrix: the transpose of `inverse`
Vec3 turn_normal(const Mat4& inverse, const Vec3& n) {
    return unit({inverse.at(0, 0) * n.x + inverse.at(1, 0) * n.y + inverse.at(2, 0) * n.z, inverse.at(0, 1) * n.x + inverse.at(1, 1) * n.y + inverse.at(2, 1) * n.z, inverse.at(0, 2) * n.x + inverse.at(1, 2) * n.y + inverse.at(2, 2) * n.z}, {0, 1, 0});
}
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
Value vec(const Vec3& v) { return Value(Array{Value(wide(v.x)), Value(wide(v.y)), Value(wide(v.z))}); }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

std::string short_name(std::string_view type) {
    const std::size_t at = type.find_last_of(".+");
    std::string out;
    for (const char c : at == std::string_view::npos ? type : type.substr(at + 1)) out += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}
std::string file_stem(std::string_view path) {
    if (const std::size_t at = path.rfind('/'); at != std::string_view::npos) path.remove_prefix(at + 1);
    return std::string(path.substr(0, path.find('.')));
}
bool patch_name(std::string_view name) {
    if (!name.starts_with("Patch ") || name.size() == 6) return false;
    return std::all_of(name.begin() + 6, name.end(), [](char c) { return c >= '0' && c <= '9'; });
}

using Bytes = std::vector<std::max_align_t>;
// The settings component's value from its fields; the ones left out keep the type's defaults.
bool settings_value(ecs::TypeId id, const Value& json, Bytes& out, std::string& error) {
    const schema::Type* t = schema::find_type(id);
    if (t == nullptr) { error = "its settings are no component the editor knows"; return false; }
    if (!t->trivial || t->defaults == nullptr) { error = "its settings " + std::string(t->name) + " hold a list, which a scene tool's may not"; return false; }
    out.assign((std::size_t{t->size} + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t), std::max_align_t{});
    std::memcpy(out.data(), t->defaults, t->size);
    std::vector<schema::Issue> issues;
    if (json.type() == core::json::Type::Object) (void)schema::from_json(*t, json, out.data(), issues, scene::scene_ref_codec());
    return true;
}

std::uint64_t made_from(std::span<const SceneToolPoint> points, std::uint32_t seed, const Bytes& settings) {
    std::uint64_t h = core::xxh64(settings.data(), settings.size() * sizeof(std::max_align_t), seed);
    for (const SceneToolPoint& p : points) {
        const float f[8] = {p.position.x, p.position.y, p.position.z, p.normal.x, p.normal.y, p.normal.z, p.radius, p.density};
        const std::uint32_t n[2] = {p.stroke, p.erase ? 1u : 0u};
        h = core::xxh64(n, sizeof n, core::xxh64(f, sizeof f, h));
    }
    return std::max<std::uint64_t>(h & kExact, 1);
}

std::span<const SceneToolPoint> points_of(const SceneToolRecipe& r) { return {r.points.data(), r.points.size()}; }

std::uint64_t owner_key(const Session& s, const OpenDocument& d, std::uint64_t stable) {
    const std::string_view home = s.in_edited_world(d.name) ? std::string_view("world") : std::string_view(d.name);
    return std::max<std::uint64_t>(core::xxh64(home.data(), home.size(), stable) & kExact, 1);
}

// One model of all meshes: a mesh and a node for each stage of each patch, a primitive for each material.
assets::Model model_of(const scripting::SceneToolResult& r) {
    assets::Model out;
    std::map<std::string, int> materials;
    for (const scripting::SceneToolMesh& m : r.meshes) {
        assets::MeshData md;
        md.name = "patch" + std::to_string(m.patch) + "_stage" + std::to_string(m.level);
        for (const scripting::SceneToolMesh::Part& part : m.parts) {
            if (part.indices.empty()) continue;
            const auto [it, fresh] = materials.emplace(part.material, static_cast<int>(out.materials.size()));
            if (fresh) {
                assets::MaterialData mat;
                mat.name = file_stem(part.material);
                out.materials.push_back(std::move(mat));
            }
            assets::MeshPrimitive p;
            p.name = md.name;
            p.material = it->second;
            std::vector<std::uint32_t> at(m.positions.size(), ~0u);
            constexpr float kFar = std::numeric_limits<float>::max();
            p.bounds_min = {kFar, kFar, kFar};
            p.bounds_max = {-kFar, -kFar, -kFar};
            for (const std::uint32_t i : part.indices) {
                if (at[i] == ~0u) {
                    at[i] = static_cast<std::uint32_t>(p.positions.size());
                    const Vec3& v = m.positions[i];
                    p.positions.push_back({v.x, v.y, v.z});
                    p.normals.push_back({m.normals[i].x, m.normals[i].y, m.normals[i].z});
                    p.uv0.push_back(m.uv0.empty() ? assets::Vec2{0, 0} : assets::Vec2{m.uv0[i].x, m.uv0[i].y});
                    if (!m.uv1.empty()) p.uv1.push_back({m.uv1[i].x, m.uv1[i].y});
                    if (!m.colors.empty()) p.colors.push_back({m.colors[i].r, m.colors[i].g, m.colors[i].b, m.colors[i].a});
                    p.bounds_min = {std::min(p.bounds_min.x, v.x), std::min(p.bounds_min.y, v.y), std::min(p.bounds_min.z, v.z)};
                    p.bounds_max = {std::max(p.bounds_max.x, v.x), std::max(p.bounds_max.y, v.y), std::max(p.bounds_max.z, v.z)};
                }
                p.indices.push_back(at[i]);
            }
            assets::generate_tangents(p);
            md.primitives.push_back(std::move(p));
        }
        if (md.primitives.empty()) continue;
        assets::NodeData node;
        node.name = md.name;
        node.mesh = static_cast<int>(out.meshes.size());
        out.roots.push_back(static_cast<int>(out.nodes.size()));
        out.nodes.push_back(std::move(node));
        out.meshes.push_back(std::move(md));
    }
    return out;
}

std::uint64_t mesh_hash(const scripting::SceneToolMesh& m) {
    const auto of = [](const auto& v, std::uint64_t h) { return core::xxh64(v.data(), v.size() * sizeof v[0], h); };
    std::uint64_t h = of(m.colors, of(m.uv1, of(m.uv0, of(m.normals, of(m.positions, 1)))));
    for (const scripting::SceneToolMesh::Part& p : m.parts) h = of(p.indices, core::xxh64(p.material.data(), p.material.size(), h));
    return h;
}

const scene::Entity* entity_in(Session& s, const std::string& document, scene::LocalId id) {
    const OpenDocument* d = s.document(document);
    return d != nullptr ? d->doc->find(id) : nullptr;
}

}  // namespace

// One call of a tool on a thread of its own, which project code that never ends can keep, and the bytes of its model when the stroke has ended.
struct SceneTools::Run {
    Tool tool;
    bool check = false, checked = false, compute = true, file = false, turned = false;
    std::uint64_t of = 0;
    Bytes settings;
    std::vector<SceneToolPoint> points;
    std::vector<Triangles> cells;
    Mat4 to_world;
    std::uint32_t seed = 0;
    std::string project;   // its folder
    std::string replaces;  // the full path of the file the model takes the place of
    std::atomic<std::int32_t> cancel{0};
    std::shared_ptr<scripting::SceneToolResult> result = std::make_shared<scripting::SceneToolResult>();
    bool ok = false;
    std::vector<std::pair<std::string, std::string>> refused;  // the assembly's tools that may not run, and why
    std::string error;
    std::vector<std::uint8_t> glb;
    std::optional<core::ContentHash> before;
    std::shared_ptr<Run> self;  // the thread's, once it runs
    platform::ThreadHandle thread;
    std::mutex mutex;
    std::condition_variable ended;
    std::atomic<bool> over{false};
    std::int64_t given_up_ns = 0;
    std::uint64_t draft = 0;
    std::uint64_t scripts = 0;  // SceneTools::scripts_ at its start

    static void main(void* of) {
        const std::shared_ptr<Run> run = std::move(static_cast<Run*>(of)->self);
        const jobs::BackgroundScope off_frame;
        const core::Work work("Growing " + run->tool.info.title);  // its end wakes a waiting editor
        {
            JAGE_PROFILE_ZONE("editor.scene_tool", "editor");
            run->go();
        }
        {
            const std::lock_guard<std::mutex> lock(run->mutex);
            run->over.store(true, std::memory_order_release);
        }
        run->ended.notify_all();
    }
    // Waits for its end, at most `ns`, below 0 without a limit.
    bool ends(std::int64_t ns) {
        {
            std::unique_lock<std::mutex> lock(mutex);
            const auto is_over = [this] { return over.load(std::memory_order_acquire); };
            if (ns < 0) ended.wait(lock, is_over);
            else if (!ended.wait_for(lock, std::chrono::nanoseconds(ns), is_over)) return false;
        }
        join();
        return true;
    }
    void join() { if (thread.joinable) platform::join_thread(thread); }

    // A point without a normal takes the side of the nearest triangle.
    void turn_points() {
        for (SceneToolPoint& p : points) {
            if (length(p.normal) > 0) continue;
            turned = true;
            float best = std::numeric_limits<float>::max();
            p.normal = {0, 1, 0};
            const Vec3 at = to_world.transform_point(p.position);
            for (const Triangles& c : cells)
                for (const scripting::SceneToolTriangle& t : *c) {
                    const Vec3 n = unit(cross(sub(t.b, t.a), sub(t.c, t.a)), {0, 0, 0});
                    const float off = std::fabs(dot(sub(at, t.a), n)), side = length(sub(at, {(t.a.x + t.b.x + t.c.x) / 3, (t.a.y + t.b.y + t.c.y) / 3, (t.a.z + t.b.z + t.c.z) / 3}));
                    const float edge = std::max({length(sub(t.b, t.a)), length(sub(t.c, t.b)), length(sub(t.a, t.c))});
                    if (length(n) == 0 || side > edge || off >= best) continue;
                    best = off;
                    p.normal = turn_normal(to_world, n);
                }
        }
    }
    void surface(std::vector<scripting::SceneToolTriangle>& out) const {
        for (const Triangles& c : cells) out.insert(out.end(), c->begin(), c->end());
        const auto key = [](const scripting::SceneToolTriangle& t) { return std::array<float, 9>{t.a.x, t.a.y, t.a.z, t.b.x, t.b.y, t.b.z, t.c.x, t.c.y, t.c.z}; };
        std::sort(out.begin(), out.end(), [&](const auto& x, const auto& y) { const auto a = key(x), b = key(y); return a != b ? a < b : x.flags != y.flags ? x.flags < y.flags : x.entity < y.entity; });
        out.erase(std::unique(out.begin(), out.end(), [&](const auto& x, const auto& y) { return x.entity == y.entity && key(x) == key(y); }), out.end());
        // the world's ids differ from run to run: equal triangles of two objects stand in the order of all their triangles
        std::map<std::uint64_t, std::uint64_t> shape, number;
        for (const scripting::SceneToolTriangle& t : out) { const auto k = key(t); std::uint64_t& h = shape[t.entity]; h = core::xxh64(k.data(), sizeof k, h + t.flags); }
        std::sort(out.begin(), out.end(), [&](const auto& x, const auto& y) { const auto a = key(x), b = key(y); return a != b ? a < b : x.flags != y.flags ? x.flags < y.flags : shape[x.entity] < shape[y.entity]; });
        const Mat4 in = to_world.inverse();
        for (scripting::SceneToolTriangle& t : out) {
            t.a = in.transform_point(t.a); t.b = in.transform_point(t.b); t.c = in.transform_point(t.c);
            if (t.entity != 0) t.entity = number.emplace(t.entity, number.size() + 1).first->second;
        }
    }
    void go() {
        if (check) {
            checked = scripting::check_scene_tools(tool.unit.path, refused, error);
            for (const auto& [type, why] : refused) if (type == tool.info.type) error = why;
            if (!error.empty()) return;
        }
        if (compute) {
            turn_points();
            std::vector<scripting::SceneToolTriangle> triangles;
            surface(triangles);
            scripting::SceneToolWork work;
            work.settings = settings.data();
            work.points = points.data();
            work.point_count = points.size();
            work.surface = triangles;
            std::copy(std::begin(to_world.m), std::end(to_world.m), work.to_world);
            work.seed = seed;
            work.project = project;
            work.cancel = &cancel;
            if (!scripting::run_scene_tool(tool.unit, tool.index, work, *result, error)) return;
        }
        if (file && !result->meshes.empty()) {
            const assets::Model model = model_of(*result);
            if (!model.meshes.empty()) glb = assets::save_glb(model);
            if (glb.empty() && !model.meshes.empty()) { error = "its meshes make no model"; return; }
            if (std::vector<std::uint8_t> old; !replaces.empty() && platform::read_file(replaces, old)) before = core::content_hash(old);
        }
        ok = true;
    }
};

SceneTools::~SceneTools() {
    if (busy_ == nullptr) return;
    busy_->cancel.store(1);
    if (!busy_->ends(kEndNs)) platform::detach_thread(busy_->thread);
}

void SceneTools::end_run() {
    if (busy_ == nullptr) return;
    busy_->cancel.store(1);
    const bool window = s_.in_window();  // its frames go on: tick looks when the run ends, and none starts before
    if (window && busy_->given_up_ns == 0) busy_->given_up_ns = platform::monotonic_ns();
    if (!window && !busy_->ends(kEndNs)) { leave_run(); return; }
    for (const std::unique_ptr<Draft>& d : drafts_) if (d->run == busy_) d->run.reset();
    if (!window) busy_.reset();
}

// One that never asks Cancelled stays on its own thread: it holds what it reads, and its tool is off until the next build, which it may already have seen.
void SceneTools::leave_run() {
    platform::detach_thread(busy_->thread);
    const std::string title = busy_->tool.info.title;
    const bool off = busy_->scripts == scripts_;
    bool waits = false;
    if (off) refused_[busy_->tool.info.type] = kNeverStops;
    for (const std::unique_ptr<Draft>& d : drafts_) {
        if (d->over || (d->run != busy_ && d->number != busy_->draft)) continue;
        d->run.reset();
        if (d->answer != nullptr || !d->painted) { drop(*d, title + " made nothing: " + std::string(kNeverStops)); continue; }
        d->stuck = kTriesOnce;
        waits = d->runaway = true;
    }
    s_.log(core::Severity::Error, "script", title + " does not stop: its Compute never asks work.Cancelled. It runs on beside the editor until it ends" + (off ? "; the tool is off until the scripts are built again" : "") + (waits ? "; its stroke grows again with Grow Again alone" : ""));
    busy_.reset();
}

void SceneTools::scripts_stay() {
    if (busy_ != nullptr && busy_->cancel.load() != 0) end_run();
    if (std::erase_if(refused_, [](const auto& refusal) { return refusal.second == kNeverStops; }) != 0) s_.touch("tool");
}

// ---- the project's tools -------------------------------------------------------------------------------------------------------

const std::vector<SceneTools::Tool>& SceneTools::list() {
    if (listed_ || s_.edit_schemas().empty() || !s_.project_code_open()) return tools_;
    listed_ = true;
    for (const scripting::SchemaUnit& unit : s_.edit_schemas()) {
        std::string error;
        const std::vector<scripting::SceneToolInfo> found = scripting::open_scene_tools(unit, error);
        if (!error.empty()) s_.log(core::Severity::Error, "script", "the project's scene tools were not read: " + error);
        for (std::size_t i = 0; i < found.size(); ++i) {
            Tool t{found[i], unit, i};
            const schema::Type* settings = schema::find_type(t.info.settings);
            if (t.info.problem.empty() && (settings == nullptr || !settings->is_component)) t.info.problem = "its settings are no component of the project";
            if (t.info.problem.empty() && !settings->trivial) t.info.problem = "its settings " + std::string(settings->name) + " hold a list";
            if (!t.info.problem.empty()) s_.log(core::Severity::Error, "script", "the scene tool " + t.info.type + " does not run: " + t.info.problem);
            tools_.push_back(std::move(t));
        }
    }
    return tools_;
}

const SceneTools::Tool* SceneTools::find(std::string_view name) {
    for (const Tool& t : list()) if (t.info.type == name) return &t;
    for (const Tool& t : list()) if (t.info.title == name) return &t;
    return nullptr;
}

const SceneTools::Tool* SceneTools::active() {
    if (s_.playing() || !std::string_view(s_.tool).starts_with(kTool)) return nullptr;
    const Tool* t = find(std::string_view(s_.tool).substr(kTool.size()));
    return t != nullptr && t->info.problem.empty() ? t : nullptr;
}

bool SceneTools::choose(std::string_view name, std::string& error) {
    const Tool* t = find(name);
    if (t == nullptr) {
        std::string known;
        for (const Tool& k : list()) known += (known.empty() ? "" : ", ") + k.info.title;
        error = "no scene tool " + std::string(name) + (known.empty() ? "; the loaded scripts have none" : "; there are " + known);
        return false;
    }
    if (!t->info.problem.empty()) { error = t->info.title + " does not run: " + t->info.problem; return false; }
    s_.tool = std::string(kTool) + t->info.type;
    hovers_ = false;
    s_.touch("tool");
    return true;
}

void SceneTools::scripts_leave() {
    release();
    end_run();
    for (const std::unique_ptr<Draft>& d : drafts_) {
        if (d->over || d->lingers > 0) { d->over = true; continue; }
        if (d->handed) continue;
        for (const Shown& shown : d->shown) if (shown.mesh != 0) left_.push_back(shown.mesh);
        d->shown.clear();
        d->shown_of = d->reached = 0;
        d->result.reset();
        d->run.reset();
        d->ready = false;
        d->lost = true;
        d->stuck = d->runaway ? kTriesOnce : std::string_view{};
    }
    ++scripts_;
    if (!drafts_.empty()) ++revision_;
    sweep();
    watched_.clear();
    watched_in_.clear();
    if (listed_) for (const scripting::SchemaUnit& unit : s_.edit_schemas()) scripting::close_scene_tools(unit);
    tools_.clear();
    made_ = {};
    listed_ = false;
    refused_.clear();
    checked_.clear();
    wrong_.clear();
}

void SceneTools::project_leaves() {
    for (const std::unique_ptr<Draft>& d : drafts_) if (!d->over) drop(*d);
    stroke_ = {};
    sweep();
    end_run();
    settings_.clear();
    parts_.clear();
    watched_.clear();
    edited_.clear();
}

Value& SceneTools::settings(const Tool& tool) {
    Value& v = settings_[tool.info.type];
    if (v.type() != core::json::Type::Object) {
        const schema::Type* t = schema::find_type(tool.info.settings);
        v = t != nullptr && t->defaults != nullptr ? schema::to_json(*t, t->defaults, scene::scene_ref_codec()) : Value(Object{});
    }
    return v;
}

const SceneTools::Made* SceneTools::made(scene::LocalId id) {
    const OpenDocument* d = s_.active();
    const scene::Entity* e = d != nullptr && id.valid() ? d->doc->find(id) : nullptr;
    const auto it = e != nullptr ? e->components.find("SceneToolRecipe") : decltype(e->components.end()){};
    if (e == nullptr || it == e->components.end()) return nullptr;
    if (made_.id == id && made_in_ == d->name && made_at_ == d->revision && made_.tool != nullptr) return &made_;
    std::vector<schema::Issue> issues;
    made_ = {};
    (void)schema::from_json(*schema::find_type("SceneToolRecipe"), it->second, &made_.recipe, issues, scene::scene_ref_codec());
    made_.tool = find(schema::intern_text(made_.recipe.tool));
    if (made_.tool == nullptr || !made_.tool->info.problem.empty()) { made_.tool = nullptr; return nullptr; }
    const auto settings = e->components.find(std::string(schema::find_type(made_.tool->info.settings)->name));
    made_.settings = settings != e->components.end() ? settings->second : Value(Object{});
    Bytes bytes;
    std::string error;
    made_.hash = settings_value(made_.tool->info.settings, made_.settings, bytes, error) ? made_from(points_of(made_.recipe), made_.recipe.seed, bytes) : 0;
    made_.id = id;
    made_in_ = d->name;
    made_at_ = d->revision;
    return &made_;
}

// ---- a draft --------------------------------------------------------------------------------------------------------------------

SceneTools::Draft& SceneTools::begin(const Tool& tool, const Made* made) {
    auto d = std::make_unique<Draft>();
    d->tool = tool;
    d->caller = CallerMarks::current();
    d->document = s_.active()->name;
    d->selected = s_.selection();
    if (made != nullptr) {
        d->id = made->id;
        d->to_world = document_matrix(s_, *s_.active()->doc, made->id);
        d->seed = made->recipe.seed;
        d->settings = made->settings;
        d->points.assign(made->recipe.points.begin(), made->recipe.points.end());
        // the last change of it may still be on its way into the scene
        for (const std::unique_ptr<Draft>& o : drafts_) if (o->id == d->id && o->document == d->document && !o->over && o->final) { d->points = o->points; d->settings = o->settings; d->seed = o->seed; }
        d->holds = true;
        // on an object physics moves it grows on that object alone
        ecs::World* world = scene_view(s_).shown_world();
        const std::vector<std::uint64_t> drawn = scene_view(s_).world_entities(std::span(&made->id, 1));
        for (const std::uint64_t id : drawn) {
            const auto* recipe = world->get_read<SceneToolRecipe>(ecs::Entity::from_id(id));
            if (recipe == nullptr) continue;
            for (ecs::Entity e = ecs::parent_of(*world, ecs::Entity::from_id(id)); e.valid() && world->alive(e); e = ecs::parent_of(*world, e))
                if (world->has<physics::RigidBody>(e)) d->parent = scene_view(s_).owner_of(e.id());
        }
        if (d->parent.valid()) d->only = scene_view(s_).world_entities(std::span(&d->parent, 1));
    } else {
        d->settings = settings(tool);
        d->seed = brush.seed;
    }
    d->number = ++numbers_;
    drafts_.push_back(std::move(d));
    return *drafts_.back();
}

SceneTools::Draft* SceneTools::numbered(std::uint64_t number) {
    for (const std::unique_ptr<Draft>& d : drafts_) if (d->number == number && !d->over) return d.get();
    return nullptr;
}

bool SceneTools::here(const Draft& d) const {
    const OpenDocument* front = s_.active();
    return front != nullptr && (front->name == d.document || (s_.in_edited_world(d.document) && s_.in_edited_world(front->name)));
}

// A new object goes into the part of a streamed world that is in front, a changed one waits for its own.
bool SceneTools::lands(const Draft& d) const {
    return !d.over && d.stuck.empty() && !d.lost && here(d) && (d.client || s_.active()->name == d.document || (!d.id.valid() && !d.parent.valid()));
}

bool SceneTools::first_of(const Draft& d) const {
    for (const std::unique_ptr<Draft>& o : drafts_) {
        if (o.get() == &d) return true;
        if (o->final && o->lingers == 0 && lands(*o)) return false;
    }
    return true;
}

// What a tool's objects draw is no surface for it.
std::vector<std::uint64_t> SceneTools::own_entities(std::string_view tool, scene::LocalId id) {
    std::vector<std::uint64_t> out = id.valid() ? scene_view(s_).world_entities(std::span(&id, 1)) : std::vector<std::uint64_t>{};
    ecs::World* world = scene_view(s_).shown_world();
    if (world == nullptr) return out;
    const std::uint64_t hash = schema::intern(tool).hash;
    ecs::QueryDesc desc;
    desc.present = {ecs::type_id<SceneToolRecipe>()};
    desc.include_disabled = true;
    ecs::Query query(*world, std::move(desc));
    std::vector<ecs::Entity> walk;
    for (ecs::ChunkView& v : query.chunks()) {
        const auto recipes = v.get_read<SceneToolRecipe>();
        for (std::size_t row = 0; row < v.count; ++row) if (recipes[row].tool.hash == hash) walk.push_back(v.entities()[row]);
    }
    while (!walk.empty()) {
        const ecs::Entity e = walk.back();
        walk.pop_back();
        out.push_back(e.id());
        for (const schema::EntityRef c : ecs::children_of(*world, e)) walk.push_back(ecs::Entity::from_id(c.id));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool SceneTools::surface_at(float x, float y, float width, float height, const Draft* on, std::span<const std::uint64_t> skip, SurfaceHit& hit) {
    float eye[3], dir[3];
    view_ray(s_.camera, width, height, x, y, eye, dir);
    if (!surface_ray(s_, {eye[0], eye[1], eye[2]}, {dir[0], dir[1], dir[2]}, kReach, skip, hit, false)) return false;
    return on == nullptr || on->only.empty() || std::binary_search(on->only.begin(), on->only.end(), hit.entity);
}

void SceneTools::changed(Draft& d, std::size_t from) {
    ++d.wanted;
    d.measured = std::min(d.measured, from > 0 ? from - 1 : 0);
}

void SceneTools::release() {
    Draft* const d = stroke_.pressed ? numbered(stroke_.draft) : nullptr;
    if (d != nullptr) {
        if (d->points.empty() || (stroke_.handle != kNone && !stroke_.moved)) drop(*d); else d->final = true;
        ++revision_;
    }
    stroke_ = {};
    hovers_ = false;
}

void SceneTools::dab(Draft& d, const SurfaceHit& hit, float share) {
    if (d.points.size() >= kMaxPoints) {
        if (!std::exchange(d.full, true)) s_.log(core::Severity::Warning, "editor", "one " + d.tool.info.title + " holds " + std::to_string(kMaxPoints) + " points: the stroke goes on in a new object");
        return;
    }
    SceneView& view = scene_view(s_);
    ecs::World* world = view.shown_world();
    if (d.points.empty() && !d.id.valid()) {
        Vec3 at = hit.point;
        for (ecs::Entity e = ecs::Entity::from_id(hit.entity); world != nullptr && e.valid() && world->alive(e); e = ecs::parent_of(*world, e))
            if (world->has<physics::RigidBody>(e)) d.parent = view.owner_of(e.id());
        const OpenDocument* doc = s_.document(d.document);
        if (doc == nullptr || doc->doc->find(d.parent) == nullptr) d.parent = {};
        Mat4 base = Mat4::identity();
        if (d.parent.valid()) {
            base = document_matrix(s_, *doc->doc, d.parent);
            at = base.inverse().transform_point(at);
            d.only = view.world_entities(std::span(&d.parent, 1));
        }
        d.to_world = base * Mat4::translation(at.x, at.y, at.z);
        if (d.seed == 0) d.seed = static_cast<std::uint32_t>(core::xxh64(&hit.point, sizeof hit.point) & 0xFFFFFF) + 1;
    }
    const Mat4 in = d.to_world.inverse();
    SceneToolPoint p;
    p.position = in.transform_point(hit.point);
    p.normal = turn_normal(d.to_world, hit.normal);
    p.radius = brush.radius * share;
    p.density = brush.density;
    p.erase = stroke_erases_;
    const StrokeRun::Step step = stroke_.run.next(p.position, p.normal, p.radius);
    if (step == StrokeRun::Step::None) return;
    if (step == StrokeRun::Step::Starts) {
        for (const SceneToolPoint& q : d.points) p.stroke = std::max(p.stroke, q.stroke + 1);
        d.points.push_back(p);
    } else {
        p.stroke = d.points.back().stroke;
        // a straight run keeps its ends alone, so a person finds few points to move
        if (step == StrokeRun::Step::Replaces) d.points.back() = p; else d.points.push_back(p);
    }
    changed(d, d.points.size() - 1);
}

void SceneTools::stroke_to(Draft& d, float x, float y, float width, float height, float share) {
    const std::vector<std::uint64_t> skip = own_entities(d.tool.info.type, d.id);
    const float dx = x - stroke_.x, dy = y - stroke_.y;
    const int steps = stroke_steps(s_.camera, hovers_ ? &hover_ : nullptr, brush.radius * std::min(stroke_.width, share), width, height, dx, dy);
    for (int i = 1; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        SurfaceHit hit;
        hovers_ = surface_at(stroke_.x + dx * t, stroke_.y + dy * t, width, height, &d, skip, hit);
        if (hovers_) { hover_ = hit; dab(d, hit, stroke_.width + (share - stroke_.width) * t); }
    }
    stroke_.x = x;
    stroke_.y = y;
    stroke_.width = share;
}

// The blocks around a line, slab by slab along its longest axis.
void SceneTools::count(Draft& d, const Piece& piece, bool more) {
    if (!(piece[6] > 0)) return;
    const float reach = piece[6], block = d.block;
    const Vec3 from{piece[0], piece[1], piece[2]}, way = sub({piece[3], piece[4], piece[5]}, from);
    const std::array<float, 3> at{from.x, from.y, from.z}, go{way.x, way.y, way.z};
    std::size_t a = 0;
    for (std::size_t c = 1; c < 3; ++c) if (std::fabs(go[c]) > std::fabs(go[a])) a = c;
    const std::size_t b = (a + 1) % 3, c = (a + 2) % 3;
    const auto cell = [block](float v) { return core::saturate_cast<std::int32_t>(std::floor(v / block)); };
    const float low = std::min(at[a], at[a] + go[a]), high = std::max(at[a], at[a] + go[a]), square = dot(way, way), far = reach + block * 0.8661f;
    const std::int32_t first = cell(low - reach), last = static_cast<std::int32_t>(std::min<std::int64_t>(cell(high + reach), std::int64_t{first} + 4096));
    for (std::int32_t s = first; s <= last; ++s) {
        const float edge = static_cast<float>(s) * block;
        const auto part = [&](float v) { return go[a] != 0 ? std::clamp((v - at[a]) / go[a], 0.0f, 1.0f) : 0.0f; };
        const float t0 = part(edge - reach), t1 = part(edge + block + reach);
        const std::int32_t b0 = cell(at[b] + std::min(go[b] * t0, go[b] * t1) - reach), b1 = cell(at[b] + std::max(go[b] * t0, go[b] * t1) + reach);
        const std::int32_t c0 = cell(at[c] + std::min(go[c] * t0, go[c] * t1) - reach), c1 = cell(at[c] + std::max(go[c] * t0, go[c] * t1) + reach);
        for (std::int32_t y = b0; y <= b1; ++y)
            for (std::int32_t z = c0; z <= c1; ++z) {
                Cell at_cell{};
                at_cell[a] = s; at_cell[b] = y; at_cell[c] = z;
                const Vec3 off = sub({(static_cast<float>(at_cell[0]) + 0.5f) * block, (static_cast<float>(at_cell[1]) + 0.5f) * block, (static_cast<float>(at_cell[2]) + 0.5f) * block}, from);
                const float along = square > 0 ? std::clamp(dot(off, way) / square, 0.0f, 1.0f) : 0.0f;
                const Vec3 gap = sub(off, {way.x * along, way.y * along, way.z * along});
                if (dot(gap, gap) > far * far) continue;
                if (more) { if (d.need[at_cell]++ == 0 && !d.cells.contains(at_cell)) d.unread.insert(at_cell); continue; }
                const auto it = d.need.find(at_cell);
                if (it == d.need.end() || --it->second != 0) continue;
                d.need.erase(it);
                d.cells.erase(at_cell);
                d.unread.erase(at_cell);
            }
    }
}

// The points that changed alone, so a long stroke costs what its new end does.
bool SceneTools::measure(Draft& d, std::int64_t until) {
    float reach = 0;
    for (const SceneToolPoint& p : d.points) if (!p.erase) reach = std::max(reach, p.radius + d.tool.info.reach);
    float block = kCell;
    while (block < reach / 4) block *= 2;
    if (block != d.block) {
        d.block = block;
        d.measured = 0;
        d.pieces.clear();
        d.need.clear();
        d.cells.clear();
        d.unread.clear();
    }
    const std::size_t n = d.points.size();
    for (; d.measured < std::max(n, d.pieces.size()); ++d.measured) {
        if (until != 0 && platform::monotonic_ns() > until) return false;
        const std::size_t i = d.measured;
        Piece next{};
        if (i < n && !d.points[i].erase) {
            const SceneToolPoint& p = d.points[i];
            const Vec3 at = d.to_world.transform_point(p.position), to = i + 1 < n && d.points[i + 1].stroke == p.stroke ? d.to_world.transform_point(d.points[i + 1].position) : at;
            next = {at.x, at.y, at.z, to.x, to.y, to.z, p.radius + d.tool.info.reach};
        }
        if (i >= d.pieces.size()) d.pieces.push_back({});
        if (d.pieces[i] == next) continue;
        count(d, next, true);
        count(d, d.pieces[i], false);
        d.pieces[i] = next;
    }
    d.pieces.resize(n);
    d.measured = n;
    return true;
}

std::size_t SceneTools::blocks() const noexcept {
    std::size_t n = 0;
    for (const std::unique_ptr<Draft>& d : drafts_) n += d->need.size();
    return n;
}

bool SceneTools::gather(Draft& d, bool wait) {
    JAGE_PROFILE_ZONE("editor.scene_tool.surface", "editor");
    const OpenDocument* doc = s_.document(d.document);
    if (doc == nullptr) return false;
    const std::int64_t start = platform::monotonic_ns();
    if (d.cells_from != doc->revision) {
        d.cells.clear();
        for (const auto& [cell, points] : d.need) d.unread.insert(cell);
        d.cells_from = doc->revision;
    }
    if (!measure(d, wait ? 0 : start + kGatherNs)) return false;
    if (d.unread.empty()) return true;
    const std::vector<std::uint64_t> skip = own_entities(d.tool.info.type, d.id);
    std::vector<SurfaceTriangle> page(4096);
    while (!d.unread.empty()) {
        if (!wait && platform::monotonic_ns() - start > kGatherNs) return false;
        const Cell c = *d.unread.begin();
        TriangleQuery q;
        q.lo = {static_cast<float>(c[0]) * d.block, static_cast<float>(c[1]) * d.block, static_cast<float>(c[2]) * d.block};
        q.hi = {q.lo.x + d.block, q.lo.y + d.block, q.lo.z + d.block};
        q.only = d.only;
        q.skip = skip;
        q.wait = wait;
        TriangleAnswer a = triangles_in_box(s_, q, page);
        if (a.total > page.size()) { page.resize(a.total); a = triangles_in_box(s_, q, page); }
        if (a.pending) return false;
        std::vector<scripting::SceneToolTriangle> list;
        list.reserve(a.written);
        for (std::size_t i = 0; i < a.written; ++i) list.push_back({page[i].a, page[i].b, page[i].c, page[i].entity, page[i].flags});
        d.cells.emplace(c, std::make_shared<const std::vector<scripting::SceneToolTriangle>>(std::move(list)));
        d.unread.erase(d.unread.begin());
    }
    return true;
}

void SceneTools::start(Draft& d, bool file) {
    const CallerMarksScope as_caller(d.caller);
    if (busy_ != nullptr) busy_->join();
    auto run = std::make_shared<Run>();
    run->tool = d.tool;
    run->check = std::find(checked_.begin(), checked_.end(), d.tool.unit.path) == checked_.end();
    run->compute = d.reached != d.wanted || d.result == nullptr;
    run->file = file;
    run->of = d.wanted;
    run->points = d.points;
    run->to_world = d.to_world;
    run->seed = d.seed;
    for (const auto& [cell, triangles] : d.cells) run->cells.push_back(triangles);
    if (!run->compute) *run->result = *d.result;
    if (file && d.id.valid()) if (const std::string path = file_of(d); !path.empty()) { std::string full, refusal; if (s_.assets()->file(path, full, refusal)) run->replaces = full; }
    run->draft = d.number;
    run->scripts = scripts_;
    d.run = busy_ = run;
    const auto root = s_.project() != nullptr ? s_.project()->resolved_root() : nullptr;
    if (root != nullptr && root->inside("", run->project, run->error, platform::FolderItself::Allowed) && settings_value(d.tool.info.settings, d.settings, run->settings, run->error)) {
        run->self = run;
        if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Run::main, run.get(), run->thread)) return;
        run->self.reset();
        run->error = "its thread did not start";
    }
    run->over.store(true, std::memory_order_release);
}

bool SceneTools::take(Draft& d) {
    if (d.run == nullptr || !d.run->over.load(std::memory_order_acquire)) return false;
    const std::shared_ptr<Run> run = std::exchange(d.run, nullptr);
    run->join();
    if (run->check && run->checked) {
        checked_.push_back(run->tool.unit.path);
        for (const auto& [type, why] : run->refused) refused_[type] = why;
    } else if (run->check)
        for (const Tool& t : tools_) if (t.unit.path == run->tool.unit.path) refused_[t.info.type] = run->error;
    if (run->cancel.load() != 0) return false;
    ++revision_;
    if (!run->ok) {
        d.reached = run->of;
        d.result.reset();
        if (d.final && run->of == d.wanted) stick(d, run->error);
        else if (run->error != wrong_) { s_.log(core::Severity::Error, "script", d.tool.info.title + " made nothing: " + run->error); wrong_ = run->error; }
        return true;
    }
    wrong_.clear();
    d.result = run->result;
    d.reached = run->of;
    if (run->turned && run->of == d.wanted) d.points = std::move(run->points);
    if (run->file && run->of == d.wanted) { d.glb = std::move(run->glb); d.before = run->before; d.ready = true; }
    return true;
}

// The model below assets/ an object's patches show, when it is the object's own.
std::string SceneTools::file_of(const Draft& d) {
    const OpenDocument* doc = s_.document(d.document);
    const scene::Entity* e = entity_in(s_, d.document, d.id);
    if (doc == nullptr || e == nullptr || s_.assets() == nullptr) return {};
    SceneToolRecipe recipe;
    std::vector<schema::Issue> issues;
    if (const auto it = e->components.find("SceneToolRecipe"); it != e->components.end()) (void)schema::from_json(*schema::find_type("SceneToolRecipe"), it->second, &recipe, issues, scene::scene_ref_codec());
    if (recipe.owner != owner_key(s_, *doc, e->stable)) return {};
    std::vector<scene::LocalId> walk;
    for (const scene::LocalId c : e->children) if (const scene::Entity* child = doc->doc->find(c); child != nullptr && patch_name(child->name)) walk.push_back(c);
    while (!walk.empty()) {
        const scene::Entity* child = doc->doc->find(walk.back());
        walk.pop_back();
        if (child == nullptr) continue;
        walk.insert(walk.end(), child->children.begin(), child->children.end());
        const auto mr = child->components.find("MeshRenderer");
        const Value* mesh = mr != child->components.end() ? mr->second.find("mesh") : nullptr;
        if (mesh == nullptr || mesh->type() != core::json::Type::String) continue;
        const assets::AssetId part = assets::AssetId::parse(mesh->as_string());
        auto rec = s_.assets()->find_subasset_owner(part);
        // a model just written lists its meshes once its import has ended
        if (const auto of = parts_.find(part.value); rec == nullptr && of != parts_.end()) rec = s_.assets()->find(of->second);
        if (rec != nullptr && rec->path.ends_with(".glb")) return rec->path;
    }
    return {};
}

bool SceneTools::plan(Draft& d, FilePlan& files, scene::Command& command, scene::LocalId& root, std::string& error) {
    OpenDocument* open = s_.document(d.document);
    assets::Database* db = s_.assets();
    if (open == nullptr || db == nullptr || d.result == nullptr) { error = "its scene is not open"; return false; }
    const scene::Document& doc = *open->doc;
    const std::string kind = short_name(d.tool.info.type), title = d.tool.info.title;
    const scene::Entity* old = d.id.valid() ? doc.find(d.id) : nullptr;
    std::vector<scene::Command> batch;
    std::uint64_t stable = 0;
    root = old != nullptr ? d.id : doc.next_id();
    if (old == nullptr) {
        std::string name = title;
        for (int n = 2; doc.find_name(name) != nullptr; ++n) name = title + " " + std::to_string(n);
        scene::Command create = scene::cmd_create(name, d.parent, 0xFFFFFFFFu, root);
        if (d.stable == 0) d.stable = scene::random_stable_id();
        create.stable = stable = d.stable;
        batch.push_back(std::move(create));
        const Mat4 local = d.parent.valid() ? document_matrix(s_, doc, d.parent).inverse() * d.to_world : d.to_world;
        batch.push_back(scene::cmd_set_component(root, "Transform", obj({{"position", vec({local.at(0, 3), local.at(1, 3), local.at(2, 3)})}})));
    } else stable = old->stable;

    // the model: the object's own file again, or a new one
    std::string path = old != nullptr ? file_of(d) : std::string();
    assets::AssetId asset;
    std::vector<assets::ManifestEntry> made;
    if (const auto rec = path.empty() ? nullptr : db->find_path(path); rec != nullptr && d.before) asset = rec->id;
    else {
        for (int n = 1;; ++n) {
            path = "generated/" + kind + "/" + kind + "-" + std::to_string(n) + ".glb";
            std::string full, refusal;
            if (!db->file(path, full, refusal)) { error = refusal; return false; }
            if (!platform::exists(full) && db->manifest_snapshot()->find_path(path) == nullptr) break;
        }
        if (!d.asset.valid() || db->manifest_snapshot()->find(d.asset) != nullptr) d.asset = assets::AssetId::random();
        assets::ManifestEntry e;
        e.id = asset = d.asset;
        e.path = path;
        e.licence = db->licence_for(path);
        made.push_back(std::move(e));
        d.before.reset();
    }
    if (!d.glb.empty()) {
        files.write("assets/" + path, std::string(d.glb.begin(), d.glb.end()), d.before);
        files.with(scanned_state(s_, files, std::move(made)));
        files.beside = true;
    }

    // the patches, under the ids they had
    std::map<std::string, scene::LocalId> had;
    if (old != nullptr)
        for (const scene::LocalId c : old->children)
            if (const scene::Entity* child = doc.find(c); child != nullptr && patch_name(child->name)) {
                had[child->name] = c;
                for (const scene::LocalId g : child->children) if (const scene::Entity* stage = doc.find(g); stage != nullptr) had[child->name + "/" + stage->name] = g;
                batch.push_back(scene::cmd_destroy(c));
            }
    scene::LocalId last = std::max(scene::LocalId{doc.next_id().value - 1}, root);
    const auto child = [&](const std::string& name, scene::LocalId parent, const std::string& key) {
        const auto it = had.find(key);
        const scene::LocalId id = it != had.end() ? it->second : last = doc.free_id(last);
        batch.push_back(scene::cmd_create(name, parent, 0xFFFFFFFFu, id));
        batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
        return id;
    };
    const bool moves = d.parent.valid();
    const std::vector<scripting::SceneToolMesh>& meshes = d.result->meshes;
    for (std::size_t i = 0; i < meshes.size();) {
        std::size_t end = i;
        while (end < meshes.size() && meshes[end].patch == meshes[i].patch) ++end;
        const std::string name = "Patch " + std::to_string(meshes[i].patch + 1);
        const scene::LocalId patch = child(name, root, name);
        const bool staged = end - i > 1;
        if (staged) {
            Vec3 lo = meshes[i].positions.front(), hi = lo;
            for (const Vec3& v : meshes[i].positions) { lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)}; hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)}; }
            Array levels;
            float height = 0.5f;
            for (std::size_t k = 0; k < end - i; ++k) {
                height = k < d.result->heights.size() ? std::clamp(d.result->heights[k], 0.0f, 1.0f) : height * 0.4f;
                levels.emplace_back(obj({{"screen_height", Value(wide(height))}}));
            }
            const Vec3 size = sub(hi, lo);
            batch.push_back(scene::cmd_set_component(patch, "LodGroup", obj({{"size", Value(wide(std::max({size.x, size.y, size.z, 0.01f})))}, {"reference_point", vec({(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2})}, {"levels", Value(std::move(levels))}})));
        }
        for (std::size_t k = i; k < end; ++k) {
            const scripting::SceneToolMesh& m = meshes[k];
            const std::string stage = "Stage " + std::to_string(k - i + 1);
            const scene::LocalId at = staged ? child(stage, patch, name + "/" + stage) : patch;
            Array materials;
            for (const scripting::SceneToolMesh::Part& part : m.parts) {
                if (part.indices.empty()) continue;
                const auto rec = db->find_path(part.material);
                if (rec == nullptr) { error = "no material at assets/" + part.material; return false; }
                materials.emplace_back(rec->id.str());
            }
            if (materials.empty()) continue;
            Object mr;
            const assets::AssetId part = assets::AssetId::sub(asset, "mesh:patch" + std::to_string(m.patch) + "_stage" + std::to_string(m.level));
            parts_[part.value] = asset;
            mr.emplace_back("mesh", Value(part.str()));
            mr.emplace_back("material", materials.front());
            if (materials.size() > 1) mr.emplace_back("materials", Value(std::move(materials)));
            if (!moves) mr.emplace_back("is_static", Value(true));
            batch.push_back(scene::cmd_set_component(at, "MeshRenderer", Value(std::move(mr))));
            if (staged) batch.push_back(scene::cmd_set_component(at, "LodMember", obj({{"group", Value(patch.str())}, {"level", whole(k - i)}})));
        }
        i = end;
    }

    Bytes settings;
    if (!settings_value(d.tool.info.settings, d.settings, settings, error)) return false;
    SceneToolRecipe recipe;
    recipe.tool = schema::intern(d.tool.info.type);
    recipe.version = d.tool.info.version;
    recipe.seed = d.seed;
    recipe.made = made_from(d.points, d.seed, settings);
    recipe.owner = owner_key(s_, *open, stable);
    for (const SceneToolPoint& p : d.points) recipe.points.push_back(p);
    batch.push_back(scene::cmd_set_component(root, schema::find_type(d.tool.info.settings)->name, d.settings));
    batch.push_back(scene::cmd_set_component(root, "SceneToolRecipe", schema::to_json(*schema::find_type("SceneToolRecipe"), &recipe, scene::scene_ref_codec())));
    command = scene::cmd_batch(std::move(batch));
    return true;
}

void SceneTools::finish(Draft& d, bool now) {
    const CallerMarksScope as_caller(d.caller);
    const std::string title = d.tool.info.title;
    if (const OpenDocument* front = s_.active(); front == nullptr || (front->name != d.document && (d.client || d.id.valid() || d.parent.valid()))) {
        drop(d, "another scene is active than the one the stroke was made in");
        return;
    }
    if (d.result->meshes.empty() && !d.id.valid()) {
        const std::string why = title + " found nothing to grow on along that stroke";
        if (!d.told_by_answer()) s_.log(core::Severity::Info, "editor", why);
        drop(d, why);
        return;
    }
    if (!d.id.valid() && !d.parent.valid()) d.document = s_.active()->name;
    if (d.id.valid() && s_.active()->doc->find(d.id) == nullptr) {
        const std::string why = title + " ended without a result: its object is gone";
        if (!d.told_by_answer()) s_.log(core::Severity::Info, "editor", why);
        drop(d, why);
        return;
    }
    FilePlan files((d.id.valid() ? "Change " : "Paint ") + title);
    scene::Command command;
    scene::LocalId root;
    std::string error;
    if (!plan(d, files, command, root, error)) { stick(d, "it was not written: " + error); return; }
    d.handed = true;
    d.planned_at = s_.document(d.document)->revision;
    const std::size_t mark = d.joins != 0 && s_.undo_mark() == d.joins ? d.joins : 0;
    const auto then = [number = d.number, root, mark](Session& s, const scene::Result& r, const FileResult&) {
        SceneTools& tools = scene_tools(s);
        Draft* const d = tools.numbered(number);
        if (!r.ok) {
            if (d == nullptr) return;
            d->handed = false;
            // an edit beside it took the ids its step had: the step is made once more for the scene as it is now
            if (const OpenDocument* doc = s.document(d->document); doc == nullptr || doc->revision == d->planned_at || ++d->tries >= 3) tools.stick(*d, "it was not written: " + r.reason);
            return;
        }
        // the change of the settings and what it made are one step, unless another came between
        const bool joined = mark != 0 && s.undo_mark() == mark + 1;
        if (joined) s.join_undo(mark - 1);
        if (d == nullptr) return;
        if (!joined) d->joins = 0;
        tools.landed(*d, root);
    };
    if (d.glb.empty()) then(s_, s_.apply(command), {});
    else if (now) { FileResult written; const scene::Result r = s_.apply_files(files, written, &command); then(s_, r, written); }
    else s_.run_files(std::move(files), command, then);
}

void SceneTools::landed(Draft& d, scene::LocalId root) {
    const bool fresh = !d.id.valid();
    const LandedEntity at = s_.landed(root);
    const Value replay = replay_of(d, fresh, d.joins != 0);
    if (fresh) {
        // a person who chose something else meanwhile keeps it, and a client's object is selected for the client alone
        if (d.client ? s_.unattended() : d.answer != nullptr || s_.selection() == d.selected) {
            const std::vector<scene::LocalId> was = d.selected;
            (void)s_.select_created(std::vector<scene::LocalId>{root});
            for (const std::unique_ptr<Draft>& o : drafts_) if (o->client == d.client && o->selected == was) o->selected = s_.selection();
        }
        for (const std::unique_ptr<Draft>& o : drafts_) if (o->after == d.number) { o->after = 0; o->id = at.id; o->document = at.document; }
    }
    // the settings it wrote are no change of a person's
    if (const auto seen = watched_.find(at.id); seen != watched_.end() && watched_in_ == at.document && s_.active()->name == at.document) if (const Made* m = made(at.id)) seen->second = m->hash;
    if (d.answer != nullptr) {
        d.answer->over = true;
        d.answer->result = CommandResult::success(made_of(d, at));
        d.answer->result.resolved = replay;
    }
    if (d.logs) s_.record_command("tool.stroke", replay);
    d.lingers = 3;
    ++revision_;
}

void SceneTools::drop(Draft& d, std::string_view why) {
    if (d.run != nullptr) { d.run->cancel.store(1); d.run.reset(); }
    d.over = true;
    if (d.answer != nullptr && !d.answer->over) {
        d.answer->over = true;
        d.answer->result = CommandResult::fail(why.empty() ? "the stroke of " + d.tool.info.title + " was given up" : std::string(why));
    }
    (void)pass_on(d);
    ++revision_;
}

bool SceneTools::pass_on(Draft& d) {
    const auto heir = std::find_if(drafts_.begin(), drafts_.end(), [&](const std::unique_ptr<Draft>& o) { return o->after == d.number && !o->over; });
    if (heir == drafts_.end()) return false;
    (*heir)->after = 0;
    for (const std::unique_ptr<Draft>& o : drafts_) if (o->after == d.number) o->after = (*heir)->number;
    return true;
}

void SceneTools::stick(Draft& d, const std::string& why) {
    const std::string line = d.tool.info.title + " made nothing: " + why;
    const bool keeps = d.answer == nullptr && d.painted;
    if (!d.told_by_answer() && (keeps || why != wrong_)) s_.log(core::Severity::Error, "script", line + (keeps ? "; the stroke waits for the next build of the scripts, Grow Again or Escape" : ""));
    if (!keeps) { if (!d.told_by_answer()) wrong_ = why; drop(d, line); return; }
    d.stuck = why;
    ++revision_;
}

void SceneTools::yield(Draft& d) {
    const bool held = std::any_of(drafts_.begin(), drafts_.end(), [&](const std::unique_ptr<Draft>& o) {
        return o->number > d.number && !o->over && o->final && o->holds && (o->after == d.number || (d.id.valid() && o->id == d.id && o->document == d.document));
    });
    if (!held) return;
    (void)pass_on(d);
    d.over = true;
    ++revision_;
}

void SceneTools::sweep() {
    for (const std::unique_ptr<Draft>& d : drafts_) if (d->over) for (const Shown& shown : d->shown) if (shown.mesh != 0) left_.push_back(shown.mesh);
    if (std::erase_if(drafts_, [](const std::unique_ptr<Draft>& d) { return d->over; }) != 0) ++revision_;
}

bool SceneTools::waiting() const {
    if (s_.playing()) return false;
    if (drafts_.empty()) return !left_.empty();
    // the end of a run, of a file step and of a client's turn wake the editor themselves
    const bool files = !s_.files_running().empty(), busy = s_.game_code_leaves() || (busy_ != nullptr && !busy_->over.load(std::memory_order_acquire));
    return std::any_of(drafts_.begin(), drafts_.end(), [&](const std::unique_ptr<Draft>& d) {
        if (d->lingers > 0) return true;
        if (d->over || d->handed || d->run != nullptr || !d->stuck.empty() || d->lost || !here(*d)) return false;
        if (d->reached != d->wanted) return !busy;
        return d->final && lands(*d) && (d->ready ? !files && !d->client : !busy);
    });
}

bool SceneTools::goes_on() const {
    return std::any_of(drafts_.begin(), drafts_.end(), [&](const std::unique_ptr<Draft>& d) { return d->final && d->lingers == 0 && lands(*d); });
}

std::string SceneTools::going_on() const {
    std::string out;
    for (const std::unique_ptr<Draft>& d : drafts_) if (d->final && d->lingers == 0 && lands(*d) && out.find(d->tool.info.title) == std::string::npos) out += (out.empty() ? "" : ", ") + d->tool.info.title;
    return out;
}

std::vector<std::string> SceneTools::unfinished(const Documents& of) const {
    std::vector<std::string> out;
    for (const std::unique_ptr<Draft>& d : drafts_) {
        if (d->over || !d->final || d->lingers > 0 || (!d->painted && d->answer == nullptr) || !of(d->document)) continue;
        std::string line = "a stroke of " + d->tool.info.title + (!d->stuck.empty() ? " that does not grow (" + d->stuck + ")" : d->lost ? " that waits for the scripts" : !lands(*d) ? " that waits for " + d->document : " that still grows");
        if (std::find(out.begin(), out.end(), line) == out.end()) out.push_back(std::move(line));
    }
    return out;
}

void SceneTools::document_renamed(const std::string& from, const std::string& to) {
    for (const std::unique_ptr<Draft>& d : drafts_) if (d->document == from) d->document = to;
    for (std::string* name : {&made_in_, &watched_in_}) if (*name == from) *name = to;
}

void SceneTools::give_up(const Documents& of) {
    for (const std::unique_ptr<Draft>& d : drafts_) if (!d->over && !d->handed && d->lingers == 0 && of(d->document)) drop(*d);
    if (stroke_.pressed && numbered(stroke_.draft) == nullptr) stroke_ = {};
    sweep();
}

void SceneTools::settle(const Documents& of, double seconds) {
    if (s_.playing() || drafts_.empty()) return;
    if (const Draft* pressed = stroke_.pressed ? numbered(stroke_.draft) : nullptr; pressed != nullptr && of(pressed->document)) release();
    const std::int64_t until = platform::monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9);
    SceneView& view = scene_view(s_);
    std::string error;
    for (std::size_t i = 0; i < drafts_.size(); ++i) {
        Draft& d = *drafts_[i];
        if (d.over || !d.final || d.lingers > 0 || !of(d.document)) continue;
        // its files and the end of their journal are two jobs
        for (int k = 0; k < 4 && d.handed && d.lingers == 0 && !s_.files_running().empty(); ++k) s_.finish_background_job("files");
        if (d.handed || !lands(d) || d.after != 0 || !s_.files_running().empty()) continue;
        if (d.client && s_.active()->name != d.document) continue;  // its own turn ends it there
        while (!view.edits_drawn() && platform::monotonic_ns() < until && view.render_now(error)) {}
        grow_now(d, std::max<std::int64_t>(until - platform::monotonic_ns(), 0));
    }
    sweep();
}

// The settings of the selected objects as they stood at the last look; what changed grows again.
void SceneTools::watch() {
    const OpenDocument* doc = s_.active();
    if (doc == nullptr) { watched_.clear(); watched_in_.clear(); return; }
    std::map<scene::LocalId, CallerMarks> callers;
    for (auto it = edited_.begin(); it != edited_.end();) {
        if (it->first.first != doc->name) { ++it; continue; }
        const scene::LocalId id = it->first.second;
        const CallerMarks& caller = callers.emplace(id, std::move(it->second)).first->second;
        it = edited_.erase(it);
        if (watched_in_ == doc->name && watched_.contains(id)) continue;  // looked at below
        const CallerMarksScope as_caller(caller);
        if (const Made* m = made(id); m != nullptr && m->hash != 0 && m->hash != m->recipe.made) (void)grow_changed(*m, false);
    }
    const bool same = watched_in_ == doc->name;
    if (!same || picked_of_ != s_.primary()) { picked_ = kNone; picked_of_ = s_.primary(); }
    if (same && watched_at_ == doc->revision && watched_of_ == s_.selection()) return;
    const std::map<scene::LocalId, std::uint64_t> before = same ? std::exchange(watched_, {}) : std::map<scene::LocalId, std::uint64_t>{};
    watched_.clear();
    watched_in_ = doc->name;
    watched_at_ = doc->revision;
    watched_of_ = s_.selection();
    // an undo or a redo is no change of a person's: growing now would end what can be redone
    const WorldEditing* world = s_.world_editing();
    const bool undone = world != nullptr && s_.in_edited_world(doc->name) ? !world->redo.empty() : doc->undo->redo_count() != 0;
    for (const scene::LocalId id : watched_of_) {
        const Made* m = made(id);
        if (m == nullptr) continue;
        watched_[id] = m->hash;
        const auto was = before.find(id);
        if (was == before.end() || was->second == m->hash || m->hash == 0) continue;
        const auto by = callers.find(id);
        const CallerMarksScope as_caller(by != callers.end() ? by->second : CallerMarks{});
        if (grow_changed(*m, undone)) settings_[m->tool->info.type] = m->settings;  // the next one is made as the last one a person set
    }
}

bool SceneTools::grow_changed(const Made& m, bool undone) {
    const OpenDocument* doc = s_.active();
    Draft* open = nullptr;
    bool on_way = false;  // a stroke of the object that is not in the scene yet: what grows next holds it
    for (const std::unique_ptr<Draft>& d : drafts_) {
        if (d->id != m.id || d->document != doc->name || d->over || d->lingers > 0) continue;
        if (!d->handed && d->answer == nullptr && (d->painted || d->joins != 0)) open = d.get(); else on_way = true;
    }
    if (open != nullptr && open->painted) {  // the stroke takes them along, in its own step
        open->settings = m.settings;
        if (!open->runaway) open->stuck.clear();
        open->ready = false;
        open->rests_ns = platform::monotonic_ns();
        changed(*open, 0);
        return true;
    }
    if (m.hash == m.recipe.made) { if (open != nullptr) drop(*open); return false; }  // an undo brought back what the meshes are of
    if (undone || !s_.project_code_open()) return false;
    if (open == nullptr) { open = &begin(*m.tool, &m); open->painted = false; }
    open->settings = m.settings;
    open->seed = m.recipe.seed;
    if (!on_way) { open->points.assign(m.recipe.points.begin(), m.recipe.points.end()); open->holds = false; }
    changed(*open, 0);
    open->final = true;
    open->ready = false;
    open->rests_ns = platform::monotonic_ns();
    open->joins = s_.undo_mark();
    if (!open->cells.empty()) open->cells_from = doc->revision;  // the change moved no surface
    return true;
}

void SceneTools::edited(const Session::EditMark& began) {
    const OpenDocument* doc = s_.active();
    const std::size_t made = doc != nullptr && !list().empty() ? s_.steps_since(began) : 0;
    if (made == 0) return;
    scene::StepTouch touch;
    const std::size_t steps = std::min(made, doc->undo->undo_count());
    for (std::size_t i = 0; i < steps; ++i) doc->undo->step_touch(false, i, touch);
    for (const std::string& key : touch.changed)
        if (const scene::LocalId id = scene::LocalId::parse(key); id.valid())
            if (const scene::Entity* e = doc->doc->find(id); e != nullptr && e->components.contains("SceneToolRecipe")) edited_.insert_or_assign({doc->name, id}, CallerMarks::current());
}

bool SceneTools::outdated() {
    if (std::any_of(drafts_.begin(), drafts_.end(), [](const auto& d) { return !d->stuck.empty() && !d->over; })) return true;
    const Made* m = made(s_.primary());
    if (m == nullptr || (m->hash == m->recipe.made && m->recipe.version == m->tool->info.version)) return false;
    return std::none_of(drafts_.begin(), drafts_.end(), [&](const auto& d) { return d->id == m->id && !d->over; });
}

void SceneTools::grow_again() {
    if (!s_.project_code_open()) return;
    bool any = false;
    const auto once_more = [&](const std::string& type) { if (const auto off = refused_.find(type); off != refused_.end() && off->second == kNeverStops) refused_.erase(off); };
    for (const std::unique_ptr<Draft>& d : drafts_) {
        if (d->over || d->stuck.empty()) continue;
        once_more(d->tool.info.type);
        d->stuck.clear();
        d->runaway = false;
        d->tries = 0;
        ++d->wanted;
        any = true;
    }
    wrong_.clear();
    ++revision_;
    const Made* m = any ? nullptr : made(s_.primary());
    if (m == nullptr || m->recipe.points.empty()) return;
    once_more(m->tool->info.type);
    Draft& d = begin(*m->tool, m);
    d.painted = false;
    ++d.wanted;
    d.final = true;
}

void SceneTools::tick() {
    ++ticks_;
    if (s_.playing()) { release(); sweep(); return; }  // the strokes go on after Stop
    if (list().empty() && (drafts_.empty() || s_.edit_schemas().empty())) { sweep(); return; }  // one given up before the scripts are back goes at once
    watch();
    const std::int64_t now = platform::monotonic_ns();
    if (busy_ != nullptr && busy_->cancel.load() != 0 && !busy_->over.load(std::memory_order_acquire)) {
        if (busy_->given_up_ns == 0) busy_->given_up_ns = now;
        else if (now - busy_->given_up_ns > 5 * kEndNs) leave_run();
    }
    if (const Draft* pressed = stroke_.pressed ? numbered(stroke_.draft) : nullptr; pressed != nullptr && !here(*pressed)) release();
    for (std::size_t i = 0; i < drafts_.size(); ++i) {
        Draft& d = *drafts_[i];
        if (d.over || d.handed || d.lingers > 0) continue;
        if (d.lost) {
            const auto tool = std::find_if(tools_.begin(), tools_.end(), [&](const Tool& t) { return t.info.type == d.tool.info.type; });
            d.lost = false;
            if (tool != tools_.end()) d.tool = *tool;
            if (tool == tools_.end() || !tool->info.problem.empty()) stick(d, tool == tools_.end() ? "the scripts have no such tool any more" : tool->info.problem);
            else if (d.runaway) ++revision_;
            else changed(d, 0);
            if (d.over) continue;
        }
        if (!d.stuck.empty()) { yield(d); continue; }
        if (s_.document(d.document) == nullptr) {
            if (!d.told_by_answer()) s_.log(core::Severity::Warning, "editor", "a stroke of " + d.tool.info.title + " ended without a result: " + d.document + " was closed");
            drop(d, d.document + " was closed before the stroke had grown");
            continue;
        }
        if (d.client && ++d.unasked > kUnasked) { drop(d, "its client is gone"); continue; }
        if (d.limit_ns != 0 && now - d.began_ns > d.limit_ns) { drop(d, late(d)); continue; }
        if (!here(d) && d.answer != nullptr) { drop(d, "the Scene view shows another scene: a stroke grows on what it draws"); continue; }
        if (d.final && !lands(d) && !std::exchange(d.told, true)) s_.log(core::Severity::Info, "editor", "a stroke of " + d.tool.info.title + " waits until " + d.document + " is in front again");
        if (!here(d)) continue;
        if (take(d) && (d.over || !d.stuck.empty())) continue;
        if (d.run != nullptr) continue;
        if (d.points.empty()) { if (d.final) drop(d); continue; }
        if (const auto refused = refused_.find(d.tool.info.type); refused != refused_.end()) { stick(d, refused->second); continue; }
        const bool rests = d.rests_ns == 0 || now - d.rests_ns >= kRestNs, first = d.after == 0 && lands(d) && first_of(d);
        if (d.final && first && d.ready && d.reached == d.wanted) {
            if (s_.files_running().empty() && !d.client) finish(d, false);  // another file step ends first
            continue;
        }
        const bool file = d.final && rests && first;
        if (d.reached == d.wanted && !file) continue;
        if (s_.game_code_leaves()) continue;  // its end frees what a Compute would hold
        if (busy_ != nullptr && !busy_->over.load(std::memory_order_acquire)) continue;  // a tool runs once at a time
        if (!draw_for(d, now)) continue;
        if (gather(d, false)) start(d, file);
    }
    sweep();
    if (const bool old = outdated(); std::exchange(was_outdated_, old) != old) s_.touch("tool");
}

// Who waits for a stroke draws for it: a panel over the Scene view, or an editor without a window, keeps nobody waiting.
bool SceneTools::draw_for(Draft& d, std::int64_t now) {
    SceneView& view = scene_view(s_);
    if (view.renderer() != nullptr && view.edits_drawn()) return true;
    if (!view.shaders_ready()) return false;  // their batch ends by itself
    if (!d.final || (d.rests_ns != 0 && now - d.rests_ns < kRestNs)) return false;
    const std::int64_t waited = d.picture.asks(ticks_, now);
    if (view.wanted() && waited < kHiddenNs) return false;
    std::string error;
    const bool drew = view.render_now(error, false);
    if (view.renderer() != nullptr && view.edits_drawn()) return true;
    if (waited < kUndrawnNs) return false;
    const std::string why = "the Scene view does not draw, and a stroke grows on what it shows" + (drew ? std::string() : ": " + error);
    if (d.answer != nullptr) drop(d, d.tool.info.title + " made nothing: " + why); else stick(d, why);
    return false;
}

std::string SceneTools::late(const Draft& d) const {
    char seconds[32];
    std::snprintf(seconds, sizeof seconds, "%g s", static_cast<double>(d.limit_ns) / 1e9);
    const std::string title = d.tool.info.title;
    if (s_.playing()) return title + " did not end within " + seconds + ": Play runs, and strokes grow after Stop";
    if (d.run != nullptr) return title + " did not end within " + seconds + ": its Compute still runs (`timeout` gives it longer)";
    if (busy_ != nullptr && !busy_->over.load(std::memory_order_acquire)) return title + " did not begin within " + seconds + ": the Compute of " + busy_->tool.info.title + " still runs, and a tool runs once at a time";
    return title + " did not end within " + std::string(seconds) + (s_.files_running().empty() ? "" : ": another step still writes files");
}

void SceneTools::grow_now(Draft& d, std::int64_t limit_ns, bool whole) {
    const std::int64_t until = platform::monotonic_ns() + std::max<std::int64_t>(limit_ns, 0);
    const auto left = [&] { return std::max<std::int64_t>(until - platform::monotonic_ns(), 0); };
    for (int i = 0; i < 8 && !d.over && d.stuck.empty() && d.lingers == 0; ++i) {
        if (d.ready && d.reached == d.wanted) { finish(d, true); continue; }
        if (d.run == nullptr) {
            if (busy_ != nullptr && !busy_->over.load(std::memory_order_acquire) && !busy_->ends(left())) return;
            while (!gather(d, whole)) {
                if (whole) { drop(d, "the surface under the points is not loaded"); return; }
                if (left() == 0) return;
                platform::sleep_ns(1'000'000);
            }
            start(d, true);
        }
        if (!d.run->ends(left())) return;
        (void)take(d);
    }
}

// ---- the preview ---------------------------------------------------------------------------------------------------------------

void SceneTools::renderer_leaves(renderer::Renderer& renderer, rhi::Device& device) {
    for (const std::unique_ptr<Draft>& d : drafts_) { for (const Shown& shown : d->shown) if (shown.mesh != 0) left_.push_back(shown.mesh); d->shown.clear(); d->shown_of = 0; }
    held_.clear();
    held_in_ = 0;
    if (left_.empty()) return;
    const auto lock = bindings::lock_services();
    bindings::edit_stage_begin(renderer, device, kOwner);
    for (const std::uint64_t mesh : std::exchange(left_, {})) scripting::api().mesh_destroy(mesh);
    bindings::edit_stage_end();
}

void SceneTools::frame(renderer::Renderer& renderer, rhi::Device& device) {
    if (drafts_.empty() && left_.empty() && held_.empty()) return;
    JAGE_PROFILE_ZONE("editor.scene_tool.preview", "editor");
    SceneView& view = scene_view(s_);
    ecs::World* world = view.shown_world();
    const auto lock = bindings::lock_services();
    // the systems' end gives back everything of the stage, these meshes too
    if (std::exchange(stage_, bindings::edit_stage_releases()) != bindings::edit_stage_releases()) { for (const std::unique_ptr<Draft>& d : drafts_) { d->shown.clear(); d->shown_of = 0; } left_.clear(); }
    // without the project the draws find no material that the scene does not use yet
    if (s_.project() != nullptr && bindings::project_root() != s_.project()->resolved_root()) bindings::bind_project_root(s_.project()->resolved_root());
    if (s_.assets() != nullptr && bindings::bound_assets() != s_.assets()) s_.bind_script_assets();
    bindings::edit_stage_begin(renderer, device, kOwner);
    const JageApi& api = scripting::api();
    for (const std::uint64_t mesh : std::exchange(left_, {})) api.mesh_destroy(mesh);
    std::vector<std::uint64_t> hide;
    for (const std::unique_ptr<Draft>& d : drafts_) {
        if (d->lingers > 0 && !s_.writing_assets() && view.assets_loading() == 0 && --d->lingers == 0) { d->over = true; continue; }
        if (d->result == nullptr || d->over || !here(*d)) continue;
        if (d->shown_of != d->reached) {
            d->shown_of = d->reached;
            std::vector<Shown> next;
            for (std::size_t i = 0; i < d->result->meshes.size(); ++i) {
                const scripting::SceneToolMesh& m = d->result->meshes[i];
                if ((i > 0 && d->result->meshes[i - 1].patch == m.patch) || m.parts.empty()) continue;  // the nearest stage alone
                Shown shown;
                shown.patch = m.patch;
                shown.hash = mesh_hash(m);
                const auto old = std::find_if(d->shown.begin(), d->shown.end(), [&](const Shown& x) { return x.mesh != 0 && x.patch == m.patch && x.hash == shown.hash; });
                if (old != d->shown.end()) { next.push_back(*old); old->mesh = 0; continue; }
                constexpr std::string_view kName = "scene tool preview";
                shown.mesh = api.mesh_create(kName.data(), static_cast<std::uint32_t>(kName.size()));
                const auto n = static_cast<std::uint32_t>(m.positions.size());
                (void)api.mesh_configure(shown.mesh, 1, static_cast<std::uint32_t>(m.parts.size()), nullptr);
                (void)api.mesh_set(shown.mesh, JAGE_MESH_POSITIONS, m.positions.data(), n, 0, 0);
                (void)api.mesh_set(shown.mesh, JAGE_MESH_NORMALS, m.normals.data(), n, 0, 1);
                if (!m.colors.empty()) (void)api.mesh_set(shown.mesh, JAGE_MESH_COLORS, m.colors.data(), n, 0, 1);
                if (!m.uv0.empty()) (void)api.mesh_set(shown.mesh, JAGE_MESH_UV0, m.uv0.data(), n, 0, 1);
                if (!m.uv1.empty()) (void)api.mesh_set(shown.mesh, JAGE_MESH_UV0 + 1, m.uv1.data(), n, 0, 1);
                for (std::size_t k = 0; k < m.parts.size(); ++k) {
                    (void)api.mesh_set(shown.mesh, JAGE_MESH_INDICES, m.parts[k].indices.data(), static_cast<std::uint32_t>(m.parts[k].indices.size()), static_cast<std::uint32_t>(k), 1);
                    const auto rec = s_.assets() != nullptr ? s_.assets()->find_path(m.parts[k].material) : nullptr;
                    shown.materials.push_back(rec != nullptr ? rec->id.value : 0);
                }
                (void)api.mesh_recalculate(shown.mesh, JAGE_MESH_BOUNDS | (m.uv0.empty() ? 0u : JAGE_MESH_TANGENTS_FROM_UV));
                next.push_back(std::move(shown));
            }
            for (const Shown& gone : d->shown) if (gone.mesh != 0) api.mesh_destroy(gone.mesh);
            d->shown = std::move(next);
        }
        // a later stroke on the same object shows it with everything
        const bool superseded = std::any_of(drafts_.begin(), drafts_.end(), [&](const auto& o) { return o->number > d->number && !o->over && o->result != nullptr && (o->after == d->number || (d->id.valid() && o->id == d->id && o->document == d->document)); });
        if (superseded) continue;
        for (const Shown& shown : d->shown)
            for (std::size_t k = 0; k < shown.materials.size(); ++k) {
                if (shown.materials[k] == 0) continue;
                JageDrawParams p{};
                p.mesh = shown.mesh;
                p.material = shown.materials[k];
                p.submesh = static_cast<std::uint32_t>(k);
                p.layers = 1;
                p.shadow_casting_mode = static_cast<std::uint32_t>(renderer::ShadowCastingMode::On);
                api.draw_mesh(&p, d->to_world.m, 1, nullptr);
            }
        // what it replaces waits unseen
        if (const OpenDocument* doc = s_.document(d->document); d->id.valid() && doc != nullptr && d->lingers == 0)
            if (const scene::Entity* e = doc->doc->find(d->id); e != nullptr) {
                std::vector<scene::LocalId> patches;
                for (const scene::LocalId c : e->children) if (const scene::Entity* child = doc->doc->find(c); child != nullptr && patch_name(child->name)) patches.push_back(c);
                const std::vector<std::uint64_t> ids = view.world_entities(patches, &d->document);
                hide.insert(hide.end(), ids.begin(), ids.end());
            }
    }
    bindings::edit_stage_end();
    const std::uint64_t of = world != nullptr && !hide.empty() ? world->id() : 0;
    if (hide != held_ || of != held_in_) {
        renderer.release_entity_group(kHeld);
        for (const std::uint64_t id : hide) renderer.hold_entity_group(of, id, kHeld);
        held_ = std::move(hide);
        held_in_ = of;
    }
    sweep();
}

// ---- the pointer ---------------------------------------------------------------------------------------------------------------

// An object's points as its newest draft has them, else the document.
std::span<const SceneToolPoint> SceneTools::points_now(const Made& m, Mat4& to_world) {
    for (auto d = drafts_.rbegin(); d != drafts_.rend(); ++d) if ((*d)->id == m.id && (*d)->document == made_in_ && !(*d)->over) { to_world = (*d)->to_world; return (*d)->points; }
    to_world = document_matrix(s_, *s_.active()->doc, m.id);
    return points_of(m.recipe);
}

// The points as handles, their ids one above their number; before them the chosen one's radius, id 0.
std::vector<SceneHandle> SceneTools::handles(std::span<const SceneToolPoint> points, const Mat4& to_world) {
    const auto at = [](const Vec3& v) { return core::Vec3d{wide(v.x), wide(v.y), wide(v.z)}; };
    const ui::Color grow = ui::Color::rgba(0.45f, 0.9f, 0.5f, 1), erase = ui::Color::rgba(0.95f, 0.4f, 0.35f, 1), chosen = ui::Color::rgba(1, 0.75f, 0.2f, 1);
    std::vector<SceneHandle> out;
    out.reserve(points.size() + 1);
    if (picked_ < points.size()) {
        const SceneToolPoint& p = points[picked_];
        float right[3], up[3], forward[3];
        camera_axes(s_.camera, right, up, forward);
        const Vec3 here = to_world.transform_point(p.position), side = unit(cross(turn_normal(to_world.inverse(), p.normal), {forward[0], forward[1], forward[2]}), {right[0], right[1], right[2]});
        out.push_back({0, SceneHandle::Kind::Axis, at(add(here, side, p.radius)), at(here), at(side), chosen});
    }
    for (std::size_t i = 0; i < points.size(); ++i) out.push_back({static_cast<std::uint32_t>(i + 1), SceneHandle::Kind::Point, at(to_world.transform_point(points[i].position)), {}, {}, i == picked_ ? chosen : points[i].erase ? erase : grow});
    return out;
}

bool SceneTools::pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height) {
    const Tool* tool = active();
    if (tool == nullptr || s_.active() == nullptr) { release(); return false; }
    Draft* d = stroke_.pressed ? numbered(stroke_.draft) : nullptr;
    if (ev.kind == "leave") { hovers_ = false; return false; }
    if (ev.kind == "cancel") {  // a lost release ends the stroke with what it painted
        release();
        return d != nullptr;
    }
    const auto hover = [&](const Draft* on) {
        SurfaceHit hit;
        const bool hits = surface_at(x, y, width, height, on, own_entities(tool->info.type, on != nullptr ? on->id : scene::LocalId{}), hit);
        const bool was = std::exchange(hovers_, hits);
        if (hits) hover_ = hit;
        return hits || was;
    };
    if (ev.kind == "down") {
        if (ev.button != 1 || ev.alt) return false;
        if (!s_.project_code_open()) { s_.log(core::Severity::Warning, "script", tool->info.title + " does not grow for a caller without project code"); return true; }
        if (const auto refused = refused_.find(tool->info.type); refused != refused_.end()) { s_.log(core::Severity::Warning, "script", tool->info.title + " does not grow: " + refused->second); return true; }
        const Made* m = made(s_.primary());
        if (m != nullptr && m->tool->info.type != tool->info.type) m = nullptr;
        stroke_ = {};
        stroke_.x = x;
        stroke_.y = y;
        stroke_.width = pen_width(ev);
        const bool erase = ev.ctrl || brush.erase || ev.eraser, more = erase || ev.shift;
        SceneHandle grabbed;
        bool grabs = false;
        if (m != nullptr && !more) {
            Mat4 to_world;
            const std::span<const SceneToolPoint> points = points_now(*m, to_world);
            const std::vector<SceneHandle> list = handles(points, to_world);
            if (const int hit = scene_handle_hit(s_, list, width, height, x, y); hit >= 0) { grabbed = list[static_cast<std::size_t>(hit)]; grabs = true; }
        }
        const std::size_t handle = grabbed.id == 0 ? picked_ : grabbed.id - 1;
        // the object the last stroke made may not be in the scene yet
        Draft* fresh = nullptr;
        for (const std::unique_ptr<Draft>& o : drafts_) if (more && !o->over && o->final && !o->id.valid() && o->lingers == 0 && o->tool.info.type == tool->info.type) fresh = o.get();
        if (erase && m == nullptr && fresh == nullptr) { s_.log(core::Severity::Info, "editor", "select what " + tool->info.title + " made before erasing in it"); return true; }
        Draft& next = begin(*tool, grabs || (more && fresh == nullptr) ? m : nullptr);
        if (fresh != nullptr) {
            next.after = fresh->after != 0 ? fresh->after : fresh->number;
            next.points = fresh->points;
            next.settings = fresh->settings;
            next.seed = fresh->seed;
            next.to_world = fresh->to_world;
            next.parent = fresh->parent;
            next.only = fresh->only;
            next.holds = true;
            changed(next, 0);
        }
        stroke_.pressed = true;
        stroke_.draft = next.number;
        stroke_erases_ = erase;
        picked_ = kNone;
        ++revision_;
        if (grabs && handle < next.points.size()) { stroke_.handle = picked_ = handle; stroke_.grabbed = grabbed; return true; }
        (void)hover(&next);
        if (hovers_) dab(next, hover_, stroke_.width);
        return true;
    }
    if (d == nullptr) {
        if (stroke_.pressed) { stroke_ = {}; return ev.kind == "up"; }  // Escape or a rebuild ended it before the release
        hover_erases_ = ev.ctrl || brush.erase || ev.eraser;
        return ev.kind == "move" && hover(nullptr);
    }
    if (ev.kind != "move" && ev.kind != "up") return true;
    ++revision_;
    if (stroke_.handle == kNone) {
        stroke_to(*d, x, y, width, height, ev.kind == "up" ? stroke_.width : pen_width(ev));  // a pen that lifts presses no more
        if (ev.kind == "up") { const bool over = hovers_; release(); hovers_ = over; }
        return true;
    }
    if (x != stroke_.x || y != stroke_.y) {
        SceneToolPoint& p = d->points[stroke_.handle];
        const Mat4 in = d->to_world.inverse();
        if (stroke_.grabbed.kind == SceneHandle::Kind::Axis) {
            SceneHandleDrag drag;
            std::string why;
            if (scene_handle_drag(s_, stroke_.grabbed, width, height, x, y, drag, why)) p.radius = static_cast<float>(std::clamp(drag.value, 0.01, 64.0));
        } else {
            (void)hover(d);
            if (hovers_) { p.position = in.transform_point(hover_.point); p.normal = turn_normal(d->to_world, hover_.normal); }
        }
        stroke_.x = x;
        stroke_.y = y;
        stroke_.moved = true;
        changed(*d, stroke_.handle);
    }
    if (ev.kind == "up") { const bool over = hovers_; release(); hovers_ = over; }
    return true;
}

bool SceneTools::key(platform::Key key) {
    if (key == platform::Key::Escape) {
        if (s_.playing() || !std::string_view(s_.tool).starts_with(kTool)) return false;  // a tool the scripts lost has its strokes still
        for (auto it = drafts_.rbegin(); it != drafts_.rend(); ++it) if (!(*it)->handed && !(*it)->over && (*it)->lingers == 0 && (*it)->painted) { drop(**it); wrong_.clear(); return true; }
        if (picked_ != kNone) { picked_ = kNone; ++revision_; return true; }
        s_.tool = "select";
        s_.touch("tool");
        return true;
    }
    if (active() == nullptr || (key != platform::Key::Delete && key != platform::Key::Backspace) || stroke_.pressed) return false;
    const Made* m = made(s_.primary());
    if (m == nullptr || picked_ >= m->recipe.points.size() || m->recipe.points.size() < 2 || !s_.project_code_open()) return false;
    Draft& d = begin(*m->tool, m);
    if (picked_ < d.points.size()) d.points.erase(d.points.begin() + static_cast<std::ptrdiff_t>(picked_));
    d.final = true;
    changed(d, picked_);
    picked_ = kNone;
    ++revision_;
    return true;
}

std::string SceneTools::status() const {
    for (auto it = drafts_.rbegin(); it != drafts_.rend(); ++it) if (!(*it)->over && !(*it)->stuck.empty()) return (*it)->stuck + "; Escape gives the stroke up";
    if (!wrong_.empty()) return wrong_;
    for (const std::unique_ptr<Draft>& d : drafts_) if (d->handed && d->lingers == 0) return "Writing";
    for (const std::unique_ptr<Draft>& d : drafts_) {
        if (d->handed || d->over || (d->reached == d->wanted && !d->final)) continue;
        return d->lost ? "Waits for the scripts" : d->final && !lands(*d) ? "Waits for " + d->document : std::string("Growing");
    }
    return {};
}

void SceneTools::paint(ui::DrawList& out, const ui::Rect& r) {
    const Tool* tool = active();
    if (tool == nullptr || s_.active() == nullptr) return;
    const auto ring = [&](const Vec3& centre, const Vec3& normal, float radius, const ui::Color& colour) { paint_brush_ring(s_, out, r, centre, normal, radius, colour); };
    const ui::Color grow = ui::Color::rgba(0.45f, 0.9f, 0.5f, 1), erase = ui::Color::rgba(0.95f, 0.4f, 0.35f, 1), chosen = ui::Color::rgba(1, 0.75f, 0.2f, 1);
    if (hovers_) {
        const ui::Color& colour = (stroke_.pressed ? stroke_erases_ : hover_erases_) ? erase : grow;
        ring(hover_.point, hover_.normal, brush.radius, colour);
        ring(hover_.point, hover_.normal, brush.radius * 0.05f, colour);
    }
    const Made* m = made(s_.primary());
    if (m == nullptr || m->tool->info.type != tool->info.type) return;
    Mat4 to_world;
    const std::span<const SceneToolPoint> points = points_now(*m, to_world);
    if (picked_ < points.size()) ring(to_world.transform_point(points[picked_].position), turn_normal(to_world.inverse(), points[picked_].normal), points[picked_].radius, chosen);
    paint_scene_handles(s_, handles(points, to_world), picked_ < points.size() ? static_cast<std::int64_t>(picked_ + 1) : -1, stroke_.handle != kNone ? static_cast<std::int64_t>(stroke_.grabbed.id) : -1, out, r);
}

// ---- without a pointer ---------------------------------------------------------------------------------------------------------

Array scene_tool_points(std::span<const SceneToolPoint> points, const Mat4& to_world) {
    const Mat4 in = to_world.inverse();
    Array out;
    out.reserve(points.size());
    for (const SceneToolPoint& p : points)
        out.push_back(obj({{"position", vec(to_world.transform_point(p.position))}, {"normal", vec(turn_normal(in, p.normal))}, {"radius", Value(wide(p.radius))}, {"density", Value(wide(p.density))}, {"stroke", whole(p.stroke)}, {"erase", Value(p.erase)}}));
    return out;
}

Value SceneTools::made_of(const Draft& d, const LandedEntity& at) {
    std::size_t triangles = 0;
    for (const scripting::SceneToolMesh& mesh : d.result->meshes) if (mesh.level == 0) for (const auto& part : mesh.parts) triangles += part.indices.size() / 3;
    Draft probe;
    probe.document = at.document;
    probe.id = at.id;
    return obj({{"id", Value(at.id.str())}, {"document", Value(at.document)}, {"tool", Value(d.tool.info.type)}, {"path", Value(file_of(probe))}, {"meshes", whole(d.result->meshes.size())}, {"triangles", whole(triangles)}, {"bytes", whole(d.glb.size())}});
}

// The arguments that make the same object again, its ids among them.
Value SceneTools::replay_of(const Draft& d, bool fresh, bool joined) {
    Object o{{"tool", Value(d.tool.info.type)}, {"points", Value(scene_tool_points({d.points.data(), d.points.size()}, d.to_world))}, {"seed", whole(d.seed)}, {"settings", d.settings}};
    if (fresh) {
        char stable[17];
        std::snprintf(stable, sizeof stable, "%016llx", static_cast<unsigned long long>(d.stable));
        o.emplace_back("stable", Value(std::string(stable)));
        if (d.parent.valid()) o.emplace_back("parent", Value(d.parent.str()));
    } else {
        o.emplace_back("id", Value(d.id.str()));
        o.emplace_back("replace", Value(true));
    }
    if (d.asset.valid()) o.emplace_back("asset", Value(d.asset.str()));
    if (joined) o.emplace_back("join", Value(true));
    return Value(std::move(o));
}

bool SceneTools::answered(std::uint64_t number, const Answer& answer, CommandResult& out) {
    if (!answer.over) {
        Draft* const d = numbered(number);
        if (d == nullptr) { out = CommandResult::fail("the stroke was given up: its project was closed"); return true; }
        d->unasked = 0;
        if (d->limit_ns != 0 && !d->handed && d->lingers == 0 && platform::monotonic_ns() - d->began_ns > d->limit_ns) { drop(*d, late(*d)); out = answer.result; return true; }
        const bool ready = d->client && d->after == 0 && d->stuck.empty() && !d->lost && !d->handed && d->ready && d->reached == d->wanted && s_.files_running().empty();
        if (ready && first_of(*d)) finish(*d, true);
    }
    if (answer.over) out = answer.result;
    return answer.over;
}

CommandResult SceneTools::stroke(const Tool& tool, const Request& request) {
    SceneView& view = scene_view(s_);
    std::string error;
    if (!view.available()) return CommandResult::fail("a stroke needs a graphics device");
    if (const auto refused = refused_.find(tool.info.type); refused != refused_.end()) return CommandResult::fail(tool.info.title + " made nothing: " + refused->second);
    const bool beside = s_.frame_loop && !s_.replaying() && (!s_.unattended() || s_.client_beside());
    if (!beside)
        for (int i = 0; i < 240 && (view.stale() || view.assets_loading() != 0); ++i) if (!view.render_now(error)) return CommandResult::fail(error);
    const Made* m = request.id.valid() ? made(request.id) : nullptr;
    if (request.id.valid() && m == nullptr) return CommandResult::fail(request.id.str() + " is no object a scene tool of the project made");
    if (m != nullptr && m->tool->info.type != tool.info.type) return CommandResult::fail(request.id.str() + " was made by " + m->tool->info.title);
    const scene::Document& doc = *s_.active()->doc;
    if (request.parent.valid() && doc.find(request.parent) == nullptr) return CommandResult::fail("parent: no object " + request.parent.str());
    if (m != nullptr && !request.replace && m->recipe.points.size() + request.points.size() > kMaxPoints) return CommandResult::fail("an object holds " + std::to_string(kMaxPoints) + " points: the stroke needs a new one");
    Draft& d = begin(tool, m);
    d.painted = false;
    d.answer = std::make_shared<Answer>();
    d.began_ns = platform::monotonic_ns();
    d.limit_ns = static_cast<std::int64_t>(request.limit_seconds * 1e9);
    d.stable = request.stable;
    d.asset = request.asset;
    if (request.join) d.joins = s_.undo_mark();
    if (request.seed) d.seed = *request.seed;
    if (request.settings.type() == core::json::Type::Object) for (const auto& [k, v] : request.settings.as_object()) d.settings.set(k, v);
    if (request.replace) { d.points.clear(); d.holds = false; }
    std::uint32_t stroke = 0;
    for (const SceneToolPoint& p : d.points) stroke = std::max(stroke, p.stroke + 1);
    if (!request.points.empty() && !request.id.valid()) {
        Vec3 at = request.points.front().position;
        if (d.seed == 0) d.seed = static_cast<std::uint32_t>(core::xxh64(&at, sizeof at) & 0xFFFFFF) + 1;
        Mat4 base = Mat4::identity();
        if (request.parent.valid()) {
            d.parent = request.parent;
            d.only = view.world_entities(std::span(&d.parent, 1));
            base = document_matrix(s_, doc, d.parent);
            at = base.inverse().transform_point(at);
        }
        d.to_world = base * Mat4::translation(at.x, at.y, at.z);
    }
    const Mat4 in = d.to_world.inverse();
    for (SceneToolPoint p : request.points) {
        const Vec3 n = p.normal;
        p.position = in.transform_point(p.position);
        p.normal = length(n) > 0 ? turn_normal(d.to_world, n) : Vec3{0, 0, 0};
        p.stroke += stroke;
        d.points.push_back(p);
    }
    if (d.points.empty()) { drop(d); sweep(); return CommandResult::fail("a stroke needs points"); }
    changed(d, 0);
    d.final = true;
    wrong_.clear();
    ++revision_;
    const std::shared_ptr<Answer> answer = d.answer;
    if (beside) {
        d.client = s_.client_beside();
        CommandResult r = CommandResult::success(obj({{"growing", Value(true)}}));
        r.later = [answer, number = d.number](Session& to, CommandResult& out) { return scene_tools(to).answered(number, *answer, out); };
        return r;
    }
    d.logs = false;
    grow_now(d, d.limit_ns, true);
    if (!d.over) {
        const bool runs = d.run != nullptr;
        drop(d, late(d));
        if (runs) end_run();
    }
    sweep();
    return answer->result;
}

SceneTools& scene_tools(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state("editor.scene_tools");
    if (st == nullptr) st = std::make_unique<SceneTools>(s);
    return static_cast<SceneTools&>(*st);
}
SceneTools* find_scene_tools(Session& s) { return static_cast<SceneTools*>(s.command_state("editor.scene_tools").get()); }

namespace {
void tick_scene_tools(Session& s) { if (find_scene_tools(s) != nullptr || (!s.edit_schemas().empty() && !s.playing())) scene_tools(s).tick(); }
void close_scene_tools(Session& s) { if (SceneTools* tools = find_scene_tools(s)) tools->project_leaves(); }
// a step taken back or made again brings its meshes along
void edited_scene_tools(Session& s, std::string_view command, const Session::EditMark& began) { if (command != "edit.undo" && command != "edit.redo" && !s.edit_schemas().empty() && !s.playing()) scene_tools(s).edited(began); }
JAGE_EDITOR_SESSION_HOOK(.name = "scene tools", .tick = &tick_scene_tools, .project_closing = &close_scene_tools, .after_edit = &edited_scene_tools);
}  // namespace

}  // namespace jage::editor
