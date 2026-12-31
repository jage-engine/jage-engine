#include "jage/ui/input_glyphs.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

namespace jage::ui {
namespace {

std::atomic<std::uint64_t> g_label_builds{0};
std::atomic<std::uint64_t> g_relayouts{0};

Color with_alpha(const Color& c, float scale) noexcept {
    return Color{c.r, c.g, c.b, std::clamp(c.a * scale, 0.0f, 1.0f)};
}

void draw_arrow(DrawList& out, GlyphSymbol sym, float cx, float cy, float sz, float sw, const Color& ink) {
    const float h = sz * 0.5f;
    const float head = sz * 0.36f;
    switch (sym) {
        case GlyphSymbol::ArrowUp: {
            out.line(cx, cy + h, cx, cy - h * 0.65f, sw, ink);
            const float tri[] = {cx, cy - h, cx - head, cy - h + head * 1.25f, cx + head, cy - h + head * 1.25f};
            out.polygon(tri, ink);
            break;
        }
        case GlyphSymbol::ArrowDown: {
            out.line(cx, cy - h, cx, cy + h * 0.65f, sw, ink);
            const float tri[] = {cx, cy + h, cx - head, cy + h - head * 1.25f, cx + head, cy + h - head * 1.25f};
            out.polygon(tri, ink);
            break;
        }
        case GlyphSymbol::ArrowLeft: {
            out.line(cx + h, cy, cx - h * 0.65f, cy, sw, ink);
            const float tri[] = {cx - h, cy, cx - h + head * 1.25f, cy - head, cx - h + head * 1.25f, cy + head};
            out.polygon(tri, ink);
            break;
        }
        case GlyphSymbol::ArrowRight: {
            out.line(cx - h, cy, cx + h * 0.65f, cy, sw, ink);
            const float tri[] = {cx + h, cy, cx + h - head * 1.25f, cy - head, cx + h - head * 1.25f, cy + head};
            out.polygon(tri, ink);
            break;
        }
        case GlyphSymbol::ArrowsX: {
            out.line(cx - h * 0.65f, cy, cx + h * 0.65f, cy, sw, ink);
            const float l[] = {cx - h, cy, cx - h + head, cy - head * 0.8f, cx - h + head, cy + head * 0.8f};
            const float r[] = {cx + h, cy, cx + h - head, cy - head * 0.8f, cx + h - head, cy + head * 0.8f};
            out.polygon(l, ink);
            out.polygon(r, ink);
            break;
        }
        case GlyphSymbol::ArrowsY: {
            out.line(cx, cy - h * 0.65f, cx, cy + h * 0.65f, sw, ink);
            const float u[] = {cx, cy - h, cx - head * 0.8f, cy - h + head, cx + head * 0.8f, cy - h + head};
            const float d[] = {cx, cy + h, cx - head * 0.8f, cy + h - head, cx + head * 0.8f, cy + h - head};
            out.polygon(u, ink);
            out.polygon(d, ink);
            break;
        }
        default: break;
    }
}

void draw_symbol(DrawList& out, GlyphSymbol sym, const Rect& r, float sw, const Color& ink) {
    const float cx = r.x + r.width * 0.5f;
    const float cy = r.y + r.height * 0.5f;
    const float sz = std::min(r.width, r.height) * 0.48f;
    const float h = sz * 0.5f;
    switch (sym) {
        case GlyphSymbol::Cross:
            out.line(cx - h, cy - h, cx + h, cy + h, sw, ink);
            out.line(cx + h, cy - h, cx - h, cy + h, sw, ink);
            break;
        case GlyphSymbol::Circle: {
            const float rad[4] = {h, h, h, h};
            const float bw[4] = {sw, sw, sw, sw};
            out.border(Rect{cx - h, cy - h, sz, sz}, ink, bw, rad);
            break;
        }
        case GlyphSymbol::Square: {
            const float bw[4] = {sw, sw, sw, sw};
            out.border(Rect{cx - h, cy - h, sz, sz}, ink, bw);
            break;
        }
        case GlyphSymbol::Triangle: {
            const float pts[] = {cx, cy - h, cx + h, cy + h, cx - h, cy + h};
            out.polyline(pts, sw, ink, true);
            break;
        }
        case GlyphSymbol::ArrowUp:
        case GlyphSymbol::ArrowRight:
        case GlyphSymbol::ArrowDown:
        case GlyphSymbol::ArrowLeft:
        case GlyphSymbol::ArrowsX:
        case GlyphSymbol::ArrowsY:
            draw_arrow(out, sym, cx, cy, sz, sw, ink);
            break;
        default: break;
    }
}

void draw_block_centered(DrawList& out, const FontSet& fonts, const TextBlock& block, const Rect& r, const Color& ink) {
    detail::draw_glyph_label_centered(out, fonts, block, r, ink);
}

struct CachedDrawLabel {
    std::uint64_t font_serial = 0;
    std::size_t font_count = 0;
    std::uint64_t face_rev = 0;
    std::uint16_t height_q = 0;
    std::uint16_t max_w_q = 0;
    std::uint8_t label_len = 0;
    std::uint8_t family_len = 0;
    char label[32] = {};
    char family[48] = {};
    std::uint64_t last_use = 0;
    TextBlock block;
};

struct DrawLabelCache {
    static constexpr std::size_t kCap = 64;
    CachedDrawLabel entries[kCap];
    std::uint64_t clock = 0;
    TextBlock overflow;
};

const TextBlock& cached_draw_label_block(const FontSet& fonts, std::string_view label, float height, float max_width,
                                         std::string_view font_family) {
    thread_local DrawLabelCache cache;
    const std::uint64_t font_serial = fonts.serial();
    const std::size_t font_count = fonts.count();
    const std::uint64_t face_rev = fonts.face_revision();
    const auto hq = static_cast<std::uint16_t>(std::clamp(std::round(height * 4.0f), 0.0f, 65535.0f));
    const auto wq = static_cast<std::uint16_t>(std::clamp(std::round(max_width * 4.0f), 0.0f, 65535.0f));
    if (label.size() <= sizeof(CachedDrawLabel::label) && font_family.size() <= sizeof(CachedDrawLabel::family)) {
        const auto ll = static_cast<std::uint8_t>(label.size());
        const auto fl = static_cast<std::uint8_t>(font_family.size());
        std::size_t victim = 0;
        std::uint64_t oldest = ~std::uint64_t{0};
        for (std::size_t i = 0; i < DrawLabelCache::kCap; ++i) {
            CachedDrawLabel& e = cache.entries[i];
            if (e.font_serial == font_serial && e.font_count == font_count && e.face_rev == face_rev && e.height_q == hq && e.max_w_q == wq
                && e.label_len == ll && e.family_len == fl
                && (ll == 0 || std::memcmp(e.label, label.data(), ll) == 0)
                && (fl == 0 || std::memcmp(e.family, font_family.data(), fl) == 0)) {
                e.last_use = ++cache.clock;
                if (e.block.pending_glyphs > 0) (void)fill_pending(e.block, fonts);
                return e.block;
            }
            if (e.last_use < oldest) {
                oldest = e.last_use;
                victim = i;
            }
        }
        CachedDrawLabel& dst = cache.entries[victim];
        dst.font_serial = font_serial;
        dst.font_count = font_count;
        dst.face_rev = face_rev;
        dst.height_q = hq;
        dst.max_w_q = wq;
        dst.label_len = ll;
        dst.family_len = fl;
        if (ll > 0) std::memcpy(dst.label, label.data(), ll);
        if (fl > 0) std::memcpy(dst.family, font_family.data(), fl);
        dst.last_use = ++cache.clock;
        detail::build_glyph_label_block(label, fonts, height, max_width, font_family, dst.block);
        detail::note_glyph_label_build();
        return dst.block;
    }
    detail::build_glyph_label_block(label, fonts, height, max_width, font_family, cache.overflow);
    detail::note_glyph_label_build();
    return cache.overflow;
}

void draw_label_centered(DrawList& out, const FontSet* fonts, std::string_view label, const Rect& r, const Color& ink,
                         const TextBlock* cached_label, std::string_view font_family) {
    if (fonts == nullptr || fonts->count() == 0) return;
    if (cached_label != nullptr) {
        draw_block_centered(out, *fonts, *cached_label, r, ink);
        return;
    }
    if (label.empty()) return;
    const TextBlock& blk = cached_draw_label_block(*fonts, label, r.height, r.width * 0.86f, font_family);
    draw_block_centered(out, *fonts, blk, r, ink);
}

void draw_dpad_shape(DrawList& out, const Rect& r, float sw, const GlyphStyle& style, GlyphSymbol lit) {
    const float cx = r.x + r.width * 0.5f;
    const float cy = r.y + r.height * 0.5f;
    const float s = std::min(r.width, r.height) * 0.88f;
    const float arm_w = s * 0.34f;
    const float rad[4] = {arm_w * 0.2f, arm_w * 0.2f, arm_w * 0.2f, arm_w * 0.2f};
    const float bw[4] = {sw, sw, sw, sw};
    const Rect vbar{cx - arm_w * 0.5f, cy - s * 0.5f, arm_w, s};
    const Rect hbar{cx - s * 0.5f, cy - arm_w * 0.5f, s, arm_w};
    const Color base_fill = style.fill.a > 0 ? style.fill : with_alpha(style.ink, 0.14f);
    out.rect(vbar, base_fill, rad);
    out.rect(hbar, base_fill, rad);
    out.border(vbar, style.ink, bw, rad);
    out.border(hbar, style.ink, bw, rad);
    if (lit == GlyphSymbol::ArrowUp) out.rect(Rect{vbar.x, vbar.y, arm_w, s * 0.36f}, style.ink, rad);
    else if (lit == GlyphSymbol::ArrowDown) out.rect(Rect{vbar.x, vbar.y + s * 0.64f, arm_w, s * 0.36f}, style.ink, rad);
    else if (lit == GlyphSymbol::ArrowLeft) out.rect(Rect{hbar.x, hbar.y, s * 0.36f, arm_w}, style.ink, rad);
    else if (lit == GlyphSymbol::ArrowRight) out.rect(Rect{hbar.x + s * 0.64f, hbar.y, s * 0.36f, arm_w}, style.ink, rad);
    else if (lit == GlyphSymbol::ArrowsX) out.rect(hbar, with_alpha(style.ink, 0.55f), rad);
    else if (lit == GlyphSymbol::ArrowsY) out.rect(vbar, with_alpha(style.ink, 0.55f), rad);
}

void draw_mouse_shape(DrawList& out, const Rect& r, float sw, const GlyphStyle& style, GlyphForm form, GlyphSymbol sym) {
    const float rad_val = std::min(r.width * 0.48f, r.height * 0.38f);
    const float rad[4] = {rad_val, rad_val, rad_val, rad_val};
    const float bw[4] = {sw, sw, sw, sw};
    if (style.fill.a > 0) out.rect(r, style.fill, rad);
    const float mid_x = r.x + r.width * 0.5f;
    const float split_y = r.y + r.height * 0.44f;
    if (form == GlyphForm::MouseButton) {
        if (sym == GlyphSymbol::Left) {
            const float lr[4] = {rad_val, 0, 0, 0};
            out.rect(Rect{r.x + sw * 0.5f, r.y + sw * 0.5f, r.width * 0.5f - sw * 0.5f, split_y - r.y - sw * 0.5f}, style.ink, lr);
        } else if (sym == GlyphSymbol::Right) {
            const float rr[4] = {0, rad_val, 0, 0};
            out.rect(Rect{mid_x, r.y + sw * 0.5f, r.width * 0.5f - sw * 0.5f, split_y - r.y - sw * 0.5f}, style.ink, rr);
        } else if (sym == GlyphSymbol::Middle) {
            const float ww = std::max(sw * 1.8f, r.width * 0.2f);
            const float wh = r.height * 0.24f;
            const float wr[4] = {ww * 0.5f, ww * 0.5f, ww * 0.5f, ww * 0.5f};
            out.rect(Rect{mid_x - ww * 0.5f, r.y + r.height * 0.14f, ww, wh}, style.ink, wr);
        } else if (sym == GlyphSymbol::Lit0) {
            out.rect(Rect{r.x - sw * 0.4f, r.y + r.height * 0.52f, sw * 2.0f, r.height * 0.2f}, style.ink);
        } else if (sym == GlyphSymbol::Lit1) {
            out.rect(Rect{r.x - sw * 0.4f, r.y + r.height * 0.28f, sw * 2.0f, r.height * 0.2f}, style.ink);
        }
    } else if (form == GlyphForm::MouseWheel) {
        const float ww = std::max(sw * 1.8f, r.width * 0.22f);
        const float wh = r.height * 0.26f;
        const float wr[4] = {ww * 0.5f, ww * 0.5f, ww * 0.5f, ww * 0.5f};
        out.rect(Rect{mid_x - ww * 0.5f, r.y + r.height * 0.14f, ww, wh}, style.ink, wr);
    }
    out.line(r.x + sw, split_y, r.x + r.width - sw, split_y, sw * 0.75f, style.ink);
    out.line(mid_x, r.y + sw, mid_x, split_y, sw * 0.75f, style.ink);
    out.border(r, style.ink, bw, rad);
    if (form == GlyphForm::Mouse && (sym == GlyphSymbol::ArrowsX || sym == GlyphSymbol::ArrowsY)) {
        draw_arrow(out, sym, mid_x, r.y + r.height * 0.72f, r.width * 0.55f, sw * 0.9f, style.ink);
    }
}

void draw_centre_shape(DrawList& out, const Rect& r, float sw, const GlyphStyle& style, GlyphSymbol sym) {
    const float rad_val = r.height * 0.35f;
    const float rad[4] = {rad_val, rad_val, rad_val, rad_val};
    const float bw[4] = {sw, sw, sw, sw};
    if (style.fill.a > 0) out.rect(r, style.fill, rad);
    out.border(r, style.ink, bw, rad);
    const float dot = std::max(sw * 1.6f, r.height * 0.22f);
    const float dr[4] = {dot * 0.5f, dot * 0.5f, dot * 0.5f, dot * 0.5f};
    const float cy = r.y + r.height * 0.5f - dot * 0.5f;
    const float xs[3] = {r.x + r.width * 0.25f - dot * 0.5f, r.x + r.width * 0.5f - dot * 0.5f, r.x + r.width * 0.75f - dot * 0.5f};
    const int lit = sym == GlyphSymbol::Left ? 0 : sym == GlyphSymbol::Middle ? 1 : 2;
    for (int i = 0; i < 3; ++i) out.rect(Rect{xs[i], cy, dot, dot}, i == lit ? style.ink : with_alpha(style.ink, 0.3f), dr);
}

void draw_stick_shape(DrawList& out, const FontSet* fonts, const Rect& r, float sw, const GlyphStyle& style, GlyphForm form,
                      GlyphSymbol sym, std::string_view label, const TextBlock* cached_label, std::string_view font_family) {
    const float s = std::min(r.width, r.height);
    const float cx = r.x + r.width * 0.5f;
    const float cy = r.y + r.height * 0.5f;
    const float outer = s * (form == GlyphForm::StickDirection || form == GlyphForm::StickAxis ? 0.72f : 0.92f);
    const float half = outer * 0.5f;
    const Rect circle{cx - half, cy - half, outer, outer};
    const float rad[4] = {half, half, half, half};
    const float bw[4] = {sw, sw, sw, sw};
    if (style.fill.a > 0) out.rect(circle, style.fill, rad);
    out.border(circle, style.ink, bw, rad);
    if (form == GlyphForm::StickPress) {
        const float inner = outer * 0.72f;
        const float ih = inner * 0.5f;
        const float ir[4] = {ih, ih, ih, ih};
        const float ibw[4] = {sw * 0.7f, sw * 0.7f, sw * 0.7f, sw * 0.7f};
        out.border(Rect{cx - ih, cy - ih, inner, inner}, with_alpha(style.ink, 0.65f), ibw, ir);
    }
    if (form == GlyphForm::StickDirection || form == GlyphForm::StickAxis) {
        const float m = s * 0.16f;
        if (sym == GlyphSymbol::ArrowUp || sym == GlyphSymbol::ArrowsY) {
            const float tri[] = {cx, r.y, cx - m, r.y + m * 1.1f, cx + m, r.y + m * 1.1f};
            out.polygon(tri, style.ink);
        }
        if (sym == GlyphSymbol::ArrowDown || sym == GlyphSymbol::ArrowsY) {
            const float tri[] = {cx, r.y + r.height, cx - m, r.y + r.height - m * 1.1f, cx + m, r.y + r.height - m * 1.1f};
            out.polygon(tri, style.ink);
        }
        if (sym == GlyphSymbol::ArrowLeft || sym == GlyphSymbol::ArrowsX) {
            const float tri[] = {r.x, cy, r.x + m * 1.1f, cy - m, r.x + m * 1.1f, cy + m};
            out.polygon(tri, style.ink);
        }
        if (sym == GlyphSymbol::ArrowRight || sym == GlyphSymbol::ArrowsX) {
            const float tri[] = {r.x + r.width, cy, r.x + r.width - m * 1.1f, cy - m, r.x + r.width - m * 1.1f, cy + m};
            out.polygon(tri, style.ink);
        }
    }
    draw_label_centered(out, fonts, label, circle, style.ink, cached_label, font_family);
}

}  // namespace

std::string_view glyph_display_label(const GlyphSet& set, GlyphId id, std::string_view fallback_text) noexcept {
    if (id == GlyphId::None) return fallback_text;
    const GlyphDef& d = set.def(id);
    if (d.form == GlyphForm::Text) {
        const std::string_view t = set.text(id);
        return !t.empty() ? t : fallback_text;
    }
    if (d.label[0] != '\0') return std::string_view(d.label);
    return {};
}

namespace detail {

void note_glyph_label_build() noexcept { g_label_builds.fetch_add(1, std::memory_order_relaxed); }
void note_glyph_relayout() noexcept { g_relayouts.fetch_add(1, std::memory_order_relaxed); }

void build_glyph_label_block(std::string_view text, const FontSet& fonts, float height, float max_width,
                             std::string_view font_family, TextBlock& out) {
    out.glyphs.clear();
    out.lines.clear();
    out.pens.clear();
    out.width = out.height = out.baseline = 0.0f;
    out.font_size = 0.0f;
    out.face_pending = false;
    out.pending_glyphs = 0;
    out.seq = 0;
    if (text.empty() || fonts.count() == 0 || height <= 0.0f) return;
    thread_local TextScratch scratch;
    TextStyle st;
    st.font_size = std::max(6.0f, height * 0.56f);
    st.font_family = std::string(font_family);
    st.white_space = WhiteSpace::NoWrap;
    st.line_height = st.font_size * 1.05f;
    layout_text(text, st, fonts, scratch, out);
    if (max_width > 0.0f && out.width > max_width && out.width > 0.0f) {
        st.font_size = std::max(5.0f, st.font_size * (max_width / out.width));
        st.line_height = st.font_size * 1.05f;
        layout_text(text, st, fonts, scratch, out);
    }
    out.font_size = st.font_size;
}

}  // namespace detail

InputGlyphStats input_glyph_stats() noexcept {
    return InputGlyphStats{g_label_builds.load(std::memory_order_relaxed), g_relayouts.load(std::memory_order_relaxed)};
}

void reset_input_glyph_stats() noexcept {
    g_label_builds.store(0, std::memory_order_relaxed);
    g_relayouts.store(0, std::memory_order_relaxed);
}

float glyph_width(const FontSet& fonts, const GlyphSet& set, GlyphId id, float height) {
    return glyph_width(&fonts, set, id, height, {});
}

float glyph_width(const FontSet* fonts, const GlyphSet& set, GlyphId id, float height, std::string_view fallback_text) {
    if (height <= 0.0f) return 0.0f;
    if (id == GlyphId::None) {
        if (fallback_text.empty()) return 0.0f;
        const float aspect = std::max(1.0f, static_cast<float>(fallback_text.size()) * 0.55f + 0.4f);
        return height * aspect;
    }
    float w = height * set.aspect(id);
    const GlyphDef& d = set.def(id);
    if (fonts != nullptr && fonts->count() > 0 && (d.form == GlyphForm::KeyCapWide || d.form == GlyphForm::Text)) {
        const std::string_view lbl = glyph_display_label(set, id, fallback_text);
        if (!lbl.empty()) {
            const float est = static_cast<float>(lbl.size()) * height * 0.38f + height * 0.45f;
            if (est > w) w = est;
        }
    }
    return w;
}

void draw_glyph(DrawList& out, const FontSet& fonts, const GlyphSet& set, GlyphId id, const Rect& box, const GlyphStyle& style) {
    draw_glyph(out, &fonts, set, id, box, style, nullptr, {}, {});
}

void draw_glyph(DrawList& out, const FontSet* fonts, const GlyphSet& set, GlyphId id, const Rect& box, const GlyphStyle& style,
                const TextBlock* cached_label, std::string_view fallback_text, std::string_view font_family) {
    if (box.width <= 0.0f || box.height <= 0.0f) return;
    const GlyphDef d = id != GlyphId::None ? set.def(id) : GlyphDef{};
    const float sw = style.stroke > 0.0f ? style.stroke : std::max(1.0f, box.height / 12.0f);
    const float w = std::min(box.width, glyph_width(fonts, set, id, box.height, fallback_text));
    const Rect r{box.x + (box.width - w) * 0.5f, box.y, w > 0.0f ? w : box.width, box.height};
    const std::string_view lbl = glyph_display_label(set, id, fallback_text);
    const float bw[4] = {sw, sw, sw, sw};

    switch (d.form) {
        case GlyphForm::KeyCap:
        case GlyphForm::KeyCapWide:
        case GlyphForm::KeyCapTall:
        case GlyphForm::Text: {
            const float rad_v = std::max(2.0f, r.height * 0.18f);
            const float rad[4] = {rad_v, rad_v, rad_v, rad_v};
            if (style.fill.a > 0) out.rect(r, style.fill, rad);
            out.border(r, style.ink, bw, rad);
            if (d.symbol != GlyphSymbol::None) draw_symbol(out, d.symbol, r, sw, style.ink);
            else draw_label_centered(out, fonts, lbl, r, style.ink, cached_label, font_family);
            break;
        }
        case GlyphForm::Round: {
            const float s = std::min(r.width, r.height);
            const Rect sq{r.x + (r.width - s) * 0.5f, r.y + (r.height - s) * 0.5f, s, s};
            const float rad[4] = {s * 0.5f, s * 0.5f, s * 0.5f, s * 0.5f};
            if (style.fill.a > 0) out.rect(sq, style.fill, rad);
            out.border(sq, style.ink, bw, rad);
            if (d.symbol != GlyphSymbol::None) draw_symbol(out, d.symbol, sq, sw, style.ink);
            else draw_label_centered(out, fonts, lbl, sq, style.ink, cached_label, font_family);
            break;
        }
        case GlyphForm::Pill: {
            const float rad_v = r.height * 0.5f;
            const float rad[4] = {rad_v, rad_v, rad_v, rad_v};
            if (style.fill.a > 0) out.rect(r, style.fill, rad);
            out.border(r, style.ink, bw, rad);
            draw_label_centered(out, fonts, lbl, r, style.ink, cached_label, font_family);
            break;
        }
        case GlyphForm::Bumper: {
            const float top_r = r.height * 0.42f;
            const float bot_r = r.height * 0.14f;
            const float rad[4] = {top_r, top_r, bot_r, bot_r};
            if (style.fill.a > 0) out.rect(r, style.fill, rad);
            out.border(r, style.ink, bw, rad);
            draw_label_centered(out, fonts, lbl, r, style.ink, cached_label, font_family);
            break;
        }
        case GlyphForm::Trigger: {
            const float top_r = r.height * 0.14f;
            const float bot_r = r.height * 0.42f;
            const float rad[4] = {top_r, top_r, bot_r, bot_r};
            if (style.fill.a > 0) out.rect(r, style.fill, rad);
            out.border(r, style.ink, bw, rad);
            draw_label_centered(out, fonts, lbl, r, style.ink, cached_label, font_family);
            break;
        }
        case GlyphForm::Stick:
        case GlyphForm::StickPress:
        case GlyphForm::StickAxis:
        case GlyphForm::StickDirection:
            draw_stick_shape(out, fonts, r, sw, style, d.form, d.symbol, lbl, cached_label, font_family);
            break;
        case GlyphForm::Dpad:
        case GlyphForm::DpadAxis:
        case GlyphForm::DpadArm:
            draw_dpad_shape(out, r, sw, style, d.symbol);
            break;
        case GlyphForm::Centre:
            draw_centre_shape(out, r, sw, style, d.symbol);
            break;
        case GlyphForm::Mouse:
        case GlyphForm::MouseButton:
        case GlyphForm::MouseWheel:
            draw_mouse_shape(out, r, sw, style, d.form, d.symbol);
            break;
        case GlyphForm::Touch: {
            const float s = std::min(r.width, r.height);
            const Rect sq{r.x + (r.width - s) * 0.5f, r.y + (r.height - s) * 0.5f, s, s};
            const float rad[4] = {s * 0.5f, s * 0.5f, s * 0.5f, s * 0.5f};
            if (style.fill.a > 0) out.rect(sq, style.fill, rad);
            out.border(sq, style.ink, bw, rad);
            draw_label_centered(out, fonts, lbl, sq, style.ink, cached_label, font_family);
            break;
        }
    }
}

namespace detail {

void draw_glyph_label_centered(DrawList& out, const FontSet& fonts, const TextBlock& block, const Rect& r, const Color& ink) {
    if (!block.complete(fonts)) { out.wait_for_text(); return; }
    if (block.glyphs.empty()) return;
    float min_x = 1e30f, min_y = 1e30f, max_x = -1e30f, max_y = -1e30f;
    bool have_ink = false;
    for (const GlyphQuad& q : block.glyphs) {
        if (q.pending || q.w <= 0.0f || q.h <= 0.0f) continue;
        min_x = std::min(min_x, q.x);
        min_y = std::min(min_y, q.y);
        max_x = std::max(max_x, q.x + q.w);
        max_y = std::max(max_y, q.y + q.h);
        have_ink = true;
    }
    const float lx = have_ink ? r.x + r.width * 0.5f - (min_x + max_x) * 0.5f : r.x + (r.width - block.width) * 0.5f;
    const float ly = have_ink ? r.y + r.height * 0.5f - (min_y + max_y) * 0.5f : r.y + (r.height - block.height) * 0.5f;
    const float fs = block.font_size > 0 ? block.font_size : r.height * 0.55f;
    out.text(block, fonts, lx, ly, ink, fs);
}

}  // namespace detail

}  // namespace jage::ui
