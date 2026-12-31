#include "jage/ui/evidence.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/text/language.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/markup.hpp"

namespace jage::ui {
namespace {

ProjectEvidenceHook g_project_hook = nullptr;

double round2(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    return std::floor(v * 100.0 + 0.5) / 100.0;
}

double round4(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    return std::floor(v * 10000.0 + 0.5) / 10000.0;
}

std::uint8_t channel_byte(float v) noexcept {
    const float clamped = std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(std::clamp(core::saturate_cast<int>(std::floor(clamped * 255.0f + 0.5f)), 0, 255));
}

bool is_visible_in_tree(const Element* e) noexcept {
    for (const Element* p = e; p != nullptr; p = p->parent()) {
        if (p->style().display == Display::None || p->style().visibility == Visibility::Hidden) return false;
    }
    return e != nullptr;
}

bool is_enabled_in_tree(const Element* e) noexcept {
    for (const Element* p = e; p != nullptr; p = p->parent()) {
        if (!p->enabled()) return false;
    }
    return e != nullptr;
}

bool is_internal_control_child(const Element& e) noexcept {
    if (e.control_part()) return true;
    if (e.has_class("jage-toggle__label") || e.has_class("jage-dropdown__label") || e.has_class("jage-prompt__label") ||
        e.has_class("jage-toggle__checkmark") || e.has_class("jage-dropdown__arrow") ||
        e.has_class("jage-dropdown__popup") || e.has_class("jage-number-pad") || e.has_class("jage-scroller")) {
        return true;
    }
    for (const Element* p = e.parent(); p != nullptr; p = p->parent()) {
        if (p->control_part() || p->has_class("jage-dropdown__popup") || p->has_class("jage-number-pad") ||
            p->has_class("jage-scroller")) {
            return true;
        }
    }
    return false;
}

bool is_focus_candidate(const Element& e) noexcept {
    if (!e.focusable() || is_internal_control_child(e)) return false;
    if (!is_visible_in_tree(&e) || !is_enabled_in_tree(&e)) return false;
    const Rect& r = e.box().world;
    return r.width > 0.0f && r.height > 0.0f;
}

std::string unique_id(std::string_view base, std::set<std::string, std::less<>>& used, std::size_t& fallback_seq) {
    std::string candidate = base.empty() ? ("node-" + std::to_string(++fallback_seq)) : std::string(base);
    if (used.insert(candidate).second) return candidate;
    for (std::size_t n = 2;; ++n) {
        std::string next = candidate + "-" + std::to_string(n);
        if (used.insert(next).second) return next;
    }
}

std::string sanitize_stem(std::string_view path) {
    std::size_t slash = path.find_last_of("/\\");
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    std::size_t dot = name.rfind('.');
    if (dot != std::string_view::npos && dot > 0) name = name.substr(0, dot);
    std::string out;
    out.reserve(name.size());
    for (const char ch : name) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || ch == '-' || ch == '_') {
            out.push_back(static_cast<char>(u >= 'A' && u <= 'Z' ? (u - 'A' + 'a') : u));
        } else if (!out.empty() && out.back() != '-') {
            out.push_back('-');
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out.empty() ? std::string("screen") : out;
}

std::string sanitize_file_part(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || ch == '-' || ch == '_') {
            out.push_back(ch);
        } else {
            out.push_back('-');
        }
    }
    return out.empty() ? std::string("item") : out;
}

std::string node_kind_of(const Element& e) {
    const std::string custom = e.attribute("data-evidence-kind");
    if (!custom.empty()) return custom;
    const std::string role = e.attribute("role");
    if (role == "tab" || e.has_class("jage-settings__tab")) return "tab";
    if (e.type() == "Toggle") return "toggle";
    if (e.type() == "Slider") return "slider";
    if (e.type() == "Dropdown") return "dropdown";
    if (e.type() == "TextField" || e.type() == "NumberField") return "text-field";
    return "button";
}

std::string reader_role_of(const Element& e, const std::string& focus_kind) {
    const std::string role = e.attribute("role");
    if (role == "heading" || role == "header") return "header";
    if (role == "tab") return "tab-button";
    if (role == "button") return "button";
    if (role == "toggle") return "toggle";
    if (role == "slider") return "slider";
    if (role == "dropdown") return "dropdown";
    if (role == "text-field" || role == "field" || role == "binding") return "text-field";
    if (role == "image") return "image";
    if (role == "static-text" || role == "text" || role == "notice") return "static-text";
    if (!focus_kind.empty()) {
        if (focus_kind == "tab") return "tab-button";
        if (focus_kind == "toggle" || focus_kind == "slider" || focus_kind == "dropdown" || focus_kind == "text-field") {
            return focus_kind;
        }
        return "button";
    }
    if (e.type() == "Button") return "button";
    if (e.type() == "Toggle") return "toggle";
    if (e.type() == "Slider") return "slider";
    if (e.type() == "Dropdown") return "dropdown";
    if (e.type() == "TextField" || e.type() == "NumberField") return "text-field";
    if (e.type() == "Image") return "image";
    if (e.type() == "Label") {
        for (const std::string& cls : e.classes()) {
            if (cls.find("title") != std::string::npos || cls.find("heading") != std::string::npos) return "header";
        }
        return "static-text";
    }
    return "none";
}

std::string dropdown_selected_text(const Element& e) {
    const std::string raw = e.attribute("choices");
    std::string_view rest = raw;
    std::string_view item;
    std::string scratch;
    std::size_t idx = 0;
    const std::size_t want = e.selected_index();
    while (next_choice(rest, item, scratch)) {
        if (idx == want) return std::string(item);
        ++idx;
    }
    return {};
}

// Never leaks password text; returns empty when no accessible label is present.
std::string safe_label_of(const Element& e) {
    const std::string aria = e.attribute("aria-label");
    if (!aria.empty()) return aria;
    if (e.password() || e.password_protected()) return {};
    if (!e.text().empty()) return e.text();
    for (const ElementPtr& c : e.children()) {
        if (c->type() == "Label" && !c->password() && !c->password_protected() && !c->text().empty()) {
            return c->text();
        }
    }
    return {};
}

std::string safe_value_of(const Element& e, std::string_view role) {
    if (e.password() || e.password_protected()) return "masked";
    if (role == "slider") return core::json::shortest_number(e.value());
    if (role == "dropdown") return dropdown_selected_text(e);
    if (role == "text-field") return e.text();
    if (role == "toggle") return e.checked() ? std::string("on") : std::string("off");
    return {};
}

double attr_number(const Element& e, std::string_view key, double fallback) {
    const std::string raw = e.attribute(key);
    if (raw.empty()) return fallback;
    double value = fallback;
    return core::json::read_number(raw, value) && std::isfinite(value) ? value : fallback;
}

// The style an element ends in: a fade that began with the focus still shows the one before it.
const ComputedStyle& at_rest(const Element& e) noexcept { return e.target_style; }

float cumulative_opacity(const Element& e) noexcept {
    float op = 1.0f;
    for (const Element* p = &e; p != nullptr; p = p->parent()) {
        op *= std::clamp(at_rest(*p).opacity, 0.0f, 1.0f);
    }
    return op;
}

void collect_background_layers(const Element& e, bool include_self, std::string_view canvas_bg, bool canvas_opaque,
                               std::vector<std::string>& layers, bool& opaque) {
    layers.clear();
    opaque = false;
    std::vector<const Element*> chain;
    for (const Element* p = include_self ? &e : e.parent(); p != nullptr; p = p->parent()) chain.push_back(p);
    std::reverse(chain.begin(), chain.end());
    if (!canvas_bg.empty()) {
        layers.emplace_back(canvas_bg);
        if (canvas_opaque) opaque = true;
    }
    float op = 1.0f;
    for (const Element* node : chain) {
        op *= std::clamp(at_rest(*node).opacity, 0.0f, 1.0f);
        const Color bg = at_rest(*node).background_color;
        const float eff_a = std::clamp(bg.a, 0.0f, 1.0f) * op;
        if (eff_a > 0.002f) {
            layers.push_back(color_to_hex(bg, op));
            if (eff_a >= 0.996f) opaque = true;
        }
    }
}

const FontFace* resolve_face(const FontSet& fonts, std::string_view family, bool bold) {
    if (fonts.count() == 0) return nullptr;
    if (!family.empty()) {
        for (std::size_t i = 0; i < fonts.count(); ++i) {
            const FontFace& f = fonts.face(i);
            if (f.family == family) {
                if (bold && f.bold_face < fonts.count()) return &fonts.face(f.bold_face);
                return &f;
            }
        }
    }
    const FontFace& first = fonts.face(0);
    if (bold && first.bold_face < fonts.count()) return &fonts.face(first.bold_face);
    return &first;
}

void measure_font_heights(const FontSet& fonts, const Element& e, float effective_size, double& body_px, double& smallest_px) {
    const float sz = effective_size > 0.0f ? effective_size : 14.0f;
    const FontFace* face = resolve_face(fonts, e.style().font_family, e.style().font_weight >= 600);
    if (face != nullptr) {
        if (const assets::Font* font = face->font(); font != nullptr && font->units_per_em() > 0) {
            const double upem = static_cast<double>(font->units_per_em());
            const double body_units = static_cast<double>(font->ascender()) - static_cast<double>(font->descender());
            body_px = body_units > 0.0 ? (body_units / upem) * static_cast<double>(sz) : static_cast<double>(sz);
            double x_units = 0.0;
            const std::uint16_t x_gid = font->glyph_index(static_cast<std::uint32_t>('x'));
            if (x_gid != 0) {
                const assets::GlyphMetrics m = font->metrics(x_gid);
                if (m.ymax > m.ymin) x_units = static_cast<double>(m.ymax - m.ymin);
            }
            if (x_units <= 0.0) {
                const std::uint16_t cap_gid = font->glyph_index(static_cast<std::uint32_t>('H'));
                if (cap_gid != 0) {
                    const assets::GlyphMetrics m = font->metrics(cap_gid);
                    if (m.ymax > m.ymin) x_units = static_cast<double>(m.ymax - m.ymin) * 0.72;
                }
            }
            smallest_px = x_units > 0.0 ? (x_units / upem) * static_cast<double>(sz) : static_cast<double>(sz) * 0.52;
            body_px = round2(body_px);
            smallest_px = round2(smallest_px);
            return;
        }
        if (face->atlas.pixel_size > 0.0f && (face->atlas.ascender != 0.0f || face->atlas.descender != 0.0f)) {
            const double ratio = (static_cast<double>(face->atlas.ascender) - static_cast<double>(face->atlas.descender)) /
                                 static_cast<double>(face->atlas.pixel_size);
            body_px = round2(ratio > 0.0 ? ratio * static_cast<double>(sz) : static_cast<double>(sz));
            smallest_px = round2(static_cast<double>(sz) * 0.52);
            return;
        }
    }
    body_px = round2(static_cast<double>(sz));
    smallest_px = round2(static_cast<double>(sz) * 0.52);
}

std::string text_role_of(const Element& e) {
    const std::string role = e.attribute("role");
    if (role == "heading" || role == "header") return "heading";
    if (e.type() == "Button") return "button";
    for (const std::string& cls : e.classes()) {
        if (cls.find("title") != std::string::npos || cls.find("heading") != std::string::npos) return "heading";
    }
    return "label";
}

bool has_visible_text(const Element& e) {
    if (is_internal_control_child(e) || !is_visible_in_tree(&e)) return false;
    if (e.password() || e.password_protected()) return false;
    if (e.type() == "InputPrompt") return !e.text().empty();
    return !e.display_text().empty();
}

void split_csv(std::string_view text, std::vector<std::string>& out) {
    std::size_t at = 0;
    while (at <= text.size()) {
        std::size_t comma = text.find(',', at);
        if (comma == std::string_view::npos) comma = text.size();
        std::string_view part = text.substr(at, comma - at);
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
        if (!part.empty()) out.emplace_back(part);
        at = comma + 1;
    }
}

bool is_wrap_move(const Rect& from, const Rect& to, NavigationDirection dir) noexcept {
    constexpr float kEps = 0.5f;
    const float fx = from.x + from.width * 0.5f;
    const float fy = from.y + from.height * 0.5f;
    const float tx = to.x + to.width * 0.5f;
    const float ty = to.y + to.height * 0.5f;
    switch (dir) {
        case NavigationDirection::Down: return ty < fy - kEps;
        case NavigationDirection::Up: return ty > fy + kEps;
        case NavigationDirection::Right: return tx < fx - kEps;
        case NavigationDirection::Left: return tx > fx + kEps;
        default: return false;
    }
}

std::string_view direction_name(NavigationDirection dir) noexcept {
    switch (dir) {
        case NavigationDirection::Up: return "up";
        case NavigationDirection::Down: return "down";
        case NavigationDirection::Left: return "left";
        case NavigationDirection::Right: return "right";
        default: return "none";
    }
}

std::string reference_bound(const std::string& dir) {
    for (std::string at = dir;;) {
        if (platform::exists(platform::join(at, "project.json"))) return at;
        const std::string up(platform::parent_path(at));
        if (up.empty() || up == at) return dir;
        at = up;
    }
}

bool raster_available() {
    for (const rhi::Backend b : rhi::available_backends()) {
        if (b != rhi::Backend::Null) return true;
    }
    return false;
}

class FileImages final : public ImageProvider {
public:
    explicit FileImages(std::string dir) : dir_(std::move(dir)) {}
    bool resolve(std::string_view source, TextureRef& out, ImagePixels* pixels) override {
        const Entry& e = load(source);
        if (e.image.width == 0) return false;
        out = TextureRef{e.key, e.image.width, e.image.height};
        if (pixels != nullptr) {
            pixels->width = e.image.width;
            pixels->height = e.image.height;
            pixels->rgba = e.image.pixels;
        }
        return true;
    }
    void upload(CanvasRenderer& r) const {
        for (const auto& [source, e] : images_) {
            if (e.image.width != 0) r.register_image(e.key, e.image.width, e.image.height, e.image.pixels);
        }
    }

private:
    struct Entry {
        std::uint64_t key = 0;
        assets::Image image;
    };
    const Entry& load(std::string_view source) {
        const std::string name(source);
        if (const auto it = images_.find(name); it != images_.end()) return it->second;
        Entry& e = images_[name];
        e.key = core::fnv1a64(source) | 1u;
        if (source.starts_with("asset:") || source.starts_with("jage-texture:") || source.starts_with(kSpriteSource)) {
            return e;
        }
        const std::string beside = platform::join(dir_, name);
        const std::string file = platform::exists(beside) ? beside : platform::exists(name) ? name : std::string();
        if (!file.empty() && !assets::load_image_rgba8(file, e.image, "ui")) e.image = assets::Image{};
        return e;
    }
    std::string dir_;
    std::map<std::string, Entry> images_;
};

void blend_pixel(std::uint8_t* dst, std::uint8_t sr, std::uint8_t sg, std::uint8_t sb, std::uint8_t sa) noexcept {
    if (sa == 0) return;
    if (sa == 255) {
        dst[0] = sr;
        dst[1] = sg;
        dst[2] = sb;
        dst[3] = 255;
        return;
    }
    const int inv = 255 - static_cast<int>(sa);
    dst[0] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(sr) + (static_cast<int>(dst[0]) * inv + 127) / 255));
    dst[1] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(sg) + (static_cast<int>(dst[1]) * inv + 127) / 255));
    dst[2] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(sb) + (static_cast<int>(dst[2]) * inv + 127) / 255));
    dst[3] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(sa) + (static_cast<int>(dst[3]) * inv + 127) / 255));
}

// A gradient's premultiplied colour at (u, w) from its box's centre, read from the ramp as canvas.slang does.
std::array<std::uint8_t, 4> gradient_at(const GradientRamp& ramp, const CanvasVertex& v, float u, float w) noexcept {
    float t = v.mode == static_cast<std::uint32_t>(DrawMode::LinearGradient) ? u * v.s0 + w * v.s1 + v.s2 : std::hypot((u - v.s0) * v.s2, (w - v.s1) * v.s3) - v.p2;
    if (v.p3 > 0.5f) t -= std::floor(t);
    const std::uint8_t* at = ramp.rgba.data() + static_cast<std::size_t>(std::clamp(t, 0.0f, 1.0f) * 255.0f + 0.5f) * 4u;
    const std::uint32_t alpha = ((v.color >> 24u) * at[3] + 127u) / 255u;
    const auto lit = [alpha](std::uint8_t c) { return static_cast<std::uint8_t>((c * alpha + 127u) / 255u); };
    return {lit(at[0]), lit(at[1]), lit(at[2]), static_cast<std::uint8_t>(alpha)};
}

bool load_font_spec_into(FontSet& set, std::string_view spec, std::string& error) {
    const std::size_t eq = spec.find('=');
    if (eq == std::string_view::npos) {
        error = "font spec must be family=file[:script,script]";
        return false;
    }
    const std::string family(spec.substr(0, eq));
    std::string file(spec.substr(eq + 1));
    std::vector<std::string> scripts;
    const std::size_t colon = file.rfind(':');
    if (colon != std::string::npos && colon > 1) {
        std::string list = file.substr(colon + 1);
        file.resize(colon);
        split_csv(list, scripts);
    }
    if (scripts.empty()) scripts = {"latin", "latin-ext"};
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) {
        error = "cannot read font " + file;
        return false;
    }
    std::vector<std::string_view> views(scripts.begin(), scripts.end());
    return load_font_face(set, family, bytes, views, 32, error);
}

std::string read_project_product_name(std::string_view project_dir) {
    std::string text;
    if (platform::read_text(platform::join(project_dir, "project.json"), text)) {
        core::json::Value root;
        core::json::ParseError err;
        if (core::json::parse(text, root, err) && root.type() == core::json::Type::Object) {
            if (const auto* settings = root.find("settings"); settings && settings->type() == core::json::Type::Object) {
                if (const auto* player = settings->find("player"); player && player->type() == core::json::Type::Object) {
                    if (const auto* pname = player->find("product_name");
                        pname && pname->type() == core::json::Type::String && !pname->as_string().empty() &&
                        pname->as_string() != "__NAME__") {
                        return pname->as_string();
                    }
                }
            }
            if (const auto* name = root.find("name");
                name && name->type() == core::json::Type::String && !name->as_string().empty() &&
                name->as_string() != "__NAME__") {
                return name->as_string();
            }
        }
    }
    return sanitize_stem(platform::normalize(project_dir));
}

bool load_project_localization(std::string_view project_dir, std::shared_ptr<text::LocalizationManager>& manager,
                               std::vector<std::string>& locales, std::string& error) {
    manager = std::make_shared<text::LocalizationManager>();
    locales.clear();
    const std::string folder = platform::join(project_dir, "localization");
    auto add_source = [&](const std::string& path) {
        if (!platform::exists(platform::join(path, "source.json"))) return true;
        auto source = std::make_shared<text::LocalizationSource>();
        if (!source->load(path, error)) return false;
        for (const text::LanguageDefinition& lang : source->languages) {
            if (std::find(locales.begin(), locales.end(), lang.code) == locales.end()) locales.push_back(lang.code);
        }
        manager->add_source(std::move(source));
        return true;
    };
    if (!add_source(folder)) return false;
    std::vector<platform::FileInfo> files;
    if (platform::list_directory(folder, files)) {
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        for (const platform::FileInfo& info : files) {
            if (info.directory && !info.link && !add_source(platform::join(folder, info.name))) return false;
        }
    }
    return true;
}

std::string pick_longest_locale(const text::LocalizationManager& manager, std::span<const std::string> locales,
                                std::string_view fallback) {
    if (locales.empty()) return std::string(fallback);
    std::string best = locales.front();
    std::size_t best_len = 0;
    for (const std::string& code : locales) {
        std::size_t total = 0;
        for (const auto& src : manager.sources()) {
            if (const text::LanguageTable* tbl = src->table(code)) {
                for (const auto& [k, entry] : tbl->entries()) total += entry.value.size();
            }
        }
        if (total > best_len || (total == best_len && code != fallback && best == fallback)) {
            best_len = total;
            best = code;
        }
    }
    return best;
}

}  // namespace

std::string color_to_hex(Color c, float opacity) {
    const std::uint8_t r = channel_byte(c.r);
    const std::uint8_t g = channel_byte(c.g);
    const std::uint8_t b = channel_byte(c.b);
    const std::uint8_t a = channel_byte(std::clamp(c.a, 0.0f, 1.0f) * std::clamp(opacity, 0.0f, 1.0f));
    char buf[16];
    if (a == 255) {
        std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", static_cast<unsigned>(r), static_cast<unsigned>(g),
                      static_cast<unsigned>(b));
    } else {
        std::snprintf(buf, sizeof(buf), "#%02x%02x%02x%02x", static_cast<unsigned>(r), static_cast<unsigned>(g),
                      static_cast<unsigned>(b), static_cast<unsigned>(a));
    }
    return std::string(buf);
}

bool parse_resolution(std::string_view text, EvidenceResolution& out) {
    const std::size_t x = text.find('x');
    if (x == std::string_view::npos || x == 0 || x + 1 >= text.size()) return false;
    std::uint32_t w = 0, h = 0;
    const auto r1 = std::from_chars(text.data(), text.data() + x, w);
    const auto r2 = std::from_chars(text.data() + x + 1, text.data() + text.size(), h);
    if (r1.ec != std::errc{} || r1.ptr != text.data() + x || r2.ec != std::errc{} || r2.ptr != text.data() + text.size()) {
        return false;
    }
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    out = EvidenceResolution{w, h};
    return true;
}

std::string format_resolution(EvidenceResolution r) {
    return std::to_string(r.width) + "x" + std::to_string(r.height);
}

bool load_evidence_fonts(const EvidenceExportOptions& opt, std::shared_ptr<FontSet>& out, std::string& error) {
    auto set = std::make_shared<FontSet>();
    for (const std::string& spec : opt.font_specs) {
        if (!load_font_spec_into(*set, spec, error)) return false;
    }
    if (opt.default_fonts) {
        std::vector<std::string> missing;
        if (!load_default_fonts(*set, error, {}, &missing)) return false;
        if (!missing.empty()) {
            error = missing_default_fonts_text({}, missing);
            return false;
        }
        (void)add_system_font(*set);
    }
    if (set->count() == 0) {
        const std::string font_dir = engine_font_directory();
        const std::string roboto = platform::join(font_dir, kChromeLatinFont);
        std::vector<std::uint8_t> bytes;
        if (platform::read_file(roboto, bytes)) {
            constexpr std::string_view scripts[] = {"latin", "latin-ext", "greek", "cyrillic"};
            std::string font_error;
            (void)load_font_face(*set, "Roboto", bytes, scripts, 32, font_error);
        }
    }
    out = std::move(set);
    return true;
}

void extract_screen_evidence(Document& doc, const FontSet& fonts, const ScreenExtractOptions& opt,
                             EvidenceScreen& out_screen, std::vector<EvidenceText>& out_text,
                             std::vector<EvidenceContrast>& out_contrast) {
    JAGE_PROFILE_ZONE("ui.evidence", "ui");
    (void)doc.update(0.0f);

    out_screen = EvidenceScreen{};
    out_screen.id = opt.screen_id;
    out_screen.kind = opt.screen_kind;
    out_screen.cancel = opt.cancel;
    out_screen.feedback = opt.feedback;

    const float doc_w = doc.width() > 0.0f ? doc.width() : static_cast<float>(opt.capture_resolution.width);
    const float doc_h = doc.height() > 0.0f ? doc.height() : static_cast<float>(opt.capture_resolution.height);
    const std::string capture_str = format_resolution(opt.capture_resolution);

    // 1. Collect navigable focusable nodes in deterministic document order.
    std::vector<Element*> focus_elements;
    std::unordered_map<const Element*, std::string> focus_ids;
    std::unordered_map<const Element*, std::string> focus_kinds;
    std::set<std::string, std::less<>> used_focus_ids;
    std::size_t focus_seq = 0;

    doc.root().visit([&](Element& e) {
        if (!is_focus_candidate(e)) return;
        const std::string id = unique_id(e.name(), used_focus_ids, focus_seq);
        const std::string kind = node_kind_of(e);
        focus_elements.push_back(&e);
        focus_ids.emplace(&e, id);
        focus_kinds.emplace(&e, kind);

        EvidenceNode node;
        node.id = id;
        node.label = safe_label_of(e);
        node.kind = kind;
        node.destructive = e.attribute("data-destructive") == "true" || opt.destructive_ids.contains(id);
        const std::string attr_confirm = e.attribute("data-confirm");
        if (!attr_confirm.empty()) {
            node.confirm = attr_confirm;
        } else if (const auto it = opt.confirm_targets.find(id); it != opt.confirm_targets.end()) {
            node.confirm = it->second;
        }
        node.hold_alternative = e.attribute("data-hold-alternative") == "true";

        if (kind == "slider" || kind == "stepper" || kind == "cycle") {
            const bool slider = e.type() == "Slider";  // the control's own range
            const bool has_bounds = !e.attribute("min").empty() || !e.attribute("max").empty() || slider;
            if (has_bounds) {
                node.range.valid = true;
                node.range.min = attr_number(e, slider ? "low" : "min", 0.0);
                node.range.max = attr_number(e, slider ? "high" : "max", slider ? 1.0 : 100.0);
                node.range.step = attr_number(e, "step", slider ? (node.range.max - node.range.min) / 20 : 1.0);
                node.range.wraps = e.attribute("data-range-wraps") == "true";
                node.range.unit = e.attribute("data-range-unit");
            }
        }

        const Rect& r = e.box().world;
        if (doc_w > 0.0f && doc_h > 0.0f) {
            node.rect.valid = true;
            node.rect.x = round4(static_cast<double>(r.x) / static_cast<double>(doc_w));
            node.rect.y = round4(static_cast<double>(r.y) / static_cast<double>(doc_h));
            node.rect.w = round4(static_cast<double>(r.width) / static_cast<double>(doc_w));
            node.rect.h = round4(static_cast<double>(r.height) / static_cast<double>(doc_h));
        }
        out_screen.nodes.push_back(std::move(node));
    });

    // Resolve initial focus and primary action.
    auto has_node = [&](std::string_view id) {
        return std::any_of(out_screen.nodes.begin(), out_screen.nodes.end(),
                           [&](const EvidenceNode& n) { return n.id == id; });
    };
    if (!opt.initial_focus.empty()) {
        out_screen.initial_focus = opt.initial_focus;
    } else if (doc.focused() != nullptr && focus_ids.contains(doc.focused())) {
        out_screen.initial_focus = focus_ids[doc.focused()];
    } else if (!out_screen.nodes.empty()) {
        out_screen.initial_focus = out_screen.nodes.front().id;
    }

    if (opt.primary_action.has_value()) {
        out_screen.primary_action = opt.primary_action;
    } else {
        for (const Element* e : focus_elements) {
            if (e->attribute("data-primary") == "true") {
                out_screen.primary_action = focus_ids[e];
                break;
            }
        }
        if (!out_screen.primary_action.has_value() && !out_screen.initial_focus.empty() && has_node(out_screen.initial_focus) &&
            opt.screen_kind != "confirm-dialog") {
            out_screen.primary_action = out_screen.initial_focus;
        }
    }

    // 2. Drive real directional navigation from every focusable element.
    Element* saved_focus = doc.focused();
    constexpr NavigationDirection kDirections[] = {
        NavigationDirection::Up, NavigationDirection::Down, NavigationDirection::Left, NavigationDirection::Right};
    for (Element* from : focus_elements) {
        const std::string& from_id = focus_ids[from];
        for (const NavigationDirection dir : kDirections) {
            doc.focus(from);
            (void)doc.navigate(*from, dir);
            Element* landed = doc.focused();
            if (landed != nullptr && landed != from) {
                if (const auto it = focus_ids.find(landed); it != focus_ids.end()) {
                    out_screen.edges.push_back(EvidenceEdge{
                        from_id,
                        std::string(direction_name(dir)),
                        it->second,
                        is_wrap_move(from->box().world, landed->box().world, dir),
                    });
                }
            }
        }
    }
    doc.focus(saved_focus);
    (void)doc.update(0.0f);

    // 3. Collect hints from InputPrompt elements and explicit hint attributes.
    std::set<std::string, std::less<>> seen_hints;
    doc.root().visit([&](const Element& e) {
        if (!is_visible_in_tree(&e)) return;
        if (e.type() == "InputPrompt") {
            std::string action = e.attribute("data-hint-action");
            if (action.empty()) {
                if (e.name() == "jage-confirm") action = "confirm";
                else if (e.name() == "jage-back") action = "back";
                else if (!e.name().empty()) action = e.name();
                else action = e.text();
            }
            if (action.empty() || !seen_hints.insert(action).second) return;
            const bool has_glyph = !e.attribute("glyph-keyboard").empty() || !e.attribute("glyph-gamepad").empty() ||
                                   !e.attribute("glyph-touch").empty();
            const bool forced_literal = e.attribute("data-hint-literal") == "true";
            out_screen.hints.push_back(EvidenceHint{std::move(action), (!forced_literal && has_glyph) ? "input-layer" : "literal"});
        } else if (!e.attribute("data-hint-action").empty()) {
            std::string action = e.attribute("data-hint-action");
            if (!seen_hints.insert(action).second) return;
            const std::string src = e.attribute("data-hint-literal") == "true" ? "literal" : "input-layer";
            out_screen.hints.push_back(EvidenceHint{std::move(action), src});
        }
    });

    // 4. Extract effective text size and resolved text contrast samples.
    std::set<std::string, std::less<>> used_text_ids;
    std::set<std::string, std::less<>> used_contrast_ids;
    std::size_t text_seq = 0;
    std::size_t contrast_seq = 0;
    std::string first_heading;

    doc.root().visit([&](const Element& e) {
        if (!has_visible_text(e)) return;
        const std::string t_role = text_role_of(e);
        if (t_role == "heading" && first_heading.empty() && !e.display_text().empty()) first_heading = e.display_text();

        const std::string base = !e.name().empty() ? e.name() : (t_role + "-" + std::to_string(text_seq + 1));
        const std::string tid = unique_id(base, used_text_ids, text_seq);
        double body_px = 0.0, smallest_px = 0.0;
        measure_font_heights(fonts, e, at_rest(e).font_size * opt.text_scale, body_px, smallest_px);
        out_text.push_back(EvidenceText{opt.screen_id, tid, t_role, capture_str, body_px, smallest_px});

        EvidenceContrast pair;
        pair.screen = opt.screen_id;
        pair.id = unique_id(base, used_contrast_ids, contrast_seq);
        pair.role = is_enabled_in_tree(&e) ? "text" : "inactive-text";
        pair.fg = color_to_hex(at_rest(e).color, cumulative_opacity(e));
        bool opaque = false;
        collect_background_layers(e, true, opt.canvas_background, opt.canvas_opaque, pair.layers, opaque);
        pair.backdrop = opaque ? "opaque" : "scene";
        if (!opaque) pair.scene_samples = opt.scene_samples;
        out_contrast.push_back(std::move(pair));
    });

    // 5. Resolve focus-indicator contrast samples under live :focus cascade; leave unchanged controls without a focus cue.
    struct UnfocusedVisual {
        Color border;
        Color bg;
        Color fg;
        float border_width = 0.0f;
    };
    std::unordered_map<const Element*, UnfocusedVisual> unfocused;
    doc.focus(nullptr);
    (void)doc.update(0.0f);
    doc.root().visit([&](const Element& el) {
        const ComputedStyle& now = at_rest(el);
        unfocused.emplace(&el, UnfocusedVisual{now.border_color[0], now.background_color, now.color, now.border_width[0]});
    });
    auto detect_focus_cue = [&](const Element& el, Color& indicator, bool& against_parent) -> bool {
        const auto it = unfocused.find(&el);
        if (it == unfocused.end()) return false;
        const UnfocusedVisual& u = it->second;
        const ComputedStyle& now = at_rest(el);
        const Color fb = now.border_color[0];
        const Color fbg = now.background_color;
        const Color fc = now.color;
        const float fw = now.border_width[0];
        if (fw > 0.0f && fb.a > 0.01f && (!(fb == u.border) || std::abs(fw - u.border_width) > 0.01f)) {
            indicator = fb;
            against_parent = true;
            return true;
        }
        if (fbg.a > 0.01f && !(fbg == u.bg)) {
            indicator = fbg;
            against_parent = true;
            return true;
        }
        if (fc.a > 0.01f && !(fc == u.fg)) {
            indicator = fc;
            against_parent = false;
            return true;
        }
        return false;
    };
    for (Element* e : focus_elements) {
        doc.focus(e);
        (void)doc.update(0.0f);

        const Element* cue_el = nullptr;
        Color indicator{};
        bool against_parent = false;
        if (detect_focus_cue(*e, indicator, against_parent)) {
            cue_el = e;
        } else {
            e->visit([&](const Element& child) {
                if (cue_el != nullptr || &child == e) return;
                if (detect_focus_cue(child, indicator, against_parent)) cue_el = &child;
            });
        }
        if (cue_el == nullptr) continue;

        EvidenceContrast pair;
        pair.screen = opt.screen_id;
        pair.id = unique_id(focus_ids[e] + "-focus", used_contrast_ids, contrast_seq);
        pair.role = "focus-indicator";
        pair.fg = color_to_hex(indicator, cumulative_opacity(*cue_el));
        bool opaque = false;
        collect_background_layers(*cue_el, !against_parent, opt.canvas_background, opt.canvas_opaque, pair.layers, opaque);
        pair.backdrop = opaque ? "opaque" : "scene";
        if (!opaque) pair.scene_samples = opt.scene_samples;
        out_contrast.push_back(std::move(pair));
    }
    doc.focus(saved_focus);
    (void)doc.update(0.0f);

    // 6. Build the reading-order screenReader tree matching every focus node id.
    if (opt.include_screen_reader && !out_screen.nodes.empty()) {
        out_screen.screen_reader.present = true;
        out_screen.screen_reader.title = !opt.title.empty() ? opt.title : (!first_heading.empty() ? first_heading : opt.screen_id);
        doc.root().visit([&](const Element& e) {
            if (!is_visible_in_tree(&e) || is_internal_control_child(e)) return;
            if (e.attribute("role") == "presentation") return;
            const auto fid_it = focus_ids.find(&e);
            const bool is_focus_node = fid_it != focus_ids.end();
            const std::string fkind = is_focus_node ? focus_kinds[&e] : std::string();
            const std::string role = reader_role_of(e, fkind);
            if (!is_focus_node && role != "header" && role != "static-text" && role != "image") return;

            std::string label = safe_label_of(e);
            if (label.empty()) return;
            EvidenceScreenReaderNode sr;
            if (is_focus_node) sr.id = fid_it->second;
            sr.role = role;
            sr.label = std::move(label);
            sr.value = safe_value_of(e, role);
            sr.focusable = is_focus_node;
            if (!is_enabled_in_tree(&e)) sr.state.emplace_back("disabled");
            if (role == "toggle" && e.checked()) sr.state.emplace_back("checked");
            if (is_focus_node) {
                sr.actions.emplace_back("activate");
                if (role == "slider") {
                    sr.actions.emplace_back("increment");
                    sr.actions.emplace_back("decrement");
                }
            }
            out_screen.screen_reader.nodes.push_back(std::move(sr));
        });
        out_screen.screen_reader.present = !out_screen.screen_reader.nodes.empty();
    }
}

core::json::Value evidence_to_json(const EvidenceManifest& m) {
    using namespace core::json;
    Object root;
    root.emplace_back("schemaVersion", Value(m.schema_version));
    root.emplace_back("product", Value(m.product));
    root.emplace_back("engine", Value(m.engine));
    {
        Object gen;
        gen.emplace_back("name", Value(m.generator_name));
        gen.emplace_back("version", Value(m.generator_version));
        if (!m.generator_command.empty()) gen.emplace_back("command", Value(m.generator_command));
        root.emplace_back("generator", Value(std::move(gen)));
    }
    root.emplace_back("capturedAt", Value(m.captured_at));
    {
        Array targets;
        for (const std::string& t : m.targets) targets.emplace_back(Value(t));
        root.emplace_back("targets", Value(std::move(targets)));
    }
    {
        Object ref;
        ref.emplace_back("width", Value(static_cast<std::int64_t>(m.reference_resolution.width)));
        ref.emplace_back("height", Value(static_cast<std::int64_t>(m.reference_resolution.height)));
        ref.emplace_back("scaleMode", Value(m.reference_resolution.scale_mode));
        ref.emplace_back("match", Value(m.reference_resolution.match));
        root.emplace_back("referenceResolution", Value(std::move(ref)));
    }
    root.emplace_back("defaultLocale", Value(m.default_locale));
    root.emplace_back("longestLocale", Value(m.longest_locale));
    if (!m.options.empty()) {
        Array opts;
        for (const std::string& o : m.options) opts.emplace_back(Value(o));
        root.emplace_back("options", Value(std::move(opts)));
    }
    if (!m.options_not_applicable.empty()) {
        Array na;
        for (const EvidenceOptionNA& item : m.options_not_applicable) {
            Object o;
            o.emplace_back("option", Value(item.option));
            o.emplace_back("reason", Value(item.reason));
            na.emplace_back(Value(std::move(o)));
        }
        root.emplace_back("optionsNotApplicable", Value(std::move(na)));
    }
    {
        Array screens;
        for (const EvidenceScreen& s : m.screens) {
            Object so;
            so.emplace_back("id", Value(s.id));
            so.emplace_back("kind", Value(s.kind));
            if (!s.initial_focus.empty()) so.emplace_back("initialFocus", Value(s.initial_focus));
            if (s.primary_action.has_value()) so.emplace_back("primaryAction", Value(*s.primary_action));
            else so.emplace_back("primaryAction", Value(nullptr));
            if (!s.cancel.action.empty()) {
                Object co;
                co.emplace_back("action", Value(s.cancel.action));
                if (!s.cancel.reason.empty()) co.emplace_back("reason", Value(s.cancel.reason));
                so.emplace_back("cancel", Value(std::move(co)));
            }
            if (!s.shortcuts.empty()) {
                Array sc;
                for (const EvidenceShortcut& item : s.shortcuts) {
                    Object o;
                    o.emplace_back("input", Value(item.input));
                    o.emplace_back("action", Value(item.action));
                    sc.emplace_back(Value(std::move(o)));
                }
                so.emplace_back("shortcuts", Value(std::move(sc)));
            }
            if (!s.hints.empty()) {
                Array hs;
                for (const EvidenceHint& item : s.hints) {
                    Object o;
                    o.emplace_back("action", Value(item.action));
                    o.emplace_back("glyphSource", Value(item.glyph_source));
                    hs.emplace_back(Value(std::move(o)));
                }
                so.emplace_back("hints", Value(std::move(hs)));
            }
            if (s.feedback.declared) {
                Object fb;
                fb.emplace_back("navigate", s.feedback.navigate.has_value() ? Value(*s.feedback.navigate) : Value(nullptr));
                fb.emplace_back("confirm", s.feedback.confirm.has_value() ? Value(*s.feedback.confirm) : Value(nullptr));
                fb.emplace_back("back", s.feedback.back.has_value() ? Value(*s.feedback.back) : Value(nullptr));
                fb.emplace_back("error", s.feedback.error.has_value() ? Value(*s.feedback.error) : Value(nullptr));
                fb.emplace_back("haptics", Value(s.feedback.haptics));
                so.emplace_back("feedback", Value(std::move(fb)));
            }
            if (s.screen_reader.present) {
                Object sr;
                sr.emplace_back("title", Value(s.screen_reader.title));
                Array srn;
                for (const EvidenceScreenReaderNode& rn : s.screen_reader.nodes) {
                    Object o;
                    if (!rn.id.empty()) o.emplace_back("id", Value(rn.id));
                    o.emplace_back("role", Value(rn.role));
                    if (!rn.label.empty()) o.emplace_back("label", Value(rn.label));
                    if (!rn.value.empty()) o.emplace_back("value", Value(rn.value));
                    if (!rn.state.empty()) {
                        Array st;
                        for (const std::string& x : rn.state) st.emplace_back(Value(x));
                        o.emplace_back("state", Value(std::move(st)));
                    }
                    if (!rn.hint.empty()) o.emplace_back("hint", Value(rn.hint));
                    o.emplace_back("focusable", Value(rn.focusable));
                    if (!rn.actions.empty()) {
                        Array ac;
                        for (const std::string& x : rn.actions) ac.emplace_back(Value(x));
                        o.emplace_back("actions", Value(std::move(ac)));
                    }
                    srn.emplace_back(Value(std::move(o)));
                }
                sr.emplace_back("nodes", Value(std::move(srn)));
                so.emplace_back("screenReader", Value(std::move(sr)));
            }
            {
                Array nodes;
                for (const EvidenceNode& n : s.nodes) {
                    Object no;
                    no.emplace_back("id", Value(n.id));
                    no.emplace_back("label", Value(n.label));
                    no.emplace_back("kind", Value(n.kind));
                    if (n.destructive) no.emplace_back("destructive", Value(true));
                    if (n.destructive || n.confirm != "none") no.emplace_back("confirm", Value(n.confirm));
                    if (n.hold_alternative) no.emplace_back("holdAlternative", Value(true));
                    if (n.range.valid) {
                        Object ro;
                        ro.emplace_back("min", Value(n.range.min));
                        ro.emplace_back("max", Value(n.range.max));
                        ro.emplace_back("step", Value(n.range.step));
                        ro.emplace_back("wraps", Value(n.range.wraps));
                        if (!n.range.unit.empty()) ro.emplace_back("unit", Value(n.range.unit));
                        no.emplace_back("range", Value(std::move(ro)));
                    }
                    if (n.rect.valid) {
                        Object rc;
                        rc.emplace_back("x", Value(n.rect.x));
                        rc.emplace_back("y", Value(n.rect.y));
                        rc.emplace_back("w", Value(n.rect.w));
                        rc.emplace_back("h", Value(n.rect.h));
                        no.emplace_back("rect", Value(std::move(rc)));
                    }
                    nodes.emplace_back(Value(std::move(no)));
                }
                so.emplace_back("nodes", Value(std::move(nodes)));
            }
            {
                Array edges;
                for (const EvidenceEdge& e : s.edges) {
                    Object eo;
                    eo.emplace_back("from", Value(e.from));
                    eo.emplace_back("dir", Value(e.dir));
                    eo.emplace_back("to", Value(e.to));
                    eo.emplace_back("wrap", Value(e.wrap));
                    edges.emplace_back(Value(std::move(eo)));
                }
                so.emplace_back("edges", Value(std::move(edges)));
            }
            screens.emplace_back(Value(std::move(so)));
        }
        root.emplace_back("screens", Value(std::move(screens)));
    }
    {
        Array texts;
        for (const EvidenceText& t : m.text) {
            Object to;
            to.emplace_back("screen", Value(t.screen));
            to.emplace_back("id", Value(t.id));
            to.emplace_back("role", Value(t.role));
            to.emplace_back("capture", Value(t.capture));
            to.emplace_back("bodyHeightPx", Value(t.body_height_px));
            to.emplace_back("smallestGlyphPx", Value(t.smallest_glyph_px));
            texts.emplace_back(Value(std::move(to)));
        }
        root.emplace_back("text", Value(std::move(texts)));
    }
    {
        Array contrasts;
        for (const EvidenceContrast& c : m.contrast) {
            Object co;
            co.emplace_back("screen", Value(c.screen));
            co.emplace_back("id", Value(c.id));
            co.emplace_back("role", Value(c.role));
            co.emplace_back("fg", Value(c.fg));
            Array layers;
            for (const std::string& l : c.layers) layers.emplace_back(Value(l));
            co.emplace_back("layers", Value(std::move(layers)));
            co.emplace_back("backdrop", Value(c.backdrop));
            if (c.backdrop == "scene" && !c.scene_samples.empty()) {
                Array ss;
                for (const std::string& s : c.scene_samples) ss.emplace_back(Value(s));
                co.emplace_back("sceneSamples", Value(std::move(ss)));
            }
            contrasts.emplace_back(Value(std::move(co)));
        }
        root.emplace_back("contrast", Value(std::move(contrasts)));
    }
    {
        Array shots;
        for (const EvidenceScreenshot& sc : m.screenshots) {
            Object so;
            so.emplace_back("file", Value(sc.file));
            so.emplace_back("screen", Value(sc.screen));
            so.emplace_back("resolution", Value(sc.resolution));
            so.emplace_back("locale", Value(sc.locale));
            if (!sc.focus.empty()) so.emplace_back("focus", Value(sc.focus));
            if (!sc.device.empty()) so.emplace_back("device", Value(sc.device));
            shots.emplace_back(Value(std::move(so)));
        }
        root.emplace_back("screenshots", Value(std::move(shots)));
    }
    return Value(std::move(root));
}

std::string serialize_evidence_json(const EvidenceManifest& manifest) {
    return core::json::write(evidence_to_json(manifest));
}

EvidenceExportSummary summarize_evidence(const EvidenceManifest& manifest, std::string_view manifest_path,
                                         std::string_view capture_backend) {
    EvidenceExportSummary s;
    s.manifest_path = std::string(manifest_path);
    s.product = manifest.product;
    s.capture_backend = std::string(capture_backend);
    s.screens = manifest.screens.size();
    for (const EvidenceScreen& scr : manifest.screens) {
        s.nodes += scr.nodes.size();
        s.edges += scr.edges.size();
    }
    s.text = manifest.text.size();
    s.contrast = manifest.contrast.size();
    s.screenshots = manifest.screenshots.size();
    return s;
}

core::json::Value evidence_summary_to_json(const EvidenceExportSummary& s) {
    using namespace core::json;
    Object o;
    o.emplace_back("manifest", Value(s.manifest_path));
    o.emplace_back("product", Value(s.product));
    o.emplace_back("screens", Value(static_cast<std::int64_t>(s.screens)));
    o.emplace_back("nodes", Value(static_cast<std::int64_t>(s.nodes)));
    o.emplace_back("edges", Value(static_cast<std::int64_t>(s.edges)));
    o.emplace_back("text", Value(static_cast<std::int64_t>(s.text)));
    o.emplace_back("contrast", Value(static_cast<std::int64_t>(s.contrast)));
    o.emplace_back("screenshots", Value(static_cast<std::int64_t>(s.screenshots)));
    o.emplace_back("captureBackend", Value(s.capture_backend));
    return Value(std::move(o));
}

bool render_document_software(const Document& doc, Painter& painter, std::uint32_t width, std::uint32_t height,
                              std::vector<std::uint8_t>& out_rgba, Color clear) {
    if (width == 0 || height == 0) return false;
    const std::size_t pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    out_rgba.resize(pixels * 4u);
    const std::uint8_t cr = channel_byte(clear.r);
    const std::uint8_t cg = channel_byte(clear.g);
    const std::uint8_t cb = channel_byte(clear.b);
    const std::uint8_t ca = channel_byte(clear.a);
    for (std::size_t i = 0; i < pixels; ++i) {
        out_rgba[i * 4u + 0u] = cr;
        out_rgba[i * 4u + 1u] = cg;
        out_rgba[i * 4u + 2u] = cb;
        out_rgba[i * 4u + 3u] = ca;
    }

    const PictureScope picture;
    DrawList list;
    painter.paint(doc, list);
    const auto& verts = list.vertices();
    const auto& idxs = list.indices();
    const int iw = static_cast<int>(width);
    const int ih = static_cast<int>(height);

    for (const DrawBatch& batch : list.batches()) {
        const int clip_x0 = std::clamp(static_cast<int>(batch.scissor.x), 0, iw);
        const int clip_y0 = std::clamp(static_cast<int>(batch.scissor.y), 0, ih);
        const int clip_x1 = batch.scissor.width == 0xFFFFFFFFu
                                ? iw
                                : std::clamp(clip_x0 + static_cast<int>(std::min<std::uint32_t>(batch.scissor.width, width)), 0, iw);
        const int clip_y1 = batch.scissor.height == 0xFFFFFFFFu
                                ? ih
                                : std::clamp(clip_y0 + static_cast<int>(std::min<std::uint32_t>(batch.scissor.height, height)), 0, ih);
        if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) continue;

        const std::size_t end = std::min<std::size_t>(idxs.size(), static_cast<std::size_t>(batch.first_index) + batch.index_count);
        for (std::size_t i = batch.first_index; i + 2 < end; i += 3) {
            const std::uint32_t i0 = idxs[i];
            const std::uint32_t i1 = idxs[i + 1];
            const std::uint32_t i2 = idxs[i + 2];
            if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size()) continue;
            const CanvasVertex& v0 = verts[i0];
            const CanvasVertex& v1 = verts[i1];
            const CanvasVertex& v2 = verts[i2];
            if (v0.mode == static_cast<std::uint32_t>(DrawMode::Text) || v0.mode == static_cast<std::uint32_t>(DrawMode::BoxShadow)) continue;
            const int x0 = std::clamp(core::saturate_cast<int>(std::floor(std::min({v0.x, v1.x, v2.x}))), clip_x0, clip_x1);
            const int y0 = std::clamp(core::saturate_cast<int>(std::floor(std::min({v0.y, v1.y, v2.y}))), clip_y0, clip_y1);
            const int x1 = std::clamp(core::saturate_cast<int>(std::ceil(std::max({v0.x, v1.x, v2.x}))), clip_x0, clip_x1);
            const int y1 = std::clamp(core::saturate_cast<int>(std::ceil(std::max({v0.y, v1.y, v2.y}))), clip_y0, clip_y1);
            if (x0 >= x1 || y0 >= y1) continue;
            if (v0.mode == static_cast<std::uint32_t>(DrawMode::LinearGradient) || v0.mode == static_cast<std::uint32_t>(DrawMode::RadialGradient)) {
                const auto ramp = std::ranges::find(list.gradient_ramps(), batch.texture, &GradientRamp::key);
                const float ax = v1.x - v0.x, ay = v1.y - v0.y, bx = v2.x - v0.x, by = v2.y - v0.y, area = ax * by - ay * bx;
                if (ramp == list.gradient_ramps().end() || area == 0) continue;
                for (int y = y0; y < y1; ++y) {
                    std::uint8_t* row = out_rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
                    for (int x = x0; x < x1; ++x) {
                        const float px = static_cast<float>(x) + 0.5f - v0.x, py = static_cast<float>(y) + 0.5f - v0.y;
                        const float b = (px * by - py * bx) / area, c = (ax * py - ay * px) / area;
                        if (b < 0 || c < 0 || b + c > 1) continue;
                        const auto [r, g, bl, a] = gradient_at(*ramp, v0, v0.u + (v1.u - v0.u) * b + (v2.u - v0.u) * c, v0.v + (v1.v - v0.v) * b + (v2.v - v0.v) * c);
                        blend_pixel(row + static_cast<std::size_t>(x) * 4u, r, g, bl, a);
                    }
                }
                continue;
            }
            const std::uint8_t sr = static_cast<std::uint8_t>(v0.color & 0xFFu);
            const std::uint8_t sg = static_cast<std::uint8_t>((v0.color >> 8u) & 0xFFu);
            const std::uint8_t sb = static_cast<std::uint8_t>((v0.color >> 16u) & 0xFFu);
            const std::uint8_t sa = static_cast<std::uint8_t>((v0.color >> 24u) & 0xFFu);
            if (sa == 0) continue;
            for (int y = y0; y < y1; ++y) {
                std::uint8_t* row = out_rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
                for (int x = x0; x < x1; ++x) {
                    blend_pixel(row + static_cast<std::size_t>(x) * 4u, sr, sg, sb, sa);
                }
            }
        }
    }
    return true;
}

bool capture_evidence_png(rhi::Device* device, Document& doc, Painter& painter, std::uint32_t width,
                          std::uint32_t height, Color clear, std::string_view png_path,
                          std::string& backend_used, std::string& error, const UploadHook& upload) {
    doc.set_measure(painter.measure());
    doc.set_size(static_cast<float>(width), static_cast<float>(height));
    (void)doc.update(0.0f);

    std::vector<std::uint8_t> pixels;
    if (device != nullptr) {
        if (!render_document_to_image(*device, doc, painter, width, height, pixels, error, clear, upload)) return false;
        backend_used = std::string(rhi::backend_name(device->capabilities().backend));
    } else {
        if (!render_document_software(doc, painter, width, height, pixels, clear)) {
            error = "software capture failed";
            return false;
        }
        backend_used = "software";
    }
    assets::Image img;
    img.width = width;
    img.height = height;
    img.pixels = std::move(pixels);
    const std::string parent(platform::parent_path(png_path));
    if (!parent.empty()) (void)platform::create_directories(parent);
    if (!platform::write_file(png_path, assets::encode_png(img))) {
        error = "cannot write screenshot " + std::string(png_path);
        return false;
    }
    return true;
}

bool export_document_evidence(std::string_view markup_path, const EvidenceExportOptions& opt,
                              EvidenceManifest& out_manifest, EvidenceExportSummary& out_summary,
                              std::string& error) {
    if (opt.out_dir.empty()) {
        error = "evidence requires --out <dir>";
        return false;
    }
    std::shared_ptr<FontSet> fonts;
    if (!load_evidence_fonts(opt, fonts, error)) return false;

    std::string text;
    if (!platform::read_text(markup_path, text)) {
        error = "cannot read " + std::string(markup_path);
        return false;
    }
    const std::string given(markup_path);
    const std::string abs = platform::normalize(platform::is_absolute(given) ? given : platform::join(platform::current_directory(), given));
    const std::string dir(platform::parent_path(abs));
    const std::string bound = reference_bound(dir);
    const platform::ResolvedRoot root(bound);
    const std::string below = dir.size() > bound.size() ? dir.substr(bound.size() + 1) : std::string();
    const FileResolver resolver = [&](std::string_view path, std::string& out) {
        std::string full, err;
        if (path.starts_with("asset:")) {
            return root.inside("assets/" + std::string(path.substr(6)), full, err) && platform::read_text(full, out);
        }
        return root.inside(below.empty() ? std::string(path) : below + "/" + std::string(path), full, err) &&
               platform::read_text(full, out);
    };

    Document doc;
    if (!doc.load_markup(text, markup_path, resolver)) {
        error = doc.issues().empty() ? ("cannot parse " + std::string(markup_path)) : doc.issues().front().message;
        return false;
    }
    for (const std::string& s : opt.extra_styles) {
        std::string css;
        if (!platform::read_text(s, css)) {
            error = "cannot read stylesheet " + s;
            return false;
        }
        (void)doc.add_stylesheet(css, s);
    }

    Painter painter(fonts);
    auto images = std::make_shared<FileImages>(dir);
    painter.set_image_provider(images);
    doc.set_measure(painter.measure());
    doc.set_size(static_cast<float>(opt.reference_resolution.width), static_cast<float>(opt.reference_resolution.height));
    (void)doc.update(0.0f);

    out_manifest = EvidenceManifest{};
    out_manifest.product = !opt.product.empty() ? opt.product : sanitize_stem(markup_path);
    out_manifest.generator_command = opt.generator_command;
    out_manifest.captured_at = opt.captured_at;
    out_manifest.targets = opt.targets.empty() ? std::vector<std::string>{"pc"} : opt.targets;
    out_manifest.reference_resolution = opt.reference_resolution;
    out_manifest.default_locale = opt.default_locale.empty() ? std::string("en") : opt.default_locale;
    out_manifest.longest_locale = opt.longest_locale.empty() ? out_manifest.default_locale : opt.longest_locale;
    out_manifest.options = opt.options;
    out_manifest.options_not_applicable = opt.options_na;
    if (out_manifest.options.empty()) {
        split_csv(doc.root().attribute("data-evidence-options"), out_manifest.options);
    }

    ScreenExtractOptions sopt;
    sopt.screen_id = !opt.screen_id.empty() ? opt.screen_id : sanitize_stem(markup_path);
    sopt.screen_kind = !opt.screen_kind.empty() ? opt.screen_kind : std::string("menu");
    sopt.cancel.action = !opt.cancel_action.empty() ? opt.cancel_action : std::string("close");
    sopt.cancel.reason = opt.cancel_reason;
    sopt.capture_resolution = EvidenceResolution{opt.reference_resolution.width, opt.reference_resolution.height};
    sopt.scene_samples = opt.scene_samples;
    sopt.include_screen_reader = std::find(out_manifest.options.begin(), out_manifest.options.end(), "screen-reader") !=
                                 out_manifest.options.end();

    if (const std::string nav = doc.root().attribute("data-feedback-navigate"); !nav.empty()) {
        sopt.feedback.declared = true;
        if (nav != "none") sopt.feedback.navigate = nav;
    }
    if (const std::string conf = doc.root().attribute("data-feedback-confirm"); !conf.empty()) {
        sopt.feedback.declared = true;
        if (conf != "none") sopt.feedback.confirm = conf;
    }
    if (const std::string back = doc.root().attribute("data-feedback-back"); !back.empty()) {
        sopt.feedback.declared = true;
        if (back != "none") sopt.feedback.back = back;
    }
    if (const std::string err_snd = doc.root().attribute("data-feedback-error"); !err_snd.empty()) {
        sopt.feedback.declared = true;
        if (err_snd != "none") sopt.feedback.error = err_snd;
    }

    EvidenceScreen screen;
    extract_screen_evidence(doc, *fonts, sopt, screen, out_manifest.text, out_manifest.contrast);
    out_manifest.screens.push_back(std::move(screen));

    std::string backend_used = "none";
    if (opt.write_captures) {
        std::unique_ptr<rhi::Device> dev;
        if (raster_available()) {
            rhi::DeviceDesc dd;
            dd.name = "jage-ui-evidence";
            dev = rhi::create_device(dd);
        }
        std::vector<std::string> locs = {out_manifest.default_locale};
        if (out_manifest.longest_locale != out_manifest.default_locale) locs.push_back(out_manifest.longest_locale);
        const auto& res_list = opt.resolutions.empty()
                                   ? std::vector<EvidenceResolution>{{opt.reference_resolution.width, opt.reference_resolution.height}}
                                   : opt.resolutions;
        const std::string safe_scr = sanitize_file_part(sopt.screen_id);
        for (const EvidenceResolution res : res_list) {
            const std::string rstr = format_resolution(res);
            for (const std::string& loc : locs) {
                const std::string rel = "shots/" + safe_scr + "_" + rstr + "_" + sanitize_file_part(loc) + ".png";
                const std::string full = platform::join(opt.out_dir, rel);
                if (!capture_evidence_png(dev.get(), doc, painter, res.width, res.height, Color::rgba(0.11f, 0.12f, 0.15f, 1.0f),
                                          full, backend_used, error, [&](CanvasRenderer& r) { images->upload(r); })) {
                    return false;
                }
                out_manifest.screenshots.push_back(EvidenceScreenshot{rel, sopt.screen_id, rstr, loc, {}, {}});
            }
        }
    }

    (void)platform::create_directories(opt.out_dir);
    const std::string manifest_path = platform::join(opt.out_dir, "manifest.json");
    if (!platform::write_text(manifest_path, serialize_evidence_json(out_manifest))) {
        error = "cannot write " + manifest_path;
        return false;
    }
    out_summary = summarize_evidence(out_manifest, manifest_path, backend_used);
    return true;
}

bool export_project_evidence(std::string_view project_dir, const EvidenceExportOptions& opt,
                             EvidenceManifest& out_manifest, EvidenceExportSummary& out_summary,
                             std::string& error) {
    if (opt.out_dir.empty()) {
        error = "evidence requires --out <dir>";
        return false;
    }
    if (g_project_hook != nullptr) {
        std::string hook_error;
        if (g_project_hook(project_dir, opt, out_manifest, out_summary, hook_error)) return true;
        if (!hook_error.empty()) {
            error = std::move(hook_error);
            return false;
        }
    }

    // Fallback for projects without a framework menu manifest: scan assets/ui/*.xml and *.uss.
    std::shared_ptr<FontSet> fonts;
    if (!load_evidence_fonts(opt, fonts, error)) return false;

    const std::string ui_dir = platform::join(project_dir, "assets/ui");
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(ui_dir, entries)) {
        error = "no assets/ui folder in " + std::string(project_dir);
        return false;
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    std::vector<std::string> xmls, uss_files;
    for (const platform::FileInfo& info : entries) {
        if (info.directory || info.link) continue;
        if (info.name.ends_with(".xml") || info.name.ends_with(".uxml")) xmls.push_back(info.name);
        else if (info.name.ends_with(".uss")) uss_files.push_back(info.name);
    }
    if (xmls.empty()) {
        error = "no UI markup files found in " + ui_dir;
        return false;
    }

    std::shared_ptr<text::LocalizationManager> lang;
    std::vector<std::string> discovered_locales;
    if (!load_project_localization(project_dir, lang, discovered_locales, error)) return false;

    out_manifest = EvidenceManifest{};
    out_manifest.product = !opt.product.empty() ? opt.product : read_project_product_name(project_dir);
    out_manifest.generator_command = opt.generator_command;
    out_manifest.captured_at = opt.captured_at;
    out_manifest.targets = opt.targets.empty() ? std::vector<std::string>{"pc"} : opt.targets;
    out_manifest.reference_resolution = opt.reference_resolution;
    out_manifest.default_locale = !opt.default_locale.empty()
                                      ? opt.default_locale
                                      : (!discovered_locales.empty() ? discovered_locales.front() : std::string("en"));
    out_manifest.longest_locale = !opt.longest_locale.empty()
                                      ? opt.longest_locale
                                      : pick_longest_locale(*lang, discovered_locales, out_manifest.default_locale);
    out_manifest.options = opt.options;
    out_manifest.options_not_applicable = opt.options_na;

    std::unique_ptr<rhi::Device> dev;
    if (opt.write_captures && raster_available()) {
        rhi::DeviceDesc dd;
        dd.name = "jage-ui-evidence";
        dev = rhi::create_device(dd);
    }
    std::string backend_used = "none";
    const platform::ResolvedRoot root(platform::normalize(project_dir));

    for (const std::string& xml_name : xmls) {
        const std::string sid = sanitize_stem(xml_name);
        if (sid == "credits") continue;
        std::string markup;
        const std::string xml_path = platform::join(ui_dir, xml_name);
        if (!platform::read_text(xml_path, markup)) continue;

        Document doc;
        doc.set_localization(lang);
        if (!out_manifest.default_locale.empty()) (void)lang->set_language(out_manifest.default_locale);
        const FileResolver resolver = [&](std::string_view p, std::string& out) {
            std::string full, err;
            if (p.starts_with("asset:")) {
                return root.inside("assets/" + std::string(p.substr(6)), full, err) && platform::read_text(full, out);
            }
            return root.inside("assets/ui/" + std::string(p), full, err) && platform::read_text(full, out);
        };
        if (!doc.load_markup(markup, xml_name, resolver)) continue;

        // Attach matching <stem>.uss if present, else any single shared stylesheet in assets/ui.
        const std::string own_uss = sid + ".uss";
        bool loaded_uss = false;
        for (const std::string& u : uss_files) {
            if (u == own_uss || (uss_files.size() == 1 && !loaded_uss)) {
                std::string css;
                if (platform::read_text(platform::join(ui_dir, u), css)) {
                    (void)doc.add_stylesheet(css, u);
                    loaded_uss = true;
                }
            }
        }
        for (const std::string& extra : opt.extra_styles) {
            std::string css;
            if (platform::read_text(extra, css)) (void)doc.add_stylesheet(css, extra);
        }

        Painter painter(fonts);
        auto images = std::make_shared<FileImages>(ui_dir);
        painter.set_image_provider(images);
        doc.set_measure(painter.measure());
        doc.set_size(static_cast<float>(opt.reference_resolution.width), static_cast<float>(opt.reference_resolution.height));
        doc.pull_localization();
        (void)doc.update(0.0f);

        ScreenExtractOptions sopt;
        sopt.screen_id = sid;
        sopt.screen_kind = sid == "hud" ? "hud" : (sid == "settings" ? "settings" : "menu");
        sopt.cancel.action = "close";
        sopt.capture_resolution = EvidenceResolution{opt.reference_resolution.width, opt.reference_resolution.height};
        sopt.scene_samples = opt.scene_samples;
        sopt.include_screen_reader = std::find(out_manifest.options.begin(), out_manifest.options.end(), "screen-reader") !=
                                     out_manifest.options.end();

        EvidenceScreen scr;
        extract_screen_evidence(doc, *fonts, sopt, scr, out_manifest.text, out_manifest.contrast);
        out_manifest.screens.push_back(std::move(scr));

        if (opt.write_captures) {
            std::vector<std::string> locs = {out_manifest.default_locale};
            if (out_manifest.longest_locale != out_manifest.default_locale) locs.push_back(out_manifest.longest_locale);
            const auto& res_list = opt.resolutions.empty()
                                       ? std::vector<EvidenceResolution>{{opt.reference_resolution.width, opt.reference_resolution.height}}
                                       : opt.resolutions;
            const std::string safe_scr = sanitize_file_part(sid);
            for (const EvidenceResolution res : res_list) {
                const std::string rstr = format_resolution(res);
                for (const std::string& loc : locs) {
                    (void)lang->set_language(loc);
                    doc.set_media_locale(loc);
                    doc.pull_localization();
                    const std::string rel = "shots/" + safe_scr + "_" + rstr + "_" + sanitize_file_part(loc) + ".png";
                    const std::string full = platform::join(opt.out_dir, rel);
                    if (!capture_evidence_png(dev.get(), doc, painter, res.width, res.height, Color::rgba(0.11f, 0.12f, 0.15f, 1.0f),
                                              full, backend_used, error, [&](CanvasRenderer& r) { images->upload(r); })) {
                        return false;
                    }
                    out_manifest.screenshots.push_back(EvidenceScreenshot{rel, sid, rstr, loc, {}, {}});
                }
            }
        }
    }

    (void)platform::create_directories(opt.out_dir);
    const std::string manifest_path = platform::join(opt.out_dir, "manifest.json");
    if (!platform::write_text(manifest_path, serialize_evidence_json(out_manifest))) {
        error = "cannot write " + manifest_path;
        return false;
    }
    out_summary = summarize_evidence(out_manifest, manifest_path, backend_used);
    return true;
}

void register_project_evidence_hook(ProjectEvidenceHook hook) noexcept {
    g_project_hook = hook;
}

}  // namespace jage::ui
