// The sun shadow cache's debug view in the viewport (manual 15, "Sun shadow cache: debug view, CLI and MCP"); the CLI and MCP reach it as viewport.shadow_cache.
#include <optional>
#include <string>
#include <vector>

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

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

CommandResult viewport_shadow_cache(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    const std::string view = a.str("view");
    std::uint32_t mode = v.debug_view();
    if (view == "off" || view == "lit") mode = 0;
    else if (view == "levels") mode = renderer::kSunCacheDebugView;
    else if (!view.empty()) return CommandResult::fail("view must be lit or levels");
    v.set_debug_view(mode);
    std::uint64_t frames = 1;
    std::string error;
    if (!a.whole("frames", 1, 1, 100000, frames, error)) return CommandResult::fail(error);
    for (std::uint64_t i = 0; i < frames; ++i) {
        if (i > 0) v.redraw();
        if (!v.render_now(error)) return CommandResult::fail(error);
    }
    renderer::Renderer* r = v.renderer();
    if (r == nullptr) return CommandResult::fail("the viewport has no renderer");
    const renderer::SunShadowState st = r->sun_shadow_state();
    Object o;
    o.emplace_back("debug_view", whole(mode));
    o.emplace_back("cache", Value(st.cache));
    o.emplace_back("update", whole(st.update));
    o.emplace_back("atlas", whole(st.atlas));
    o.emplace_back("levels_drawn", whole(st.drawn));
    o.emplace_back("levels_kept", whole(st.kept));
    o.emplace_back("levels_scrolled", whole(st.scrolled));
    o.emplace_back("moving_drawn", whole(st.moving));
    o.emplace_back("moving_kept", whole(st.moving_kept));
    o.emplace_back("strips", whole(st.strips));
    o.emplace_back("rects", whole(st.rects));
    o.emplace_back("picks", whole(st.picks));
    o.emplace_back("casters", whole(st.casters));
    o.emplace_back("texels", whole(st.texels));
    o.emplace_back("turns", whole(st.turns));
    Array suns;
    for (const renderer::SunShadowLightState& sun : st.suns) {
        Array levels;
        for (const renderer::SunShadowLevelState& l : sun.levels) {
            Object e;
            e.emplace_back("size", whole(l.size));
            e.emplace_back("tile", Value(Array{whole(l.x), whole(l.y)}));
            e.emplace_back("radius", Value(static_cast<double>(l.radius)));
            e.emplace_back("texel", Value(static_cast<double>(l.texel)));
            e.emplace_back("draw", Value(renderer::sun_level_draw_name(l.draw)));
            e.emplace_back("strips", whole(l.strips));
            e.emplace_back("rects", whole(l.rects));
            e.emplace_back("moving", Value(l.moving));
            e.emplace_back("moving_drawn", Value(l.moving_drawn));
            levels.emplace_back(Value(std::move(e)));
        }
        Object e;
        e.emplace_back("entity", Value(v.owner_of(sun.entity).str()));
        e.emplace_back("levels", Value(std::move(levels)));
        suns.emplace_back(Value(std::move(e)));
    }
    o.emplace_back("suns", Value(std::move(suns)));
    if (const std::string out = a.str("out"); !out.empty()) {
        if (std::optional<CommandResult> later = picture_later(s, "scene", a, &viewport_shadow_cache)) return std::move(*later);
        std::vector<std::uint8_t> rgba;
        if (!v.read_whole(rgba, error)) return CommandResult::fail(error);
        say_lacks(s, "scene", o);
        assets::Image img;
        img.width = v.width(); img.height = v.height(); img.pixels = std::move(rgba);
        std::string file;
        if (!write_project_output(s, out, assets::encode_png(img), file, error)) return CommandResult::fail("out: " + error);
        o.emplace_back("out", Value(file));
    }
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kShadowCache[] = {{"view", "string", "lit, or levels (each surface in the colour of what its sun level did: drawn red, scrolled yellow, kept blue, a moving tile in magenta stripes); absent keeps the current", false},
    {"frames", "number", "frames rendered before the answer, each drawn although the view stands (1)", false}, {"out", "string", "a PNG path for the frame; a relative one is under the project", false}};
}  // namespace

JAGE_EDITOR_COMMAND("viewport.shadow_cache", "Sun Shadow Cache View", "View", "", "shows what the sun's shadow levels did this frame in the viewport (drawn, scrolled, kept, moving tiles) and reports each level and the frame's counts", kShadowCache, &viewport_shadow_cache, true, true, false, None);

}  // namespace jage::editor
