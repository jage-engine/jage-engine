#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

CommandResult viewport_aa(Session& session, const CommandArgs& args) {
    SceneView& view = scene_view(session);
    const std::string method = args.str("method");
    if (!method.empty()) {
        std::optional<renderer::AaMethod> choice;
        if (method == "none") choice = renderer::AaMethod::None;
        else if (method == "fxaa") choice = renderer::AaMethod::Fxaa;
        else if (method == "temporal") choice = renderer::AaMethod::Temporal;
        else if (method != "project") return CommandResult::fail("method must be project, none, fxaa or temporal");
        view.set_aa_method(choice);
    }
    if (const Value* sharpness = args.get("sharpness")) {
        std::optional<float> choice;
        if (sharpness->type() == core::json::Type::String && sharpness->as_string() == "project") {}
        else if (sharpness->is_number() && std::isfinite(sharpness->as_double()) && sharpness->as_double() >= 0 && sharpness->as_double() <= 1) choice = static_cast<float>(sharpness->as_double());
        else if (sharpness->type() == core::json::Type::String) {
            const std::string& value = sharpness->as_string();
            char* end = nullptr;
            const float parsed = std::strtof(value.c_str(), &end);
            if (end != value.c_str() + value.size() || !std::isfinite(parsed) || parsed < 0 || parsed > 1) return CommandResult::fail("sharpness must be project or a number from 0 to 1");
            choice = parsed;
        }
        else return CommandResult::fail("sharpness must be project or a number from 0 to 1");
        view.set_aa_sharpness(choice);
    }
    std::uint32_t mode = view.debug_view();
    const std::string debug = args.str("view");
    if (debug == "lit") mode = 0;
    else if (debug == "motion") mode = renderer::kMotionDebugView;
    else if (debug == "reactive") mode = renderer::kReactiveDebugView;
    else if (debug == "weight") mode = renderer::kHistoryWeightDebugView;
    else if (debug == "rejection") mode = renderer::kHistoryRejectionDebugView;
    else if (!debug.empty()) return CommandResult::fail("view must be lit, motion, reactive, weight or rejection");
    view.set_debug_view(mode);
    std::uint64_t frames = 1;
    std::string error;
    if (!args.whole("frames", 1, 1, 100000, frames, error)) return CommandResult::fail(error);
    for (std::uint64_t i = 0; i < frames; ++i) {
        view.redraw();
        if (!view.render_now(error)) return CommandResult::fail(error);
    }
    renderer::Renderer* renderer = view.renderer();
    if (renderer == nullptr) return CommandResult::fail("the viewport has no renderer");
    const renderer::RenderStats& stats = renderer->stats();
    const auto selected = static_cast<renderer::AaMethod>(stats.aa_method);
    Object result;
    result.emplace_back("method", Value(selected == renderer::AaMethod::Temporal ? "temporal" : selected == renderer::AaMethod::Fxaa ? "fxaa" : "none"));
    result.emplace_back("sharpness", Value(static_cast<double>(view.aa_sharpness())));
    result.emplace_back("debug_view", Value(static_cast<std::int64_t>(mode)));
    result.emplace_back("mip_bias", Value(static_cast<double>(stats.texture_lod_bias)));
    result.emplace_back("jitter_phase", Value(static_cast<std::int64_t>(stats.jitter_phase)));
    result.emplace_back("history_resets", Value(static_cast<std::int64_t>(stats.history_resets)));
    result.emplace_back("history_bytes", Value(static_cast<std::int64_t>(stats.aa_bytes)));
    result.emplace_back("history_valid", Value(stats.history_valid));
    if (method == "temporal" && selected != renderer::AaMethod::Temporal) result.emplace_back("reason", Value(std::string(renderer::feature_refusal(renderer->device().capabilities(), "aa.method"))));
    if (const std::string out = args.str("out"); !out.empty()) {
        if (std::optional<CommandResult> later = picture_later(session, "scene", args, &viewport_aa)) return std::move(*later);
        std::vector<std::uint8_t> rgba;
        if (!view.read_display(rgba, error)) return CommandResult::fail(error);
        say_lacks(session, "scene", result);
        assets::Image image;
        image.width = view.width(); image.height = view.height(); image.pixels = std::move(rgba);
        std::string file;
        if (!write_project_output(session, out, assets::encode_png(image), file, error)) return CommandResult::fail(error);
        result.emplace_back("out", Value(file));
    }
    return CommandResult::success(Value(std::move(result)));
}

constexpr CommandParam kAa[] = {
    {"method", "string", "project, none, fxaa or temporal; absent keeps the current choice", false},
    {"sharpness", "any", "project or a value from 0 to 1; absent keeps the current choice", false},
    {"view", "string", "lit, motion, reactive, weight or rejection; absent keeps the current view", false},
    {"frames", "number", "frames rendered before the answer (1)", false},
    {"out", "string", "a PNG of the frame, relative to the project", false}};
}  // namespace

JAGE_EDITOR_COMMAND("viewport.aa", "Anti-Aliasing View", "View", "", "sets the viewport's anti-aliasing method and sharpness, draws frames, and reports temporal history", kAa, &viewport_aa, true, true, false, None);

void link_aa_editor_commands() noexcept {}

}  // namespace jage::editor
