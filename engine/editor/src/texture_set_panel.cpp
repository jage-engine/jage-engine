// The fields of a texture set as the Inspector and the Project window's details show them; every change is a textureset.set (manual 14, "Texture sets on objects").
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/texture_set.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/element.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr assets::TextureMap kChoices[] = {assets::TextureMap::Color, assets::TextureMap::Normal, assets::TextureMap::Metallic, assets::TextureMap::Roughness, assets::TextureMap::Smoothness, assets::TextureMap::Occlusion,
                                           assets::TextureMap::Height, assets::TextureMap::Emissive, assets::TextureMap::Opacity, assets::TextureMap::Packed, assets::TextureMap::Extra, assets::TextureMap::None};
}  // namespace

void build_texture_set_fields(Session& s, ui::Element& parent, const std::string& path, const std::function<void()>& changed) {
    if (s.assets() == nullptr) return;
    ui::Element& box = add_child(parent, "VisualElement", "texture-set", "jage-component");
    add_child(box, "Label", "", "jage-title", "Texture set");
    std::string text, error;
    assets::TextureSet set;
    if (!platform::read_text(s.assets()->checked_file(path), text) || !assets::parse_texture_set(text, set, error)) { add_child(box, "Label", "texture-set-error", "jage-console--error", error.empty() ? "no file assets/" + path : error); return; }
    const auto send = [&s, path, changed](const std::string& file, const std::string& field, Value value) {
        Object args{{"path", Value(path)}, {"field", Value(field)}, {"value", std::move(value)}};
        if (!file.empty()) args.emplace_back("file", Value(file));
        when_answered(s, s.run("textureset.set", Value(std::move(args))), [changed](Session& in, const CommandResult& r) { if (!r.ok) in.log(core::Severity::Warning, "assets", "textureset.set: " + r.error); changed(); });
    };
    const auto row = [&](const std::string& label) -> ui::Element& {
        ui::Element& out = add_child(box, "VisualElement", "", "jage-row");
        add_child(out, "Label", "", "jage-grow", label);
        return out;
    };
    const auto field = [&](const std::string& label, const std::string& name, const std::string& now, std::function<void(const std::string&)> then) {
        ui::Element& input = add_child(row(label), "TextField", name, "");
        input.set_attribute("is-delayed", "true");
        input.set_text(now);
        input.on_change = [now, then = std::move(then)](ui::Element& e) { if (e.text() != now) then(e.text()); };
    };
    field("Name", "texture-set-name", set.name, [send](const std::string& v) { send({}, "name", Value(v)); });
    field("Program", "texture-set-tool", set.tool, [send](const std::string& v) { send({}, "tool", Value(v)); });
    for (std::size_t i = 0; i < set.maps.size(); ++i) {
        const assets::TextureSetMap& m = set.maps[i];
        const std::string file = m.file, name = "texture-set-map-" + std::to_string(i);
        ui::Element& line = row(file);
        const auto choice = [&](const std::string& id, const std::string& choices, std::size_t at, std::function<void(std::size_t)> then) {
            ui::Element& dd = add_child(line, "Dropdown", id, "");
            dd.set_attribute("choices", choices);
            dd.set_selected_index(at);
            dd.on_change = [then = std::move(then)](ui::Element& e) { then(e.selected_index()); };
        };
        std::string names;
        std::size_t at = 0;
        for (std::size_t c = 0; c < std::size(kChoices); ++c) { names += (c == 0 ? "" : ",") + std::string(assets::texture_map_name(kChoices[c])); if (kChoices[c] == m.map) at = c; }
        choice(name, names, at, [send, file](std::size_t to) { if (to < std::size(kChoices)) send(file, "map", Value(std::string(assets::texture_map_name(kChoices[to])))); });
        if (m.map == assets::TextureMap::Normal)
            choice(name + "-green", "not said,up,down", static_cast<std::size_t>(m.green), [send, file](std::size_t to) { send(file, "green", to == 1 ? Value("up") : to == 2 ? Value("down") : Value()); });
        if (m.map == assets::TextureMap::Packed) for (std::size_t c = 0; c < 4; ++c) {
            std::string of;
            std::vector<assets::TextureMap> held;
            for (const assets::TextureMap x : kChoices) if (x != assets::TextureMap::Packed) { of += (held.empty() ? "" : ",") + std::string(assets::texture_map_name(x)); held.push_back(x); }
            std::size_t now = 0;
            for (std::size_t k = 0; k < held.size(); ++k) if (held[k] == m.channels[c]) now = k;
            choice(name + "-" + "rgba"[c], of, now, [send, file, held, c, channels = m.channels](std::size_t to) {
                if (to >= held.size()) return;
                Array all;
                for (std::size_t k = 0; k < 4; ++k) all.emplace_back(std::string(assets::texture_map_name(k == c ? held[to] : channels[k])));
                send(file, "channels", Value(std::move(all)));
            });
        }
    }
    struct Pair { const char *label, *name, *first, *second; const std::optional<std::array<double, 2>>& now; };
    for (const Pair& p : {Pair{"Tile (metres)", "tile", "width", "height", set.tile}, {"Depth, surface", "depth", "range", "surface", set.depth}, {"Second reading", "second_reading", "x", "y", set.second_reading}}) {
        const std::string now = p.now ? core::json::write(Value((*p.now)[0])) + ", " + core::json::write(Value((*p.now)[1])) : std::string();
        field(p.label, std::string("texture-set-") + p.name, now, [send, &s, changed, name = std::string(p.name)](const std::string& v) {
            if (v.find_first_not_of(' ') == std::string::npos) { send({}, name, Value()); return; }
            Value pair;
            core::json::ParseError perr;
            if (!core::json::parse("[" + v + "]", pair, perr) || pair.as_array().size() != 2) { s.log(core::Severity::Warning, "assets", name + " takes two numbers with a comma between them"); changed(); return; }
            send({}, name, std::move(pair));
        });
    }
    ui::Element& point = add_child(box, "Toggle", "texture-set-point", "", "Point filter (pixel art)");
    point.set_checked(set.point_filter);
    point.on_change = [send](ui::Element& e) { send({}, "filter", e.checked() ? Value("point") : Value()); };
    for (const std::string& q : assets::texture_set_questions(set)) add_child(box, "Label", "", "jage-console--warning", q);
    ui::Element& make = add_child(box, "Button", "texture-set-make", "", "Make Material");
    make.set_attribute("tooltip", "Makes the set's material, or brings it up to date, and asks what the set does not say");
    make.on_click = [&s, path, changed](ui::Element&) { bring_in_on(s, {"assets/" + path}, {}, 0); changed(); };
    const std::string folder(platform::parent_path(path));
    ui::Element& out = add_child(box, "VisualElement", "", "jage-row");
    ui::Element& program = add_child(out, "Dropdown", "texture-set-script-tool", "jage-grow");
    std::string titles;
    for (const TextureTool& t : texture_tools()) titles += (titles.empty() ? "" : ",") + std::string(t.title);
    program.set_attribute("choices", titles);
    program.set_selected_index(texture_tool_of(set.tool));
    ui::Element& copy = add_child(out, "Button", "texture-set-script", "", "Copy Export Script");
    copy.set_attribute("tooltip", "Copies what makes the program write its maps into this folder, named and packed as JAGE reads them");
    copy.on_click = [&s, &program, folder](ui::Element&) {
        const std::size_t at = program.selected_index();
        if (at >= texture_tools().size()) return;
        when_answered(s, s.run("textureset.script", Value(Object{{"tool", Value(std::string(texture_tools()[at].id))}, {"folder", Value(folder)}})), [](Session& in, const CommandResult& r) {
            if (!r.ok) { in.log(core::Severity::Warning, "assets", "textureset.script: " + r.error); return; }
            const std::string file = r.value.find("file")->as_string(), title = r.value.find("title")->as_string();
            platform::set_clipboard_text(r.value.find("script")->as_string());
            in.log(core::Severity::Info, "assets", "The export for " + title + " is on the clipboard: " + (file.empty() ? "paste it into a terminal and name your project's file in it" : "save it as " + file + ", its first lines say what to do with it"));
        });
    };
    ui::Element& show = add_child(out, "Button", "texture-set-folder", "", "Show Folder");
    show.set_attribute("tooltip", "Shows the folder the maps of this set lie in");
    show.on_click = [&s, folder](ui::Element&) { (void)s.run("asset.reveal", Value(Object{{"path", Value(folder)}})); };
}

}  // namespace jage::editor
