// The local light shadows' debug view in the viewport (manual 15, "Local light shadows"); the CLI and MCP reach it as viewport.local_shadows.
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

Value tiles(const std::uint32_t* x, const std::uint32_t* y, std::uint32_t n) {
    Array a;
    for (std::uint32_t i = 0; i < n; ++i) { Array p; p.emplace_back(Value(static_cast<std::int64_t>(x[i]))); p.emplace_back(Value(static_cast<std::int64_t>(y[i]))); a.emplace_back(Value(std::move(p))); }
    return Value(std::move(a));
}

bool write_png(Session& s, const std::string& out, std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t> rgba, std::string& file, std::string& error) {
    assets::Image img;
    img.width = w; img.height = h; img.pixels = std::move(rgba);
    return write_project_output(s, out, assets::encode_png(img), file, error);
}

CommandResult viewport_local_shadows(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    const std::string view = a.str("view");
    std::uint32_t mode = v.debug_view();
    if (view == "off" || view == "lit") mode = 0;
    else if (view == "faces") mode = renderer::kLocalShadowDebugView;
    else if (!view.empty()) return CommandResult::fail("view must be lit or faces");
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
    const renderer::LocalShadowState st = r->local_shadow_state();
    Object o;
    o.emplace_back("debug_view", Value(static_cast<std::int64_t>(mode)));
    o.emplace_back("atlas", Value(static_cast<std::int64_t>(st.atlas)));
    o.emplace_back("atlas_cap", Value(static_cast<std::int64_t>(st.atlas_cap)));
    o.emplace_back("face_cap", Value(static_cast<std::int64_t>(st.face_cap)));
    o.emplace_back("update_texels", Value(static_cast<std::int64_t>(st.update_texels)));
    o.emplace_back("moving_interval", Value(static_cast<std::int64_t>(st.moving_interval)));
    o.emplace_back("texels_drawn", Value(static_cast<std::int64_t>(st.texels_drawn)));
    o.emplace_back("views_drawn", Value(static_cast<std::int64_t>(st.views_drawn)));
    o.emplace_back("views_cached", Value(static_cast<std::int64_t>(st.views_cached)));
    o.emplace_back("views_waiting", Value(static_cast<std::int64_t>(st.views_deferred)));
    o.emplace_back("views_moving", Value(static_cast<std::int64_t>(st.views_moving)));
    o.emplace_back("lights_shrunk", Value(static_cast<std::int64_t>(st.lights_shrunk)));
    o.emplace_back("lights_folded", Value(static_cast<std::int64_t>(st.lights_folded)));
    Array lights;
    for (const renderer::LocalShadowLightState& l : st.lights) {
        Object e;
        e.emplace_back("entity", Value(v.owner_of(l.entity).str()));
        e.emplace_back("kind", Value(l.kind == renderer::LightKind::Spot ? "spot" : "point"));
        e.emplace_back("face", Value(static_cast<std::int64_t>(l.face)));
        e.emplace_back("asked", Value(static_cast<std::int64_t>(l.asked)));
        e.emplace_back("shrunk", Value(l.shrunk));
        e.emplace_back("drawn", Value(l.drawn));
        e.emplace_back("tiles", tiles(l.x, l.y, l.faces));
        e.emplace_back("moving_drawn", Value(l.moving_drawn));
        e.emplace_back("moving_tiles", tiles(l.mx, l.my, l.moving_faces));
        lights.emplace_back(Value(std::move(e)));
    }
    o.emplace_back("lights", Value(std::move(lights)));
    if (!a.str("out").empty() || !a.str("atlas_out").empty())
        if (std::optional<CommandResult> later = picture_later(s, "scene", a, &viewport_local_shadows)) return std::move(*later);
    if (const std::string out = a.str("out"); !out.empty()) {
        std::vector<std::uint8_t> rgba;
        if (!v.read_whole(rgba, error)) return CommandResult::fail(error);
        say_lacks(s, "scene", o);
        std::string file;
        if (!write_png(s, out, v.width(), v.height(), std::move(rgba), file, error)) return CommandResult::fail("out: " + error);
        o.emplace_back("out", Value(file));
    }
    if (const std::string out = a.str("atlas_out"); !out.empty()) {
        std::vector<float> depths;
        std::uint32_t side = 0, map_side = 0;
        if (!r->read_local_shadow_atlas(depths, side)) return CommandResult::fail("no local shadow atlas: no spot or point light has a tile");
        std::vector<std::uint8_t> rgba;
        renderer::local_shadow_atlas_map(st, depths, side, 1024, rgba, map_side);
        std::string file;
        if (!write_png(s, out, map_side, map_side, std::move(rgba), file, error)) return CommandResult::fail("atlas_out: " + error);
        o.emplace_back("atlas_out", Value(file));
    }
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kLocalShadows[] = {{"view", "string", "lit, or faces (each surface in its local light's face colour, dim where the tile kept its depths, a moving layer in magenta stripes); absent keeps the current", false},
    {"frames", "number", "frames rendered before the answer, each drawn although the view stands (1)", false}, {"out", "string", "a PNG path for the frame; a relative one is under the project", false},
    {"atlas_out", "string", "a PNG path for the local atlas, a relative one under the project: depths in grey, tiles framed in their face colour, moving layers in magenta", false}};
}  // namespace

JAGE_EDITOR_COMMAND("viewport.local_shadows", "Local Shadows View", "View", "", "shows the spot and point lights' shadow faces in the viewport and reports the local atlas: each light's face, tiles and what drew, and the budget", kLocalShadows, &viewport_local_shadows, true, true, false, None);

}  // namespace jage::editor
