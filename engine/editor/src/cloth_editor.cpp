#include "cloth_editor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "jage/editor/asset_files.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/cloth.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/scene/commands.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::editor {
namespace {
using namespace core::json;
using renderer::PreparedCloth;

const scene::Entity* selected(Session& s, const CommandArgs& args) {
    const auto id = args.str("id", "primary");
    return s.active() ? s.active()->doc->find(id == "primary" ? s.primary() : scene::LocalId::parse(id)) : nullptr;
}

CommandResult write_asset(Session& s, const CommandArgs& args, const PreparedCloth& asset, scene::LocalId entity, std::size_t changed = 0) {
    const bool create = asset.id == 0;
    FilePlan plan(create ? "Create cloth" : "Edit cloth");
    plan.write("assets/" + asset.path, write(renderer::cloth_json(asset)) + "\n", create ? std::nullopt : std::optional{asset.read_as});
    plan.with(scanned_state(s, plan));
    const std::string path = asset.path;
    const auto capsules = static_cast<std::int64_t>(asset.settings.capsules.size());
    std::function<std::optional<scene::Command>(const scene::Document&)> named;
    if (create) named = [&s, path, entity](const scene::Document& now) -> std::optional<scene::Command> {
        const auto manifest = s.assets()->manifest_snapshot();
        const auto* entry = manifest->find_path(path);
        if (entry == nullptr || now.find(entity) == nullptr) return std::nullopt;
        return scene::cmd_set_component(entity, "Cloth", Value(Object{{"asset", Value(entry->id.str())}}));
    };
    return files_first(s, args.command, args, std::move(plan), [path, capsules, changed, create](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason);
        if (create && to.assets()->manifest_snapshot()->find_path(path) == nullptr) return CommandResult::fail("No manifest entry for " + path);
        scene_view(to).cloth_changed();
        return CommandResult::success(Value(Object{{"path", Value(path)}, {"changed", Value(static_cast<std::int64_t>(changed))}, {"capsules", Value(capsules)}}));
    }, std::move(named));
}

schema::Quat bone_frame(const Value& skin) {
    const auto* q = skin.find("bone_frame");
    if (!q || q->type() != Type::Array || q->as_array().size() != 4) return {};
    const auto& v = q->as_array();
    return {static_cast<float>(v[0].as_double()), static_cast<float>(v[1].as_double()), static_cast<float>(v[2].as_double()), static_cast<float>(v[3].as_double())};
}

// The character a cloth hangs on: the skinned meshes under its Animator, or beside it.
bool fit_to_body(Session& s, const scene::Entity& e, PreparedCloth& asset, std::string& error) {
    const auto& doc = *s.active()->doc;
    const auto skin = e.components.find("SkinnedMesh");
    if (skin == e.components.end() || asset.joints.empty()) { error = "The cloth has no skin to find a body by"; return false; }
    const auto* root = &e;
    for (const auto* up = doc.find(e.parent); up; up = doc.find(up->parent)) {
        if (root == &e || up->components.contains("Animator")) root = up;
        if (root->components.contains("Animator")) break;
    }
    std::vector<std::uint64_t> meshes{asset.mesh};
    for (const auto& body : body_skins(doc, *root)) meshes.push_back(body.mesh);
    const auto lock = s.asset_lock();
    return renderer::fit_cloth(*s.assets(), meshes, bone_frame(skin->second), asset, error);
}

CommandResult create_cloth(Session& s, const CommandArgs& args) {
    const auto* e = selected(s, args);
    if (!s.assets() || !e || !e->components.contains("MeshRenderer")) return CommandResult::fail("Select a MeshRenderer");
    const auto* ref = e->components.at("MeshRenderer").find("mesh");
    if (!ref || ref->type() != Type::String) return CommandResult::fail("Assign a mesh first");
    PreparedCloth asset;
    asset.mesh = assets::AssetId::parse(ref->as_string()).value;
    std::uint64_t part = 0, channel = 0;
    std::string error;
    if (!args.whole("primitive", 0, 0, 65535, part, error) || !args.whole("channel", 0, 0, 3, channel, error)) return CommandResult::fail(error);
    asset.settings.primitive = static_cast<std::uint32_t>(part);
    asset.settings.channel = static_cast<std::uint32_t>(channel);
    asset.path = args.str("path", "cloth-" + assets::AssetId{asset.mesh}.str() + "-" + std::to_string(part) + ".cloth.json");
    if (!asset.path.ends_with(".cloth.json") || s.assets()->checked_file(asset.path).empty()) return CommandResult::fail("Expected a .cloth.json path below assets");
    {
        const auto lock = s.asset_lock();
        if (!renderer::cloth_region(*s.assets(), asset, error)) return CommandResult::fail(error);
    }
    if (args.flag("fit", true)) (void)fit_to_body(s, *e, asset, error);
    return write_asset(s, args, asset, e->id);
}

struct Point {
    float x, y, depth;
    bool visible(std::string_view layer) const {
        return layer == "both" || (layer == "front" ? depth >= 0 : depth <= 0);
    }
};
std::vector<Point> projection(const assets::MeshPrimitive& m) {
    const auto a = m.bounds_min, b = m.bounds_max;
    const float w = b.x - a.x, h = b.y - a.y, d = b.z - a.z;
    const bool side = w < d && w < h, top = !side && h < d;
    std::vector<Point> points;
    for (const auto& v : m.positions) {
        const float u = side ? (v.z - a.z) / std::max(d, 1e-8f) : (v.x - a.x) / std::max(w, 1e-8f);
        const float t = top ? (v.z - a.z) / std::max(d, 1e-8f) : (v.y - a.y) / std::max(h, 1e-8f);
        const float depth = side ? v.x - (a.x + w * 0.5f) : top ? v.y - (a.y + h * 0.5f) : v.z - (a.z + d * 0.5f);
        points.push_back({u, 1 - t, depth});
    }
    return points;
}

bool read_asset(Session& s, const scene::Entity* e, PreparedCloth& asset, std::string& error) {
    if (!e || !s.assets()) { error = "Select a Cloth entity"; return false; }
    const auto lock = s.asset_lock();
    return renderer::load_cloth(*s.assets(), *e, asset, error);
}

CommandResult paint(Session& s, const CommandArgs& args) {
    const auto* e = selected(s, args);
    PreparedCloth asset;
    std::string error;
    if (!read_asset(s, e, asset, error)) return CommandResult::fail(error);
    const double r = args.num("radius", 0.06), weight = args.num("weight", 1);
    const Value* stroke = args.get("points");
    if (!(r > 0 && r <= 2 && weight >= 0 && weight <= 1) || !stroke || stroke->type() != Type::Array ||
        stroke->as_array().empty() || stroke->as_array().size() > 4096) return CommandResult::fail("Expected a stroke, radius in (0,2] and weight in [0,1]");
    const auto depth = args.str("depth", "both");
    if (depth != "front" && depth != "back" && depth != "both") return CommandResult::fail("Expected depth front, back or both");
    const auto points = projection(asset.region);
    auto& pins = asset.settings.pins;
    if (pins.empty()) {
        for (std::size_t i = 0; i < points.size(); ++i) pins.push_back(renderer::pin_weight(asset.settings, asset.region, i));
    }
    if (pins.size() != points.size()) return CommandResult::fail("Painted weights do not match the mesh");
    std::size_t changed = 0;
    for (const auto& p : stroke->as_array()) {
        if (p.type() != Type::Array || p.as_array().size() != 2 || !p.as_array()[0].is_number() || !p.as_array()[1].is_number())
            return CommandResult::fail("Each stroke point is an [x,y] pair");
        const double x = p.as_array()[0].as_double(), y = p.as_array()[1].as_double();
        if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1)) return CommandResult::fail("Stroke points must be in [0,1]");
        for (std::size_t i = 0; i < points.size(); ++i) {
            if (!points[i].visible(depth)) continue;
            const double dx = static_cast<double>(points[i].x) - x, dy = static_cast<double>(points[i].y) - y;
            if (dx * dx + dy * dy > r * r || pins[i] == static_cast<float>(weight)) continue;
            pins[i] = static_cast<float>(weight);
            ++changed;
        }
    }
    return changed ? write_asset(s, args, asset, e->id, changed) : CommandResult::success(Value(Object{{"changed", Value(std::int64_t{0})}}));
}

CommandResult set_cloth(Session& s, const CommandArgs& args) {
    const auto* e = selected(s, args);
    PreparedCloth asset;
    std::string error;
    if (!read_asset(s, e, asset, error)) return CommandResult::fail(error);
    auto settings = *renderer::cloth_json(asset).find("settings");
    const auto field = args.str("field");
    if (!settings.find(field) || field == "primitive" || !args.get("value")) return CommandResult::fail("Expected a cloth material field and value");
    settings.set(field, *args.get("value"));
    std::vector<schema::Issue> issues;
    renderer::ClothAsset next;
    if (!schema::from_json(*schema::find_type("ClothAsset"), settings, &next, issues)) return CommandResult::fail("Invalid cloth settings");
    renderer::ClothSurface check;
    if (!check.bind(asset.region, next) || next.lod_distance < 0 || next.sleep_distance < next.lod_distance || next.gust < 0 || next.gust > 1 || next.bone_radius < 0)
        return CommandResult::fail("Invalid cloth material, pins or distances");
    asset.settings = std::move(next);
    return write_asset(s, args, asset, e->id);
}

CommandResult fit(Session& s, const CommandArgs& args) {
    const auto* e = selected(s, args);
    PreparedCloth asset;
    std::string error;
    if (!read_asset(s, e, asset, error) || !fit_to_body(s, *e, asset, error)) return CommandResult::fail(error);
    return write_asset(s, args, asset, e->id);
}

CommandResult preview(Session& s, const CommandArgs& args) {
    auto& view = scene_view(s);
    if (!args.flag("play", true)) { view.set_cloth_preview(false); return CommandResult::success(); }
    PreparedCloth asset;
    std::string error;
    if (!read_asset(s, selected(s, args), asset, error)) return CommandResult::fail(error);
    std::uint64_t frames = 0;
    if (!args.whole("frames", 0, 0, 600, frames, error)) return CommandResult::fail(error);
    renderer::ClothSurface surface;
    if (!surface.bind(asset.region, asset.settings)) return CommandResult::fail("Cannot simulate this cloth");
    const auto wind = renderer::kDefaultSceneWind;
    for (std::uint64_t i = 0; i <= frames; ++i) {
        if (!surface.update(asset.settings, {}, {}, {wind.velocity[0], 0, wind.velocity[2]}, {0, -9.81f, 0}, static_cast<double>(i) / 60, 0))
            return CommandResult::fail("Cloth preview failed");
    }
    view.set_cloth_preview(true);
    const auto& m = surface.mesh();
    const auto p = m.positions.back();
    return CommandResult::success(Value(Object{{"vertices", Value(static_cast<std::int64_t>(m.positions.size()))},
        {"tip", Value(Array{Value(static_cast<double>(p.x)), Value(static_cast<double>(p.y)), Value(static_cast<double>(p.z))})}}));
}

constexpr CommandParam create_params[] = {{"id", "string", "MeshRenderer entity", false}, {"path", "string", "new .cloth.json below assets", false},
    {"primitive", "number", "zero-based mesh primitive", false}, {"channel", "number", "R G B A as 0 to 3", false},
    {"fit", "bool", "fit capsules to the character's other skinned meshes (default true)", false}};
constexpr CommandParam fit_params[] = {{"id", "string", "Cloth entity", false}};
constexpr CommandParam paint_params[] = {{"id", "string", "Cloth entity", false}, {"points", "array", "stroke of [x,y] pairs on the unit projection", true},
    {"depth", "string", "front, back or both halves along the projection axis", false},
    {"weight", "number", "pin weight from zero to one", false}, {"radius", "number", "brush radius", false}};
constexpr CommandParam set_params[] = {{"id", "string", "Cloth entity", false}, {"field", "string", "cloth setting", true}, {"value", "any", "new value", true}};
constexpr CommandParam preview_params[] = {{"id", "string", "Cloth entity", false}, {"play", "bool", "animate cloth in the Scene view", false},
    {"frames", "number", "steps to sample at 60 Hz with default wind", false}};
JAGE_EDITOR_COMMAND("cloth.new", "Create Cloth", "Animation", "", "creates and assigns a cloth asset on the selected mesh", create_params, &create_cloth, true, true, true, None);
JAGE_EDITOR_COMMAND("cloth.fit", "Fit Cloth to Body", "Animation", "", "replaces the cloth's capsules by ones fitted to the character's other skinned meshes", fit_params, &fit, true, true, true, None);
JAGE_EDITOR_COMMAND("cloth.paint", "Paint Cloth Pins", "Animation", "", "paints a pin weight stroke on the cloth asset", paint_params, &paint, true, true, true, None);
JAGE_EDITOR_COMMAND("cloth.set", "Set Cloth Material", "Animation", "", "edits the shared cloth simulation settings", set_params, &set_cloth, true, true, true, None);
JAGE_EDITOR_COMMAND("cloth.preview", "Preview Cloth", "Animation", "", "runs the presentation solver in the Scene view and samples a bind pose flag headless", preview_params, &preview, true, true, false, None);
}  // namespace

std::vector<BodySkin> body_skins(const scene::Document& doc, const scene::Entity& root) {
    std::vector<BodySkin> out;
    const auto hidden = [](const scene::Entity& e) {
        const auto it = e.components.find("Enabled");
        const auto* on = it != e.components.end() ? it->second.find("value") : nullptr;
        return on && on->type() == Type::Bool && !on->as_bool();
    };
    struct Open { const scene::Entity* entity; bool worn; };  // worn: below an Animator, where another one is another character's
    std::vector<Open> open{{&root, root.components.contains("Animator")}};
    while (!open.empty()) {
        const auto [at, worn] = open.back();
        open.pop_back();
        for (const auto child : at->children) {
            const auto* c = doc.find(child);
            const bool animator = c && c->components.contains("Animator");
            if (!c || hidden(*c) || (worn && animator)) continue;
            open.push_back({c, worn || animator});
        }
        const auto mr = at->components.find("MeshRenderer"), skin = at->components.find("SkinnedMesh");
        if (mr == at->components.end() || skin == at->components.end() || at->components.contains("Cloth")) continue;
        const auto* mesh = mr->second.find("mesh");
        if (mesh && mesh->type() == Type::String) out.push_back({assets::AssetId::parse(mesh->as_string()).value, bone_frame(skin->second)});
    }
    return out;
}

void cloth_inspector(Session& s, ui::Element& parent, const scene::Entity& entity) {
    auto& box = add_child(parent, "VisualElement", "cloth-tool", "jage-component");
    const auto id = entity.id.str();
    const auto& failed = scene_view(s).cloth_failed;
    auto& warning = add_child(box, "Label", "cloth-error", "jage-dim", failed.first == id ? failed.second : "");
    const auto run = [&s, &warning, id](std::string_view name, const Value& args) {
        auto result = s.run(name, args);
        const bool ok = result.ok;
        if (!result.later) warning.set_text(result.error);
        when_answered(s, std::move(result), [id, before = s.version()](Session& to, const CommandResult& end) {
            auto& last = scene_view(to).cloth_failed;
            last = {id, end.error};
            if (!end.ok && to.version() != before) to.touch("cloth");
        });
        return ok;
    };
    const auto number = [&warning](const ui::Element& field, double& value) {
        char* end = nullptr;
        value = std::strtod(field.text().c_str(), &end);
        if (end != field.text().c_str() && *end == 0 && std::isfinite(value)) return true;
        warning.set_text("Enter a finite number");
        return false;
    };
    auto asset = std::make_shared<PreparedCloth>();
    std::string error;
    if (!read_asset(s, &entity, *asset, error)) {
        add_child(box, "Label", "", "jage-dim", error);
        auto& row = add_child(box, "VisualElement", "", "jage-row");
        add_child(row, "Label", "", "jage-dim", "Primitive");
        auto& index = add_child(row, "TextField", "cloth-primitive", "jage-grow", "0");
        auto& create = add_child(row, "Button", "cloth-new", "jage-ghost", "Create cloth");
        create.on_click = [run, number, id, &index](ui::Element&) {
            double n = 0;
            if (number(index, n)) run("cloth.new", Value(Object{{"id", Value(id)}, {"primitive", Value(n)}}));
        };
        return;
    }
    add_child(box, "Label", "", "jage-dim", asset->path);
    const auto settings = *renderer::cloth_json(*asset).find("settings");
    for (const auto& [key, v] : settings.as_object()) {
        if (!v.is_number() || key == "primitive") continue;
        auto& row = add_child(box, "VisualElement", "", "jage-row");
        add_child(row, "Label", "", "jage-grow", key);
        auto& field = add_child(row, "TextField", "cloth-" + key, "jage-grow", core::json::shortest_number(v.as_double()));
        field.set_attribute("is-delayed", "true");
        field.on_change = [run, number, id, name = key](ui::Element& el) {
            double n = 0;
            if (number(el, n)) run("cloth.set", Value(Object{{"id", Value(id)}, {"field", Value(name)}, {"value", Value(n)}}));
        };
    }
    auto& body = add_child(box, "VisualElement", "", "jage-row");
    add_child(body, "Label", "", "jage-grow", "Body capsules: " + std::to_string(asset->settings.capsules.size()));
    auto& refit = add_child(body, "Button", "cloth-fit", "jage-ghost", "Fit to body");
    refit.set_attribute("tooltip", "Fit the capsules to the character's other skinned meshes");
    refit.on_click = [run, id](ui::Element&) { run("cloth.fit", Value(Object{{"id", Value(id)}})); };
    auto& bar = add_child(box, "VisualElement", "", "jage-row");
    add_child(bar, "Label", "", "jage-dim", "Pin");
    auto& weight = add_child(bar, "TextField", "cloth-weight", "jage-grow", "1");
    add_child(bar, "Label", "", "jage-dim", "Radius");
    auto& radius = add_child(bar, "TextField", "cloth-radius", "jage-grow", "0.06");
    auto& reset = add_child(bar, "Button", "cloth-reset", "jage-ghost", "Use colours");
    reset.on_click = [run, id](ui::Element&) {
        run("cloth.set", Value(Object{{"id", Value(id)}, {"field", Value("pins")}, {"value", Value(Array{})}}));
    };
    auto& depth = add_child(box, "Button", "cloth-depth", "jage-ghost", scene_view(s).cloth_depth);
    depth.set_attribute("tooltip", "Paint both halves, the front half or the back half");
    depth.on_click = [&s](ui::Element& el) {
        auto& layer = scene_view(s).cloth_depth;
        layer = layer == "both" ? "front" : layer == "front" ? "back" : "both";
        el.set_text(layer);
    };
    auto& canvas = add_child(box, "VisualElement", "cloth-paint", "");
    canvas.set_inline_property("height", "200px");
    canvas.set_inline_property("width", "100%");
    canvas.set_picking(true);
    canvas.set_attribute("tooltip", "Drag to paint. Orange is pinned. Shift erases.");
    const auto points = projection(asset->region);
    auto stroke = std::make_shared<Array>();
    canvas.on_paint = [asset, points, stroke, &depth](ui::Element&, ui::DrawList& dl, const ui::Rect& r) {
        const float corners[4] = {2, 2, 2, 2};
        dl.rect(r, {0.07f, 0.1f, 0.13f, 1}, corners);
        for (std::size_t i = 0; i < points.size(); ++i) {
            if (!points[i].visible(depth.text())) continue;
            const float p = renderer::pin_weight(asset->settings, asset->region, i);
            dl.rect({r.x + points[i].x * r.width - 2, r.y + points[i].y * r.height - 2, 4, 4},
                    {0.15f + 0.85f * p, 0.65f - 0.22f * p, 0.95f - 0.84f * p, 1}, corners);
        }
        for (const Value& v : *stroke)
            dl.rect({r.x + static_cast<float>(v.as_array()[0].as_double()) * r.width - 2,
                     r.y + static_cast<float>(v.as_array()[1].as_double()) * r.height - 2, 4, 4}, {1, 1, 1, 1}, corners);
    };
    canvas.on_pointer = [run, number, id, &weight, &radius, &depth, stroke](ui::Element& el, const ui::PointerEventRef& ev) {
        if (ev.kind == "cancel") { stroke->clear(); return; }
        if (ev.kind == "down") stroke->clear();
        else if (stroke->empty()) return;
        const auto& r = el.box().world;
        if (r.width <= 0 || r.height <= 0) return;
        if (stroke->size() < 4096) stroke->emplace_back(Array{Value(static_cast<double>(std::clamp((ev.x - r.x) / r.width, 0.0f, 1.0f))),
            Value(static_cast<double>(std::clamp((ev.y - r.y) / r.height, 0.0f, 1.0f)))});
        if (ev.kind != "up") return;
        Array path;
        path.swap(*stroke);
        double w = 0, size = 0;
        if ((!ev.shift && !number(weight, w)) || !number(radius, size)) return;
        run("cloth.paint", Value(Object{{"id", Value(id)}, {"depth", Value(depth.text())}, {"weight", Value(w)}, {"radius", Value(size)}, {"points", Value(std::move(path))}}));
    };
    auto& play = add_child(box, "Button", "cloth-preview", "jage-ghost", scene_view(s).cloth_preview() ? "Stop cloth" : "Preview cloth");
    play.on_click = [&s, run, id](ui::Element& el) {
        const bool start = !scene_view(s).cloth_preview();
        if (run("cloth.preview", Value(Object{{"id", Value(id)}, {"play", Value(start)}}))) el.set_text(start ? "Stop cloth" : "Preview cloth");
    };
}
}  // namespace jage::editor
