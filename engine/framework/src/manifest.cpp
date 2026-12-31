#include "jage/framework/menu_stack.hpp"
#include "jage/framework/hints.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/json.hpp"

#include <set>

namespace jage::framework {
namespace {
using namespace jage::core::json;

bool path_ok(std::string_view path) {
    return !path.empty() && !path.starts_with('/') && !path.ends_with('/') &&
           path.find_first_of("\\:") == path.npos && path.find('\0') == path.npos &&
           path.find("//") == path.npos && path.find("../") == path.npos && !path.ends_with("/..") && path != "..";
}

bool field(const Value& row, std::string_view key, std::string& out) {
    const auto* v = row.find(key);
    if (!v) return true;
    if (v->type() != Type::String || v->as_string().find('\0') != std::string::npos) return false;
    out = v->as_string();
    return true;
}

bool flag(const Value& row, std::string_view key, bool& out) {
    const auto* v = row.find(key);
    if (!v) return true;
    if (v->type() != Type::Bool) return false;
    out = v->as_bool();
    return true;
}

bool seconds(const Value& row, std::string_view key, float& value) {
    const auto* v = row.find(key);
    if (!v) return true;
    if ((v->type() != Type::Double && v->type() != Type::Int) || !(v->as_double() >= 0 && v->as_double() <= 86400)) return false;
    value = static_cast<float>(v->as_double());
    return true;
}

// what is wrong with the step, empty when it is good
std::string parse_step(const Value& row, BootStep& step) {
    if (row.type() != Type::Object || !field(row, "kind", step.kind)) return "a step is an object that names its kind";
    step.id = step.kind;
    if (step.kind == "game" || step.kind == "studio") {
        if (!field(row, "image", step.image) || !path_ok(step.image) || !field(row, "alt", step.alt) || step.alt.empty()) return "it needs an image below assets/ and an alt text";
        step.duration = 3;
    } else if (step.kind == "legal") {
        step.title = "jage.boot.legal";
        step.minimum = 1;
    } else if (step.kind == "photosensitivity") {
        step.title = "jage.boot.warning";
        step.text = "jage.boot.sensitivity";
        step.minimum = 3;
    } else if (step.kind == "autosave") {
        step.title = "jage.save.auto";
        step.text = "jage.boot.autosave";
        step.minimum = 2;
    } else if (step.kind == "language") {
        step.title = "jage.boot.language";
        step.minimum = 0.5f;
        step.skippable = false;
    } else if (step.kind != "notice") return "there is no such kind; there are studio, game, legal, photosensitivity, autosave, language and notice";
    if (!field(row, "id", step.id) || step.id.empty() || !field(row, "title", step.title) || !field(row, "text", step.text)) return "id, title and text are texts, and the id is not empty";
    if (!flag(row, "first", step.first) || !flag(row, "skippable", step.skippable)) return "first and skippable are true or false";
    if (!seconds(row, "minimum", step.minimum) || !seconds(row, "duration", step.duration) || !seconds(row, "fade", step.fade)) return "minimum, duration and fade are seconds from 0 to 86400";
    if (step.kind == "language") return !step.skippable && step.duration == 0 ? "" : "the player has to choose, so it takes no duration and no skippable";
    if (step.image.empty() && step.text.empty()) return "it needs a text";
    if (step.duration == 0 && !step.skippable) return "it would never end: give it a duration or let it be skipped";
    return step.duration == 0 || step.duration >= step.minimum ? "" : "its duration ends before its minimum";
}

bool parse_screen(const Value& row, ScreenDesc& s) {
    std::string back = "pop";
    if (row.type() != Type::Object || !field(row, "id", s.id) || s.id.empty() ||
        !field(row, "markup", s.markup) || !path_ok(s.markup) ||
        !field(row, "default_focus", s.default_focus) || !field(row, "input_context", s.input_context) ||
        !flag(row, "pauses", s.pauses) || !flag(row, "modal", s.modal) ||
        !flag(row, "overlay", s.overlay) || !flag(row, "allow_remote_pause", s.allow_remote_pause) ||
        !field(row, "back", back) || (back != "pop" && back != "ignore")) return false;
    s.back = back == "pop" ? BackBehaviour::Pop : BackBehaviour::Ignore;
    if (const auto* styles = row.find("styles")) {
        if (styles->type() != Type::Array) return false;
        for (const auto& item : styles->as_array()) {
            if (item.type() != Type::String || !path_ok(item.as_string())) return false;
            s.styles.push_back(item.as_string());
        }
    }
    if (const auto* sounds = row.find("sounds")) {
        if (sounds->type() != Type::Object) return false;
        for (const auto& [key, value] : sounds->as_object())
            if (value.type() != Type::String || !s.sounds.emplace(key, value.as_string()).second) return false;
    }
    return true;
}
}  // namespace

bool read_manifest(std::string_view json, MenuManifest& out, std::string& error, std::vector<std::string>* left_out) {
    jage::core::json::Value root;
    jage::core::json::ParseError problem;
    if (!jage::core::json::parse(json, root, problem)) { error = "line " + std::to_string(problem.line) + ": invalid menu JSON: " + problem.message; return false; }
    if (jage::core::newer_format(root, "jage-menus", error)) return false;
    MenuManifest next;
    std::string format;
    const auto* version = root.find("version");
    const auto* screens = root.find("screens");
    if (!field(root, "format", format) || format != "jage-menus" || !version ||
        version->type() != Type::Int || version->as_int() != 1 || !screens || screens->type() != Type::Array ||
        !field(root, "start", next.start) || !field(root, "pause", next.pause) ||
        !field(root, "theme", next.theme) || (!next.theme.empty() && !path_ok(next.theme))) {
        error = "expected jage-menus version 1 with a screens array and asset-relative paths";
        return false;
    }
    if (!flag(root, "narrate", next.narrate)) { error = "expected a boolean for narrate"; return false; }
    if (const auto* boot = root.find("boot")) {
        if (boot->type() != Type::Array) { error = "expected a boot array"; return false; }
        std::set<std::string> steps;
        std::size_t index = 0;
        for (const auto& entry : boot->as_array()) {
            BootStep step;
            std::string wrong = parse_step(entry, step);
            if (wrong.empty() && !steps.insert(step.id).second) wrong = "another step has the id \"" + step.id + "\"";
            const std::string name = "boot step at index " + std::to_string(index++) + ", kind \"" + step.kind + "\": ";
            if (wrong.empty()) next.boot.push_back(std::move(step));
            else if (left_out != nullptr) left_out->push_back(name + wrong);
            else { error = name + wrong; return false; }
        }
    }
    std::set<std::string> ids;
    for (const auto& row : screens->as_array()) {
        auto& screen = next.screens.emplace_back();
        if (!parse_screen(row, screen)) { error = "invalid screen at index " + std::to_string(next.screens.size() - 1); return false; }
        if (!ids.insert(screen.id).second) { error = "duplicate screen: " + screen.id; return false; }
    }
    for (const auto* id : {&next.start, &next.pause})
        if (!id->empty() && !ids.contains(*id)) { error = "unknown screen: " + *id; return false; }
    out = std::move(next);
    return true;
}

bool load_screen(const ScreenDesc& screen, std::string_view theme, const jage::ui::FileResolver& read, jage::ui::Document& doc, std::string& error) {
    std::string bytes;
    const auto slash = screen.markup.rfind('/');
    const auto folder = slash == std::string::npos ? std::string() : screen.markup.substr(0, slash + 1);
    auto resolve = [&](std::string_view path, std::string& out) { return path.starts_with("asset:") ? read(path.substr(6), out) : read(folder + std::string(path), out); };
    if (!doc.localization()) doc.set_localization(std::make_shared<jage::text::LocalizationManager>());
    if (!menu_terms(*doc.localization())) return false;
    (void)doc.add_stylesheet(menu_asset("ui/menus/menu.uss"), "jage.framework");
    if (!read_menu_markup(screen.markup, read, bytes)) bytes = menu_asset(screen.markup);
    if (bytes.empty() || !doc.load_markup(bytes, screen.markup, resolve)) {
        error = "cannot load markup " + screen.markup;
        if (bytes.empty()) error += ": the file is missing or empty";
        else if (!doc.issues().empty()) error += ": line " + std::to_string(doc.issues().back().line) + ": " + doc.issues().back().message;
        return false;
    }
    install_hint_bar(doc);
    auto style = [&](std::string_view name) {
        if (read(name, bytes)) {
            (void)doc.add_stylesheet(bytes, name);
            return true;
        }
        error = "cannot load stylesheet " + std::string(name) + ": the file is missing";
        return false;
    };
    if (!theme.empty() && !style(theme)) return false;
    for (const auto& path : screen.styles) if (!style(path)) return false;
    return true;
}
}  // namespace jage::framework
