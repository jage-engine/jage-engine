// Sprite atlases: the document, the integer packer (cells, trim, dilation, extrusion, per-cell mips) and the JAGESPA1 blob (manual 46).
#include "jage/assets/sprite_atlas.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <numeric>
#include <string>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kProfiles[] = {"desktop", "low", "mobile-astc", "mobile-etc2"};
// scale keys: "mobile" covers both mobile profiles, a profile's own key over it
constexpr std::string_view kScaleProfiles[] = {"desktop", "low", "mobile", "mobile-astc", "mobile-etc2"};
constexpr std::uint32_t kMaxShift = 3;  // scale 0.125

bool whole(const Value* v, std::uint64_t min, std::uint64_t max, std::uint32_t& out) {
    if (v == nullptr) return true;
    if (v->type() != Type::Int || v->as_int() < 0 || static_cast<std::uint64_t>(v->as_int()) < min || static_cast<std::uint64_t>(v->as_int()) > max) return false;
    out = static_cast<std::uint32_t>(v->as_int());
    return true;
}
bool boolean(const Value* v, bool& out) {
    if (v == nullptr) return true;
    if (v->type() != Type::Bool) return false;
    out = v->as_bool();
    return true;
}
bool path_list(const Value* v, std::vector<std::string>& out) {
    out.clear();
    if (v == nullptr) return true;
    if (v->type() != Type::Array) return false;
    for (const Value& p : v->as_array()) {
        if (p.type() != Type::String || p.as_string().empty() || p.as_string().size() > 1024) return false;
        out.push_back(p.as_string());
    }
    return true;
}
bool power_of_two(std::uint32_t v) noexcept { return v != 0 && (v & (v - 1)) == 0; }
std::uint32_t round_up(std::uint32_t v, std::uint32_t m) noexcept { return (v + m - 1) / m * m; }
bool covered(std::string_view path, std::string_view entry) noexcept {
    while (!entry.empty() && entry.back() == '/') entry.remove_suffix(1);
    return path == entry || (path.size() > entry.size() && path.starts_with(entry) && path[entry.size()] == '/');
}

// A member's texels, scaled and trimmed, before it becomes a cell.
struct Piece {
    std::size_t member = 0;
    Image texels;  // RGBA8, rows top-down: the trimmed rect
    std::uint32_t trim_x = 0, trim_y = 0, full_w = 0, full_h = 0;  // trim offset (origin bottom-left) and untrimmed size, scaled
    std::uint16_t border[4] = {0, 0, 0, 0};
    std::uint32_t cell_w = 0, cell_h = 0;
};

// The member's untrimmed rect, box-filtered by 2^shift (integers, rounded), then trimmed of alpha-0 rows and columns.
bool cut(const SpriteAtlasMember& m, std::uint32_t shift, bool trim, Piece& out, std::string& error) {
    const Image& img = *m.image;
    const SpriteRect& r = m.def.rect;
    if (img.format != PixelFormat::RGBA8 || img.pixels.size() != static_cast<std::size_t>(img.width) * img.height * 4) { error = m.label + ": the texture is not 8-bit RGBA"; return false; }
    if (r.width == 0 || r.height == 0 || r.x > img.width || r.y > img.height || r.width > img.width - r.x || r.height > img.height - r.y) { error = m.label + ": the rect lies outside its texture"; return false; }
    const std::uint32_t f = 1u << shift, w = (r.width + f - 1) / f, h = (r.height + f - 1) / f, top = img.height - r.y - r.height;
    Image s;
    s.width = w; s.height = h; s.srgb = img.srgb; s.format = PixelFormat::RGBA8;
    s.pixels.assign(static_cast<std::size_t>(w) * h * 4, 0);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint32_t sum[4] = {0, 0, 0, 0}, n = 0;
            for (std::uint32_t dy = 0; dy < f && y * f + dy < r.height; ++dy)
                for (std::uint32_t dx = 0; dx < f && x * f + dx < r.width; ++dx) {
                    const std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(top + y * f + dy) * img.width + r.x + x * f + dx) * 4;
                    for (int c = 0; c < 4; ++c) sum[c] += px[c];
                    ++n;
                }
            for (int c = 0; c < 4; ++c) s.pixels[(static_cast<std::size_t>(y) * w + x) * 4 + static_cast<std::size_t>(c)] = static_cast<std::uint8_t>((sum[c] + n / 2) / n);
        }
    out.full_w = w; out.full_h = h;
    for (int i = 0; i < 4; ++i) out.border[i] = static_cast<std::uint16_t>(m.def.border[i] >> shift);
    const bool bordered = m.def.border[0] != 0 || m.def.border[1] != 0 || m.def.border[2] != 0 || m.def.border[3] != 0;
    std::uint32_t x0 = 0, y0 = 0, x1 = w, y1 = h;  // y top-down here
    if (trim && !bordered) {
        const auto alpha = [&](std::uint32_t x, std::uint32_t y) { return s.pixels[(static_cast<std::size_t>(y) * w + x) * 4 + 3]; };
        const auto row_empty = [&](std::uint32_t y) { for (std::uint32_t x = 0; x < w; ++x) if (alpha(x, y) != 0) return false; return true; };
        const auto col_empty = [&](std::uint32_t x, std::uint32_t ya, std::uint32_t yb) { for (std::uint32_t y = ya; y < yb; ++y) if (alpha(x, y) != 0) return false; return true; };
        while (y0 < y1 && row_empty(y0)) ++y0;
        if (y0 == y1) { x0 = 0; x1 = 1; y0 = 0; y1 = 1; }
        else {
            while (y1 > y0 && row_empty(y1 - 1)) --y1;
            while (x0 < x1 && col_empty(x0, y0, y1)) ++x0;
            while (x1 > x0 && col_empty(x1 - 1, y0, y1)) --x1;
        }
    }
    out.texels.width = x1 - x0; out.texels.height = y1 - y0; out.texels.srgb = img.srgb; out.texels.format = PixelFormat::RGBA8;
    out.texels.pixels.resize(static_cast<std::size_t>(out.texels.width) * out.texels.height * 4);
    for (std::uint32_t y = y0; y < y1; ++y)
        std::memcpy(out.texels.pixels.data() + static_cast<std::size_t>(y - y0) * out.texels.width * 4, s.pixels.data() + (static_cast<std::size_t>(y) * w + x0) * 4, static_cast<std::size_t>(out.texels.width) * 4);
    out.trim_x = x0;
    out.trim_y = h - y1;
    return true;
}

struct Geometry { std::uint32_t block = 1, levels = 1, b = 1, layer = 0; };
Geometry geometry(const SpriteAtlasDocument& doc, const SpriteAtlasFormat& fmt, std::string_view profile) {
    Geometry g;
    g.block = fmt.block;
    g.levels = doc.mipmaps ? doc.mip_levels : 1;
    g.b = g.block << (g.levels - 1);
    g.layer = std::min(doc.max_page_size, sprite_atlas_layer_cap(profile));
    return g;
}

// MaxRects, best short side fit, no rotation; ties: the lowest y, then the lowest x.
struct Rect { std::uint32_t x = 0, y = 0, w = 0, h = 0; };
struct Layer { std::vector<Rect> free; };
bool contains(const Rect& a, const Rect& b) noexcept { return b.x >= a.x && b.y >= a.y && b.x + b.w <= a.x + a.w && b.y + b.h <= a.y + a.h; }
bool find_spot(const Layer& l, std::uint32_t w, std::uint32_t h, Rect& out) {
    bool found = false;
    std::uint32_t best = 0;
    for (const Rect& f : l.free) {
        if (f.w < w || f.h < h) continue;
        const std::uint32_t score = std::min(f.w - w, f.h - h);
        if (!found || score < best || (score == best && (f.y < out.y || (f.y == out.y && f.x < out.x)))) { found = true; best = score; out = Rect{f.x, f.y, w, h}; }
    }
    return found;
}
void place(Layer& l, const Rect& used) {
    std::vector<Rect> next;
    for (const Rect& f : l.free) {
        if (used.x >= f.x + f.w || used.x + used.w <= f.x || used.y >= f.y + f.h || used.y + used.h <= f.y) { next.push_back(f); continue; }
        if (used.x > f.x) next.push_back(Rect{f.x, f.y, used.x - f.x, f.h});
        if (used.x + used.w < f.x + f.w) next.push_back(Rect{used.x + used.w, f.y, f.x + f.w - used.x - used.w, f.h});
        if (used.y > f.y) next.push_back(Rect{f.x, f.y, f.w, used.y - f.y});
        if (used.y + used.h < f.y + f.h) next.push_back(Rect{f.x, used.y + used.h, f.w, f.y + f.h - used.y - used.h});
    }
    std::vector<Rect> kept;
    for (std::size_t i = 0; i < next.size(); ++i) {
        bool inside = false;
        for (std::size_t j = 0; j < next.size() && !inside; ++j) {
            if (i == j || !contains(next[j], next[i])) continue;
            // of two equal rects the first stays
            inside = !contains(next[i], next[j]) || j < i;
        }
        if (!inside) kept.push_back(next[i]);
    }
    l.free = std::move(kept);
}
struct Placed { std::uint32_t layer = 0; Rect cell; };
// Packs the cells in `order` into layers of `size`; at most `max_layers`; false when a cell does not fit a layer or the layers run out.
bool pack_cells(const std::vector<Piece>& pieces, const std::vector<std::size_t>& order, std::uint32_t size, std::uint32_t max_layers, std::vector<Placed>& out) {
    std::vector<Layer> layers;
    out.assign(pieces.size(), Placed{});
    for (const std::size_t i : order) {
        const Piece& p = pieces[i];
        if (p.cell_w > size || p.cell_h > size) return false;
        bool done = false;
        for (std::uint32_t l = 0; l < layers.size() && !done; ++l) {
            Rect spot;
            if (find_spot(layers[l], p.cell_w, p.cell_h, spot)) { place(layers[l], spot); out[i] = Placed{l, spot}; done = true; }
        }
        if (done) continue;
        if (layers.size() >= max_layers) return false;
        layers.push_back(Layer{{Rect{0, 0, size, size}}});
        Rect spot;
        if (!find_spot(layers.back(), p.cell_w, p.cell_h, spot)) return false;
        place(layers.back(), spot);
        out[i] = Placed{static_cast<std::uint32_t>(layers.size() - 1), spot};
    }
    return true;
}
std::uint32_t layers_used(const std::vector<Placed>& placed) {
    std::uint32_t n = 0;
    for (const Placed& p : placed) n = std::max(n, p.layer + 1);
    return n;
}

// Replicates the edge texels of the sprite at (sx, sy) outward by `n` texels, corners from corners.
void extrude(Image& cell, std::uint32_t sx, std::uint32_t sy, std::uint32_t w, std::uint32_t h, std::uint32_t n) {
    if (n == 0) return;
    const auto at = [&](std::uint32_t x, std::uint32_t y) { return cell.pixels.data() + (static_cast<std::size_t>(y) * cell.width + x) * 4; };
    for (std::uint32_t y = sy - n; y < sy + h + n; ++y)
        for (std::uint32_t x = sx - n; x < sx + w + n; ++x) {
            if (x >= sx && x < sx + w && y >= sy && y < sy + h) continue;
            const std::uint32_t cx = std::clamp(x, sx, sx + w - 1), cy = std::clamp(y, sy, sy + h - 1);
            std::memcpy(at(x, y), at(cx, cy), 4);
        }
}

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t v) { out.push_back(static_cast<std::uint8_t>(v)); out.push_back(static_cast<std::uint8_t>(v >> 8)); }
void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v) { for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
void put_f32(std::vector<std::uint8_t>& out, float f) { std::uint32_t bits = 0; std::memcpy(&bits, &f, 4); put_u32(out, bits); }
struct Reader {
    std::span<const std::uint8_t> b;
    std::size_t at = 0;
    bool ok = true;
    std::uint64_t take(int n) {
        if (!ok || b.size() - at < static_cast<std::size_t>(n)) { ok = false; return 0; }
        std::uint64_t v = 0;
        for (int i = 0; i < n; ++i) v |= std::uint64_t{b[at + static_cast<std::size_t>(i)]} << (8 * i);
        at += static_cast<std::size_t>(n);
        return v;
    }
    std::uint16_t u16() { return static_cast<std::uint16_t>(take(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(take(4)); }
    std::uint64_t u64() { return take(8); }
    float f32() { const std::uint32_t bits = u32(); float f = 0; std::memcpy(&f, &bits, 4); return f; }
};

std::string read_file_text(Database& db, std::string_view relative, std::string& error) {
    std::string full, text;
    if (!db.file(relative, full, error)) return {};
    if (!platform::read_text(full, text)) { error = "cannot read " + std::string(relative); return {}; }
    return text;
}

}  // namespace

std::uint32_t SpriteAtlasDocument::shift_for(std::string_view profile) const noexcept {
    for (const auto& [p, k] : scale_shift) if (p == profile) return k;
    if (profile.starts_with("mobile-"))
        for (const auto& [p, k] : scale_shift) if (p == "mobile") return k;
    return 0;
}

bool is_sprite_atlas_path(std::string_view relative) noexcept {
    if (relative.size() < kSpriteAtlasSuffix.size()) return false;
    const std::string_view tail = relative.substr(relative.size() - kSpriteAtlasSuffix.size());
    for (std::size_t i = 0; i < tail.size(); ++i) {
        const char c = tail[i] >= 'A' && tail[i] <= 'Z' ? static_cast<char>(tail[i] + 32) : tail[i];
        if (c != kSpriteAtlasSuffix[i]) return false;
    }
    return true;
}

bool parse_sprite_atlas(std::string_view text, SpriteAtlasDocument& out, std::string& error) {
    out = SpriteAtlasDocument{};
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = "the atlas is no JSON: " + pe.message; return false; }
    if (v.type() != Type::Object) { error = "the atlas is no JSON object"; return false; }
    constexpr std::string_view kKeys[] = {"include", "exclude", "max_page_size", "padding", "extrude", "trim", "mipmaps", "mip_levels", "scale", "filter_mode", "compression"};
    for (const auto& [key, value] : v.as_object())
        if (std::ranges::find(kKeys, std::string_view(key)) == std::end(kKeys)) { error = key + ": no such key of a sprite atlas"; return false; }
    if (!path_list(v.find("include"), out.include)) { error = "include must be an array of paths"; return false; }
    if (!path_list(v.find("exclude"), out.exclude)) { error = "exclude must be an array of paths"; return false; }
    if (!whole(v.find("max_page_size"), 256, 8192, out.max_page_size) || !power_of_two(out.max_page_size)) { error = "max_page_size must be a power of two 256..8192"; return false; }
    if (!whole(v.find("padding"), 0, 16, out.padding)) { error = "padding must be a whole number 0..16"; return false; }
    if (v.find("extrude") == nullptr) out.extrude = std::min<std::uint32_t>(1, out.padding / 2);
    if (!whole(v.find("extrude"), 0, out.padding / 2, out.extrude)) { error = "extrude must be a whole number 0..padding / 2"; return false; }
    if (!boolean(v.find("trim"), out.trim)) { error = "trim must be true or false"; return false; }
    if (!boolean(v.find("mipmaps"), out.mipmaps)) { error = "mipmaps must be true or false"; return false; }
    if (!whole(v.find("mip_levels"), 1, 8, out.mip_levels)) { error = "mip_levels must be a whole number 1..8"; return false; }
    if (const Value* s = v.find("scale")) {
        if (s->type() != Type::Object) { error = "scale must be an object of profile: 1, 0.5, 0.25 or 0.125"; return false; }
        for (const auto& [profile, value] : s->as_object()) {
            if (std::ranges::find(kScaleProfiles, std::string_view(profile)) == std::end(kScaleProfiles)) { error = "scale." + profile + ": no such profile (desktop, low, mobile, mobile-astc, mobile-etc2)"; return false; }
            std::uint32_t k = 0;
            const double d = value.is_number() ? value.as_double() : 0.0;
            while (k <= kMaxShift && d != 1.0 / static_cast<double>(1u << k)) ++k;
            if (k > kMaxShift) { error = "scale." + profile + " must be 1, 0.5, 0.25 or 0.125"; return false; }
            if (std::ranges::any_of(out.scale_shift, [&](const auto& e) { return e.first == profile; })) { error = "scale." + profile + " is given twice"; return false; }
            out.scale_shift.emplace_back(profile, k);
        }
        std::ranges::sort(out.scale_shift);
    }
    if (const Value* f = v.find("filter_mode")) {
        SamplerSettings ss;
        Object o{{"filter_mode", *f}};
        if (!parse_sampler_settings(Value(std::move(o)), ss, error)) return false;
        out.has_filter = true;
        out.filter = ss.filter;
    }
    if (const Value* c = v.find("compression")) {
        if (c->type() != Type::String || !parse_texture_compression(c->as_string(), out.compression)) { error = "compression must be normal, none, high or low"; return false; }
        out.has_compression = true;
    }
    return true;
}

std::string sprite_atlas_json(const SpriteAtlasDocument& d) {
    Array inc, exc;
    for (const std::string& p : d.include) inc.emplace_back(p);
    for (const std::string& p : d.exclude) exc.emplace_back(p);
    Object scale;
    for (const auto& [p, k] : d.scale_shift) scale.emplace_back(p, Value(1.0 / static_cast<double>(1u << k)));
    Object o;
    o.emplace_back("include", Value(std::move(inc)));
    o.emplace_back("exclude", Value(std::move(exc)));
    o.emplace_back("max_page_size", Value(static_cast<std::int64_t>(d.max_page_size)));
    o.emplace_back("padding", Value(static_cast<std::int64_t>(d.padding)));
    o.emplace_back("extrude", Value(static_cast<std::int64_t>(d.extrude)));
    o.emplace_back("trim", Value(d.trim));
    o.emplace_back("mipmaps", Value(d.mipmaps));
    o.emplace_back("mip_levels", Value(static_cast<std::int64_t>(d.mip_levels)));
    o.emplace_back("scale", Value(std::move(scale)));
    if (d.has_filter) o.emplace_back("filter_mode", Value(std::string(texture_filter_name(d.filter))));
    if (d.has_compression) o.emplace_back("compression", Value(std::string(texture_compression_name(d.compression))));
    return core::json::write(Value(std::move(o)));
}

TextureCompression sprite_compression_for(TextureFilter filter) noexcept { return filter == TextureFilter::Point ? TextureCompression::None : TextureCompression::Normal; }

std::uint32_t sprite_atlas_layer_cap(std::string_view profile) noexcept {
    const std::uint32_t cap = texture_format_rule(profile, TextureRole::Color).max_size;
    return cap == 0 ? kSpriteAtlasDesktopCap : std::min(cap, kSpriteAtlasDesktopCap);
}

SpriteAtlasFormat sprite_atlas_format(const SpriteAtlasInput& input, std::string_view profile) {
    SpriteAtlasFormat f;
    const SpriteAtlasDocument& d = input.doc;
    if (d.has_filter) f.filter = d.filter;
    else if (!input.members.empty()) {
        f.filter = input.members.front().filter;
        for (const SpriteAtlasMember& m : input.members)
            if (m.filter != f.filter) {
                f.warning = input.label + ": its members' filters differ (" + input.members.front().label + " " + std::string(texture_filter_name(input.members.front().filter)) + ", " + m.label + " " +
                            std::string(texture_filter_name(m.filter)) + "): the atlas samples bilinear";
                f.filter = TextureFilter::Bilinear;
                break;
            }
    }
    f.compression = d.has_compression ? d.compression : sprite_compression_for(f.filter);
    f.srgb = input.members.empty() || input.members.front().image == nullptr || input.members.front().image->srgb;
    f.format = sprite_atlas_encoded_format(profile, f.compression, f.srgb);
    f.quality = f.compression == TextureCompression::High ? 2 : f.compression == TextureCompression::Low ? 0 : 1;
    f.block = std::lcm(rhi::format_block_width(f.format), rhi::format_block_height(f.format));
    return f;
}

rhi::Format sprite_atlas_encoded_format(std::string_view profile, TextureCompression compression, bool srgb) noexcept {
    const TextureFormatRule& rule = texture_format_rule(profile, TextureRole::Color);
    rhi::Format format = rule.format;
    if (compression == TextureCompression::None) format = rule.uncompressed;
    else if (compression == TextureCompression::High) format = rule.high;
    else if (compression == TextureCompression::Low) format = rule.low;
    return srgb ? format : linear_colour_format(format);
}

void dilate_alpha(Image& img, std::uint32_t x0, std::uint32_t y0, std::uint32_t w, std::uint32_t h) {
    const std::size_t bpp = img.bytes_per_pixel();
    if (img.pixels.size() != static_cast<std::size_t>(img.width) * img.height * bpp) return;
    if (x0 >= img.width || y0 >= img.height) return;
    w = std::min(w, img.width - x0);
    h = std::min(h, img.height - y0);
    const std::size_t n = static_cast<std::size_t>(w) * h;
    constexpr std::uint32_t kNone = 0xFFFFFFFFu;
    std::vector<std::uint32_t> source(n, kNone);  // the texel (index in the region) whose rgb this texel takes
    std::vector<std::uint32_t> step(n, kNone);    // the sweep that reached it
    std::vector<std::uint32_t> frontier, next;
    const auto px = [&](std::uint32_t i) { return img.pixels.data() + (static_cast<std::size_t>(y0 + i / w) * img.width + x0 + i % w) * bpp; };
    const auto opaque = [&](std::uint32_t i) {
        const std::uint8_t* t = px(i);
        if (img.format == PixelFormat::RGBA8) return t[3] != 0;
        if (img.format == PixelFormat::RGBA16) return t[6] != 0 || t[7] != 0;
        float a = 0;
        std::memcpy(&a, t + 12, 4);
        return a > 0.0f;
    };
    for (std::uint32_t i = 0; i < n; ++i) if (opaque(i)) { source[i] = i; step[i] = 0; frontier.push_back(i); }
    if (frontier.empty() || frontier.size() == n) return;
    // rows top-down: a smaller index is the lower y, then the lower x
    for (std::uint32_t sweep = 1; !frontier.empty(); ++sweep) {
        next.clear();
        for (const std::uint32_t i : frontier) {
            const std::uint32_t x = i % w, y = i / w;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    if ((dx == 0 && dy == 0) || (dx < 0 && x == 0) || (dy < 0 && y == 0) || (dx > 0 && x + 1 == w) || (dy > 0 && y + 1 == h)) continue;
                    const std::uint32_t j = static_cast<std::uint32_t>(static_cast<std::int64_t>(y) + dy) * w + static_cast<std::uint32_t>(static_cast<std::int64_t>(x) + dx);
                    if (step[j] == kNone) { step[j] = sweep; source[j] = source[i]; next.push_back(j); }
                    else if (step[j] == sweep && source[i] < source[j]) source[j] = source[i];
                }
        }
        frontier.swap(next);
    }
    const std::size_t rgb = bpp / 4 * 3;
    for (std::uint32_t i = 0; i < n; ++i)
        if (step[i] != 0 && source[i] != kNone) std::memcpy(px(i), px(source[i]), rgb);
}

bool check_sprite_atlas_profiles(const SpriteAtlasInput& input, std::string& error) {
    for (const std::string_view profile : kProfiles) {
        const SpriteAtlasFormat fmt = sprite_atlas_format(input, profile);
        const Geometry g = geometry(input.doc, fmt, profile);
        for (const SpriteAtlasMember& m : input.members) {
            Piece p;
            if (!cut(m, input.doc.shift_for(profile), input.doc.trim, p, error)) return false;
            const std::uint32_t cw = round_up(p.texels.width + input.doc.padding, g.b), ch = round_up(p.texels.height + input.doc.padding, g.b);
            if (cw > g.layer || ch > g.layer) {
                error = m.label + ": its cell of " + std::to_string(cw) + " x " + std::to_string(ch) + " texels is larger than a layer of " + std::to_string(g.layer) + " on the profile " + std::string(profile);
                return false;
            }
        }
    }
    return true;
}

bool pack_sprite_atlas(const SpriteAtlasInput& given, std::string_view profile, SpriteAtlasBlob& out, std::string& error) {
    out = SpriteAtlasBlob{};
    // the members in ascending sprite id whatever order they came in
    SpriteAtlasInput input = given;
    std::ranges::stable_sort(input.members, [](const SpriteAtlasMember& a, const SpriteAtlasMember& b) { return a.sprite.value < b.sprite.value; });
    for (std::size_t i = 1; i < input.members.size(); ++i)
        if (input.members[i].sprite == input.members[i - 1].sprite) { error = input.label + ": " + input.members[i].label + " is a member twice"; return false; }
    const SpriteAtlasDocument& doc = input.doc;
    const SpriteAtlasFormat fmt = sprite_atlas_format(input, profile);
    const Geometry g = geometry(doc, fmt, profile);
    const std::uint32_t shift = doc.shift_for(profile);
    bool srgb = true;
    std::vector<Piece> pieces(input.members.size());
    for (std::size_t i = 0; i < input.members.size(); ++i) {
        const SpriteAtlasMember& m = input.members[i];
        if (m.image == nullptr) { error = m.label + ": no image"; return false; }
        if (i == 0) srgb = m.image->srgb;
        else if (m.image->srgb != srgb) { error = m.label + ": its colour space differs from " + input.members.front().label + "'s (srgb)"; return false; }
        if (!cut(m, shift, doc.trim, pieces[i], error)) return false;
        pieces[i].member = i;
        pieces[i].cell_w = round_up(pieces[i].texels.width + doc.padding, g.b);
        pieces[i].cell_h = round_up(pieces[i].texels.height + doc.padding, g.b);
        if (pieces[i].full_w > 0xFFFF || pieces[i].full_h > 0xFFFF) { error = m.label + ": over 65535 texels"; return false; }
    }
    std::vector<std::size_t> order(pieces.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::sort(order, [&](std::size_t a, std::size_t b) {
        const Piece& p = pieces[a];
        const Piece& q = pieces[b];
        const std::uint32_t ps = std::max(p.cell_w, p.cell_h), qs = std::max(q.cell_w, q.cell_h);
        if (ps != qs) return ps > qs;
        if (p.cell_h != q.cell_h) return p.cell_h > q.cell_h;
        if (p.cell_w != q.cell_w) return p.cell_w > q.cell_w;
        return input.members[a].sprite.value < input.members[b].sprite.value;
    });
    for (const Piece& p : pieces)
        if (p.cell_w > g.layer || p.cell_h > g.layer) {
            error = input.members[p.member].label + ": its cell of " + std::to_string(p.cell_w) + " x " + std::to_string(p.cell_h) + " texels is larger than a layer of " + std::to_string(g.layer) + " on the profile " + std::string(profile);
            return false;
        }
    // one layer: the smallest power-of-two square from b up that holds every cell; more: layers of the page size
    std::vector<Placed> placed;
    std::uint32_t size = 1;
    while (size < g.b) size <<= 1;
    bool one = false;
    for (; size <= g.layer && !pieces.empty(); size <<= 1) if ((one = pack_cells(pieces, order, size, 1, placed))) break;
    if (!one) {
        size = g.layer;
        if (!pieces.empty() && !pack_cells(pieces, order, size, kMaxSpriteAtlasLayers, placed)) { error = input.label + ": the sprites need more than " + std::to_string(kMaxSpriteAtlasLayers) + " layers of " + std::to_string(size) + " on the profile " + std::string(profile); return false; }
    }
    if (pieces.empty()) size = std::min(std::bit_ceil(g.b), g.layer);
    out.profile = rhi::format_is_compressed(fmt.format) ? std::string(profile) : std::string();
    out.filter = fmt.filter;
    out.compression = fmt.compression;
    out.mip_levels = g.levels;
    out.layer_size = size;
    out.layer_count = pieces.empty() ? 1 : layers_used(placed);
    const std::uint32_t inset = (doc.padding + 1) / 2;
    MipSettings mips;
    mips.enabled = g.levels > 1;
    mips.border = true;
    mips.alpha_transparency = true;
    std::vector<SpriteAtlasEntry> entries(pieces.size());
    // one layer after another: its levels exist only while it is filled and encoded
    for (std::uint32_t l = 0; l < out.layer_count; ++l) {
        std::vector<Image> levels(g.levels);
        for (std::uint32_t k = 0; k < g.levels; ++k) {
            Image& im = levels[k];
            im.width = im.height = std::max<std::uint32_t>(1, out.layer_size >> k);
            im.srgb = srgb; im.format = PixelFormat::RGBA8;
            im.pixels.assign(static_cast<std::size_t>(im.width) * im.height * 4, 0);
        }
        for (const Piece& p : pieces) {
            const Placed& at = placed[p.member];
            if (at.layer != l) continue;
            Image cell;
            cell.width = p.cell_w; cell.height = p.cell_h; cell.srgb = srgb; cell.format = PixelFormat::RGBA8;
            cell.pixels.assign(static_cast<std::size_t>(cell.width) * cell.height * 4, 0);
            for (std::uint32_t y = 0; y < p.texels.height; ++y)
                std::memcpy(cell.pixels.data() + (static_cast<std::size_t>(inset + y) * cell.width + inset) * 4, p.texels.pixels.data() + static_cast<std::size_t>(y) * p.texels.width * 4, static_cast<std::size_t>(p.texels.width) * 4);
            dilate_alpha(cell, 0, 0, cell.width, cell.height);
            extrude(cell, inset, inset, p.texels.width, p.texels.height, doc.extrude);
            std::vector<Image> chain;
            {
                const MipBuildScope scope(MipBuildCause::Derivation);
                chain = build_mips(cell, TextureRole::Color, 0, mips);
            }
            if (chain.size() < g.levels) { error = input.members[p.member].label + ": its cell has fewer than " + std::to_string(g.levels) + " levels"; return false; }
            for (std::uint32_t k = 0; k < g.levels; ++k) {
                const Image& src = chain[k];
                Image& dst = levels[k];
                const std::uint32_t ox = at.cell.x >> k, oy = at.cell.y >> k;
                for (std::uint32_t y = 0; y < src.height && oy + y < dst.height; ++y)
                    std::memcpy(dst.pixels.data() + (static_cast<std::size_t>(oy + y) * dst.width + ox) * 4, src.pixels.data() + static_cast<std::size_t>(y) * src.width * 4, static_cast<std::size_t>(std::min(src.width, dst.width - ox)) * 4);
            }
            const SpriteAtlasMember& m = input.members[p.member];
            SpriteAtlasEntry& e = entries[p.member];
            e.sprite = m.sprite;
            e.layer = static_cast<std::uint16_t>(at.layer);
            e.x = static_cast<std::uint16_t>(at.cell.x + inset);
            e.y = static_cast<std::uint16_t>(at.cell.y + inset);
            e.width = static_cast<std::uint16_t>(p.texels.width);
            e.height = static_cast<std::uint16_t>(p.texels.height);
            e.trim_x = static_cast<std::uint16_t>(p.trim_x);
            e.trim_y = static_cast<std::uint16_t>(p.trim_y);
            e.untrimmed_width = static_cast<std::uint16_t>(p.full_w);
            e.untrimmed_height = static_cast<std::uint16_t>(p.full_h);
            for (int i = 0; i < 4; ++i) e.border[i] = p.border[i];
            e.pivot = m.def.pivot;
            e.pixels_per_unit = m.pixels_per_unit / static_cast<float>(1u << shift);
        }
        TextureBlob t;
        t.format = fmt.format;
        t.width = t.height = out.layer_size;
        t.srgb = srgb;
        for (const Image& level : levels) {
            TextureMip tm;
            tm.width = level.width; tm.height = level.height;
            if (!encode_texture(level, TextureRole::Color, fmt.format, fmt.quality, tm.bytes, error)) { error = input.label + ": layer " + std::to_string(l) + ": " + error; return false; }
            note_derivation_work();
            t.mips.push_back(std::move(tm));
        }
        texture_mean(std::span<const Image>(&levels.front(), 1), t.mean);
        t.has_mean = true;
        out.layers.push_back(std::move(t));
    }
    out.entries = std::move(entries);
    return true;
}

std::vector<std::uint8_t> serialize_sprite_atlas(const SpriteAtlasBlob& b) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGESPA1"), reinterpret_cast<const std::uint8_t*>("JAGESPA1") + 8);
    put_u32(out, kSpriteAtlasFormat);
    put_u32(out, static_cast<std::uint32_t>(b.profile.size()));
    out.insert(out.end(), b.profile.begin(), b.profile.end());
    put_u32(out, static_cast<std::uint32_t>(b.filter));
    put_u32(out, static_cast<std::uint32_t>(b.compression));
    put_u32(out, b.mip_levels);
    put_u32(out, b.layer_size);
    put_u32(out, b.layer_count);
    put_u32(out, static_cast<std::uint32_t>(b.entries.size()));
    for (const SpriteAtlasEntry& e : b.entries) {
        put_u64(out, e.sprite.value);
        for (const std::uint16_t v : {e.layer, e.x, e.y, e.width, e.height, e.trim_x, e.trim_y, e.untrimmed_width, e.untrimmed_height, e.border[0], e.border[1], e.border[2], e.border[3]}) put_u16(out, v);
        put_f32(out, e.pivot.x);
        put_f32(out, e.pivot.y);
        put_f32(out, e.pixels_per_unit);
    }
    for (const TextureBlob& t : b.layers) {
        const std::vector<std::uint8_t> bytes = serialize_texture(t);
        put_u32(out, static_cast<std::uint32_t>(bytes.size()));
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
    return out;
}

bool sprite_atlas_matches_profile(const SpriteAtlasBlob& blob, std::string_view profile) noexcept {
    return blob.profile.empty() ? blob.compression == TextureCompression::None : blob.profile == profile;
}

bool deserialize_sprite_atlas(std::span<const std::uint8_t> bytes, SpriteAtlasBlob& out) {
    out = SpriteAtlasBlob{};
    if (bytes.size() < 8 || std::memcmp(bytes.data(), "JAGESPA1", 8) != 0) return false;
    Reader r{bytes, 8};
    if (r.u32() != kSpriteAtlasFormat) return false;
    const std::uint32_t name = r.u32();
    if (!r.ok || name > 64 || bytes.size() - r.at < name) return false;
    out.profile.assign(reinterpret_cast<const char*>(bytes.data() + r.at), name);
    r.at += name;
    if (!out.profile.empty() && std::ranges::find(kProfiles, std::string_view(out.profile)) == std::end(kProfiles)) return false;
    const std::uint32_t filter = r.u32(), compression = r.u32();
    out.mip_levels = r.u32(); out.layer_size = r.u32(); out.layer_count = r.u32();
    const std::uint32_t count = r.u32();
    if (!r.ok || filter > 2 || compression > 3 || out.mip_levels < 1 || out.mip_levels > 8 || !power_of_two(out.layer_size) || out.layer_size > kSpriteAtlasDesktopCap || out.layer_count == 0 || out.layer_count > kMaxSpriteAtlasLayers) return false;
    if ((out.layer_size >> (out.mip_levels - 1)) == 0) return false;
    out.filter = static_cast<TextureFilter>(filter);
    out.compression = static_cast<TextureCompression>(compression);
    if (out.profile.empty() && out.compression != TextureCompression::None) return false;
    constexpr std::size_t kEntryBytes = 8 + 13 * 2 + 3 * 4;
    if ((bytes.size() - r.at) / kEntryBytes < count) return false;
    out.entries.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        SpriteAtlasEntry& e = out.entries[i];
        e.sprite = AssetId{r.u64()};
        e.layer = r.u16(); e.x = r.u16(); e.y = r.u16(); e.width = r.u16(); e.height = r.u16();
        e.trim_x = r.u16(); e.trim_y = r.u16(); e.untrimmed_width = r.u16(); e.untrimmed_height = r.u16();
        for (std::uint16_t& v : e.border) v = r.u16();
        e.pivot.x = r.f32(); e.pivot.y = r.f32(); e.pixels_per_unit = r.f32();
        if (!r.ok || !e.sprite.valid() || (i > 0 && !(out.entries[i - 1].sprite.value < e.sprite.value))) return false;
        if (e.layer >= out.layer_count || e.width == 0 || e.height == 0 || std::uint32_t{e.x} + e.width > out.layer_size || std::uint32_t{e.y} + e.height > out.layer_size) return false;
        if (std::uint32_t{e.trim_x} + e.width > e.untrimmed_width || std::uint32_t{e.trim_y} + e.height > e.untrimmed_height) return false;
        if (std::uint32_t{e.border[0]} + e.border[2] > e.untrimmed_width || std::uint32_t{e.border[1]} + e.border[3] > e.untrimmed_height) return false;
        if (!(e.pixels_per_unit >= kMinPixelsPerUnit / 8 && e.pixels_per_unit <= kMaxPixelsPerUnit)) return false;
        if (!(e.pivot.x >= -kMaxPivot && e.pivot.x <= kMaxPivot && e.pivot.y >= -kMaxPivot && e.pivot.y <= kMaxPivot)) return false;
    }
    for (std::uint32_t l = 0; l < out.layer_count; ++l) {
        const std::uint32_t size = r.u32();
        if (!r.ok || bytes.size() - r.at < size) return false;
        TextureBlob t;
        if (!deserialize_texture(bytes.subspan(r.at, size), t)) return false;
        r.at += size;
        if (t.faces != 1 || t.width != out.layer_size || t.height != out.layer_size || t.mips.size() != out.mip_levels) return false;
        const std::string_view fmt_profile = out.profile.empty() ? std::string_view("desktop") : std::string_view(out.profile);
        if (t.format != sprite_atlas_encoded_format(fmt_profile, out.compression, t.srgb)) return false;
        if (l > 0 && t.srgb != out.layers.front().srgb) return false;
        for (std::uint32_t k = 0; k < out.mip_levels; ++k) {
            const std::uint32_t side = std::max<std::uint32_t>(1, out.layer_size >> k);
            if (t.mips[k].width != side || t.mips[k].height != side) return false;
        }
        out.layers.push_back(std::move(t));
    }
    return r.at == bytes.size();
}

bool collect_sprite_atlas(Database& db, std::string_view atlas_path, SpriteAtlasInput& out, std::vector<Image>& images, std::string& error) {
    out = SpriteAtlasInput{};
    images.clear();
    out.label = std::string(atlas_path);
    const std::string text = read_file_text(db, atlas_path, error);
    if (!error.empty()) return false;
    if (!parse_sprite_atlas(text, out.doc, error)) { error = std::string(atlas_path) + ": " + error; return false; }
    const auto members_of = [&](const SpriteAtlasDocument& doc) {
        std::vector<std::shared_ptr<const AssetRecord>> textures;
        for (const AssetRecord& r : db.records()) {
            if (r.kind != Kind::Texture) continue;
            const bool in = std::ranges::any_of(doc.include, [&](const std::string& p) { return covered(r.path, p); });
            const bool out_of = std::ranges::any_of(doc.exclude, [&](const std::string& p) { return covered(r.path, p); });
            if (in && !out_of && r.metadata.find("sprites") != nullptr) if (auto rec = db.find(r.id)) textures.push_back(std::move(rec));
        }
        return textures;
    };
    const auto textures = members_of(out.doc);
    // a sprite claimed by two atlases fails both
    for (const AssetRecord& other : db.records()) {
        if (other.path == atlas_path || !is_sprite_atlas_path(other.path)) continue;
        std::string other_error;
        SpriteAtlasDocument od;
        const std::string other_text = read_file_text(db, other.path, other_error);
        if (!other_error.empty() || !parse_sprite_atlas(other_text, od, other_error)) continue;
        for (const auto& t : members_of(od))
            if (std::ranges::any_of(textures, [&](const auto& mine) { return mine->id == t->id; })) { error = std::string(atlas_path) + ": " + t->path + " is a member of " + other.path + " too"; return false; }
    }
    images.reserve(textures.size());
    for (const auto& t : textures) {
        SpriteImport table;
        if (!t->imported || !read_sprite_table(t->metadata, table, error)) { error = std::string(atlas_path) + ": " + t->path + " has no readable sprite table" + (t->error.empty() ? std::string() : ": " + t->error); return false; }
        Image img;
        TextureRole role = TextureRole::Color;
        if (!read_texture_image(db, t->id, img, role)) { error = std::string(atlas_path) + ": cannot read the image of " + t->path; return false; }
        if (img.format != PixelFormat::RGBA8) { error = std::string(atlas_path) + ": " + t->path + " is 16-bit or floating point, an atlas packs 8-bit RGBA"; return false; }
        images.push_back(std::move(img));
        const Image* image = &images.back();
        SamplerSettings sampler;
        std::string ignored;
        (void)parse_sampler_settings(t->metadata, sampler, ignored);
        for (const SpriteDef& d : table.sprites) {
            SpriteAtlasMember m;
            m.sprite = AssetId::sub(t->id, sprite_subasset_name(d.name));
            m.texture = t->id;
            m.def = d;
            m.pixels_per_unit = table.pixels_per_unit;
            m.filter = sampler.filter;
            m.label = t->path + "#" + d.name;
            m.image = image;
            out.members.push_back(std::move(m));
        }
    }
    std::ranges::sort(out.members, [](const SpriteAtlasMember& a, const SpriteAtlasMember& b) { return a.sprite.value < b.sprite.value; });
    for (std::size_t i = 1; i < out.members.size(); ++i)
        if (out.members[i].sprite == out.members[i - 1].sprite) { error = std::string(atlas_path) + ": " + out.members[i].label + " is listed twice"; return false; }
    return true;
}

std::string sprite_atlas_of(Database& db, std::string_view texture_path) {
    std::vector<std::string> atlases;
    for (const AssetRecord& r : db.records()) if (is_sprite_atlas_path(r.path)) atlases.push_back(r.path);
    std::ranges::sort(atlases);
    for (const std::string& path : atlases) {
        std::string error;
        SpriteAtlasDocument doc;
        const std::string text = read_file_text(db, path, error);
        if (!error.empty() || !parse_sprite_atlas(text, doc, error)) continue;
        const bool in = std::ranges::any_of(doc.include, [&](const std::string& p) { return covered(texture_path, p); });
        const bool out_of = std::ranges::any_of(doc.exclude, [&](const std::string& p) { return covered(texture_path, p); });
        if (in && !out_of) return path;
    }
    return {};
}

std::map<std::string, std::string, std::less<>> sprite_atlas_members(Database& db) {
    std::vector<std::pair<std::string, SpriteAtlasDocument>> atlases;
    for (const AssetRecord& r : db.records()) {
        if (!is_sprite_atlas_path(r.path)) continue;
        std::string error;
        SpriteAtlasDocument doc;
        const std::string text = read_file_text(db, r.path, error);
        if (error.empty() && parse_sprite_atlas(text, doc, error)) atlases.emplace_back(r.path, std::move(doc));
    }
    std::ranges::sort(atlases, [](const auto& a, const auto& b) { return a.first < b.first; });
    std::map<std::string, std::string, std::less<>> out;
    for (const AssetRecord& r : db.records()) {
        if (r.kind != Kind::Texture || r.metadata.find("sprites") == nullptr) continue;
        for (const auto& [path, doc] : atlases) {
            const bool in = std::ranges::any_of(doc.include, [&](const std::string& p) { return covered(r.path, p); });
            const bool out_of = std::ranges::any_of(doc.exclude, [&](const std::string& p) { return covered(r.path, p); });
            if (in && !out_of) { out.emplace(r.path, path); break; }
        }
    }
    return out;
}

core::Sha256 sprite_atlas_key(Database& db, std::string_view atlas_path, const SpriteAtlasInput& input, std::string_view profile) {
    DerivationKey k;
    k.input("packer", "jage-sprite-atlas");
    k.input("version", static_cast<std::uint64_t>(kSpriteAtlasPackerVersion));
    k.input("encoder", static_cast<std::uint64_t>(kTextureEncoderVersion));
    std::string error;
    k.input("document", read_file_text(db, atlas_path, error));
    const SpriteAtlasFormat fmt = sprite_atlas_format(input, profile);
    if (rhi::format_is_compressed(fmt.format)) k.input("profile", std::string(profile));
    else k.input("scale_shift", static_cast<std::uint64_t>(input.doc.shift_for(profile)));
    k.input("layer_cap", static_cast<std::uint64_t>(sprite_atlas_layer_cap(profile)));
    k.input("format", static_cast<std::uint64_t>(fmt.format));
    k.input("srgb", static_cast<std::uint64_t>(fmt.srgb ? 1 : 0));
    if (rhi::format_is_astc(fmt.format)) {
        k.input("astc_encoder", "astcenc " + std::string(kAstcEncoderRelease) + " invariant");
        k.input("astc_version", static_cast<std::uint64_t>(kAstcEncoderVersion));
    }
    if (rhi::format_is_etc2(fmt.format)) k.input("etc2_version", static_cast<std::uint64_t>(kEtc2EncoderVersion));
    const auto manifest = db.manifest_snapshot();
    std::vector<std::uint64_t> textures;
    for (const SpriteAtlasMember& m : input.members) textures.push_back(m.texture.value);
    std::ranges::sort(textures);
    textures.erase(std::unique(textures.begin(), textures.end()), textures.end());
    for (const std::uint64_t id : textures) {
        const AssetId texture{id};
        const auto r = db.find(texture);
        if (r == nullptr) continue;
        k.input("member", r->content_hash);
        const ManifestEntry* e = manifest != nullptr ? manifest->find(texture) : nullptr;
        k.input("settings", core::json::write(e != nullptr ? e->settings : Value()));
        const Value* table = r->metadata.find("sprites");
        k.input("sprites", core::json::write(table != nullptr ? *table : Value()));
        k.input("importer", static_cast<std::uint64_t>(r->importer_version));
        k.input("key_version", static_cast<std::uint64_t>(r->key_version));
    }
    return db.derivations().relaxed_key(k.finish());
}

bool derive_sprite_atlas(Database& db, std::string_view atlas_path, std::string_view profile, SpriteAtlasBlob& out, std::string& error, std::string* warning, core::Sha256* key_out) {
    SpriteAtlasInput input;
    std::vector<Image> images;
    if (!collect_sprite_atlas(db, atlas_path, input, images, error)) return false;
    const SpriteAtlasFormat fmt = sprite_atlas_format(input, profile);
    if (warning != nullptr) *warning = fmt.warning;
    const core::Sha256 key = sprite_atlas_key(db, atlas_path, input, profile);
    if (key_out != nullptr) *key_out = key;
    std::vector<std::uint8_t> bytes;
    const auto produce = [&](std::vector<std::uint8_t>& produced) {
        if (!check_sprite_atlas_profiles(input, error)) { error = std::string(atlas_path) + ": " + error; return false; }
        SpriteAtlasBlob blob;
        if (!pack_sprite_atlas(input, profile, blob, error)) return false;
        produced = serialize_sprite_atlas(blob);
        return true;
    };
    if (!db.derivations().derive(key, produce, bytes)) { if (error.empty()) error = std::string(atlas_path) + ": the atlas derivation failed"; return false; }
    if (deserialize_sprite_atlas(bytes, out)) return true;
    bytes.clear();
    if (!produce(bytes) || !deserialize_sprite_atlas(bytes, out)) { if (error.empty()) error = std::string(atlas_path) + ": the atlas derivation is unreadable"; return false; }
    if (!db.derivations().read_only()) (void)db.derivations().write(key, bytes);
    return true;
}

}  // namespace jage::assets

JAGE_FP_STRICT_END
