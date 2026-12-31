#include "jage/ui/credits.hpp"

#include "jage/core/file_format.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"

namespace jage::ui {
namespace {
using core::json::Type;
using core::json::Value;

constexpr std::string_view kRule = "================================================================================";
constexpr float kStep = 96;  // points one press of Up or Down moves the page
constexpr std::uint32_t kLogoPixels = 256;

std::string_view take_line(std::string_view& text) {
    const std::size_t end = text.find('\n');
    std::string_view line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (line.ends_with('\r')) line.remove_suffix(1);
    return line;
}

// `key` or `loc` of an object: at most one, as text
bool read_text(const Value& v, std::string_view key, CreditsText& out) {
    const Value* text = v.find(key);
    const Value* term = v.find("loc");
    if (text != nullptr && term != nullptr) return false;
    const Value* given = text != nullptr ? text : term;
    if (given == nullptr) return true;
    if (given->type() != Type::String || given->as_string().empty()) return false;
    (text != nullptr ? out.text : out.term) = given->as_string();
    return true;
}

bool read_names(const Value* names, std::vector<std::string>& out) {
    if (names == nullptr || names->type() != Type::Array || names->as_array().empty()) return false;
    for (const Value& n : names->as_array()) {
        if (n.type() != Type::String || n.as_string().empty()) return false;
        out.push_back(n.as_string());
    }
    return true;
}

Element& add_box(Element& parent, std::string_view look) {
    Element& box = parent.add(make_element("VisualElement"));
    box.add_class(look);
    return box;
}

Element& add_label(Element& parent, const CreditsText& text, std::string_view look) {
    Element& label = parent.add(make_element("Label"));
    label.set_text(text.term.empty() ? text.text : text.term);
    if (!text.term.empty()) label.set_attribute("loc", text.term);
    label.add_class(look);
    return label;
}

void scroll_page(Element& page, NavigationEvent& event) {
    const bool down = event.direction == NavigationDirection::Down;
    if (event.kind != NavigationEvent::Kind::Move || event.prevented || (!down && event.direction != NavigationDirection::Up)) return;
    page.document()->glide_by(page, down ? kStep : -kStep);
    event.prevented = event.stopped = true;
}
}  // namespace

bool read_credits(std::string_view json, CreditsFile& out, std::string& error) {
    Value root;
    core::json::ParseError bad;
    if (json.starts_with("\xef\xbb\xbf")) json.remove_prefix(3);
    if (!core::json::parse(json, root, bad)) { error = "line " + std::to_string(bad.line) + ": " + bad.message; return false; }
    const Value* format = root.find("format");
    const Value* version = root.find("version");
    const Value* title = root.find("title");
    const Value* sections = root.find("sections");
    if (core::newer_format(root, "jage-credits", error)) return false;
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-credits" || version == nullptr || version->type() != Type::Int || version->as_int() != 1 ||
        sections == nullptr || sections->type() != Type::Array) {
        error = "expected format jage-credits, version 1 and a sections array";
        return false;
    }
    CreditsFile read;
    if (title != nullptr) {
        if (title->type() != Type::String) { error = "expected the title as text"; return false; }
        read.title = title->as_string();
    }
    for (const Value& v : sections->as_array()) {
        CreditsSection& s = read.sections.emplace_back();
        const std::string at = "section " + std::to_string(read.sections.size());
        const Value* roles = v.find("roles");
        const Value* names = v.find("names");
        if (!read_text(v, "title", s.title)) { error = at + ": expected a title or a loc term"; return false; }
        if ((roles == nullptr) == (names == nullptr)) { error = at + ": expected roles or names"; return false; }
        if (names != nullptr) {
            if (!read_names(names, s.names)) { error = at + ": expected a list of names"; return false; }
            continue;
        }
        if (roles->type() != Type::Array || roles->as_array().empty()) { error = at + ": expected a list of roles"; return false; }
        for (const Value& r : roles->as_array()) {
            CreditsRole& role = s.roles.emplace_back();
            if (read_text(r, "role", role.role) && role.role.text.size() + role.role.term.size() > 0 && read_names(r.find("names"), role.names)) continue;
            error = at + ", role " + std::to_string(s.roles.size()) + ": expected a role or a loc term, and a list of names";
            return false;
        }
    }
    out = std::move(read);
    return true;
}

std::vector<std::string> on_screen_lines(std::string_view notices) {
    constexpr std::string_view kMark = "On screen: ";
    std::vector<std::string> out;
    for (std::string_view before; !notices.empty();) {
        const std::string_view line = take_line(notices);
        if (line.starts_with(kMark) && before.starts_with("Used in: ") && notices.starts_with(kRule)) out.emplace_back(line.substr(kMark.size()));
        before = line;
    }
    return out;
}

void fill_credits(Element& credits, const FileResolver& resolver, std::string& problem) {
    credits.clear_children();
    const std::string named = credits.attribute("src");
    CreditsFile file;
    std::string json, error;
    if (const std::string path = named.empty() ? std::string(kCreditsFile) : named; resolver && resolver(path, json)) {
        if (!read_credits(json, file, error)) problem = path + ": " + error;
    } else if (!named.empty()) problem = "credits not found: " + named;
    Element& page = credits.add(make_element("ScrollView"));
    page.set_name("credits-page");
    page.add_class("jage-credits__page");
    page.set_attribute("vertical-scrollbar", "hidden");
    page.set_attribute("role", "document");
    page.set_focusable(true);
    page.on_navigation = &scroll_page;
    if (!file.title.empty()) {
        Element& title = add_label(page, {file.title, {}}, "jage-credits__title");
        title.set_name("credits-title");
        title.set_attribute("role", "heading");
    }
    for (const CreditsSection& s : file.sections) {
        Element& section = add_box(page, "jage-credits__section");
        if (!s.title.text.empty() || !s.title.term.empty()) add_label(section, s.title, "jage-credits__heading").set_attribute("role", "heading");
        for (const CreditsRole& r : s.roles) {
            Element& role = add_box(section, "jage-credits__role");
            add_label(role, r.role, "jage-credits__job");
            Element& people = add_box(role, "jage-credits__people");
            for (const std::string& name : r.names) add_label(people, {name, {}}, "jage-credits__name");
        }
        if (!s.names.empty()) section.add_class("jage-credits__section--plain");
        for (const std::string& line : s.names) add_label(section, {line, {}}, "jage-credits__line");
    }
    Element& engine = add_box(page, "jage-credits__engine");
    add_label(engine, {std::string(kEngineLine), {}}, "jage-credits__made-with").set_name("credits-engine");
    Element& logo = engine.add(make_element("Image"));
    logo.add_class("jage-credits__logo");
    logo.set_attribute("src", kEngineLogo);
    logo.set_attribute("role", "presentation");
    std::string notices;
    if (const std::string folder = platform::configured_loose_data_path(); !folder.empty() && platform::read_text(platform::join(folder, "THIRD_PARTY_NOTICES.txt"), notices))
        for (const std::string& line : on_screen_lines(notices)) add_label(engine, {line, {}}, "jage-credits__required");
}

float style_number(const Element& e, std::string_view variable) {
    double value = 0;
    if (const auto& vars = e.style().variables)
        if (const auto it = vars->find(variable); it != vars->end() && !core::json::read_number(it->second, value)) value = 0;
    return static_cast<float>(value);
}

std::string_view image_source(const Element& image) {
    const std::string_view source = image.attribute_view("src");
    if (source != kEngineLogo) return source;
    const Color ink = image.style().color;
    return 0.2126f * ink.r + 0.7152f * ink.g + 0.0722f * ink.b > 0.5f ? std::string_view("jage:logo-dark") : std::string_view("jage:logo-light");
}

bool engine_logo_png(std::string_view source, std::span<const std::uint8_t>& png, std::uint32_t& width, std::uint32_t& height) {
    if (!source.starts_with(kEngineLogo)) return false;
    const std::string_view version = source.substr(kEngineLogo.size());
    if (version != "-dark" && version != "-light") return false;
    for (const platform::SplashLogoImage& i : platform::splash_logo_images(version == "-light")) {
        if (i.height != kLogoPixels) continue;
        png = i.png;
        width = i.width;
        height = i.height;
        return true;
    }
    return false;
}

}  // namespace jage::ui
