// The start window's picture: everything is drawn in points at the screen's scale, so it is sharp at every scale and the same on every system.
#include "start_picture.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <utility>

#include "jage/assets/image.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/unicode.hpp"

namespace jage::editor {
namespace {

struct Ink { float r, g, b; };
constexpr Ink kWhite{255, 255, 255}, kShade{0x07, 0x16, 0x1B}, kBar{0x7A, 0xCE, 0x2A};

// points of a window of 720 x 405
constexpr float kEdge = 32, kLogoLeft = 14, kLogoTop = 20, kLogoWidth = 280;
constexpr float kVersionLine = 56, kVersionSize = 17, kFootLine = 358, kStepSize = 13, kMakerSize = 11, kFootTop = 340, kBarHeight = 4;

void blend(std::uint8_t* pixel, const Ink& ink, float alpha) {
    const float values[3] = {ink.r, ink.g, ink.b};
    for (int c = 0; c < 3; ++c) pixel[c] = core::saturate_cast<std::uint8_t>(std::round(static_cast<float>(pixel[c]) * (1 - alpha) + values[c] * alpha));
}

// One direction of a triangle filter as wide as the step between two source pixels, at least one pixel: a mean where it shrinks, linear where it grows.
struct Weights {
    struct One { std::uint32_t from = 0, count = 0; std::size_t at = 0; };
    std::vector<One> ones;
    std::vector<float> values;
    Weights(double first, double size, std::uint32_t source, std::uint32_t out) {
        const double step = size / out, reach = std::max(1.0, step);
        for (std::uint32_t i = 0; i < out; ++i) {
            const double centre = first + (i + 0.5) * step - 0.5;
            const double low = std::max(0.0, std::ceil(centre - reach)), high = std::min(source - 1.0, std::floor(centre + reach));
            One one{static_cast<std::uint32_t>(std::min(low, source - 1.0)), 0, values.size()};
            double sum = 0;
            for (double k = low; k <= high; ++k) {
                const double w = std::max(0.0, 1 - std::abs(k - centre) / reach);
                values.push_back(static_cast<float>(w));
                sum += w;
                ++one.count;
            }
            if (sum <= 0) { values.resize(one.at); values.push_back(1); one.count = 1; sum = 1; }
            for (std::size_t k = one.at; k < values.size(); ++k) values[k] = static_cast<float>(static_cast<double>(values[k]) / sum);
            ones.push_back(one);
        }
    }
};

// The part of `in` from (x, y) of w x h source pixels, scaled to out_w x out_h, with its colours multiplied by their alpha.
std::vector<float> resample(const assets::Image& in, double x, double y, double w, double h, std::uint32_t out_w, std::uint32_t out_h) {
    const Weights across(x, w, in.width, out_w), down(y, h, in.height, out_h);
    const std::uint32_t top = down.ones.front().from, bottom = down.ones.back().from + down.ones.back().count;
    std::vector<float> rows(std::size_t{out_w} * (bottom - top) * 4), out(std::size_t{out_w} * out_h * 4);
    for (std::uint32_t r = top; r < bottom; ++r) {
        const std::uint8_t* const source = in.pixels.data() + std::size_t{r} * in.width * 4;
        float* to = rows.data() + std::size_t{r - top} * out_w * 4;
        for (const Weights::One& one : across.ones) {
            float sum[4] = {};
            for (std::uint32_t k = 0; k < one.count; ++k) {
                const std::uint8_t* const p = source + std::size_t{one.from + k} * 4;
                const float weight = across.values[one.at + k], alpha = weight * static_cast<float>(p[3]) / 255;
                for (int c = 0; c < 3; ++c) sum[c] += static_cast<float>(p[c]) * alpha;
                sum[3] += alpha;
            }
            for (const float v : sum) *to++ = v;
        }
    }
    for (std::uint32_t r = 0; r < out_h; ++r) {
        const Weights::One& one = down.ones[r];
        float* const to = out.data() + std::size_t{r} * out_w * 4;
        for (std::uint32_t k = 0; k < one.count; ++k) {
            const float* const from = rows.data() + std::size_t{one.from - top + k} * out_w * 4;
            const float weight = down.values[one.at + k];
            for (std::size_t i = 0; i < std::size_t{out_w} * 4; ++i) to[i] += from[i] * weight;
        }
    }
    return out;
}

assets::ShapeOptions latin() {
    assets::ShapeOptions options;
    options.script = "Latn";
    return options;
}

// The area each pixel of a run of letters covers, from the signed areas right of its edges.
class Cover {
public:
    Cover(int width, int height) : width_(width), height_(height), area_(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) + 2) {}
    void line(float x0, float y0, float x1, float y1) {
        if (y0 == y1) return;
        const float way = y0 < y1 ? 1.0f : -1.0f;
        if (y0 > y1) { std::swap(x0, x1); std::swap(y0, y1); }
        const float slope = (x1 - x0) / (y1 - y0);
        float x = y0 < 0 ? x0 - y0 * slope : x0;
        for (int row = core::saturate_cast<int>(std::max(0.0f, std::floor(y0))); row < std::min(height_, core::saturate_cast<int>(std::ceil(y1))); ++row) {
            const float dy = std::min(static_cast<float>(row + 1), y1) - std::max(static_cast<float>(row), y0);
            const float next = x + slope * dy, d = dy * way;
            span(static_cast<std::size_t>(row) * static_cast<std::size_t>(width_), std::clamp(std::min(x, next), 0.0f, limit()), std::clamp(std::max(x, next), 0.0f, limit()), d);
            x = next;
        }
    }
    void curve(float x0, float y0, float cx, float cy, float x1, float y1) {
        const float bend = std::abs(x0 - 2 * cx + x1) + std::abs(y0 - 2 * cy + y1);
        const int n = 1 + static_cast<int>(std::sqrt(bend * 2));
        float px = x0, py = y0;
        for (int i = 1; i <= n; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(n), u = 1 - t;
            const float qx = u * u * x0 + 2 * u * t * cx + t * t * x1, qy = u * u * y0 + 2 * u * t * cy + t * t * y1;
            line(px, py, qx, qy);
            px = qx;
            py = qy;
        }
    }
    [[nodiscard]] std::vector<float> take() {
        float sum = 0;
        for (float& a : area_) { sum += a; a = std::min(1.0f, std::abs(sum)); }
        return std::move(area_);
    }

private:
    [[nodiscard]] float limit() const { return static_cast<float>(width_ - 1); }
    void span(std::size_t row, float x0, float x1, float d) {
        const float floor0 = std::floor(x0), ceil1 = std::ceil(x1);
        const std::size_t i0 = row + static_cast<std::size_t>(floor0), cells = static_cast<std::size_t>(std::max(0.0f, ceil1 - floor0));
        if (cells <= 1) {
            const float middle = (x0 + x1) / 2 - floor0;
            area_[i0] += d - d * middle;
            area_[i0 + 1] += d * middle;
            return;
        }
        const float s = 1 / (x1 - x0), f0 = 1 - (x0 - floor0), f1 = x1 - ceil1 + 1;
        const float first = 0.5f * s * f0 * f0, last = 0.5f * s * f1 * f1;
        area_[i0] += d * first;
        if (cells == 2) {
            area_[i0 + 1] += d * (1 - first - last);
        } else {
            const float second = s * (f0 + 0.5f);
            area_[i0 + 1] += d * (second - first);
            for (std::size_t i = 2; i + 1 < cells; ++i) area_[i0 + i] += d * s;
            area_[i0 + cells - 1] += d * (1 - (second + static_cast<float>(cells - 3) * s) - last);
        }
        area_[i0 + cells] += d * last;
    }
    int width_, height_;
    std::vector<float> area_;
};

// A glyph's contours with its origin at (x, y) of the run, `to` pixels per font unit.
void add_glyph(Cover& cover, const assets::GlyphOutline& outline, float x, float y, float to) {
    const auto at = [&](const assets::GlyphPoint& p) { return std::pair<float, float>{x + p.x * to, y - p.y * to}; };
    for (const std::vector<assets::GlyphPoint>& c : outline.contours) {
        const std::size_t n = c.size();
        if (n < 2 || outline.cubic) continue;
        const auto middle = [&](const assets::GlyphPoint& a, const assets::GlyphPoint& b) { return at({(a.x + b.x) / 2, (a.y + b.y) / 2, true}); };
        const std::size_t first = static_cast<std::size_t>(std::ranges::find_if(c, [](const assets::GlyphPoint& p) { return p.on_curve; }) - c.begin());
        const auto start = first < n ? at(c[first]) : middle(c[0], c[n - 1]);
        auto now = start;
        const std::size_t from = first < n ? first + 1 : 0, count = first < n ? n - 1 : n;
        for (std::size_t i = 0; i < count; ++i) {
            const assets::GlyphPoint& p = c[(from + i) % n];
            if (p.on_curve) { const auto q = at(p); cover.line(now.first, now.second, q.first, q.second); now = q; continue; }
            const assets::GlyphPoint& after = c[(from + i + 1) % n];
            const auto control = at(p), end = i + 1 == count ? start : after.on_curve ? at(after) : middle(p, after);
            cover.curve(now.first, now.second, control.first, control.second, end.first, end.second);
            now = end;
            if (after.on_curve) ++i;
        }
        cover.line(now.first, now.second, start.first, start.second);
    }
}

}  // namespace

struct StartPicture::Canvas {
    std::uint8_t* pixels;
    std::uint32_t width, first, rows;  // the rows from `first` on
    float scale;
    [[nodiscard]] std::uint8_t* at(int x, int y) const {
        if (x < 0 || y < static_cast<int>(first) || x >= static_cast<int>(width) || y >= static_cast<int>(first + rows)) return nullptr;
        return pixels + (static_cast<std::size_t>(y - static_cast<int>(first)) * width + static_cast<std::size_t>(x)) * 4;
    }
};

StartPictureFiles start_picture_files(std::string_view share) {
    return {platform::join(share, "engine/editor/theme/start-window.jpg"), platform::join(share, "fonts/Roboto-Regular.ttf")};
}

std::string start_line(StartStep step, std::string_view project) {
    switch (step) {
        case StartStep::Program: return "Starting " + std::string(core::kProductName);
        case StartStep::Graphics: return "Starting the graphics";
        case StartStep::Interface: return "Loading the interface";
        case StartStep::Window: return "Opening the window";
        case StartStep::Project: break;
    }
    return project.empty() ? std::string("Opening the start view") : "Opening " + std::string(project);
}

StartPicture::StartPicture(StartPictureFiles files, std::string version) : files_(std::move(files)), version_(std::move(version)) {}

bool StartPicture::paint(std::uint32_t width, std::uint32_t height, float scale, std::vector<std::uint8_t>& rgba) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    assets::Image picture;
    if (width == 0 || height == 0 || !platform::read_file(files_.picture, bytes) || !assets::decode_image_rgba8(bytes, picture, error) || picture.width == 0 || picture.height == 0) return false;
    if (!platform::read_file(files_.font, bytes) || !font_.load(bytes, error)) return false;
    width_ = width;
    height_ = height;
    scale_ = scale;
    rgba.resize(std::size_t{width} * height * 4);
    if (picture.width == width && picture.height == height) {
        rgba = std::move(picture.pixels);
    } else {
        // the middle of the picture, as much of it as has the window's shape
        const double by = std::min(static_cast<double>(picture.width) / width, static_cast<double>(picture.height) / height);
        const double w = by * width, h = by * height;
        const std::vector<float> scaled = resample(picture, (picture.width - w) / 2, (picture.height - h) / 2, w, h, width, height);
        for (std::size_t i = 0; i < rgba.size(); ++i) rgba[i] = core::saturate_cast<std::uint8_t>(std::round(std::clamp(scaled[i], 0.0f, 255.0f)));
    }
    for (std::uint32_t y = 0; y < height; ++y) {
        const float t = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
        const float shade = t < 0.36f ? 0.82f * (1 - t / 0.36f) : t > 0.66f ? 0.92f * (t - 0.66f) / 0.34f : 0.0f;
        std::uint8_t* const row = rgba.data() + std::size_t{y} * width * 4;
        for (std::uint32_t x = 0; x < width; ++x) {
            if (shade > 0) blend(row + std::size_t{x} * 4, kShade, shade);
            row[std::size_t{x} * 4 + 3] = 255;
        }
    }
    const Canvas canvas{rgba.data(), width, 0, height, scale};
    if (!logo(canvas)) return false;
    const float right = static_cast<float>(width) / scale - kEdge;
    text(canvas, "Version " + version_, right, kVersionLine, kVersionSize, Align::Right, 1, true);
    text(canvas, core::kMaker, right, kFootLine, kMakerSize, Align::Right, 0.75f, false);
    foot_first_ = std::min(height - 1, static_cast<std::uint32_t>(kFootTop * scale));
    foot_.assign(rgba.begin() + static_cast<std::ptrdiff_t>(std::size_t{foot_first_} * width * 4), rgba.end());
    return true;
}

bool StartPicture::logo(const Canvas& canvas) const {
    const std::uint32_t width = core::saturate_cast<std::uint32_t>(std::round(kLogoWidth * canvas.scale));
    const platform::SplashLogoImage* from = nullptr;
    for (const platform::SplashLogoImage& image : platform::splash_logo_images(false)) {
        from = &image;
        if (image.width >= width) break;
    }
    assets::Image logo;
    std::string error;
    if (from == nullptr || width == 0 || !assets::decode_png(from->png, logo, error) || logo.format != assets::PixelFormat::RGBA8 || logo.width == 0) return false;
    const std::uint32_t height = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<double>(width) * logo.height / logo.width)));
    const std::vector<float> scaled = resample(logo, 0, 0, logo.width, logo.height, width, height);
    const int left = core::saturate_cast<int>(std::round(kLogoLeft * canvas.scale)), top = core::saturate_cast<int>(std::round(kLogoTop * canvas.scale));
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint8_t* const pixel = canvas.at(left + static_cast<int>(x), top + static_cast<int>(y));
            const float* const p = scaled.data() + (std::size_t{y} * width + x) * 4;
            if (pixel == nullptr) continue;
            for (int c = 0; c < 3; ++c) pixel[c] = core::saturate_cast<std::uint8_t>(std::round(std::clamp(static_cast<float>(pixel[c]) * (1 - p[3]) + p[c], 0.0f, 255.0f)));
        }
    return true;
}

float StartPicture::width_of(std::string_view text, float size) const {
    std::vector<char32_t> letters;
    jage::text::utf8_decode(text, letters);
    std::vector<assets::ShapedGlyph> glyphs;
    float units = 0;
    if (font_.shape(letters, latin(), glyphs)) for (const assets::ShapedGlyph& g : glyphs) units += g.x_advance;
    return units * size / static_cast<float>(font_.units_per_em());
}

void StartPicture::text(const Canvas& canvas, std::string_view text, float x, float y, float size, Align align, float alpha, bool heavier) const {
    std::vector<char32_t> letters;
    jage::text::utf8_decode(text, letters);
    std::vector<assets::ShapedGlyph> glyphs;
    if (letters.empty() || !font_.shape(letters, latin(), glyphs)) return;
    const float to = size * canvas.scale / static_cast<float>(font_.units_per_em()), width = width_of(text, size) * canvas.scale;
    const float left = x * canvas.scale - (align == Align::Right ? width : 0), base = std::round(y * canvas.scale);
    const int pad = 2, above = core::saturate_cast<int>(std::ceil(font_.ascender() * to)) + pad, below = core::saturate_cast<int>(std::ceil(-font_.descender() * to)) + pad;
    const int origin = core::saturate_cast<int>(std::floor(left)) - pad, wide = core::saturate_cast<int>(std::ceil(width)) + 2 * pad + core::saturate_cast<int>(std::ceil(size * canvas.scale)), high = above + below;
    // a second strike beside the first makes the strokes heavier
    const float strikes[] = {0.0f, size * canvas.scale / 50};
    std::vector<float> cover;
    for (const float strike : std::span(strikes, heavier ? 2 : 1)) {
        Cover letters_cover(wide, high);
        float pen = left - static_cast<float>(origin) + strike;
        for (const assets::ShapedGlyph& g : glyphs) {
            assets::GlyphOutline outline;
            if (font_.outline(g.glyph, outline)) add_glyph(letters_cover, outline, pen + g.x_offset * to, static_cast<float>(above) - g.y_offset * to, to);
            pen += g.x_advance * to;
        }
        const std::vector<float> one = letters_cover.take();
        if (cover.empty()) cover = one;
        else for (std::size_t i = 0; i < cover.size(); ++i) cover[i] = std::max(cover[i], one[i]);
    }
    for (int row = 0; row < high; ++row)
        for (int column = 0; column < wide; ++column) {
            const float covered = cover[static_cast<std::size_t>(row) * static_cast<std::size_t>(wide) + static_cast<std::size_t>(column)];
            if (covered <= 0) continue;
            if (std::uint8_t* const pixel = canvas.at(origin + column, static_cast<int>(base) - above + row); pixel != nullptr) blend(pixel, kWhite, covered * alpha);
        }
}

std::string StartPicture::spelled(std::string_view line) const {
    std::vector<char32_t> letters;
    jage::text::utf8_decode(line, letters);
    const bool known = std::ranges::all_of(letters, [this](char32_t c) { return font_.glyph_index(static_cast<std::uint32_t>(c)) != 0; });
    return known ? std::string(line) : std::string("Opening the project");
}

void StartPicture::paint_line(std::string_view line, double share, std::vector<std::uint8_t>& rgba, std::uint32_t& first, std::uint32_t& rows) {
    first = foot_first_;
    rows = height_ - foot_first_;
    std::uint8_t* const foot = rgba.data() + std::size_t{first} * width_ * 4;
    std::ranges::copy(foot_, foot);
    const Canvas canvas{foot, width_, first, rows, scale_};
    const float all = static_cast<float>(width_) / scale_;
    std::string shown = spelled(line);
    const float room = all - 3 * kEdge - width_of(core::kMaker, kMakerSize);
    if (width_of(shown, kStepSize) > room) {
        while (!shown.empty() && width_of(shown + "...", kStepSize) > room) {
            shown.pop_back();
            while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80) shown.pop_back();  // not half of a letter
            if (!shown.empty() && static_cast<unsigned char>(shown.back()) >= 0xC0) shown.pop_back();
        }
        shown += "...";
    }
    text(canvas, shown, kEdge, kFootLine, kStepSize, Align::Left, 1, false);
    const int top = core::saturate_cast<int>(std::round((static_cast<float>(height_) / scale_ - kBarHeight) * scale_)), end = core::saturate_cast<int>(std::round(std::clamp(share, 0.0, 1.0) * width_));
    for (int y = top; y < static_cast<int>(height_); ++y)
        for (int x = 0; x < static_cast<int>(width_); ++x)
            if (std::uint8_t* const pixel = canvas.at(x, y); pixel != nullptr) blend(pixel, x < end ? kBar : kWhite, x < end ? 1.0f : 0.16f);
}

}  // namespace jage::editor
