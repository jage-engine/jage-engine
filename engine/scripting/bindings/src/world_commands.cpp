#include "jage/ui/world.hpp"
#include "jage/scripting/world_bench.hpp"

#include <charconv>
#include <cstdio>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/ui/panel_renderer.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/core/command_part.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"

namespace jage::ui {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

struct Options {
    std::uint32_t width = 1280, height = 720, frames = 1;
    float scale = 1;
    bool json = false;
    std::string_view camera, out;
    schema::Vec2 at{};
    bool point = false;
};

bool parse_world_ui_options(std::span<const std::string_view> args, Options& o) {
    const auto number = [](std::string_view s, auto& out) {
        const auto result = std::from_chars(s.data(), s.data() + s.size(), out);
        return result.ec == std::errc{} && result.ptr == s.data() + s.size() && out > 0;
    };
    for (std::size_t n = 0; n < args.size(); ++n) {
        const auto key = args[n];
        if (key == "--json") { o.json = true; continue; }
        if (++n == args.size()) return false;
        const auto v = args[n];
        if (key == "--camera") o.camera = v;
        else if (key == "--out") o.out = v;
        else if (key == "--at") {
            const auto comma = v.find(',');
            const auto coordinate = [](std::string_view token, float& x) {
                Value value;
                core::json::ParseError error;
                if (!core::json::parse(token, value, error) || !value.is_number() || value.as_double() < 0 || value.as_double() > 16384) return false;
                x = static_cast<float>(value.as_double());
                return true;
            };
            if (comma == v.npos || !coordinate(v.substr(0, comma), o.at.x) || !coordinate(v.substr(comma + 1), o.at.y)) return false;
            o.point = true;
        } else if (key == "--size") {
            const auto x = v.find('x');
            if (x == v.npos || !number(v.substr(0, x), o.width) || !number(v.substr(x + 1), o.height) || o.width > 16384 || o.height > 16384) return false;
        } else if (key == "--frames") {
            if (!number(v, o.frames) || o.frames > 36000) return false;
        } else if (key == "--scale") {
            Value scale;
            core::json::ParseError error;
            if (!core::json::parse(v, scale, error) || !scale.is_number() || scale.as_double() < 0.1 || scale.as_double() > 8) return false;
            o.scale = static_cast<float>(scale.as_double());
        } else return false;
    }
    return true;
}

namespace b = scripting::bindings;

struct ProjectUi {
    ~ProjectUi() {
        b::bind_renderer(nullptr, nullptr);
        b::bind_assets(nullptr);
        b::bind_project({});
        b::reset();
    }
};

bool render_world_picture(const Options& o, const scene::Project& project, const scene::Document& scene, ecs::World& world,
             const renderer::ExtractedCamera& camera, renderer::RenderSettings settings, const LabelOptions& options, std::string& error) {
    rhi::DeviceDesc desc;
    desc.name = "ui-world";
    auto device = rhi::create_device(desc);
    if (!device || device->capabilities().backend == rhi::Backend::Null) { error = "Choose a native graphics device."; return false; }
    renderer::Renderer renderer(*device);
    if (!renderer.init(error)) return false;
    const shaders::ProjectRootScope root(project.resolved_root());
    std::vector<std::string> issues;
    if (!renderer::apply_renderer_json(renderer, renderer::project_renderer_json(project.settings(), nullptr), project.folder(), settings, issues)) {
        error = issues.empty() ? "Check the project's renderer settings." : issues.front();
        return false;
    }
    settings.width = o.width;
    settings.height = o.height;
    settings.view = &camera;
    renderer.set_sprite_settings(renderer::project_sprite_settings(project.settings(), &issues));
    if (!renderer::bind_project_assets(renderer, project, scene, error, &settings)) return false;
    b::bind_renderer(&renderer, device.get());
    struct Bound { ~Bound() { b::bind_renderer(nullptr, nullptr); } } bound;
    b::set_render_settings(settings);
    const auto resources = b::ui_scene_fonts(renderer);
    Painter painter(resources.fonts);
    Document doc;
    doc.set_size(static_cast<float>(o.width) / o.scale, static_cast<float>(o.height) / o.scale);
    doc.set_pixel_grid(o.scale);
    doc.set_measure(painter.measure());
    LabelLayer layer(world, doc, options);
    layer.settle();
    physics::sync(world);
    std::vector<std::uint8_t> pixels;
    for (const auto& c : renderer::cameras_in_render_order(world))
        if (c.camera.target_texture.id) (void)renderer.render_camera(world, c.entity, settings);
    for (std::uint32_t i = 0; i < std::max(o.frames, renderer.still_frames()); ++i) {
        b::ui_scene_panels(renderer, world, settings);
        if (!renderer.render_to_image(world, settings, pixels, error)) return false;
    }
    doc.root().on_paint = [&](Element&, DrawList& list, const Rect& rect) { list.image(rect, {407, o.width, o.height}, {1, 1, 1, 1}); };
    layer.update_labels(camera, settings, 0);
    assets::Image image;
    image.width = o.width;
    image.height = o.height;
    const auto upload = [&](CanvasRenderer& canvas) { canvas.register_image(407, o.width, o.height, pixels); };
    if (!render_document_to_image(*device, doc, painter, o.width, o.height, image.pixels, error, {}, upload, o.scale, resources.pages)) return false;
    if (!platform::write_file(o.out, assets::encode_png(image))) { error = "Choose a writable output PNG."; return false; }
    DrawList overlay;
    painter.paint(doc, overlay);
    const auto result = Value(Object{{"batches", Value(static_cast<std::int64_t>(overlay.draw_count()))},
                                     {"draws", Value(static_cast<std::int64_t>(renderer.stats().draws))},
                                     {"labels", Value(static_cast<std::int64_t>(layer.stats().shown))}, {"world", b::ui_world_stats(&world, &layer)}});
    std::puts(core::json::write_line(result).c_str());
    return true;
}

int world_ui_command(std::span<const std::string_view> args) {
    if (args.size() >= 2 && args[1] == "bench") {
        Value report;
        std::string error;
        const int result = world_bench(args.subspan(2), report, error);
        std::puts(result ? error.c_str() : core::json::write_line(report).c_str());
        return result;
    }
    Options o;
    if (args.size() < 4 || (args[1] != "list" && args[1] != "labels" && args[1] != "pick" && args[1] != "render") ||
        !parse_world_ui_options(args.subspan(4), o) || (args[1] == "pick" && !o.point) || (args[1] == "render" && o.out.empty())) {
        std::puts("Use jage ui world list|labels|pick|render <project> <scene> [--at X,Y] [--out file.png] [--camera <name>] [--size WxH] [--scale 0.1..8] [--frames 1..36000] [--json]");
        return 2;
    }
    scene::Project project;
    scene::Document source, scene;
    std::vector<scene::Issue> issues;
    std::string error;
    if (!project.open(args[2], error) || !project.load_document(args[3], source, issues, error)) {
        std::printf("Cannot open the scene: %s\n", error.c_str());
        return 1;
    }
    scene::PrefabCache cache;
    (void)scene::expand_prefabs(source, scene::project_prefab_loader(project, cache), scene, issues, cache);
    Array result;
    const auto append = [&](Object row) {
        if (o.json) result.emplace_back(std::move(row));
        else std::puts(core::json::write_line(Value(std::move(row))).c_str());
    };
    if (args[1] == "list") {
        for (auto id : scene.all()) {
            const auto* e = scene.find(id);
            for (const auto& [key, value] : e->components) if (key == "WorldLabel" || key == "WorldText" || key == "WorldPanel")
                append({{"id", Value(id.str())}, {"name", Value(e->name)}, {"component", Value(key)}, {"fields", value}});
        }
    } else {
        ecs::World world;
        const auto made = scene::instantiate(scene, world);
        renderer::RenderSettings settings;
        settings.width = o.width;
        settings.height = o.height;
        if (!o.camera.empty()) {
            const auto* e = scene.find_name(o.camera);
            if (!e || !made.entities.contains(e->id) || !world.has<renderer::Camera>(made.entities.at(e->id))) {
                std::puts("Choose a Camera by its entity name, as listed by jage camera.");
                return 1;
            }
            settings.frame_camera = made.entities.at(e->id).id();
        }
        ecs::Query cameras(world, ecs::QueryDesc{{ecs::type_id<renderer::Camera>()}, {}, {}, {}, false});
        const auto camera = renderer::Renderer::upcoming_camera(world, settings, cameras);
        if (!camera.valid || (settings.frame_camera && camera.entity != settings.frame_camera)) {
            std::puts("Add an enabled screen camera or name one with --camera.");
            return 1;
        }
        const auto* ui = project.settings().find("ui");
        const auto* group = ui ? ui->find("world") : nullptr;
        std::vector<std::string> errors;
        LabelOptions opts;
        read_label_options(opts, group ? group->find("labels") : nullptr, errors);
        if (!errors.empty()) { std::puts(errors.front().c_str()); return 1; }
        if (args[1] == "render" || args[1] == "pick") {
            jobs::ScopedStart jobs;
            assets::Database db(project.resolved_root());
            if (!db.open()) { std::puts("Open the project asset database before inspecting panels."); return 1; }
            const ProjectUi cleanup;
            b::bind_project_root(project.resolved_root());
            b::bind_assets(&db);
            b::set_ui_glyph_clock(false);
            if (args[1] == "render") {
                if (render_world_picture(o, project, scene, world, camera, settings, opts, error)) return 0;
                std::puts(error.c_str());
                return 1;
            }
            auto pick = b::ui_world_pick(world, camera, o.width, o.height, o.at);
            for (const auto& [id, entity] : made.entities) {
                if (pick.find("entity")->as_string() != std::to_string(entity.id())) continue;
                pick.set("id", Value(id.str()));
                pick.set("name", Value(scene.find(id)->name));
                break;
            }
            std::puts(core::json::write_line(pick).c_str());
            return 0;
        }
        auto fonts = std::make_shared<FontSet>();
        if (!load_default_fonts(*fonts, error)) { std::puts(error.c_str()); return 1; }
        Painter painter(fonts);
        Document doc;
        doc.set_size(static_cast<float>(o.width) / o.scale, static_cast<float>(o.height) / o.scale);
        doc.set_pixel_grid(o.scale);
        doc.set_measure(painter.measure());
        LabelLayer layer(world, doc, opts);
        physics::sync(world);
        for (std::uint32_t n = 0; n < o.frames; ++n) layer.update_labels(camera, settings, 1.0f / 60);
        for (auto id : scene.all()) {
            auto it = made.entities.find(id);
            WorldLabelState s;
            if (it == made.entities.end() || !layer.state(it->second, s)) continue;
            append({{"id", Value(id.str())}, {"name", Value(scene.find(id)->name)}, {"x", Value(static_cast<double>(s.x))},
                    {"y", Value(static_cast<double>(s.y))}, {"slot", Value(static_cast<int>(s.slot))}, {"opacity", Value(static_cast<double>(s.opacity))},
                    {"shown", Value(s.shown)}, {"blocked", Value(s.blocked)}, {"occluded", Value(s.occluded)}, {"clamped", Value(s.clamped)}});
        }
    }
    if (o.json) std::puts(core::json::write_line(Value(std::move(result))).c_str());
    return 0;
}

bool probe_world() {
    link_ui_components();
    ecs::World world;
    renderer::ExtractedCamera camera;
    camera.valid = true;
    renderer::RenderSettings settings;
    Document doc;
    doc.set_size(800, 600);
    LabelLayer layer(world, doc);
    for (int n = 0; n < 3; ++n) {
        const auto e = world.create<scene::Transform, WorldLabel>();
        world.get<scene::Transform>(e)->position = {n == 2 ? 2.0f : 0.0f, 0, -6};
        world.get<WorldLabel>(e)->text = schema::intern("Gate");
    }
    for (int i = 0; i < 30; ++i) layer.update_labels(camera, settings, 1.0f / 60);
    return layer.stats().shown == 2 && layer.stats().blocked == 1;
}
}  // namespace
}  // namespace jage::ui

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ui", "world", "list|labels|pick|render <project> <scene> [--at X,Y] [--out file.png] [--camera <name>] [--size WxH] [--scale s] [--frames n] [--json] | world bench [--labels n] [--texts n] [--panels n] [--animated n] [--tier high|medium|low] [--platform-family desktop|mobile] [--frames n] [--json]", &jage::ui::world_ui_command, {.values = "camera scale at labels texts panels animated tier platform-family"}});
JAGE_TEST_SCENE_PROBE("world", "ui", &jage::ui::probe_world);
