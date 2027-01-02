#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/file.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "view_sources.hpp"

namespace {
namespace ed = jage::editor;
namespace r = jage::renderer;
namespace ui = jage::ui;

struct Studio : ed::CommandState {
    jage::ecs::World world;
    r::ExtractedCamera camera{};
    std::uint64_t revision = 1;
    unsigned draws = 0, starts = 0;
    bool available = true;
};

Studio& studio(ed::Session& s) {
    auto& state = s.command_state("test.studio");
    if (!state) state = std::make_unique<Studio>();
    return static_cast<Studio&>(*state);
}

ed::ViewInfo describe(ed::Session& s, std::string_view, bool available) {
    Studio& scene = studio(s);
    scene.available = available;
    return {160, 96, scene.revision};
}

jage::ecs::World* prepare(ed::Session& s, std::string_view source, ed::ViewFrame frame) {
    Studio& scene = studio(s);
    JAGE_CHECK(source == "studio:front");
    JAGE_CHECK(frame.settings.width == 160 && frame.settings.height == 96);
    ++scene.draws;
    if (frame.first) ++scene.starts;
    scene.camera.valid = true;
    scene.camera.camera.clear_flags = r::CameraClearFlags::SolidColor;
    scene.camera.camera.clear_color = {0.01f, 0.9f, 0.02f, 1};
    frame.settings.view = &scene.camera;
    return &scene.world;
}

class StudioPanel final : public ed::Panel {
public:
    std::string_view id() const noexcept override { return "test.studio"; }
    void build(ed::Session& s, ui::Element& root) override {
        auto& image = ed::add_child(root, "Image", "studio-picture");
        image.set_attribute("src", "studio:front");
        image.set_inline_property("width", "160px");
        image.set_inline_property("height", "96px");
        if (s.find_command_state("test.showroom")) {
            auto& second = ed::add_child(root, "Image", "sample-picture");
            second.set_attribute("src", "sample:head");
            second.set_inline_property("width", "224px");
            second.set_inline_property("height", "160px");
        }
    }
};

std::unique_ptr<ed::Panel> make_studio() { return std::make_unique<StudioPanel>(); }
}  // namespace

JAGE_EDITOR_PANEL(.id = "test.studio", .title = "Studio", .make = &make_studio, .chapter = 14);
JAGE_EDITOR_VIEW_SOURCE("studio", &describe, &prepare);

namespace {
std::uint64_t fallback_revision(ed::Session& s, std::string_view, bool) { return studio(s).revision; }

bool fallback(ed::Session& s, std::string_view, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& pixels) {
    JAGE_CHECK(!studio(s).available);
    width = height = 1;
    pixels = {35, 91, 39, 255};
    return true;
}
}  // namespace

JAGE_EDITOR_IMAGE_SOURCE("studio", &fallback_revision, &fallback);

JAGE_TEST(view_sources, without_a_device_the_module_can_supply_pixels_instead) {
    ed::Session session;
    ed::EditorImageProvider images(session);
    ui::TextureRef ref;
    JAGE_CHECK(images.resolve("studio:front", ref, nullptr));
    JAGE_CHECK(!studio(session).available && studio(session).draws == 0);
    const auto uploads = images.take_pending();
    const std::vector<std::uint8_t> expected{35, 91, 39, 255};
    JAGE_CHECK(uploads.size() == 1 && uploads.front().key == ref.key && uploads.front().rgba == expected);
    JAGE_CHECK(ref.width == 1 && ref.height == 1);
}

JAGE_TEST(view_sources, a_registered_window_paints_its_camera_once_and_sleeps_when_hidden) {
    jage::test::TempDir project("module-window", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project.path(), "Studio", error));
    ed::Session s;
    ed::EditorApp app(s, true);
    if (!app.init(error)) { JAGE_CHECK(false); return; }
    app.set_size(960, 600);
    JAGE_CHECK(app.open_project(project.path(), error));
    JAGE_CHECK(app.layout().dock("test.studio", "viewport", ed::DockEdge::Center));
    JAGE_CHECK(app.show_panel("test.studio"));
    JAGE_CHECK(app.frame(0.016f));
    Studio& scene = studio(s);
    JAGE_CHECK(scene.draws == 0);
    if (app.host().device()->capabilities().backend == jage::rhi::Backend::Null) return;
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(app.screenshot(pixels, error));
    JAGE_CHECK(scene.draws > 0 && scene.starts == 1 && scene.available);
    JAGE_CHECK(jage::core::latest_value("editor.view.studio:front", false) >= 0);
    auto* image = app.main_window().doc->root().find("studio-picture");
    JAGE_CHECK(image != nullptr);
    if (!image) return;
    const auto box = image->box().world;
    const auto at = (static_cast<std::size_t>(box.y + box.height / 2) * 960 + static_cast<std::size_t>(box.x + box.width / 2)) * 4;
    JAGE_CHECK(at + 3 < pixels.size() && pixels[at + 1] > 170 && pixels[at] < 80 && pixels[at + 2] < 90);
    const auto draws = scene.draws;
    JAGE_CHECK(app.screenshot(pixels, error) && scene.draws == draws);
    image->set_inline_property("display", "none");
    ++scene.revision;
    JAGE_CHECK(app.screenshot(pixels, error) && scene.draws == draws);
    image->set_inline_property("display", "flex");
    JAGE_CHECK(app.screenshot(pixels, error) && scene.draws > draws);
    JAGE_CHECK(scene.starts == 1);
}

namespace {
struct Sample {
    jage::ecs::World world;
    jage::ecs::Entity camera;
    std::uint64_t hair = 0, colour = 0, applied = 0;

    static r::RenderSettings settings() {
        auto result = r::test_scene_settings();
        result.width = 224;
        result.height = 160;
        result.msaa = 1;
        result.post = false;
        result.skin_scatter = r::SkinScatterTier::High;
        return result;
    }

    void build(r::Renderer& renderer) {
        using jage::scene::Transform;
        const auto place = [&](std::uint64_t mesh, std::uint64_t material, jage::schema::Vec3 at) {
            const auto part = world.create<Transform, r::MeshRenderer>();
            world.get<Transform>(part)->position = at;
            world.get<r::MeshRenderer>(part)->mesh.id = mesh;
            world.get<r::MeshRenderer>(part)->material.id = material;
        };
        r::DiffusionProfile profile;
        profile.scatter_distance = 0.006f;
        profile.thickness_remap = {0, 0.025f};
        profile.transmission_tint = {1, 0.5f, 0.3f};
        renderer.materials().bind_diffusion_profile("profile.diffusion.json", profile, &renderer.textures());
        constexpr std::array<std::uint8_t, 16> mask{0, 0, 0, 255, 40, 40, 40, 255, 128, 128, 128, 255, 255, 255, 255, 255};
        (void)renderer.textures().add_rgba8("thickness", 2, 2, mask, false, jage::rhi::BindlessResidency::Window);
        r::MaterialAsset skin;
        skin.name = "skin";
        skin.shader = "Lit";
        skin.surface.skin = true;
        skin.surface.base_color = {0.83f, 0.51f, 0.3f, 1};
        skin.surface.diffusion_profile = jage::schema::intern("profile.diffusion.json");
        skin.textures["_ThicknessMap"] = "thickness";
        std::vector<std::string> issues;
        renderer.bind_material(101, r::add_material_asset(renderer.materials(), renderer.textures(), "skin", skin, {}, issues));
        JAGE_CHECK(issues.empty());
        renderer.bind_mesh(102, renderer.meshes().add_primitive("head", r::make_sphere(0.45f, 40, 24)));
        place(102, 101, {0, 0.45f, 0});
        renderer.bind_mesh(103, renderer.meshes().add_primitive("ground", r::make_plane(6, 2)));
        place(103, renderer.create_material("floor", r::RuntimeMaterial("Lit")), {});
        hair = renderer.create_mesh("strands");
        colour = renderer.create_material("hair", r::RuntimeMaterial("Lit"));
        place(hair, colour, {0, 0.45f, 0});
        const auto sun = world.create<Transform, r::Light>();
        world.get<Transform>(sun)->rotation = r::quat_from_euler_degrees(-40, 55, 0);
        auto& light = *world.get<r::Light>(sun);
        light.kind = r::LightKind::Directional;
        light.shadows = true;
        r::set_reference_intensity(light, 0.9f);
        const auto sky = world.create<r::Environment>();
        world.get<r::Environment>(sky)->ambient_mode = r::AmbientMode::Trilight;
        world.get<r::Environment>(sky)->ambient_sky_color = {0.15f, 0.24f, 0.35f, 1};
        camera = world.create<Transform, r::Camera>();
        world.get<Transform>(camera)->position = {0, 1.15f, 2};
        world.get<Transform>(camera)->rotation = r::quat_from_euler_degrees(-16, 0, 0);
        world.get<r::Camera>(camera)->fov = 43;
        world.advance_tick();
    }

    void set_strands(r::Renderer& renderer, std::uint64_t revision) {
        if (applied == revision) return;
        applied = revision;
        std::vector<jage::schema::Vec3> positions;
        std::vector<std::uint32_t> indices;
        const float height = revision >= 2 ? 0.64f : 0.47f;
        for (int i = -7; i <= 7; ++i) {
            const auto base = static_cast<std::uint32_t>(positions.size());
            const float x = static_cast<float>(i) * 0.043f;
            const float y = height - x * x;
            positions.insert(positions.end(), {{x - 0.02f, y - 0.29f, 0.33f}, {x + 0.02f, y - 0.29f, 0.33f}, {x + 0.075f, y, 0.13f}});
            indices.insert(indices.end(), {base, base + 1, base + 2});
        }
        auto& mesh = *renderer.dynamic_mesh(hair);
        JAGE_CHECK(mesh.set_positions(positions) && mesh.set_indices(indices) && mesh.recalculate_normals());
        const jage::schema::Color tint = revision == 3 ? jage::schema::Color{0.02f, 0.8f, 0.2f, 1} : jage::schema::Color{0.11f, 0.025f, 0.01f, 1};
        JAGE_CHECK(renderer.runtime_material(colour)->set_color("_BaseColor", tint));
    }
};

struct Showroom : ed::CommandState {
    std::unique_ptr<Sample> sample;
    std::uint64_t ready = 1, wanted = 1;
    unsigned builds = 0;
};

Showroom& showroom(ed::Session& s) {
    auto& state = s.command_state("test.showroom");
    if (!state) state = std::make_unique<Showroom>();
    return static_cast<Showroom&>(*state);
}

ed::ViewInfo sample_info(ed::Session& s, std::string_view, bool) {
    return {224, 160, showroom(s).ready};
}

jage::ecs::World* show_sample(ed::Session& s, std::string_view, ed::ViewFrame frame) {
    auto& room = showroom(s);
    if (frame.first) {
        room.sample = std::make_unique<Sample>();
        room.sample->build(frame.renderer);
        ++room.builds;
    }
    if (room.ready < room.wanted) return nullptr;
    room.sample->set_strands(frame.renderer, room.wanted);
    frame.settings = Sample::settings();
    frame.settings.frame_camera = room.sample->camera.id();
    return &room.sample->world;
}

std::vector<std::uint8_t> region(ed::EditorApp& app, const char* name, const std::vector<std::uint8_t>& pixels) {
    const auto* picture = app.main_window().doc->root().find(name);
    if (!picture) return {};
    const auto box = picture->box().world;
    const auto stride = app.main_window().width * 4;
    const auto width = static_cast<std::size_t>(box.width + 0.5f) * 4;
    const auto height = static_cast<std::size_t>(box.height + 0.5f);
    const auto start = static_cast<std::size_t>(box.y + 0.5f) * stride + static_cast<std::size_t>(box.x + 0.5f) * 4;
    std::vector<std::uint8_t> out;
    for (std::size_t y = 0; y < height; ++y) {
        const auto p = start + stride * y;
        if (p + width > pixels.size()) return {};
        out.insert(out.end(), pixels.data() + p, pixels.data() + p + width);
    }
    return out;
}

std::size_t changed(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return a.size() + b.size();
    std::size_t pixels = 0;
    for (std::size_t i = 0; i < a.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
            if (std::abs(int(a[i + c]) - int(b[i + c])) > 3) { ++pixels; break; }
        }
    }
    return pixels;
}
}  // namespace

JAGE_EDITOR_VIEW_SOURCE("sample", &sample_info, &show_sample);

JAGE_TEST(view_sources, two_worlds_match_the_scene_and_only_the_changed_mesh_and_material_move) {
    jage::test::TempDir project("module-two-views", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project.path(), "Showroom", error));
    ed::Session s;
    ed::EditorApp app(s, true);
    if (!app.init(error)) { JAGE_CHECK(false); return; }
    app.set_size(1280, 900);
    JAGE_CHECK(app.open_project(project.path(), error));
    JAGE_CHECK(app.layout().dock("test.studio", "viewport", ed::DockEdge::Center));
    JAGE_CHECK(app.show_panel("test.studio"));
    JAGE_CHECK(app.layout().maximise("test.studio"));  // integer origin for the one-to-one pixel comparison
    auto& room = showroom(s);
    JAGE_CHECK(app.frame(0.016f));
    auto& device = *app.host().device();
    if (device.capabilities().backend == jage::rhi::Backend::Null) return;
    const auto displays = [&] {
        unsigned count = 0;
        for (const auto& allocation : device.memory_by_name()) {
            if (allocation.kind == jage::rhi::MemoryUse::Kind::Texture && !allocation.deferred && allocation.name == "editor-view-display") count += allocation.count;
        }
        return count;
    };
    const auto before = displays();
    std::vector<std::uint8_t> pixels;
    const auto draw = [&] {
        JAGE_CHECK(app.screenshot(pixels, error));
        return region(app, "sample-picture", pixels);
    };
    const auto original = draw();
    JAGE_CHECK(room.builds == 1 && studio(s).starts == 1);
    const auto calls = studio(s).draws;
    const auto other = region(app, "studio-picture", pixels);
    JAGE_CHECK(original.size() == 224 * 160 * 4 && other.size() == 160 * 96 * 4);
    JAGE_CHECK(displays() == before + 2);
    {
        r::Renderer reference(device);
        if (!reference.init(error)) { JAGE_CHECK(false); return; }
        Sample scene;
        scene.build(reference);
        scene.set_strands(reference, 1);
        auto settings = Sample::settings();
        settings.frame_camera = scene.camera.id();
        std::vector<std::uint8_t> expected;
        JAGE_CHECK(reference.render_to_image(scene.world, settings, expected, error));
        const auto frames = reference.still_frames();
        for (std::uint32_t i = 1; i < frames; ++i) JAGE_CHECK(reference.render_to_image(scene.world, settings, expected, error));
        JAGE_CHECK(reference.stats().forward_skin_pass);
        const auto save = [&](const char* path, const std::vector<std::uint8_t>& image) {
            if (image.size() != 224 * 160 * 4) return;
            jage::assets::Image file;
            file.width = 224;
            file.height = 160;
            file.pixels = image;
            JAGE_CHECK(jage::platform::write_file(path, jage::assets::encode_png(file)));
        };
        save("module-panel.png", original);
        save("module-scene.png", expected);
        JAGE_CHECK(expected.size() == original.size() && changed(original, expected) < 20);
        settings.shadows = false;
        std::vector<std::uint8_t> flat;
        JAGE_CHECK(reference.render_to_image(scene.world, settings, flat, error) && changed(expected, flat) > 50);
    }
    room.wanted = 2;
    room.ready = 0;
    JAGE_CHECK(draw() == original);
    room.ready = 2;
    const auto taller = draw();
    JAGE_CHECK(taller.size() == original.size() && changed(taller, original) > 80);
    room.wanted = room.ready = 3;
    const auto green = draw();
    JAGE_CHECK(green.size() == original.size() && changed(green, taller) > 80);
    JAGE_CHECK(room.builds == 1 && studio(s).draws == calls && region(app, "studio-picture", pixels) == other);
    JAGE_CHECK(app.layout().close("test.studio") && app.show_panel("viewport") && app.frame(0.016f));
    JAGE_CHECK(displays() == before);
    JAGE_CHECK(app.layout().dock("test.studio", "viewport", ed::DockEdge::Center));
    JAGE_CHECK(app.layout().maximise("test.studio"));
    JAGE_CHECK(app.show_panel("test.studio") && app.frame(0.016f));
    JAGE_CHECK(draw() == green && room.builds == 2);
    s.close_project();
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(displays() == before);
}

JAGE_TEST(view_sources, live_draw_does_not_wait_for_loading_or_read_the_picture_back) {
    ed::Session session;
    ed::EditorApp app(session, true);
    std::string error;
    if (!app.init(error)) { JAGE_CHECK(false); return; }
    auto& device = *app.host().device();
    if (device.capabilities().backend == jage::rhi::Backend::Null) return;
    auto& window = app.main_window();
    auto& canvas = *app.host().renderer();
    ed::EditorImageProvider images(session);
    auto& views = images.views();
    views.use_device(&device);
    auto& room = showroom(session);
    ui::TextureRef ref;
    JAGE_CHECK(images.resolve("sample:head", ref, nullptr));
    ui::DrawList visible, clipped;
    visible.image({0, 0, 224, 160}, ref, {1, 1, 1, 1});
    clipped.push_clip({300, 0, 80, 80});
    clipped.image({0, 0, 224, 160}, ref, {1, 1, 1, 1});
    clipped.pop_clip();
    const auto frame = [&](const ui::DrawList& list) {
        const jage::core::FrameThread thread("window view");
        views.begin_frame();
        views.painted(window, list);
        device.begin_frame();
        canvas.begin_frame();
        views.draw(canvas);
        device.end_frame();
    };
    jage::core::reset_frame_load_waits();
    frame(clipped);
    JAGE_CHECK(room.builds == 0 && !views.stale(window));
    const auto settle = [&] {
        const jage::test::HangDeadline deadline;
        do {
            frame(visible);
            if (room.builds && !views.stale(window)) break;
            jage::platform::sleep_ns(1'000'000);
        } while (deadline.open());
        JAGE_CHECK(!views.stale(window) && room.builds == 1);
    };
    settle();
    const auto first = views.texture("sample:head");
    JAGE_CHECK(first.valid() && device.alive(first));
    JAGE_CHECK(images.take_pending().empty());
    room.wanted = 2;
    room.ready = 0;
    JAGE_CHECK(views.stale(window));
    frame(visible);
    JAGE_CHECK(views.texture("sample:head") == first && !views.stale(window));
    room.ready = 2;
    settle();
    JAGE_CHECK(room.sample && room.sample->applied == 2 && views.texture("sample:head") == first);
    JAGE_CHECK(jage::core::frame_load_waits().count == 0 && images.take_pending().empty());
    views.retain({}, &canvas);
    JAGE_CHECK(!device.alive(first));
}
