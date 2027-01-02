// source: own, manual 14 "Project windows"
#include "model_preview.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/scene/transform.hpp"
#include "jage/ui/document.hpp"

namespace jage::editor {
using core::json::Value;

void ModelPreview::orbit(double horizontal, double elevation) {
    yaw = std::remainder(horizontal, 360.0);
    pitch = std::clamp(elevation, 0.0, 85.0);
}

void ModelPreview::describe(Value& out) const {
    out.set("yaw", yaw);
    out.set("pitch", pitch);
}

namespace {
using scene::Transform;
using renderer::MeshRenderer;

void bind(Session& s, EditorCode::Window& window, EditorCode::Window::Previews& old, Value& node, bool enabled) {
    enabled = enabled && node.find("enabled")->as_bool();
    if (auto* spec = node.find("preview")) {
        const auto& name = node.find("name")->as_string();
        auto& view = window.previews[name];
        view = std::move(old[name]);
        if (!view) view = std::make_shared<ModelPreview>();
        view->enabled = enabled;
        view->info.width = static_cast<std::uint32_t>(spec->find("width")->as_int());
        view->info.height = static_cast<std::uint32_t>(spec->find("height")->as_int());
        const auto id = scene::LocalId::parse(spec->find("entity")->as_string());
        const auto* entity = s.active() ? s.active()->doc->find(id) : nullptr;
        const auto* type = schema::find_type("MeshRenderer");
        std::vector<schema::Issue> issues;
        MeshRenderer model;
        if (entity && type && entity->components.contains("MeshRenderer") &&
            schema::from_json(*type, entity->components.at("MeshRenderer"), &model, issues, scene::scene_ref_codec()) && model.mesh.id) {
            node.set("src", "panel:" + std::string(window.info.id) + ":" + name);
        } else {
            spec->set("message", "Choose an object with a MeshRenderer in the active scene.");
            model = {};
        }
        auto revision = model.mesh.id;
        for (std::size_t i = 0; i < renderer::material_count(model); ++i)
            revision = core::hash_combine(revision, renderer::material_of(model, i));
        view->info.revision = revision;
        view->model = std::move(model);
    }
    for (auto& child : node.find("children")->as_array()) bind(s, window, old, child, enabled);
}

ModelPreview* lookup(Session& s, std::string_view source) {
    source.remove_prefix(std::string_view("panel:").size());
    const auto colon = source.find(':');
    if (colon == source.npos) return nullptr;
    auto& windows = editor_code(s).windows;
    const auto window = windows.find(source.substr(0, colon));
    if (window == windows.end()) return nullptr;
    auto& views = window->second.previews;
    const auto it = views.find(source.substr(colon + 1));
    return it == views.end() ? nullptr : it->second.get();
}

ViewInfo describe(Session& s, std::string_view source, bool) {
    const auto* view = lookup(s, source);
    if (!view || !view->model.mesh.id) return {};
    auto info = view->info;
    const auto angles = core::hash_combine(std::bit_cast<std::uint64_t>(view->yaw), std::bit_cast<std::uint64_t>(view->pitch));
    info.revision = core::hash_combine(core::hash_combine(info.revision, angles), s.assets_written());
    return info;
}

struct Studio final : CommandState {
    static constexpr float kFov = 34;
    ecs::World world;
    ecs::Entity object = world.create<Transform, MeshRenderer>();
    ecs::Entity camera = world.create<Transform, renderer::Camera>();
    std::vector<std::uint64_t> ids;

    explicit Studio(renderer::Renderer& r) {
        const auto floor = world.create<Transform, MeshRenderer>();
        constexpr auto mesh = core::runtime_asset_id("mesh", "preview-floor", 1);
        r.bind_mesh(mesh, r.meshes().add_primitive("preview-floor", renderer::make_plane(80, 2)));
        auto& surface = *world.get<MeshRenderer>(floor);
        surface.mesh.id = mesh;
        surface.material.id = r.create_material("preview-floor", renderer::RuntimeMaterial("Lit"));
        (void)r.runtime_material(surface.material.id)->set_color("_BaseColor", {0.32f, 0.39f, 0.46f, 1});
        const auto sun = world.create<Transform, renderer::Light>();
        world.get<Transform>(sun)->rotation = renderer::quat_from_euler_degrees(-40, 55, 0);
        auto& light = *world.get<renderer::Light>(sun);
        light.kind = renderer::LightKind::Directional;
        light.shadows = true;
        light.color = {1, 0.94f, 0.84f, 1};
        renderer::set_reference_intensity(light, 1.6f);
        const auto sky = world.create<renderer::Environment>();
        auto& environment = *world.get<renderer::Environment>(sky);
        environment.ambient_mode = renderer::AmbientMode::Trilight;
        environment.ambient_sky_color = {0.24f, 0.32f, 0.46f, 1};
        environment.ambient_equator_color = {0.13f, 0.15f, 0.21f, 1};
        environment.ambient_ground_color = {0.08f, 0.07f, 0.07f, 1};
        auto& eye = *world.get<renderer::Camera>(camera);
        eye.fov = kFov;
        eye.clear_flags = renderer::CameraClearFlags::SolidColor;
        eye.clear_color = {0.15f, 0.20f, 0.27f, 1};
    }

    bool show(Session& s, ViewFrame frame, const ModelPreview& view) {
        ids.clear();
        ids.push_back(view.model.mesh.id);
        for (std::size_t i = 0; i < renderer::material_count(view.model); ++i)
            if (const auto id = renderer::material_of(view.model, i)) ids.push_back(id);
        if (!frame.load(s, ids)) return false;
        schema::Vec3 lo, hi;
        if (!frame.renderer.mesh_bounds(view.model.mesh.id, lo, hi)) {
            s.log(core::Severity::Warning, "editor", "Cannot preview the mesh. Check its Import Report in the Project window.");
            return false;
        }
        const float span = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z, 0.001f});
        const float scale = 2.0f / span;
        const float centre = (hi.y - lo.y) * scale * 0.5f;
        world.advance_tick();
        auto& transform = *world.get<Transform>(object);
        transform.scale = {scale, scale, scale};
        transform.position = {-(lo.x + hi.x) * scale * 0.5f, -lo.y * scale, -(lo.z + hi.z) * scale * 0.5f};
        auto& mesh = *world.get<MeshRenderer>(object);
        mesh.mesh = view.model.mesh;
        mesh.material = view.model.material;
        mesh.materials = view.model.materials;
        const float radius = std::hypot(hi.x - lo.x, hi.z - lo.z) * scale * 0.5f;
        const float aspect = static_cast<float>(view.info.width) / static_cast<float>(view.info.height);
        constexpr float degrees = std::numbers::pi_v<float> / 180;
        const float pitch = static_cast<float>(view.pitch), yaw = static_cast<float>(view.yaw);
        const float up = std::sin(pitch * degrees), out = std::cos(pitch * degrees);
        // Fit the bounding sphere at every angle so the orbit never zooms.
        const float half_angle = std::atan(std::tan(kFov * degrees * 0.5f) * std::min(aspect, 1.0f));
        const float distance = std::max(0.25f, 1.1f * std::hypot(centre, radius) / std::sin(half_angle));
        auto& eye = *world.get<Transform>(camera);
        eye.position = {std::sin(yaw * degrees) * out * distance, centre + up * distance, std::cos(yaw * degrees) * out * distance};
        eye.rotation = renderer::quat_from_euler_degrees(-pitch, yaw, 0);
        frame.settings.frame_camera = camera.id();
        return true;
    }
};

ecs::World* prepare(Session& s, std::string_view source, ViewFrame frame) {
    const auto* view = lookup(s, source);
    if (!view) return nullptr;
    if (!frame.state) frame.state = std::make_unique<Studio>(frame.renderer);
    auto& studio = static_cast<Studio&>(*frame.state);
    return studio.show(s, frame, *view) ? &studio.world : nullptr;
}
}  // namespace

void bind_previews(Session& s, EditorCode::Window& window, Value& tree) {
    EditorCode::Window::Previews old;
    old.swap(window.previews);
    bind(s, window, old, tree, true);
}

void place_preview(ui::Element& image, const std::shared_ptr<ModelPreview>& preview, const Value& node) {
    image.set_attribute("src", node.find("src")->as_string());
    image.set_inline_property("width", "100%");
    image.set_inline_property("aspect-ratio", std::to_string(preview->info.width) + " / " + std::to_string(preview->info.height));
    image.set_inline_property("background-scale", "scale-to-fit");
    image.set_picking(true);
    struct Drag { float x, y; double yaw, pitch; };
    image.on_pointer = [preview, from = Drag{}](ui::Element& el, const ui::PointerEventRef& ev) mutable {
        auto* doc = el.document();
        if (!doc) return;
        if (ev.kind == "down" && ev.button == static_cast<int>(ui::PointerButton::Left) && doc->capture_pointer(el, ev.pointer_id))
            from = {ev.x, ev.y, preview->yaw, preview->pitch};
        if (doc->explicit_capture(ev.pointer_id) != &el) return;
        if (ev.kind == "move") preview->orbit(from.yaw - static_cast<double>(ev.x - from.x) * 0.5, from.pitch + static_cast<double>(ev.y - from.y) * 0.5);
        if (ev.kind == "up" || ev.kind == "cancel") doc->release_pointer(el, ev.pointer_id);
    };
}
}  // namespace jage::editor

JAGE_EDITOR_VIEW_SOURCE("panel", &jage::editor::describe, &jage::editor::prepare);
