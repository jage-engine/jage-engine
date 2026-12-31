// The scene clipmap's debug view in the viewport (manual 15, "Scene clipmap"); the CLI and MCP reach it as viewport.clipmap.
#include <optional>
#include <string>

#include "jage/assets/image.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

CommandResult viewport_clipmap(Session& s, const CommandArgs& a);
CommandResult viewport_gi(Session& s, const CommandArgs& a);

CommandResult gi_state(Session& s, const CommandArgs& a, bool gather) {
    SceneView& v = scene_view(s);
    if (gather) {
        std::string issue;
        std::uint64_t w = v.width(), h = v.height();
        if (!a.whole("width", w, 8, 8192, w, issue) || !a.whole("height", h, 8, 8192, h, issue)) return CommandResult::fail(issue);
        v.set_size(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
    }
    const std::string view = a.str("view");
    std::uint32_t mode = v.debug_view();
    if (view == "off" || view == "lit") mode = 0;
    else if (gather && view == "irradiance") mode = 42;
    else if (gather && view == "rays") mode = 43;
    else if (gather && view == "history") mode = 44;
    else if (gather && view != "bounce" && !view.empty()) return CommandResult::fail("view must be lit, irradiance, rays, history or bounce");
    else if (view == "visibility") mode = 15;
    else if (view == "levels") mode = 16;
    else if (view == "radiance") mode = 17;
    else if (view == "bounce") mode = 45;
    else if (!view.empty()) return CommandResult::fail("view must be lit, visibility, levels, radiance or bounce");
    const auto set_tier = [&](int tier) {
        v.set_gi_tier(gather ? tier : -1);
        v.set_clipmap_tier(gather ? -1 : tier);
    };
    v.set_debug_view(mode);
    if (const std::string tier = a.str("tier"); tier == "project") set_tier(-1);
    else if (!tier.empty()) {
        renderer::SceneClipmapTier t = renderer::SceneClipmapTier::Off;
        if (!renderer::parse_scene_clipmap_tier(tier, t)) return CommandResult::fail("tier must be project, off, low, medium or high");
        set_tier(static_cast<int>(t));
    }
    std::uint64_t frames = 1;
    std::string error;
    if (!a.whole("frames", 1, 1, 100000, frames, error)) return CommandResult::fail(error);
    if (gather && !v.wait_for_sky_light(error)) return CommandResult::fail(error);
    for (std::uint64_t i = 0; i < frames; ++i) if (!v.render_now(error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("debug_view", Value(static_cast<std::int64_t>(mode)));
    renderer::Renderer* r = v.renderer();
    const renderer::SceneClipmap* clipmap = r != nullptr ? r->scene_clipmap() : nullptr;
    if (clipmap == nullptr) {
        o.emplace_back("tier", Value("off"));
    } else {
        const renderer::SceneClipmapStats& st = clipmap->stats();
        o.emplace_back("tier", Value(std::string(renderer::scene_clipmap_tier_name(st.tier))));
        if (!st.reason.empty()) o.emplace_back("reason", Value(st.reason));
        o.emplace_back("levels", Value(static_cast<std::int64_t>(st.levels)));
        o.emplace_back("settled", Value(st.settled));
        o.emplace_back("static_sources", Value(static_cast<std::int64_t>(st.sources)));
        o.emplace_back("dynamic_boxes", Value(static_cast<std::int64_t>(st.boxes)));
        o.emplace_back("bricks_pending", Value(static_cast<std::int64_t>(st.bricks_pending)));
        o.emplace_back("gpu_bytes", Value(static_cast<std::int64_t>(st.gpu_bytes)));
        o.emplace_back("cpu_bytes", Value(static_cast<std::int64_t>(st.cpu_bytes)));
        o.emplace_back("light_bricks", Value(static_cast<std::int64_t>(st.light_bricks)));
        o.emplace_back("light_active", Value(static_cast<std::int64_t>(st.light_active)));
        o.emplace_back("light_walks_owed", Value(static_cast<std::int64_t>(st.light_walks_owed)));
        o.emplace_back("light_events", Value(static_cast<std::int64_t>(st.light_events)));
        o.emplace_back("light_event_bricks", Value(static_cast<std::int64_t>(st.light_event_bricks)));
        o.emplace_back("light_moving_bricks", Value(static_cast<std::int64_t>(st.light_moving_bricks)));
        Array valid;
        for (std::uint32_t l = 0; l < st.levels; ++l) {
            Array box;
            for (const std::int32_t c : st.valid[l]) box.emplace_back(Value(static_cast<std::int64_t>(c)));
            valid.emplace_back(Value(std::move(box)));
        }
        o.emplace_back("valid_cells", Value(std::move(valid)));
    }
    if (gather && r != nullptr) {
        const auto& st = r->stats();
        o.emplace_back("final_gather", Value(std::string(renderer::final_gather_name(st.final_gather))));
        o.emplace_back("gather_reason", Value(std::string(st.final_gather_reason)));
        o.emplace_back("trace_width", Value(static_cast<std::int64_t>(st.gi_trace_width)));
        o.emplace_back("trace_height", Value(static_cast<std::int64_t>(st.gi_trace_height)));
        o.emplace_back("history_used", Value(st.gi_history_used));
        o.emplace_back("gather_bytes", Value(static_cast<std::int64_t>(st.gi_gpu_bytes)));
    }
    if (const std::string out = a.str("out"); !out.empty()) {
        if (std::optional<CommandResult> later = picture_later(s, "scene", a, gather ? &viewport_gi : &viewport_clipmap)) return std::move(*later);
        std::vector<std::uint8_t> rgba;
        if (!v.read_whole(rgba, error)) return CommandResult::fail(error);
        say_lacks(s, "scene", o);
        assets::Image img;
        img.width = v.width(); img.height = v.height(); img.pixels = std::move(rgba);
        std::string file;
        if (!write_project_output(s, out, assets::encode_png(img), file, error)) return CommandResult::fail(error);
        o.emplace_back("out", Value(file));
    }
    return CommandResult::success(Value(std::move(o)));
}

CommandResult viewport_clipmap(Session& s, const CommandArgs& a) { return gi_state(s, a, false); }
CommandResult viewport_gi(Session& s, const CommandArgs& a) { return gi_state(s, a, true); }

constexpr CommandParam kGi[] = {{"view", "string", "lit, irradiance, rays, history or bounce", false},
    {"tier", "string", "project, off, low, medium or high", false},
    {"width", "number", "target width in pixels", false}, {"height", "number", "target height in pixels", false},
    {"frames", "number", "frames before reading the view, counted once the clipmap's first level is in (1)", false}, {"out", "string", "PNG relative to the project", false}};

constexpr CommandParam kClipmap[] = {{"view", "string", "lit, visibility (the sky visibility), levels (the level a point reads), bounce (cell irradiance) or radiance (its cell's); absent keeps the current", false},
    {"tier", "string", "project (the project's setting), off, low, medium or high: the tier the viewport draws with; absent keeps the current", false},
    {"frames", "number", "frames rendered before the answer, so the clipmap can build (1)", false}, {"out", "string", "a PNG of the frame, relative to the project", false}};
}  // namespace

JAGE_EDITOR_COMMAND("viewport.gi", "Indirect Lighting View", "View", "", "show indirect light, ray outcomes or history and report the active path, trace size, light walk and memory", kGi, &viewport_gi, true, true, false, None);

JAGE_EDITOR_COMMAND("viewport.clipmap", "Scene Clipmap View", "View", "", "shows the scene clipmap in the viewport (sky visibility, levels, radiance or bounce) and reports its tier, levels, valid cells, light walk, memory and whether it has settled", kClipmap, &viewport_clipmap, true, true, false, None);

}  // namespace jage::editor
