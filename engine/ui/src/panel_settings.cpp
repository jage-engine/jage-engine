#include "jage/ui/panel_settings.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"

namespace jage::ui {

std::string style_src_path(std::string_view folder, std::string_view src) {
    const std::string relative = src.starts_with("asset:") ? std::string(src.substr(6)) : folder.empty() ? std::string(src) : std::string(folder) + "/" + std::string(src);
    std::vector<std::string> parts;
    for (std::size_t at = 0; at <= relative.size();) {
        const std::size_t end = std::min(relative.find('/', at), relative.size());
        const std::string_view part = std::string_view(relative).substr(at, end - at);
        if (part == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!part.empty() && part != ".") parts.emplace_back(part);
        at = end + 1;
    }
    std::string path;
    for (const std::string& part : parts) path += (path.empty() ? "" : "/") + part;
    return path;
}

namespace {

namespace json = core::json;

bool refuse(std::string& error, std::string_view key, std::string_view what) {
    error = "panel settings key \"" + std::string(key) + "\": " + std::string(what);
    return false;
}

// a number the key must hold when present
bool number(const json::Value& root, std::string_view key, float& out, std::string& error) {
    const json::Value* v = root.find(key);
    if (v == nullptr) return true;
    if (!v->is_number()) return refuse(error, key, "not a number");
    out = static_cast<float>(v->as_double());
    return true;
}

// a text the key holds when present: null reads as absent, as System.Text.Json's GetString answers it
bool text(const json::Value& root, std::string_view key, std::string& out, std::string& error) {
    const json::Value* v = root.find(key);
    if (v == nullptr || v->is_null()) return true;
    if (v->type() != json::Type::String) return refuse(error, key, "not a text");
    out = v->as_string();
    return true;
}

bool hex_id(std::string_view s, std::uint64_t& out) {
    if (s.empty() || s.size() > 16) return false;
    std::uint64_t v = 0;
    for (const char c : s) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        v = (v << 4) | static_cast<std::uint64_t>(d);
    }
    out = v;
    return true;
}

bool space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

std::string_view trim(std::string_view s) {
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

std::string resolve_one(std::string_view url, std::string_view folder) {
    std::vector<std::string> parts;
    std::string f(folder);
    for (char& c : f) if (c == '\\') c = '/';
    auto split = [](std::string_view s, auto&& each) {
        std::size_t at = 0;
        while (at <= s.size()) {
            const std::size_t end = std::min(s.find('/', at), s.size());
            each(s.substr(at, end - at));
            at = end + 1;
        }
    };
    split(f, [&](std::string_view part) { if (!part.empty()) parts.emplace_back(part); });
    split(url, [&](std::string_view part) {
        if (part == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (part != "." && !part.empty()) parts.emplace_back(part);
    });
    std::string out = "url(\"asset:";
    for (std::size_t i = 0; i < parts.size(); ++i) { if (i != 0) out += '/'; out += parts[i]; }
    return out + "\")";
}

}  // namespace

bool read_panel_settings(std::string_view text_in, PanelSettingsFile& out, std::string& error) {
    json::Value root;
    json::ParseError pe;
    if (!json::parse(text_in, root, pe)) {
        error = "panel settings line " + std::to_string(pe.line) + ": " + pe.message;
        return false;
    }
    if (root.type() != json::Type::Object) { error = "panel settings: the file is not a JSON object"; return false; }
    PanelSettingsFile p;
    std::string mode, match_mode;
    if (!text(root, "name", p.name, error) || !text(root, "scale_mode", mode, error) || !text(root, "screen_match_mode", match_mode, error)) return false;
    if (const json::Value* m = root.find("scale_mode"); m != nullptr && !m->is_null())
        p.scaling.mode = mode == "scale-with-screen-size" ? PanelScaleMode::ScaleWithScreenSize : mode == "constant-physical-size" ? PanelScaleMode::ConstantPhysicalSize : PanelScaleMode::ConstantPixelSize;
    if (const json::Value* m = root.find("screen_match_mode"); m != nullptr && !m->is_null())
        p.scaling.match_mode = match_mode == "shrink" ? PanelScreenMatchMode::Shrink : match_mode == "expand" ? PanelScreenMatchMode::Expand : PanelScreenMatchMode::MatchWidthOrHeight;
    if (const json::Value* rr = root.find("reference_resolution"); rr != nullptr && rr->type() == json::Type::Array && rr->as_array().size() == 2) {
        const json::Array& a = rr->as_array();
        if (!a[0].is_number() || !a[1].is_number()) return refuse(error, "reference_resolution", "not two numbers");
        p.scaling.reference_width = static_cast<float>(a[0].as_double());
        p.scaling.reference_height = static_cast<float>(a[1].as_double());
    }
    if (!number(root, "match", p.scaling.match, error) || !number(root, "scale", p.scaling.scale, error)) return false;
    if (const json::Value* so = root.find("sort_order"); so != nullptr && so->is_number())
        p.sort_order = core::saturate_cast<std::int32_t>(std::nearbyint(static_cast<float>(so->as_double())));
    if (const json::Value* c = root.find("clear_color"); c != nullptr) {
        if (c->type() != json::Type::Bool) return refuse(error, "clear_color", "not true or false");
        p.clear = c->as_bool();
    }
    if (const json::Value* cc = root.find("color_clear_value"); cc != nullptr && cc->type() == json::Type::Array && cc->as_array().size() == 4) {
        const json::Array& a = cc->as_array();
        for (const json::Value& v : a) if (!v.is_number()) return refuse(error, "color_clear_value", "not four numbers");
        p.clear_color = Color{static_cast<float>(a[0].as_double()), static_cast<float>(a[1].as_double()), static_cast<float>(a[2].as_double()), static_cast<float>(a[3].as_double())};
    }
    std::string target;
    if (!text(root, "target_texture", target, error) || !text(root, "theme", p.theme, error)) return false;
    if (!target.empty() && !hex_id(target, p.target_texture)) return refuse(error, "target_texture", "not a hexadecimal asset id");
    if (const json::Value* fl = root.find("fonts"); fl != nullptr && fl->type() == json::Type::Array) {
        for (const json::Value& entry : fl->as_array()) {
            PanelSettingsFile::Font f;
            if (entry.type() == json::Type::String) {
                f.path = entry.as_string();
            } else if (entry.type() == json::Type::Object) {
                const json::Value* family = entry.find("family");
                const json::Value* path = entry.find("path");
                const json::Value* id = entry.find("id");
                if (id == nullptr || id->type() != json::Type::String) id = entry.find("asset");
                if (family != nullptr && family->type() == json::Type::String) f.family = family->as_string();
                if (path != nullptr && path->type() == json::Type::String) f.path = path->as_string();
                if (id != nullptr && id->type() == json::Type::String) f.id = id->as_string();
            }
            if (!f.path.empty()) f.label = f.path;
            else if (!f.id.empty()) f.label = f.id;
            else if (!f.family.empty()) f.label = f.family;
            else f.label = std::string(trim(json::write_line(entry)));
            p.fonts.push_back(std::move(f));
        }
    }
    out = std::move(p);
    return true;
}

bool read_ui_theme(std::string_view text_in, UiThemeFile& out, std::string& error) {
    json::Value root;
    json::ParseError pe;
    if (!json::parse(text_in, root, pe)) {
        error = "ui theme line " + std::to_string(pe.line) + ": " + pe.message;
        return false;
    }
    if (root.type() != json::Type::Object) {
        error = "ui theme: root is not a JSON object";
        return false;
    }
    UiThemeFile t;
    if (const json::Value* fmt = root.find("format"); fmt != nullptr && !fmt->is_null()) {
        if (fmt->type() != json::Type::String) { error = "ui theme key \"format\": not a text"; return false; }
        if (fmt->as_string() != "jage-ui-theme") {
            error = "ui theme key \"format\": expected jage-ui-theme";
            return false;
        }
    }
    if (const json::Value* sheets = root.find("stylesheets"); sheets != nullptr && !sheets->is_null()) {
        if (sheets->type() != json::Type::Array) { error = "ui theme key \"stylesheets\": not an array"; return false; }
        for (const json::Value& s : sheets->as_array()) {
            if (s.type() != json::Type::String) { error = "ui theme key \"stylesheets\": entry is not a text"; return false; }
            if (!s.as_string().empty()) t.stylesheets.push_back(s.as_string());
        }
    }
    const auto fail_sounds = [&](std::string message) {
        out = {};
        out.stylesheets = std::move(t.stylesheets);
        error = std::move(message);
        return false;
    };
    if (const json::Value* sb = root.find("sound_bus"); sb != nullptr && !sb->is_null()) {
        if (sb->type() != json::Type::String) return fail_sounds("ui theme key \"sound_bus\": not a text");
        t.sounds.bus = sb->as_string();
    }
    if (const json::Value* sounds = root.find("sounds"); sounds != nullptr && !sounds->is_null()) {
        if (sounds->type() != json::Type::Object) return fail_sounds("ui theme key \"sounds\": not an object");
        for (const auto& [k, v] : sounds->as_object()) {
            if (v.is_null()) continue;
            if (v.type() != json::Type::String) return fail_sounds("ui theme key \"sounds." + k + "\": not a text");
            if (k == "focus") t.sounds.focus = v.as_string();
            else if (k == "press") t.sounds.press = v.as_string();
            else if (k == "confirm") t.sounds.confirm = v.as_string();
            else if (k == "cancel") t.sounds.cancel = v.as_string();
            else if (k == "bus") t.sounds.bus = v.as_string();
            else return fail_sounds("ui theme key \"sounds." + k + "\": unknown event (expected focus, press, confirm, cancel or bus)");
        }
    }
    out = std::move(t);
    return true;
}

std::string theme_sounds_stylesheet(const UiThemeSounds& sounds) {
    if (sounds.empty()) return {};
    std::string out = ":root {";
    const auto add = [&](std::string_view prop, std::string_view raw) {
        const std::string_view v = trim(raw);
        if (v.empty()) return;
        out += ' ';
        out.append(prop);
        out += ": ";
        if (v == "none") {
            out += "none;";
            return;
        }
        out += '"';
        for (const char c : v) {
            if (c == '\\' || c == '"') out += '\\';
            out += c;
        }
        out += "\";";
    };
    add("sound-focus", sounds.focus);
    add("sound-press", sounds.press);
    add("sound-confirm", sounds.confirm);
    add("sound-cancel", sounds.cancel);
    add("sound-bus", sounds.bus);
    out += " }";
    return out;
}

std::string resolve_stylesheet_urls(std::string_view text_in, std::string_view folder) {
    std::string out;
    out.reserve(text_in.size());
    std::size_t copied = 0;
    for (std::size_t at = text_in.find("url("); at != std::string_view::npos; at = text_in.find("url(", at + 1)) {
        std::size_t i = at + 4;
        while (i < text_in.size() && space(text_in[i])) ++i;
        const char quote = i < text_in.size() && (text_in[i] == '"' || text_in[i] == '\'') ? text_in[i] : '\0';
        std::size_t start = quote != '\0' ? i + 1 : i, stop = start;
        while (stop < text_in.size() && text_in[stop] != '"' && text_in[stop] != '\'' && text_in[stop] != ')') ++stop;
        if (stop >= text_in.size()) break;
        if (stop == start) {
            // url(  ) still matches: the last blank before the bracket is the url, which trims to nothing
            if (quote != '\0' || text_in[stop] != ')' || i == at + 4) continue;
            start = i - 1;
        }
        std::size_t close = stop;
        if (quote != '\0') {
            if (text_in[stop] != quote) continue;
            close = stop + 1;
            while (close < text_in.size() && space(text_in[close])) ++close;
            if (close >= text_in.size() || text_in[close] != ')') continue;
        } else if (text_in[stop] != ')') {
            continue;
        }
        const std::string_view url = trim(text_in.substr(start, stop - start));
        out.append(text_in.substr(copied, at - copied));
        if (url.find(':') != std::string_view::npos || url.starts_with('/') || url.starts_with('#')) out.append(text_in.substr(at, close + 1 - at));
        else out += resolve_one(url, folder);
        copied = close + 1;
        at = close;
    }
    out.append(text_in.substr(copied));
    return out;
}

}  // namespace jage::ui
