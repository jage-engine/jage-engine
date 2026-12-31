// The loading screen's status line: one line of text drawn on the CPU with a font's signed distance fields.
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string>
#include <vector>
#include <unordered_map>

#include "jage/assets/font.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/splash/splash.hpp"
#include "jage/text/rtl.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::splash {
namespace {
constexpr float kSdfRadius = 2.0f;        // pixels a glyph's distance field reaches
constexpr std::uint32_t kPadding = 2;     // pixels around the line
// The engine's faces in fallback order, each opened at the first run of one of its scripts: a Latin line reads only Roboto.
struct DefaultFace { const char* file; std::initializer_list<std::string_view> scripts; };
const DefaultFace kDefaultFaces[] = {
    {"Roboto-Regular.ttf", {"Latn", "Grek", "Cyrl"}},
    {"NotoSansSC-Regular.otf", {"Hani", "Hira", "Kana", "Bopo"}},
    {"NotoSansKR-Regular.otf", {"Hang"}},
    {"NotoSansThai-Regular.ttf", {"Thai"}},
    {"NotoSansArabic-Regular.ttf", {"Arab"}},
    {"NotoSansHebrew-Regular.ttf", {"Hebr"}},
};
}  // namespace

struct StatusLine::Impl {
    struct Face {
        std::string path;
        std::vector<std::string_view> scripts;  // empty: every script
        assets::Font font;
        bool tried = false, open = false;
        std::unordered_map<std::uint16_t, assets::GlyphBitmap> glyphs;
    };
    std::vector<Face> faces;  // the first gives the line's metrics
    bool open = false;
    float pixel_size = 0;  // the size the cached glyphs were drawn for
    bool load(Face& f, std::string& error) {
        if (f.tried) return f.open;
        f.tried = true;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(f.path, bytes)) { error = "cannot read the font " + f.path; return false; }
        f.open = f.font.load(bytes, error);
        if (!f.open) error = "the font " + f.path + " does not load: " + error;
        return f.open;
    }
    // the face of a run's script, opened now when it was not; the first face for every script without one
    Face& face_for(std::string_view script) {
        for (Face& f : faces) {
            if (std::find(f.scripts.begin(), f.scripts.end(), script) == f.scripts.end()) continue;
            std::string ignored;
            if (load(f, ignored)) return f;
        }
        return faces.front();
    }
};

std::string loading_status(const SplashSettings& s, std::string_view game, std::string_view engine) {
    if (!game.empty()) return std::string(game);
    return s.show_engine_status ? std::string(engine) : std::string();
}

StatusLine::StatusLine() : impl_(std::make_unique<Impl>()) {}
StatusLine::~StatusLine() = default;

bool StatusLine::open(std::string_view font_file, std::string& error) {
    Impl& s = *impl_;
    s.faces.clear();
    s.pixel_size = 0;
    if (!font_file.empty()) {
        s.faces.push_back(Impl::Face{std::string(font_file), {}, {}, false, false, {}});
    } else {
        const std::string dir = ui::engine_font_directory();
        for (const DefaultFace& d : kDefaultFaces) s.faces.push_back(Impl::Face{platform::join(dir, d.file), std::vector<std::string_view>(d.scripts), {}, false, false, {}});
    }
    s.open = s.load(s.faces.front(), error);
    return s.open;
}

std::size_t StatusLine::faces_open() const {
    std::size_t n = 0;
    for (const Impl::Face& f : impl_->faces) n += f.open ? 1 : 0;
    return n;
}

bool StatusLine::render(std::string_view utf8, std::uint32_t pixel_height, std::uint32_t max_width, assets::Image& out) const {
    out = assets::Image{};
    Impl& s = *impl_;
    if (!s.open || utf8.empty() || pixel_height == 0 || max_width <= 2 * kPadding) return false;
    const assets::Font& metrics = s.faces.front().font;
    const float line = metrics.ascender() - metrics.descender();
    if (line <= 0) return false;
    // the line from ascender to descender is `pixel_height` high
    const float pixel_size = static_cast<float>(pixel_height) * static_cast<float>(metrics.units_per_em()) / line;
    if (pixel_size != s.pixel_size) {
        for (Impl::Face& f : s.faces) f.glyphs.clear();
        s.pixel_size = pixel_size;
    }
    // right-to-left text arrives in visual order with its letters joined, so every run draws left to right
    const bool rtl = text::contains_right_to_left(utf8);
    std::vector<char32_t> cps;
    text::utf8_decode(rtl ? text::rtl_to_visual(utf8) : std::string(utf8), cps);
    struct Placed { Impl::Face* face; std::uint16_t glyph; float x, y; };
    std::vector<Placed> placed;
    float pen = 0;
    for (std::size_t begin = 0; begin < cps.size();) {
        // a run of one script; common and inherited characters stay with the script before them
        std::string_view script = "Zyyy";
        std::size_t end = begin;
        for (; end < cps.size(); ++end) {
            const std::string_view sc = text::script_code(cps[end]);
            if (sc == "Zyyy" || sc == "Zinh") continue;
            if (script == "Zyyy") script = sc;
            else if (sc != script) break;
        }
        const std::span<const char32_t> run(cps.data() + begin, end - begin);
        Impl::Face& face = s.face_for(script);
        const assets::Font& font = face.font;
        const float scale = pixel_size / static_cast<float>(font.units_per_em());
        std::vector<assets::ShapedGlyph> shaped;
        assets::ShapeOptions options;
        options.script = script == "Zyyy" ? std::string("DFLT") : std::string(script);
        options.substitution = !rtl;
        if (!font.has_layout() || !font.shape(run, options, shaped)) {
            shaped.clear();
            for (std::size_t i = 0; i < run.size(); ++i) {
                const std::uint16_t g = font.glyph_index(run[i]);
                const float kern = i + 1 < run.size() ? font.kerning(g, font.glyph_index(run[i + 1])) : 0.0f;
                shaped.push_back(assets::ShapedGlyph{g, static_cast<std::uint32_t>(i), font.advance(g) + kern, 0, 0});
            }
        }
        for (const assets::ShapedGlyph& g : shaped) {
            placed.push_back(Placed{&face, g.glyph, pen + g.x_offset * scale, g.y_offset * scale});
            pen += g.x_advance * scale;
        }
        begin = end;
    }
    const std::uint32_t width = std::min(max_width, jage::core::saturate_cast<std::uint32_t>(std::ceil(pen)) + 2 * kPadding), height = pixel_height + 2 * kPadding;
    if (width <= 2 * kPadding) return false;
    out.width = width;
    out.height = height;
    out.format = assets::PixelFormat::RGBA8;
    out.srgb = true;
    out.pixels.assign(static_cast<std::size_t>(width) * height * 4, 255);
    for (std::size_t i = 3; i < out.pixels.size(); i += 4) out.pixels[i] = 0;
    const float baseline = static_cast<float>(kPadding) + metrics.ascender() * pixel_size / static_cast<float>(metrics.units_per_em());
    for (const Placed& p : placed) {
        auto it = p.face->glyphs.find(p.glyph);
        if (it == p.face->glyphs.end()) {
            assets::GlyphBitmap bitmap;
            if (!assets::render_sdf(p.face->font, p.glyph, pixel_size, kSdfRadius, bitmap)) bitmap = assets::GlyphBitmap{};
            it = p.face->glyphs.emplace(p.glyph, std::move(bitmap)).first;
        }
        const assets::GlyphBitmap& b = it->second;
        if (b.width == 0) continue;
        // whole pixels: the field is sampled where it was drawn
        const int x0 = static_cast<int>(jage::core::saturate_cast<long>(std::round(static_cast<float>(kPadding) + p.x + b.bearing_x))), y0 = static_cast<int>(jage::core::saturate_cast<long>(std::round(baseline - p.y - b.bearing_y)));
        for (std::uint32_t y = 0; y < b.height; ++y) {
            const int oy = y0 + static_cast<int>(y);
            if (oy < 0 || oy >= static_cast<int>(height)) continue;
            for (std::uint32_t x = 0; x < b.width; ++x) {
                const int ox = x0 + static_cast<int>(x);
                if (ox < 0 || ox >= static_cast<int>(width)) continue;
                // 128 is the edge and the field saturates at the radius: coverage is the distance plus half a pixel
                const float distance = (static_cast<float>(b.pixels[static_cast<std::size_t>(y) * b.width + x]) / 255.0f - 0.5f) * 2.0f * kSdfRadius;
                const auto coverage = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(std::clamp(distance + 0.5f, 0.0f, 1.0f) * 255.0f)));
                std::uint8_t& alpha = out.pixels[(static_cast<std::size_t>(oy) * width + static_cast<std::size_t>(ox)) * 4 + 3];
                alpha = std::max(alpha, coverage);
            }
        }
    }
    return true;
}

std::string status_font_file(const SplashSettings& s, std::string_view project_folder) {
    if (s.loading_font.empty()) return {};
    const platform::ResolvedRoot root{std::string(project_folder)};
    std::string full, error;
    return root.inside(schema::intern_text(s.loading_font), full, error) ? full : std::string();
}

bool draw_status(const SplashSettings& s, std::string_view project_folder, std::string_view text, std::uint32_t width, std::uint32_t height, SplashImages& images, std::string& error, bool start) {
    images.status = assets::Image{};
    if (text.empty()) return true;
    const LoadingLayout l = loading_layout(width, height);
    StatusLine line;
    if (!line.open(status_font_file(s, project_folder), error)) return false;
    if (!line.render(text, static_cast<std::uint32_t>(start ? l.start_text_height : l.text_height), static_cast<std::uint32_t>(l.text_max_width), images.status)) { error = "the status line did not draw"; return false; }
    return true;
}

}  // namespace jage::splash
