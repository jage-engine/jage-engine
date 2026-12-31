// The traced reflections in the viewport (manual 15, "Traced reflections"); the CLI and MCP reach them as viewport.reflections.
#include <string>

#include "jage/assets/image.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::editor {
void link_reflections_editor_commands() noexcept;

namespace {
using core::json::Object;
using core::json::Value;

CommandResult viewport_reflections(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    const std::string view = a.str("view");
    std::uint32_t mode = v.debug_view();
    if (view == "lit") mode = 0;
    else if (view == "light") mode = renderer::kReflectionLightDebugView;
    else if (view == "source") mode = renderer::kReflectionSourceDebugView;
    else if (view == "history") mode = renderer::kReflectionHistoryDebugView;
    else if (!view.empty()) return CommandResult::fail("view must be lit, light, source or history");
    renderer::ReflectionsTier tier = renderer::ReflectionsTier::Off;
    const std::string wanted = a.str("tier");
    if (!wanted.empty() && wanted != "project" && !renderer::parse_reflections_tier(wanted, tier)) return CommandResult::fail("tier must be project, off, half or full");
    std::uint64_t frames = 1;
    std::string error;
    if (!a.whole("frames", 1, 1, 100000, frames, error)) return CommandResult::fail(error);
    v.set_debug_view(mode);
    if (!wanted.empty()) v.set_reflections_tier(wanted == "project" ? -1 : static_cast<int>(tier));
    for (std::uint64_t i = 0; i < frames; ++i) if (!v.render_now(error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("debug_view", Value(static_cast<std::int64_t>(mode)));
    const renderer::ReflectionStats st = v.renderer() != nullptr ? v.renderer()->stats().reflections : renderer::ReflectionStats{};
    o.emplace_back("tier", Value(std::string(renderer::reflections_tier_name(st.tier))));
    o.emplace_back("reason", Value(std::string(st.reason)));
    o.emplace_back("width", Value(static_cast<std::int64_t>(st.width)));
    o.emplace_back("height", Value(static_cast<std::int64_t>(st.height)));
    o.emplace_back("history", Value(st.history));
    o.emplace_back("gpu_bytes", Value(static_cast<std::int64_t>(st.gpu_bytes)));
    if (const std::string out = a.str("out"); !out.empty()) {
        std::vector<std::uint8_t> rgba;
        if (!v.read_display(rgba, error)) return CommandResult::fail(error);
        assets::Image img;
        img.width = v.width(); img.height = v.height(); img.pixels = std::move(rgba);
        std::string file;
        if (!write_project_output(s, out, assets::encode_png(img), file, error)) return CommandResult::fail(error);
        o.emplace_back("out", Value(file));
    }
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kReflections[] = {{"view", "string", "lit, light (what the rays brought), source (screen green, clipmap red, probes and sky blue) or history (the frames gathered); absent keeps the current", false},
    {"tier", "string", "project (the project's setting), off, half or full: the tier the viewport draws with; absent keeps the current", false},
    {"frames", "number", "frames rendered before the answer, so the history can gather (1)", false}, {"out", "string", "a PNG of the frame, relative to the project", false}};
}  // namespace

void link_reflections_editor_commands() noexcept {}

JAGE_EDITOR_COMMAND("viewport.reflections", "Traced Reflections View", "View", "", "shows the traced reflections in the viewport (their light, where each ray ended, the frames gathered) and reports the tier that ran, why, the trace's size and memory", kReflections, &viewport_reflections, true, true, false, None);

}  // namespace jage::editor
