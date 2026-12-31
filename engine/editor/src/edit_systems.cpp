// The game's presentation systems in the Scene view while editing: checked on a job, set up per world, run once a drawn frame.
#include "jage/editor/edit_systems.hpp"

#include <algorithm>
#include <atomic>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scripting/bindings.hpp"

namespace jage::editor {
using core::json::Object;
using core::json::Value;
namespace bindings = scripting::bindings;

namespace {
EditSystemsRun* g_run = nullptr;  // the one whose systems stand on a world

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
}  // namespace

struct EditSystemsRun::Check {
    std::vector<std::string> assemblies;
    std::vector<std::uint8_t> marked;
    std::string refused;
    jobs::Counter done;
    std::atomic<bool> ready{false};
    bool taken = false;
};

struct EditSystemsRun::MeshRead {
    std::vector<physics::ColliderMesh> meshes;
    std::string document;
    jobs::Counter done;
    std::atomic<bool> ready{false};
};

EditSystemsRun::EditSystemsRun(Session& session) : s_(session) {
    static const bool hooked = [] {
        ecs::on_world_destroy([](ecs::World& w) { if (g_run != nullptr && g_run->world_ == w.id()) { g_run->values_.forget(); g_run->stop(); } });
        scripting::set_edit_physics([](ecs::World& w) { if (g_run != nullptr && g_run->world_ == w.id()) g_run->physics_asked(w); });
        return true;
    }();
    (void)hooked;
}

EditSystemsRun::~EditSystemsRun() {
    stop();
    if (check_ != nullptr) jobs::wait(check_->done);
    if (meshes_ != nullptr) jobs::wait(meshes_->done);
}

// The world's first query: bodies for the colliders where the user placed them.
void EditSystemsRun::physics_asked(ecs::World& world) {
    if (asks_physics_) return;
    asks_physics_ = true;
    while_edited(world, [&] { sync_physics(world); });
}

void EditSystemsRun::while_edited(ecs::World& world, const std::function<void()>& read) {
    const bool shown = values_.shown();
    if (shown && values_.hide(world)) (void)transforms_.update(world);
    read();
    if (shown && values_.show(world)) (void)transforms_.update(world);
}

void EditSystemsRun::sync_physics(ecs::World& world) {
    if (synced_ == colliders_) return;
    JAGE_PROFILE_ZONE("editor.systems.physics", "editor");
    read_meshes();
    physics::sync(world);
    synced_ = colliders_;
}

void EditSystemsRun::read_meshes() {
    if (document_ == nullptr || s_.assets() == nullptr || meshes_ != nullptr) return;
    std::vector<physics::ColliderMesh> list = physics::collider_meshes_to_read(*s_.assets(), *document_, bound_);
    if (list.empty()) return;
    meshes_ = std::make_shared<MeshRead>();
    meshes_->meshes = std::move(list);
    meshes_->document = std::string(document_->name());
    jobs::JobDesc d;
    d.name = "editor.systems.meshes";
    d.subsystem = "editor";
    d.background = true;
    d.signal = &meshes_->done;
    d.fn = [m = meshes_, root = s_.project()->resolved_root()] {
        JAGE_PROFILE_ZONE("editor.systems.meshes", "editor");
        const core::Work work("Reading collider meshes for the Scene view");  // its end wakes a waiting editor
        assets::Database db(root);
        if (db.open()) physics::read_collider_meshes(db, m->document, m->meshes);
        m->ready.store(true, std::memory_order_release);
    };
    jobs::run(std::move(d));
}

void EditSystemsRun::restart() {
    stop();
    failed_.clear();
    refused_ = check_ != nullptr && check_->taken ? check_->refused : std::string();  // a setup that failed tries again, code that may not run does not
    ++revision_;
}

void EditSystemsRun::changed() {
    restart();
    if (check_ != nullptr) jobs::wait(check_->done);
    check_.reset();
    names_.clear();
    refused_.clear();
}

void EditSystemsRun::world_leaves(const ecs::World& world) {
    if (systems_.world() == &world) stop();
}

void EditSystemsRun::stop() {
    if (drawing_ != nullptr) after_draw();
    if (g_run == this) g_run = nullptr;
    world_ = 0;
    asks_physics_ = false;
    if (ecs::World* w = systems_.world(); w != nullptr && values_.restore(*w)) (void)transforms_.update(*w);
    values_.forget();
    if (!systems_.running() && renderer_ == nullptr) return;
    const auto lock = bindings::lock_services();
    if (renderer_ != nullptr) bindings::edit_stage_begin(*renderer_, renderer_->device(), 0);
    systems_.stop();
    if (renderer_ != nullptr) { bindings::edit_stage_end(); bindings::edit_stage_release(); }
    renderer_ = nullptr;
    cpu_ms_ = 0;
    ++revision_;
}

// Reads on a job what the setup can reach; the frame that finds it done sets the systems up.
void EditSystemsRun::check() {
    if (check_ != nullptr) return;
    check_ = std::make_shared<Check>();
    check_->assemblies = s_.edit_schema_assemblies();
    check_->marked.assign(check_->assemblies.size(), 0);
    jobs::JobDesc d;
    d.name = "editor.systems.check";
    d.subsystem = "editor";
    d.background = true;
    d.signal = &check_->done;
    d.fn = [c = check_] {
        JAGE_PROFILE_ZONE("editor.systems.check", "editor");
        const core::Work work("Reading the scripts' Edit Mode systems");  // its end wakes a waiting editor
        for (std::size_t i = 0; i < c->assemblies.size(); ++i) {
            bool marked = false;
            std::string reason;
            const bool ok = scripting::check_edit_setup(c->assemblies[i], marked, reason);
            c->marked[i] = marked ? 1 : 0;
            if (!ok && c->refused.empty()) c->refused = reason;
        }
        c->ready.store(true, std::memory_order_release);
    };
    jobs::run(std::move(d));
}

void EditSystemsRun::wait_checked() {
    s_.wait_script_types();
    if (s_.playing() || !s_.edit_systems_on || s_.edit_schema_assemblies().empty()) return;
    check();
    jobs::wait(check_->done);
}

void EditSystemsRun::fail(const scripting::EditSystem& system) {
    failed_.emplace_back(system.name, system.reason);
    s_.log(core::Severity::Error, "script", system.name + " is off in the Scene view: " + system.reason);
    s_.touch("tool");
}

bool EditSystemsRun::set_up(ecs::World& world) {
    const std::vector<std::string> assemblies = s_.edit_schema_assemblies();
    for (std::size_t i = 0; i < check_->marked.size() && i < s_.edit_schemas().size(); ++i) {
        if (check_->marked[i] == 0) continue;
        std::string error;
        if (!systems_.start(s_.edit_schemas()[i], world, error)) {
            refused_ = error;
            s_.log(core::Severity::Error, "script", "the Edit Mode setup does not run: " + error);
            return false;
        }
        break;
    }
    if (!systems_.running()) return false;
    (void)values_.show(world);  // what an OnCreate writes is held as an update's is
    names_.clear();
    bool all = true;
    for (scripting::EditSystem& sys : systems_.systems()) {
        names_.push_back(sys.name);
        const bool failed = std::any_of(failed_.begin(), failed_.end(), [&](const auto& f) { return f.first == sys.name; });
        if (sys.failed && !failed) fail(sys);
        if (failed || std::find(s_.edit_systems_off.begin(), s_.edit_systems_off.end(), sys.name) != s_.edit_systems_off.end()) sys.on = false;
    }
    std::uint32_t owner = 0;
    for (scripting::EditSystem& sys : systems_.systems()) {
        ++owner;
        if (!sys.on) continue;
        bindings::edit_stage_begin(*renderer_, renderer_->device(), owner);
        if (!systems_.create(sys, values_)) { fail(sys); all = false; }
    }
    return all;
}

void EditSystemsRun::before_draw(ecs::World& world, renderer::Renderer& renderer, rhi::Device& device, const scripting::EditFrame& frame, const scene::Document* document) {
    if (s_.playing() || !s_.edit_systems_on || s_.edit_schemas().empty()) { if (world_ != 0) stop(); return; }
    if (!s_.project_code_open()) return;  // this frame is for a caller without project code
    check();
    if (!check_->ready.load(std::memory_order_acquire) || s_.game_code_leaves()) return;
    if (!check_->taken) {
        check_->taken = true;
        if (!check_->refused.empty()) {
            refused_ = check_->refused;
            s_.log(core::Severity::Error, "script", "Edit Mode does not run the project's systems: " + refused_);
        }
    }
    if (!refused_.empty() || std::find(check_->marked.begin(), check_->marked.end(), 1) == check_->marked.end()) return;
    JAGE_PROFILE_ZONE("editor.systems", "editor");
    const auto lock = bindings::lock_services();
    if (world_ != 0 && (world_ != world.id() || renderer_ != &renderer)) stop();
    if (s_.project() != nullptr && bindings::project_root() != s_.project()->resolved_root()) bindings::bind_project_root(s_.project()->resolved_root());
    if (s_.assets() != nullptr && bindings::bound_assets() != s_.assets()) s_.bind_script_assets();
    if (meshes_ != nullptr && meshes_->ready.load(std::memory_order_acquire)) {
        std::vector<std::string> issues;
        (void)physics::bind_collider_meshes(meshes_->meshes, bound_, issues);
        for (const std::string& i : issues) s_.log(core::Severity::Warning, "viewport", i);
        meshes_.reset();
        ++colliders_;
    }
    if (ground_seen_ != frame.colliders || colliders_ == 0) { ground_seen_ = frame.colliders; ++colliders_; }
    if (settle_ > 0) --settle_;
    const bool changed = world_ == 0 || std::exchange(changes_, frame.changes) != frame.changes;
    document_ = document;
    const std::int64_t start = platform::monotonic_ns();
    // a system that fails takes the set with it: the others start again without it, so none holds what it made
    for (std::size_t tries = 0; tries < 256; ++tries) {
        world.advance_tick();  // what an OnCreate writes is newer than the last frame as well
        if (world_ == 0) {
            renderer_ = &renderer;
            world_ = world.id();
            g_run = this;
            synced_ = 0;
            bindings::edit_stage_begin(renderer, device, 0);
            const bool made = set_up(world);
            bindings::edit_stage_end();
            if (!systems_.running()) {
                if (refused_.empty()) refused_ = "the setup adds no system";
                stop();
                break;
            }
            if (!made) { stop(); continue; }
        }
        if (asks_physics_) sync_physics(world);
        if (values_.show(world)) (void)transforms_.update(world);
        bindings::edit_stage_begin(renderer, device, 0);
        bindings::edit_stage_globals();
        scripting::EditFrame f = frame;
        f.frame = ++frame_;
        f.colliders = colliders_;
        bool ok = true;
        std::uint32_t owner = 0;
        for (scripting::EditSystem& sys : systems_.systems()) {
            bindings::edit_stage_begin(renderer, device, ++owner);
            if (!systems_.update(sys, f, values_)) { fail(sys); ok = false; break; }
        }
        bindings::edit_stage_end();
        if (ok) { drawing_ = &world; if (changed) settle_ = systems_.settle_frames(); break; }
        renderer.clear_draws();
        stop();
    }
    document_ = nullptr;
    if (world_ != 0) cpu_ms_ = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
}

bool EditSystemsRun::reads_components() const {
    if (s_.playing() || !s_.edit_systems_on || !refused_.empty() || check_ == nullptr || !check_->ready.load(std::memory_order_acquire) || !check_->refused.empty()) return false;
    if (std::find(check_->marked.begin(), check_->marked.end(), 1) == check_->marked.end()) return false;
    return names_.empty() || std::any_of(names_.begin(), names_.end(), [&](const std::string& n) {
        return std::find(s_.edit_systems_off.begin(), s_.edit_systems_off.end(), n) == s_.edit_systems_off.end() && std::none_of(failed_.begin(), failed_.end(), [&](const auto& f) { return f.first == n; });
    });
}

bool EditSystemsRun::due() const {
    if (s_.playing() || !s_.edit_systems_on || s_.edit_schemas().empty() || !s_.project_code_open()) return false;
    if (check_ == nullptr) return true;
    if (!check_->ready.load(std::memory_order_acquire) || s_.game_code_leaves()) return false;  // the job's end wakes the window
    if (!check_->taken) return true;
    if (!refused_.empty() || !systems_.running()) return false;  // no frame takes anything more
    return settle_ > 0 || (meshes_ != nullptr && meshes_->ready.load(std::memory_order_acquire));
}

bool EditSystemsRun::comes() const {
    if (s_.playing() || !s_.edit_systems_on || !refused_.empty() || s_.edit_schemas().empty() || !s_.project_code_open()) return false;
    if (check_ == nullptr || !check_->ready.load(std::memory_order_acquire)) return true;
    return !systems_.running() && std::find(check_->marked.begin(), check_->marked.end(), 1) != check_->marked.end();
}

void EditSystemsRun::after_draw() {
    ecs::World* world = std::exchange(drawing_, nullptr);
    if (world == nullptr) return;
    world->advance_tick();
    if (values_.hide(*world)) (void)transforms_.update(*world);
}

std::string EditSystemsRun::state() const {
    constexpr const char* kLeaves = "waiting until the last game's code is unloaded";
    if (!s_.edit_systems_on) return "off";
    if (!refused_.empty()) return refused_;
    if (s_.edit_schemas().empty()) return s_.game_code_leaves() && s_.script_types_loading() ? kLeaves : "none";
    if (check_ == nullptr || !check_->ready.load(std::memory_order_acquire)) return "checking";
    if (std::find(check_->marked.begin(), check_->marked.end(), 1) == check_->marked.end()) return "none";
    return systems_.running() ? "running" : s_.game_code_leaves() ? kLeaves : "waiting for a frame";
}

bool EditSystemsRun::has(std::string_view name) const { return std::find(names_.begin(), names_.end(), name) != names_.end(); }

std::vector<EditSystemsRun::Row> EditSystemsRun::rows() const {
    std::vector<Row> out;
    const std::span<const scripting::EditSystem> live = const_cast<scripting::EditSystems&>(systems_).systems();
    for (std::size_t i = 0; i < names_.size(); ++i) {
        Row r;
        r.name = names_[i];
        r.on = std::find(s_.edit_systems_off.begin(), s_.edit_systems_off.end(), r.name) == s_.edit_systems_off.end();
        for (const auto& [name, reason] : failed_) if (name == r.name) r.reason = reason;
        r.state = !s_.edit_systems_on || !r.on ? "off" : !r.reason.empty() ? "failed" : systems_.running() ? "running" : "waiting";
        if (r.state == "running" && i < live.size()) {
            r.cpu_ms = live[i].cpu_ms;
            const auto lock = bindings::lock_services();
            r.objects = bindings::edit_stage_objects(static_cast<std::uint32_t>(i + 1));
        }
        out.push_back(std::move(r));
    }
    return out;
}

namespace {

CommandResult report(Session& s) {
    const EditSystemsRun& run = edit_systems(s);
    core::json::Array rows;
    for (const EditSystemsRun::Row& r : run.rows())
        rows.push_back(obj({{"name", Value(r.name)}, {"on", Value(r.on)}, {"state", Value(r.state)}, {"reason", Value(r.reason)}, {"cpu_ms", Value(r.cpu_ms)}, {"objects", Value(static_cast<std::int64_t>(r.objects))}}));
    return CommandResult::success(obj({{"on", Value(s.edit_systems_on)}, {"state", Value(run.state())}, {"cpu_ms", Value(run.cpu_ms())}, {"systems", Value(std::move(rows))}}));
}

constexpr std::string_view kRunsSystems = "switches on systems of the game, which are project code";

// At once: a system that holds the editor is still off at the next start.
void keep_choice(Session& s) {
    s.touch("tool");
    std::string error;
    if (s.has_project() && !s.save_preferences(error)) s.log(core::Severity::Warning, "editor", error);
}

CommandResult view_systems(Session& s, const CommandArgs& a) {
    if (const Value* on = a.get("on")) {
        if (on->type() != core::json::Type::Bool) return CommandResult::fail("on is true or false");
        if (std::string why = on->as_bool() ? mcp_code_refusal("view.systems", kRunsSystems) : std::string(); !why.empty()) return CommandResult::refusal(std::move(why));
        if (s.edit_systems_on != on->as_bool()) {
            s.edit_systems_on = on->as_bool();
            edit_systems(s).restart();
            keep_choice(s);
        }
    }
    return report(s);
}

CommandResult view_system(Session& s, const CommandArgs& a) {
    const std::string name = a.str("name");
    if (name.empty() || !edit_systems(s).has(name)) return CommandResult::fail("no system " + name + " in the Scene view; view.systems lists them");
    const auto at = std::find(s.edit_systems_off.begin(), s.edit_systems_off.end(), name);
    const Value* given = a.get("on");
    if (given != nullptr && given->type() != core::json::Type::Bool) return CommandResult::fail("on is true or false");
    const bool on = given != nullptr ? given->as_bool() : at != s.edit_systems_off.end();
    if (std::string why = on ? mcp_code_refusal("view.system", kRunsSystems) : std::string(); !why.empty()) return CommandResult::refusal(std::move(why));
    if (on && at != s.edit_systems_off.end()) s.edit_systems_off.erase(at);
    else if (!on && at == s.edit_systems_off.end()) s.edit_systems_off.push_back(name);
    edit_systems(s).restart();
    keep_choice(s);
    return report(s);
}

constexpr CommandParam kSystems[] = {{"on", "bool", "true runs the project's Edit Mode systems, false none of them; without it the list alone", false}};
constexpr CommandParam kSystem[] = {{"name", "string", "the system's name in view.systems", true}, {"on", "bool", "true or false; without it the other of the two, and a failed system tries again with true", false}};

JAGE_EDITOR_COMMAND("view.systems", "Systems in Scene View", "View", "", "lists the game's systems that run in the Scene view while editing, each with its state, its time in the last frame and its objects; on switches all of them", kSystems, &view_systems, true, false, false, None);
JAGE_EDITOR_COMMAND("view.system", "Scene View System On or Off", "View", "", "switches one of the game's systems in the Scene view on or off, kept for the project", kSystem, &view_system, true, false, false, None);

}  // namespace
}  // namespace jage::editor
