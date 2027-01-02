#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ed = jage::editor;
namespace r = jage::renderer;
namespace ui = jage::ui;

struct Studio : ed::CommandState {
    jage::ecs::World world;
    r::ExtractedCamera camera{};
    std::uint64_t revision = 1;
    unsigned draws = 0, starts = 0;
    bool available = false;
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
    void build(ed::Session&, ui::Element& root) override {
        auto& image = ed::add_child(root, "Image", "studio-picture");
        image.set_attribute("src", "studio:front");
        image.set_inline_property("width", "160px");
        image.set_inline_property("height", "96px");
    }
};

std::unique_ptr<ed::Panel> make_studio() { return std::make_unique<StudioPanel>(); }
}  // namespace

JAGE_EDITOR_PANEL(.id = "test.studio", .title = "Studio", .make = &make_studio, .chapter = 14);
JAGE_EDITOR_VIEW_SOURCE("studio", &describe, &prepare);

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
