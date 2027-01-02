// The libraries' tools in the Scene view and their commands tool.drag and viewport.surface (manual 14, "Tools of a library").
#include "view_tools.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::editor {

namespace bindings = scripting::bindings;

constinit core::Registry<ViewTool> view_tool_registry{"Scene view tools", "editor", [](const ViewTool& t) noexcept { return t.id; }};

namespace {
constexpr std::string_view kTool = "library:";  // Session::tool of a chosen one: this and its id
constexpr std::uint32_t kOwner = 0x7F000002u;   // the edit stage's objects of the tools
constexpr float kReach = 100000;

ToolInput input_of(const ui::PointerEventRef& ev, float x, float y) {
    ToolInput in;
    in.x = x;
    in.y = y;
    in.pen = ev.pointer_type == ui::PointerType::Pen;
    in.pressure = ev.pointer_type == ui::PointerType::Mouse ? 1 : ev.pressure;
    in.tilt_x = ev.tilt_x;
    in.tilt_y = ev.tilt_y;
    in.turn = ev.turn;
    in.eraser = ev.eraser;
    in.barrel = ev.barrel;
    in.upper = ev.upper;
    in.shift = ev.shift;
    in.toggle = ev.ctrl;
    return in;
}

std::uint64_t material_named(Session& s, std::string_view name) {
    if (s.assets() == nullptr || name.empty()) return 0;
    if (const auto record = s.assets()->find_path(name); record != nullptr) return record->id.value;
    return name.size() == 16 ? assets::AssetId::parse(name).value : 0;
}

void build_trees(const ToolMesh& mesh, std::vector<TriangleTree>& trees) {
    trees.clear();
    for (const ToolMesh::Part& part : mesh.parts) {
        TriangleTree& tree = trees.emplace_back();
        tree.part = static_cast<std::uint32_t>(trees.size() - 1);
        for (std::size_t i = 0; i + 2 < part.indices.size(); i += 3) {
            Corners t{};
            bool whole = true;
            for (std::size_t k = 0; k < 3; ++k) {
                const std::uint32_t v = part.indices[i + k];
                whole = whole && v < mesh.positions.size();
                if (whole) t[k] = {mesh.positions[v].x, mesh.positions[v].y, mesh.positions[v].z};
            }
            if (whole) tree.add(t); else if (!mesh.positions.empty()) tree.nothing({mesh.positions[0].x, mesh.positions[0].y, mesh.positions[0].z});
        }
        tree.build();
    }
}
}  // namespace

const ViewTool* ViewTools::find(std::string_view name) {
    for (const ViewTool& t : view_tool_registry.all()) if (t.id == name) return &t;
    for (const ViewTool& t : view_tool_registry.all()) if (t.title == name) return &t;
    return nullptr;
}

const ViewTool* ViewTools::active() const {
    if (s_.playing() || !std::string_view(s_.tool).starts_with(kTool)) return nullptr;
    return find(std::string_view(s_.tool).substr(kTool.size()));
}

void ViewTools::choose(const ViewTool& tool) {
    finish();
    s_.tool = std::string(kTool) + std::string(tool.id);
    hot_ = -1;
    ++revision_;
    s_.touch("tool");
}

void ViewTools::look(const ViewTool& tool) {
    Shown& shown = shown_[tool.id];
    shown.picture = {};
    if (tool.show != nullptr) tool.show(s_, active() == &tool, shown.picture);
    for (auto& [id, live] : shown.meshes) live.seen = false;
    for (const ToolMesh& m : shown.picture.meshes) {
        Live& live = shown.meshes[m.id];
        live.seen = true;
        if (live.revision != m.revision) { live.revision = m.revision; live.drawn = live.treed = false; }
    }
    std::erase_if(shown.meshes, [&](auto& entry) {
        if (!entry.second.seen && entry.second.mesh != 0) left_.push_back(entry.second.mesh);
        return !entry.second.seen;
    });
}

bool ViewTools::surface(const ViewTool* tool, const Camera& camera, float width, float height, ToolInput& input, bool wait, bool pose_now) {
    input.hits = false;
    input.surface = {};
    input.place = {};
    input.mesh = 0;
    float eye[3], dir[3];
    view_ray(camera, width, height, input.x, input.y, eye, dir);
    const schema::Vec3 origin{eye[0], eye[1], eye[2]}, direction{dir[0], dir[1], dir[2]};
    input.hits = surface_ray(s_, origin, direction, kReach, {}, input.surface, wait, false, nullptr, pose_now);
    const bool around = input.surface.around;
    double best = input.hits ? static_cast<double>(input.surface.distance) : static_cast<double>(kReach);
    if (const auto it = tool != nullptr ? shown_.find(tool->id) : shown_.end(); it != shown_.end()) {
        for (const ToolMesh& m : it->second.picture.meshes) {
            if (!m.held) continue;
            Live& live = it->second.meshes[m.id];
            if (!std::exchange(live.treed, true)) build_trees(m, live.trees);
            const scene::Mat4 into = m.to_world.inverse();
            const schema::Vec3 o = into.transform_point(origin);
            const schema::Vec4 d = into.transform({direction.x, direction.y, direction.z, 0});
            const D3 from{static_cast<double>(o.x), static_cast<double>(o.y), static_cast<double>(o.z)}, along{static_cast<double>(d.x), static_cast<double>(d.y), static_cast<double>(d.z)};
            Met met;
            bool meets = false;
            for (const TriangleTree& tree : live.trees) meets = tree.hit(from, along, best, met) || meets;
            if (!meets) continue;
            input.hits = true;
            input.mesh = m.id;
            SurfaceHit& hit = input.surface;
            hit = {};
            hit.distance = static_cast<float>(best);
            hit.point = {origin.x + direction.x * hit.distance, origin.y + direction.y * hit.distance, origin.z + direction.z * hit.distance};
            hit.part = met.part;
            hit.triangle = met.source;
            hit.weights = {static_cast<float>(1 - met.u - met.v), static_cast<float>(met.u), static_cast<float>(met.v)};
            MeshPlace& place = input.place;
            place = {};
            place.part = hit.part;
            place.triangle = hit.triangle;
            place.weights = hit.weights;
            const std::span<const std::uint32_t> indices = m.parts[met.part].indices.subspan(met.source * std::size_t{3}, 3);
            for (std::size_t k = 0; k < 3; ++k) {
                const schema::Vec3& p = m.positions[indices[k]];
                place.rest.x += p.x * hit.weights[k]; place.rest.y += p.y * hit.weights[k]; place.rest.z += p.z * hit.weights[k];
                if (indices[k] < m.uv.size()) for (std::size_t c = 0; c < 2; ++c) place.uv[c] += m.uv[indices[k]][c] * hit.weights[k];
            }
            const double length = std::sqrt(dot(met.normal, met.normal));
            if (length > 0) place.rest_normal = {static_cast<float>(met.normal.x / length), static_cast<float>(met.normal.y / length), static_cast<float>(met.normal.z / length)};
            const schema::Vec4 up = into.transposed().transform({place.rest_normal.x, place.rest_normal.y, place.rest_normal.z, 0});
            const schema::Vec3 normal = scene::normalize({up.x, up.y, up.z});
            const bool away = scene::dot(normal, direction) > 0;
            hit.normal = away ? schema::Vec3{-normal.x, -normal.y, -normal.z} : normal;
        }
    }
    // what stands nearest is not known before the mesh around the eye is read
    if (around) { input.hits = false; return false; }
    if (!input.hits || input.mesh != 0) return true;
    if (input.surface.pending) { input.hits = false; return false; }
    if (input.surface.entity == 0) return true;
    input.place.pending = false;
    if (!mesh_place(s_, input.surface, input.place, wait) && input.place.pending) { input.hits = false; return false; }
    return true;
}

ViewTools::Asked ViewTools::press(Event& at, bool wait) {
    const ViewTool& tool = *at.tool;
    width_ = at.width;
    height_ = at.height;
    ToolPress to;
    to.input = at.input;
    if (!std::exchange(at.asked, true)) {
        look(tool);
        const std::vector<SceneHandle>& handles = shown_[tool.id].picture.handles;
        const int handle = scene_handle_hit(s_, handles, width_, height_, at.input.x, at.input.y);
        to.on_handle = handle >= 0;
        if (to.on_handle) { grabbed_ = handles[static_cast<std::size_t>(handle)]; to.handle = grabbed_.id; }
    }
    if (!to.on_handle && !surface(&tool, at.camera, width_, height_, to.input, wait, true)) return Asked::Waits;
    Session::EditMark began = s_.edit_mark();
    button_ = to.input.button;
    if (tool.press == nullptr || !tool.press(s_, to)) { button_ = ToolButton::None; return Asked::Refused; }
    pressed_ = &tool;
    grabs_ = to.on_handle;
    began_ = std::move(began);
    ++revision_;
    return Asked::Taken;
}

ViewTools::Asked ViewTools::deliver(bool wait) {
    if (events_.empty()) return Asked::Taken;
    if (std::exchange(delivering_, true)) return Asked::Waits;  // a tool's own call came back here: the outer one goes on
    JAGE_PROFILE_ZONE("editor.view_tool.drag", "editor");
    Asked last = Asked::Taken;
    std::vector<ToolInput> now;
    std::vector<SceneHandleDrag> handles;
    const auto give = [&] {
        if (now.empty()) return;
        if (pressed_ != nullptr && pressed_->drag != nullptr) pressed_->drag(s_, {now, handles});
        now.clear();
        handles.clear();
        ++revision_;
    };
    while (!events_.empty()) {
        Event e = std::move(events_.front());
        events_.pop_front();
        if (e.kind == Event::Kind::Press) {
            last = press(e, wait);
            if (last == Asked::Waits) { events_.push_front(std::move(e)); break; }
            if (last == Asked::Taken) continue;
            while (!events_.empty() && events_.front().kind != Event::Kind::Press) events_.pop_front();
            if (events_.empty()) held_ = nullptr;
        } else if (e.kind == Event::Kind::Release) {
            give();
            end();
        } else if (grabs_) {
            SceneHandleDrag at;
            std::string error;
            // where the view gives no answer the handle stays at its last place
            if (!scene_handle_drag(s_, grabbed_, width_, height_, e.input.x, e.input.y, at, error)) continue;
            handles.push_back(at);
            now.push_back(e.input);
        } else {
            if (!surface(pressed_, e.camera, width_, height_, e.input, wait, true)) { events_.push_front(std::move(e)); last = Asked::Waits; break; }
            now.push_back(e.input);
        }
    }
    give();
    delivering_ = false;
    return last;
}

// The steps since `began`, those that wrote files as well: an Escape leaves those alone, a count of a drag's steps does not.
std::size_t steps_made(Session& s, const Session::EditMark& began) {
    return began.playing || began.places.empty() ? s.steps_since(began) : s.steps_after(began.places.front().step, false);
}

void ViewTools::finish() {
    if (std::exchange(held_, nullptr) != nullptr) events_.push_back({.kind = Event::Kind::Release});
    (void)deliver(true);
}

void ViewTools::end() {
    const ViewTool* const tool = std::exchange(pressed_, nullptr);
    grabs_ = false;
    if (tool == nullptr) return;
    const Session::EditMark began = std::exchange(began_, {});
    if (tool->release != nullptr) tool->release(s_);
    button_ = ToolButton::None;
    if (steps_made(s_, began) > 1) s_.join_own(began);
    ++revision_;
}

void ViewTools::drop() {
    if (std::exchange(held_, nullptr) == nullptr) return;
    ++revision_;
    // a press that still waits changed nothing yet
    if (const auto press = std::find_if(events_.rbegin(), events_.rend(), [](const Event& e) { return e.kind == Event::Kind::Press; }); press != events_.rend()) {
        events_.erase(press.base() - 1, events_.end());
        return;
    }
    events_.clear();
    const ViewTool* const tool = std::exchange(pressed_, nullptr);
    grabs_ = false;
    if (tool == nullptr) return;
    const Session::EditMark began = std::exchange(began_, {});
    if (tool->cancel != nullptr) tool->cancel(s_);
    button_ = ToolButton::None;
    s_.take_back(began);
}

void ViewTools::settle() {
    const ViewTool* const tool = active();
    if (held_ != nullptr && held_ != tool) drop();
    if (over_ != tool) off();
    // the next edit must not join the stroke's undo step, so this waits for its meshes
    if (!events_.empty() && (pressed_ != nullptr ? pressed_ : events_.front().tool) != tool) finish();
}

void ViewTools::stop() {
    off();
    drop();
    finish();
}

void ViewTools::off() {
    const ViewTool* const tool = std::exchange(over_, nullptr);
    asks_ = false;
    if (std::exchange(told_once_, false)) tool->hover(s_, nullptr);
}

void ViewTools::hover() {
    asks_ = false;
    if (over_ == nullptr || over_->hover == nullptr || held_ != nullptr || pressed_ != nullptr || !events_.empty() || s_.playing() || s_.active() == nullptr) return;
    if (over_at_.x < 0 || over_at_.y < 0 || over_at_.x >= over_width_ || over_at_.y >= over_height_) { off(); return; }  // a drag ended outside
    ToolInput now = over_at_;
    if (!surface(over_, s_.camera, over_width_, over_height_, now, false, false)) { asks_ = true; return; }
    const schema::Vec3 &a = now.surface.point, &b = told_.surface.point;
    const bool same = now.x == told_.x && now.y == told_.y && now.pressure == told_.pressure && now.tilt_x == told_.tilt_x && now.tilt_y == told_.tilt_y && now.turn == told_.turn && now.eraser == told_.eraser && now.shift == told_.shift &&
                      now.toggle == told_.toggle && now.hits == told_.hits && now.mesh == told_.mesh && now.surface.entity == told_.surface.entity && a.x == b.x && a.y == b.y && a.z == b.z;
    if (std::exchange(told_once_, true) && same) return;
    told_ = now;
    over_->hover(s_, &told_);
}

bool ViewTools::takes_right(const ui::PointerEventRef& press) const {
    const ViewTool* const tool = press.kind == "down" && press.button == 2 && (press.shift || press.ctrl) && !press.alt ? active() : nullptr;
    return tool != nullptr && tool->right_button;
}

bool ViewTools::pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height) {
    settle();
    const ViewTool* const tool = active();
    if (tool == nullptr || s_.active() == nullptr) return false;
    if (ev.kind == "leave") { off(); if (std::exchange(hot_, -1) != -1) ++revision_; return false; }
    if (ev.kind == "cancel") {  // a lost release keeps what the drag did
        if (std::exchange(held_, nullptr) == nullptr) return false;
        events_.push_back({.kind = Event::Kind::Release});
        return true;
    }
    ToolInput in = input_of(ev, x, y);
    over_ = tool;
    over_at_ = in;
    over_width_ = width;
    over_height_ = height;
    if (ev.kind == "down") {
        const ToolButton pressed = ev.button == 1 && !ev.alt ? ToolButton::Left : takes_right(ev) ? ToolButton::Right : ToolButton::None;
        if (pressed == ToolButton::None || (held_ != nullptr && pressed != hand_)) return held_ != nullptr;  // one drag at a time
        in.button = hand_ = pressed;
        if (held_ != nullptr) events_.push_back({.kind = Event::Kind::Release});
        events_.push_back({.kind = Event::Kind::Press, .input = in, .camera = s_.camera, .tool = tool, .width = width, .height = height});
        held_ = tool;
        last_ = in;
        if (deliver(false) == Asked::Refused) return false;
        s_.set_pointer_drag_active(true);
        return true;
    }
    if (ev.kind == "up") {
        if (held_ == nullptr) return false;
        if (ev.button != held_button()) return true;
        // a pen that lifts presses no more: the last place has the pressure before it
        if (in.x != last_.x || in.y != last_.y) { ToolInput end = last_; end.x = in.x; end.y = in.y; events_.push_back({.input = end, .camera = s_.camera}); }
        events_.push_back({.kind = Event::Kind::Release});
        held_ = nullptr;
        s_.set_pointer_drag_active(false);
        (void)deliver(false);
        return true;
    }
    if (ev.kind != "move") return false;
    if (held_ != nullptr) {
        in.button = hand_;
        if (in.x == last_.x && in.y == last_.y && in.pressure == last_.pressure && in.tilt_x == last_.tilt_x && in.tilt_y == last_.tilt_y && in.turn == last_.turn && in.barrel == last_.barrel && in.upper == last_.upper) return true;
        events_.push_back({.input = in, .camera = s_.camera});
        last_ = in;
        return true;
    }
    const auto it = shown_.find(tool->id);
    const int handle = it == shown_.end() ? -1 : scene_handle_hit(s_, it->second.picture.handles, width, height, x, y);
    const std::int64_t hot = handle < 0 ? -1 : static_cast<std::int64_t>(it->second.picture.handles[static_cast<std::size_t>(handle)].id);
    return std::exchange(hot_, hot) != hot;
}

bool ViewTools::escape() {
    if (held_ == nullptr) return false;
    s_.set_pointer_drag_active(false);
    drop();
    return true;
}

bool ViewTools::key(platform::Key key, bool shift) {
    const ViewTool* const tool = active();
    if (key == platform::Key::Escape && escape()) return true;
    if (tool == nullptr) return false;
    if (tool->key != nullptr && tool->key(s_, key, shift)) { ++revision_; return true; }
    if (key != platform::Key::Escape) return false;
    s_.tool = "select";
    ++revision_;
    s_.touch("tool");
    return true;
}

bool ViewTools::stroke(std::span<const ToolInput> inputs, float width, float height, bool cancel) {
    const ViewTool* const tool = active();
    if (tool == nullptr || inputs.empty()) return false;
    finish();
    events_.push_back({.kind = Event::Kind::Press, .input = inputs.front(), .camera = s_.camera, .tool = tool, .width = width, .height = height});
    held_ = tool;
    hand_ = inputs.front().button;
    if (deliver(true) == Asked::Refused) return false;
    for (const ToolInput& in : inputs.subspan(1)) events_.push_back({.input = in, .camera = s_.camera});
    if (cancel) { (void)deliver(true); drop(); }
    else finish();
    return true;
}

void ViewTools::tick() {
    settle();
    (void)deliver(false);
    hover();
}

void ViewTools::paint(ui::DrawList& out, const ui::Rect& r) {
    if (s_.playing()) return;
    const ViewTool* const tool = active();
    const auto at = [&](const core::Vec3d& p, float& x, float& y) {
        float depth = 0;
        const float w[3] = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        if (!world_to_view(s_.camera, r.width, r.height, w, x, y, depth)) return false;
        x += r.x;
        y += r.y;
        return true;
    };
    for (const auto& [id, shown] : shown_) {
        for (const ToolLine& line : shown.picture.lines) {
            float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (at(line.from, x0, y0) && at(line.to, x1, y1)) out.line(x0, y0, x1, y1, line.width, line.colour);
        }
        for (const ToolPoint& point : shown.picture.points) {
            float x = 0, y = 0;
            if (at(point.at, x, y)) out.line(x - point.size / 2, y, x + point.size / 2, y, point.size, point.colour);
        }
        if (tool != nullptr && tool->id == id) paint_scene_handles(s_, shown.picture.handles, hot_, pressed_ != nullptr && grabs_ ? static_cast<std::int64_t>(grabbed_.id) : -1, out, r);
    }
}

void ViewTools::frame(renderer::Renderer& renderer, rhi::Device& device) {
    if (view_tool_registry.all().empty()) return;
    JAGE_PROFILE_ZONE("editor.view_tool.show", "editor");
    bool any = !left_.empty() || staged_;
    for (const ViewTool& tool : view_tool_registry.all()) { look(tool); any = any || !shown_[tool.id].picture.meshes.empty(); }
    if (!any) return;
    const auto lock = bindings::lock_services();
    // the systems' end gives back everything of the stage, these meshes too
    if (std::exchange(stage_, bindings::edit_stage_releases()) != bindings::edit_stage_releases()) {
        for (auto& [id, shown] : shown_) for (auto& [number, live] : shown.meshes) { live.mesh = 0; live.drawn = false; }
        left_.clear();
    }
    if (s_.project() != nullptr && bindings::project_root() != s_.project()->resolved_root()) bindings::bind_project_root(s_.project()->resolved_root());
    if (s_.assets() != nullptr && bindings::bound_assets() != s_.assets()) s_.bind_script_assets();
    bindings::edit_stage_begin(renderer, device, kOwner);
    const JageApi& api = scripting::api();
    for (const std::uint64_t mesh : std::exchange(left_, {})) api.mesh_destroy(mesh);
    staged_ = false;
    for (auto& [id, shown] : shown_)
        for (const ToolMesh& m : shown.picture.meshes) {
            Live& live = shown.meshes[m.id];
            if (m.positions.empty() || m.parts.empty()) continue;
            if (!std::exchange(live.drawn, true)) {
                constexpr std::string_view kName = "scene view tool";
                const bool normals = m.normals.size() == m.positions.size(), uv = m.uv.size() == m.positions.size(), colours = m.colours.size() == m.positions.size();
                const unsigned streams = (normals ? 1u : 0u) | (uv ? 2u : 0u) | (colours ? 4u : 0u);
                // other counts or arrays make another mesh: no index points past the new vertices, no colour stays from the old ones
                if (live.mesh != 0 && (live.vertices != m.positions.size() || live.parts != m.parts.size() || live.streams != streams)) api.mesh_destroy(std::exchange(live.mesh, 0));
                live.vertices = m.positions.size();
                live.parts = m.parts.size();
                live.streams = streams;
                if (live.mesh == 0) live.mesh = api.mesh_create(kName.data(), static_cast<std::uint32_t>(kName.size()));
                const auto n = static_cast<std::uint32_t>(m.positions.size());
                (void)api.mesh_configure(live.mesh, 1, static_cast<std::uint32_t>(m.parts.size()), nullptr);
                (void)api.mesh_set(live.mesh, JAGE_MESH_POSITIONS, m.positions.data(), n, 0, 0);
                if (normals) (void)api.mesh_set(live.mesh, JAGE_MESH_NORMALS, m.normals.data(), n, 0, 1);
                if (uv) (void)api.mesh_set(live.mesh, JAGE_MESH_UV0, m.uv.data(), n, 0, 1);
                if (colours) (void)api.mesh_set(live.mesh, JAGE_MESH_COLORS, m.colours.data(), n, 0, 1);
                live.materials.clear();
                for (std::size_t k = 0; k < m.parts.size(); ++k) {
                    (void)api.mesh_set(live.mesh, JAGE_MESH_INDICES, m.parts[k].indices.data(), static_cast<std::uint32_t>(m.parts[k].indices.size()), static_cast<std::uint32_t>(k), 1);
                    live.materials.push_back(material_named(s_, m.parts[k].material));
                }
                (void)api.mesh_recalculate(live.mesh, JAGE_MESH_BOUNDS | (normals ? 0u : JAGE_MESH_NORMALS_FROM_FACES) | (uv ? JAGE_MESH_TANGENTS_FROM_UV : 0u));
            }
            for (std::size_t k = 0; k < live.materials.size(); ++k) {
                if (live.materials[k] == 0) live.materials[k] = material_named(s_, m.parts[k].material);  // the index may have met it since
                if (live.materials[k] == 0) continue;
                JageDrawParams p{};
                p.mesh = live.mesh;
                p.material = live.materials[k];
                p.submesh = static_cast<std::uint32_t>(k);
                p.layers = 1;
                p.shadow_casting_mode = static_cast<std::uint32_t>(m.casts_shadows ? renderer::ShadowCastingMode::On : renderer::ShadowCastingMode::Off);
                api.draw_mesh(&p, m.to_world.m, 1, nullptr);
                staged_ = true;
            }
        }
    bindings::edit_stage_end();
}

void ViewTools::renderer_leaves(renderer::Renderer& renderer, rhi::Device& device) {
    std::vector<std::uint64_t> gone = std::exchange(left_, {});
    for (auto& [id, shown] : shown_) for (auto& [number, live] : shown.meshes) { if (live.mesh != 0) gone.push_back(live.mesh); live.mesh = 0; live.drawn = false; }
    if (gone.empty()) return;
    const auto lock = bindings::lock_services();
    bindings::edit_stage_begin(renderer, device, kOwner);
    for (const std::uint64_t mesh : gone) scripting::api().mesh_destroy(mesh);
    bindings::edit_stage_end();
}

void ViewTools::project_leaves() {
    stop();
    for (auto& [id, shown] : shown_) {
        for (auto& [number, live] : shown.meshes) if (live.mesh != 0) left_.push_back(live.mesh);
        shown = {};
    }
    hot_ = -1;
}

std::uint64_t ViewTools::revision() const {
    std::uint64_t out = revision_;
    for (const ViewTool& t : view_tool_registry.all()) if (t.revision != nullptr) out = out * 0x9E3779B97F4A7C15ull + t.revision(s_);
    return out;
}

ViewTools& view_tools(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state("editor.view_tools");
    if (st == nullptr) st = std::make_unique<ViewTools>(s);
    return static_cast<ViewTools&>(*st);
}
ViewTools* find_view_tools(Session& s) { return static_cast<ViewTools*>(s.command_state("editor.view_tools").get()); }

std::string tool_hint(Session& s) {
    const ViewTool* const tool = view_tools(s).active();
    return tool != nullptr && tool->hint != nullptr ? tool->hint(s) : std::string();
}

ToolButton tool_button(Session& session) {
    const ViewTools* const tools = find_view_tools(session);
    return tools != nullptr ? tools->button() : ToolButton::None;
}

bool tool_surface(Session& session, const ViewTool& tool, float width, float height, ToolInput& input, bool wait) {
    return view_tools(session).surface(&tool, session.camera, width, height, input, wait, false);
}

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
Value numbers(std::span<const float> v) { Array a; for (const float f : v) a.emplace_back(static_cast<double>(f)); return Value(std::move(a)); }
Value vec(const schema::Vec3& v) { return numbers(std::array<float, 3>{v.x, v.y, v.z}); }

Value place_of(const ToolInput& in) {
    Object o{{"x", Value(static_cast<double>(in.x))}, {"y", Value(static_cast<double>(in.y))}, {"hit", Value(in.hits)}};
    if (!in.hits) return Value(std::move(o));
    o.emplace_back("position", vec(in.surface.point));
    o.emplace_back("normal", vec(in.surface.normal));
    o.emplace_back("distance", Value(static_cast<double>(in.surface.distance)));
    if (in.place.object.valid()) o.emplace_back("object", Value(in.place.object.str()));
    if (in.place.mesh != 0) o.emplace_back("mesh", Value(assets::AssetId{in.place.mesh}.str()));
    if (in.mesh != 0) o.emplace_back("tool_mesh", Value(static_cast<std::int64_t>(in.mesh)));
    if (in.mesh == 0 && in.surface.entity == 0) { o.emplace_back("terrain", Value(true)); return Value(std::move(o)); }
    o.emplace_back("part", Value(static_cast<std::int64_t>(in.place.part)));
    o.emplace_back("triangle", Value(static_cast<std::int64_t>(in.place.triangle)));
    o.emplace_back("weights", numbers(in.place.weights));
    o.emplace_back("uv", numbers(in.place.uv));
    o.emplace_back("rest", vec(in.place.rest));
    o.emplace_back("rest_normal", vec(in.place.rest_normal));
    return Value(std::move(o));
}

bool read_size(Session& s, const CommandArgs& a, float& width, float& height, std::string& error) {
    const SceneView& view = scene_view(s);
    const double scale = view.scale() > 0 ? static_cast<double>(view.scale()) : 1;
    const double w = a.num("width", view.width() > 0 ? view.width() / scale : 1280), h = a.num("height", view.height() > 0 ? view.height() / scale : 720);
    if (!(w >= 1 && w <= 1e5 && h >= 1 && h <= 1e5)) { error = "width and height: the view's size in points, 1 to 100000"; return false; }
    width = static_cast<float>(w);
    height = static_cast<float>(h);
    return true;
}

bool read_input(const Value& v, ToolInput& in) {
    const auto number = [](const Value* n, float& out) {
        if (n == nullptr) return true;
        if (!n->is_number() || !std::isfinite(n->as_double()) || std::fabs(n->as_double()) > 1e6) return false;
        out = static_cast<float>(n->as_double());
        return true;
    };
    bool good = false;
    if (v.type() == core::json::Type::Array) {
        const Array& a = v.as_array();
        good = (a.size() == 2 || a.size() == 3) && number(&a[0], in.x) && number(&a[1], in.y) && (a.size() == 2 || number(&a[2], in.pressure));
        in.pen = a.size() == 3;
    } else if (v.type() == core::json::Type::Object) {
        good = v.find("x") != nullptr && v.find("y") != nullptr && number(v.find("x"), in.x) && number(v.find("y"), in.y) && number(v.find("pressure"), in.pressure) &&
               number(v.find("tilt_x"), in.tilt_x) && number(v.find("tilt_y"), in.tilt_y);
        in.pen = v.find("pressure") != nullptr || v.find("tilt_x") != nullptr || v.find("tilt_y") != nullptr;
        if (const Value* e = v.find("eraser"); e != nullptr) in.eraser = e->as_bool();
    }
    return good && in.pressure >= 0 && in.pressure <= 1 && std::fabs(in.tilt_x) <= 1 && std::fabs(in.tilt_y) <= 1;
}

CommandResult tool_drag(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("Play runs: a tool's drag is an edit of the scene, stop it first");
    ViewTools& tools = view_tools(s);
    const ViewTool* const tool = tools.active();
    if (tool == nullptr) return CommandResult::fail("no tool of a library is chosen; tool.scene lists and chooses them");
    const Value* const points = a.get("points");
    if (points == nullptr || points->type() != core::json::Type::Array || points->as_array().empty()) return CommandResult::fail("points: [[x, y], ...] in points of the view, the first presses");
    const std::string button = a.str("button", "left");
    if (button != "left" && button != "right") return CommandResult::fail("button is left or right");
    if (button == "right" && !tool->right_button) return CommandResult::fail(std::string(tool->title) + " leaves the right button to the camera");
    if (button == "right" && !a.flag("shift") && !a.flag("ctrl")) return CommandResult::fail("the right button is a tool's with shift or ctrl held, the camera's without");
    std::string error;
    float width = 0, height = 0;
    if (!read_size(s, a, width, height, error)) return CommandResult::fail(error);
    std::vector<ToolInput> inputs;
    for (const Value& v : points->as_array()) {
        ToolInput& in = inputs.emplace_back();
        if (!read_input(v, in)) return CommandResult::fail("points: " + std::to_string(inputs.size() - 1) + " is no [x, y], [x, y, pressure] or {x, y, pressure, tilt_x, tilt_y, eraser}; pressure is 0 to 1, a tilt -1 to 1");
        in.shift = a.flag("shift");
        in.toggle = a.flag("ctrl");
        in.button = button == "right" ? ToolButton::Right : ToolButton::Left;
    }
    const Session::EditMark began = s.edit_mark();
    const bool taken = tools.stroke(inputs, width, height, a.flag("cancel"));
    return CommandResult::success(obj({{"tool", Value(std::string(tool->id))}, {"taken", Value(taken)}, {"points", Value(static_cast<std::int64_t>(inputs.size()))},
                                       {"steps", Value(static_cast<std::int64_t>(steps_made(s, began)))}}));
}

CommandResult view_surface(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("Play runs: the Scene view is at rest then");
    std::string error;
    float width = 0, height = 0;
    if (!read_size(s, a, width, height, error)) return CommandResult::fail(error);
    ToolInput in;
    in.x = static_cast<float>(a.num("x", static_cast<double>(width) / 2));
    in.y = static_cast<float>(a.num("y", static_cast<double>(height) / 2));
    if (!std::isfinite(in.x) || !std::isfinite(in.y)) return CommandResult::fail("x and y: a place in points of the view");
    ViewTools& tools = view_tools(s);
    (void)tools.surface(tools.active(), s.camera, width, height, in, true, true);
    return CommandResult::success(place_of(in));
}

constexpr CommandParam kDrag[] = {{"points", "array", "[[x, y], ...] in points of the view from its upper left corner, [x, y, pressure], or objects with x, y, pressure, tilt_x, tilt_y and eraser; the first presses", true},
                                  {"shift", "bool", "with Shift held", false}, {"ctrl", "bool", "with Ctrl or Command held", false},
                                  {"button", "string", "left (the default) or right, which a tool may take with shift or ctrl", false},
                                  {"cancel", "bool", "Escape in place of the release: the drag is taken back", false},
                                  {"width", "number", "the view's width in points (as it was last drawn, else 1280)", false}, {"height", "number", "its height (as it was last drawn, else 720)", false}};
constexpr CommandParam kSurface[] = {{"x", "number", "points from the view's left edge (its middle)", false}, {"y", "number", "points from its upper edge (its middle)", false},
                                     {"width", "number", "the view's width in points (as it was last drawn, else 1280)", false}, {"height", "number", "its height (as it was last drawn, else 720)", false}};

void tick_view_tools(Session& s) { if (ViewTools* tools = find_view_tools(s)) tools->tick(); }
void stop_view_tools(Session& s) { if (ViewTools* tools = find_view_tools(s)) tools->stop(); }
void close_view_tools(Session& s) { if (ViewTools* tools = find_view_tools(s)) tools->project_leaves(); }
}  // namespace

JAGE_EDITOR_SESSION_HOOK(.name = "editor.view_tools", .tick = &tick_view_tools, .project_closing = &close_view_tools, .play_starting = &stop_view_tools);

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("tool.drag", "Drag with the Scene View Tool", "View", "", "a press, a drag and its release with the tool a library brought, as the mouse or the pen makes them; one undo step (manual 14)", kDrag, &tool_drag, true, true, false, None);
JAGE_EDITOR_COMMAND("viewport.surface", "Surface under a Point", "View", "", "what the Scene view shows at a point: the object, the part and the triangle of its mesh, the UV and the place in the mesh's rest form", kSurface, &view_surface, true, true, false, None);
