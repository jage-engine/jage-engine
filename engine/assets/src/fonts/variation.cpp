// TrueType variable font tables (fvar, avar, HVAR, gvar) and Apple AAT tracking (trak), own code.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "font_internal.hpp"
#include "jage/core/bounds.hpp"

// No fused multiply-adds: every operation rounds on its own, matching truetype.cpp across platforms.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets::detail {
namespace {

constexpr std::uint16_t kMaxAxes = 256;
constexpr std::uint16_t kMaxAvarPairs = 4096;
constexpr std::uint16_t kMaxTrakSizes = 4096;
constexpr std::uint16_t kMaxTrakEntries = 256;
constexpr std::size_t kMaxGvarPoints = (std::size_t{1} << 20) + 4;
constexpr std::size_t kMaxPhantomWork = std::size_t{1} << 18;    // of kMaxGvarWork's units, for one advance without HVAR
constexpr std::size_t kMaxItemDeltaWork = std::size_t{1} << 16;  // region axes one ItemVariationStore row may visit

// Takes `amount` from `room`; false, with nothing left, when it holds less.
bool spend(std::size_t& room, std::size_t amount) noexcept {
    if (amount >= room) { room = 0; return false; }
    room -= amount;
    return true;
}

float f16_16(std::int32_t v) noexcept { return static_cast<float>(v) / 65536.0f; }
float f2_14(std::int16_t v) noexcept { return static_cast<float>(v) / 16384.0f; }
float zero_canonical(float v) noexcept { return v == 0.0f ? 0.0f : v; }

bool parse_fvar(const Reader& r, std::vector<VariationAxis>& axes) {
    if (r.n < 16 || r.u16(0) != 1) return false;
    const std::uint16_t axes_off = r.u16(4);
    const std::uint16_t axis_count = r.u16(8);
    const std::uint16_t axis_size = r.u16(10);
    if (axis_count == 0 || axis_count > kMaxAxes || axis_size < 20) return false;
    if (!r.has(axes_off, static_cast<std::size_t>(axis_count) * axis_size)) return false;
    axes.reserve(axis_count);
    for (std::uint16_t i = 0; i < axis_count; ++i) {
        const std::size_t at = axes_off + static_cast<std::size_t>(i) * axis_size;
        VariationAxis a;
        a.tag = r.u32(at);
        a.minimum = f16_16(r.s32(at + 4));
        a.default_value = f16_16(r.s32(at + 8));
        a.maximum = f16_16(r.s32(at + 12));
        if (!(a.minimum <= a.default_value && a.default_value <= a.maximum)) { axes.clear(); return false; }
        axes.push_back(a);
    }
    return true;
}

void parse_avar(const Reader& r, std::size_t axis_count, std::vector<std::vector<std::pair<float, float>>>& out) {
    if (r.n < 8 || r.u16(0) != 1 || r.u16(6) != axis_count) return;
    std::vector<std::vector<std::pair<float, float>>> maps(axis_count);
    std::size_t pos = 8;
    for (std::size_t a = 0; a < axis_count; ++a) {
        if (!r.has(pos, 2)) return;
        const std::uint16_t count = r.u16(pos);
        pos += 2;
        if (count > kMaxAvarPairs || !r.has(pos, static_cast<std::size_t>(count) * 4)) return;
        maps[a].reserve(count);
        for (std::uint16_t k = 0; k < count; ++k) {
            const float from = f2_14(r.s16(pos));
            const float to = f2_14(r.s16(pos + 2));
            pos += 4;
            maps[a].emplace_back(from, to);
        }
    }
    out = std::move(maps);
}

void parse_hvar(const Reader& r, std::uint32_t offset, std::uint32_t length, VariationTables& out) {
    if (r.n < 20 || r.u16(0) != 1) return;
    const std::uint32_t ivs = r.u32(4);
    const std::uint32_t adv = r.u32(8);
    const std::uint32_t lsb = r.u32(12);
    if (ivs == 0 || !r.has(ivs, 8)) return;
    if (adv != 0 && !r.has(adv, 4)) return;
    if (lsb != 0 && !r.has(lsb, 4)) return;
    out.hvar_offset = offset;
    out.hvar_length = length;
    out.hvar_ivs = ivs;
    out.hvar_adv_map = adv;
    out.hvar_lsb_map = lsb;
}

void parse_gvar(const Reader& r, std::uint32_t offset, std::uint32_t length, std::size_t fvar_axes, std::uint16_t font_glyphs, VariationTables& out) {
    if (r.n < 20 || r.u16(0) != 1) return;
    const std::uint16_t axes = r.u16(4);
    const std::uint16_t shared_count = r.u16(6);
    const std::uint32_t shared_off = r.u32(8);
    const std::uint16_t glyph_count = r.u16(12);
    const std::uint16_t flags = r.u16(14);
    const std::uint32_t data_off = r.u32(16);
    if (axes == 0 || axes != fvar_axes || glyph_count == 0 || glyph_count > font_glyphs) return;
    const std::size_t off_stride = (flags & 1u) != 0 ? 4u : 2u;
    if (!r.has(20, (static_cast<std::size_t>(glyph_count) + 1) * off_stride)) return;
    if (shared_count > 0 && !r.has(shared_off, static_cast<std::size_t>(shared_count) * axes * 2u)) return;
    if (data_off > r.n) return;
    out.gvar_offset = offset;
    out.gvar_length = length;
    out.gvar_axis_count = axes;
    out.gvar_shared_count = shared_count;
    out.gvar_glyph_count = glyph_count;
    out.gvar_flags = flags;
    out.gvar_shared_offset = shared_off;
    out.gvar_data_offset = data_off;
}

void parse_trak(const Reader& r, VariationTables& out) {
    if (r.n < 12 || r.u32(0) != 0x00010000u || r.u16(4) != 0) return;
    const std::uint16_t horiz_off = r.u16(6);
    if (horiz_off == 0 || !r.has(horiz_off, 8)) return;
    const std::uint16_t n_tracks = r.u16(horiz_off);
    const std::uint16_t n_sizes = r.u16(horiz_off + 2);
    const std::uint32_t size_off = r.u32(horiz_off + 4);
    if (n_tracks == 0 || n_tracks > kMaxTrakEntries || n_sizes == 0 || n_sizes > kMaxTrakSizes) return;
    if (!r.has(horiz_off + 8u, static_cast<std::size_t>(n_tracks) * 8u)) return;
    if (!r.has(size_off, static_cast<std::size_t>(n_sizes) * 4u)) return;
    std::uint16_t track0_off = 0;
    bool found = false;
    for (std::uint16_t i = 0; i < n_tracks; ++i) {
        const std::size_t e = horiz_off + 8u + static_cast<std::size_t>(i) * 8u;
        if (r.s32(e) == 0) { track0_off = r.u16(e + 6); found = true; break; }
    }
    if (!found || !r.has(track0_off, static_cast<std::size_t>(n_sizes) * 2u)) return;
    out.trak_sizes.reserve(n_sizes);
    out.trak_values.reserve(n_sizes);
    for (std::uint16_t i = 0; i < n_sizes; ++i) {
        out.trak_sizes.push_back(f16_16(r.s32(size_off + static_cast<std::size_t>(i) * 4u)));
        out.trak_values.push_back(static_cast<float>(r.s16(track0_off + static_cast<std::size_t>(i) * 2u)));
    }
}

bool map_delta_set_index(const Reader& map, std::uint16_t glyph, std::uint16_t& outer, std::uint16_t& inner) noexcept {
    if (map.n < 4) return false;
    const std::uint8_t fmt = map.u8(0);
    const std::uint8_t entry_fmt = map.u8(1);
    std::uint32_t count = 0;
    std::size_t start = 0;
    if (fmt == 0) { count = map.u16(2); start = 4; }
    else if (fmt == 1 && map.n >= 6) { count = map.u32(2); start = 6; }
    else return false;
    if (count == 0) { outer = 0; inner = 0; return true; }
    const std::uint32_t inner_bits = (entry_fmt & 0x0Fu) + 1u;
    const std::size_t entry_size = static_cast<std::size_t>((entry_fmt & 0x30u) >> 4) + 1u;
    const std::uint32_t idx = std::min<std::uint32_t>(glyph, count - 1u);
    const std::size_t at = start + static_cast<std::size_t>(idx) * entry_size;
    if (!map.has(at, entry_size)) return false;
    std::uint32_t val = 0;
    for (std::size_t b = 0; b < entry_size; ++b) val = (val << 8) | map.u8(at + b);
    const std::uint32_t mask = inner_bits < 32u ? ((std::uint32_t{1} << inner_bits) - 1u) : 0xFFFFFFFFu;
    outer = static_cast<std::uint16_t>(inner_bits < 32u ? (val >> inner_bits) : 0u);
    inner = static_cast<std::uint16_t>(val & mask);
    return true;
}

bool unpack_points(const Reader& r, std::size_t& pos, std::size_t max_points, bool& all_points, std::vector<std::uint32_t>& out) {
    out.clear();
    all_points = false;
    if (!r.has(pos, 1)) return false;
    const std::uint8_t b0 = r.u8(pos++);
    if (b0 == 0) { all_points = true; return true; }
    std::size_t count = 0;
    if ((b0 & 0x80u) == 0) count = b0;
    else {
        if (!r.has(pos, 1)) return false;
        count = (static_cast<std::size_t>(b0 & 0x7Fu) << 8) | r.u8(pos++);
    }
    if (count > max_points) return false;
    out.reserve(count);
    std::uint32_t cur = 0;
    while (out.size() < count) {
        if (!r.has(pos, 1)) return false;
        const std::uint8_t ctrl = r.u8(pos++);
        const std::size_t run = static_cast<std::size_t>(ctrl & 0x7Fu) + 1u;
        const bool words = (ctrl & 0x80u) != 0;
        for (std::size_t k = 0; k < run && out.size() < count; ++k) {
            if (words) {
                if (!r.has(pos, 2)) return false;
                cur += r.u16(pos);
                pos += 2;
            } else {
                if (!r.has(pos, 1)) return false;
                cur += r.u8(pos++);
            }
            out.push_back(cur);
        }
    }
    return true;
}

bool unpack_deltas(const Reader& r, std::size_t& pos, std::size_t count, std::vector<float>& out) {
    out.clear();
    out.reserve(count);
    while (out.size() < count) {
        if (!r.has(pos, 1)) return false;
        const std::uint8_t ctrl = r.u8(pos++);
        const std::size_t run = static_cast<std::size_t>(ctrl & 0x3Fu) + 1u;
        const bool zero = (ctrl & 0x80u) != 0;
        const bool words = (ctrl & 0x40u) != 0;
        for (std::size_t k = 0; k < run && out.size() < count; ++k) {
            if (zero) out.push_back(0.0f);
            else if (words) {
                if (!r.has(pos, 2)) return false;
                out.push_back(static_cast<float>(r.s16(pos)));
                pos += 2;
            } else {
                if (!r.has(pos, 1)) return false;
                out.push_back(static_cast<float>(r.s8(pos++)));
            }
        }
    }
    return out.size() == count;
}

float iup_coord(float ci, float c1, float d1, float c2, float d2) noexcept {
    const float lo = c1 <= c2 ? c1 : c2;
    const float hi = c1 <= c2 ? c2 : c1;
    const float d_lo = c1 <= c2 ? d1 : d2;
    const float d_hi = c1 <= c2 ? d2 : d1;
    if (lo == hi) return d_lo == d_hi ? d_lo : 0.0f;
    if (ci <= lo) return d_lo;
    if (ci >= hi) return d_hi;
    return d_lo + (d_hi - d_lo) * ((ci - lo) / (hi - lo));
}

void apply_iup(std::span<const std::uint16_t> contour_ends, std::span<const float> orig_x, std::span<const float> orig_y,
               std::span<const std::uint8_t> touched, std::vector<float>& dx, std::vector<float>& dy) {
    const std::size_t npts = orig_x.size();
    std::size_t start = 0;
    std::vector<std::size_t> refs;
    for (const std::uint16_t end_u16 : contour_ends) {
        const std::size_t end = end_u16;
        if (end < start || end >= npts) break;
        refs.clear();
        for (std::size_t i = start; i <= end; ++i) if (touched[i] != 0) refs.push_back(i);
        if (refs.size() == 1) {
            const std::size_t p = refs[0];
            for (std::size_t i = start; i <= end; ++i) {
                if (touched[i] == 0) { dx[i] = dx[p]; dy[i] = dy[p]; }
            }
        } else if (refs.size() >= 2) {
            for (std::size_t ti = 0; ti < refs.size(); ++ti) {
                const std::size_t p1 = refs[ti];
                const std::size_t p2 = refs[(ti + 1) % refs.size()];
                std::size_t i = p1 == end ? start : p1 + 1;
                while (i != p2) {
                    dx[i] = iup_coord(orig_x[i], orig_x[p1], dx[p1], orig_x[p2], dx[p2]);
                    dy[i] = iup_coord(orig_y[i], orig_y[p1], dy[p1], orig_y[p2], dy[p2]);
                    i = i == end ? start : i + 1;
                }
            }
        }
        start = end + 1;
    }
}

bool eval_gvar_deltas(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized,
                      std::size_t point_count, bool do_iup, std::span<const std::uint16_t> contour_ends,
                      std::span<const float> orig_x, std::span<const float> orig_y,
                      std::vector<float>& total_dx, std::vector<float>& total_dy, std::size_t& room) {
    if (!var.has_gvar() || glyph >= var.gvar_glyph_count || normalized.empty()) return false;
    const Reader gvar = file.slice(var.gvar_offset, var.gvar_length);
    if (gvar.empty()) return false;
    const bool long_off = (var.gvar_flags & 1u) != 0;
    std::uint32_t start = 0, end = 0;
    if (long_off) {
        start = gvar.u32(20u + static_cast<std::size_t>(glyph) * 4u);
        end = gvar.u32(20u + (static_cast<std::size_t>(glyph) + 1u) * 4u);
    } else {
        start = static_cast<std::uint32_t>(gvar.u16(20u + static_cast<std::size_t>(glyph) * 2u)) * 2u;
        end = static_cast<std::uint32_t>(gvar.u16(20u + (static_cast<std::size_t>(glyph) + 1u) * 2u)) * 2u;
    }
    if (end <= start) return false;
    const std::size_t gv_off = static_cast<std::size_t>(var.gvar_data_offset) + start;
    const std::size_t gv_len = end - start;
    if (!gvar.has(gv_off, gv_len) || gv_len < 4) return false;
    const Reader gv = gvar.slice(gv_off, gv_len);
    const std::uint16_t count_field = gv.u16(0);
    const std::uint16_t tuple_count = count_field & 0x0FFFu;
    const bool has_shared_points = (count_field & 0x8000u) != 0;
    const std::uint16_t data_offset = gv.u16(2);
    if (tuple_count == 0 || data_offset > gv.n) return false;

    const std::size_t total_points = point_count + 4u;
    if (total_points > kMaxGvarPoints || !spend(room, total_points)) return false;
    total_dx.assign(total_points, 0.0f);
    total_dy.assign(total_points, 0.0f);

    std::size_t dp = data_offset;
    bool shared_all = true;
    std::vector<std::uint32_t> shared_pts;
    if (has_shared_points && !unpack_points(gv, dp, kMaxGvarPoints, shared_all, shared_pts)) return false;
    if (!spend(room, shared_pts.size())) return false;

    const std::uint16_t axis_count = var.gvar_axis_count;
    std::vector<float> peak(axis_count), rstart(axis_count), rend(axis_count);
    std::vector<std::uint32_t> priv_pts;
    std::vector<float> dxs, dys, tup_dx, tup_dy;
    std::vector<std::uint8_t> touched;

    std::size_t hp = 4;
    bool applied = false;
    for (std::uint16_t ti = 0; ti < tuple_count; ++ti) {
        if (!gv.has(hp, 4)) break;
        if (!spend(room, axis_count)) return false;
        const std::uint16_t var_size = gv.u16(hp);
        const std::uint16_t flags = gv.u16(hp + 2);
        hp += 4;
        const bool embedded_peak = (flags & 0x8000u) != 0;
        const bool intermediate = (flags & 0x4000u) != 0;
        const bool private_pts = (flags & 0x2000u) != 0;
        const std::uint16_t shared_idx = flags & 0x0FFFu;
        if (embedded_peak) {
            if (!gv.has(hp, static_cast<std::size_t>(axis_count) * 2u)) break;
            for (std::uint16_t a = 0; a < axis_count; ++a) { peak[a] = f2_14(gv.s16(hp)); hp += 2; }
        } else {
            if (shared_idx >= var.gvar_shared_count) break;
            const std::size_t sp = static_cast<std::size_t>(var.gvar_shared_offset) + static_cast<std::size_t>(shared_idx) * axis_count * 2u;
            for (std::uint16_t a = 0; a < axis_count; ++a) peak[a] = f2_14(gvar.s16(sp + static_cast<std::size_t>(a) * 2u));
        }
        if (intermediate) {
            if (!gv.has(hp, static_cast<std::size_t>(axis_count) * 4u)) break;
            for (std::uint16_t a = 0; a < axis_count; ++a) { rstart[a] = f2_14(gv.s16(hp)); hp += 2; }
            for (std::uint16_t a = 0; a < axis_count; ++a) { rend[a] = f2_14(gv.s16(hp)); hp += 2; }
        }
        if (!gv.has(dp, var_size)) break;
        const Reader td = gv.slice(dp, var_size);
        dp += var_size;

        float scalar = 1.0f;
        for (std::uint16_t a = 0; a < axis_count; ++a) {
            const float p = peak[a];
            if (p == 0.0f) continue;
            const float c = a < normalized.size() ? normalized[a] : 0.0f;
            if (c == p) continue;
            if (intermediate) {
                const float s = rstart[a], e = rend[a];
                if (s > p || p > e || (s < 0.0f && e > 0.0f)) continue;
                if (c <= s || c >= e) { scalar = 0.0f; break; }
                scalar *= c < p ? (c - s) / (p - s) : (e - c) / (e - p);
            } else {
                if (p > 0.0f) {
                    if (c <= 0.0f || c > p) { scalar = 0.0f; break; }
                    scalar *= c / p;
                } else {
                    if (c >= 0.0f || c < p) { scalar = 0.0f; break; }
                    scalar *= c / p;
                }
            }
        }
        if (scalar == 0.0f) continue;

        std::size_t tpos = 0;
        bool all_pts = shared_all;
        const std::vector<std::uint32_t>* pts = &shared_pts;
        if (private_pts) {
            const bool read = unpack_points(td, tpos, kMaxGvarPoints, all_pts, priv_pts);
            if (!spend(room, priv_pts.size())) return false;
            if (!read) continue;
            pts = &priv_pts;
        }
        const std::size_t n_deltas = all_pts ? total_points : pts->size();
        if (!spend(room, 2 * n_deltas + (do_iup && !all_pts ? 2 * total_points : 0))) return false;
        if (!unpack_deltas(td, tpos, n_deltas, dxs) || !unpack_deltas(td, tpos, n_deltas, dys)) continue;

        applied = true;
        if (all_pts) {
            for (std::size_t i = 0; i < total_points; ++i) {
                total_dx[i] += dxs[i] * scalar;
                total_dy[i] += dys[i] * scalar;
            }
        } else if (do_iup) {
            tup_dx.assign(total_points, 0.0f);
            tup_dy.assign(total_points, 0.0f);
            touched.assign(point_count, 0);
            for (std::size_t k = 0; k < pts->size(); ++k) {
                const std::uint32_t idx = (*pts)[k];
                if (idx < total_points) {
                    tup_dx[idx] = dxs[k];
                    tup_dy[idx] = dys[k];
                    if (idx < point_count) touched[idx] = 1;
                }
            }
            apply_iup(contour_ends, orig_x, orig_y, touched, tup_dx, tup_dy);
            for (std::size_t i = 0; i < total_points; ++i) {
                total_dx[i] += tup_dx[i] * scalar;
                total_dy[i] += tup_dy[i] * scalar;
            }
        } else {
            for (std::size_t k = 0; k < pts->size(); ++k) {
                const std::uint32_t idx = (*pts)[k];
                if (idx < total_points) {
                    total_dx[idx] += dxs[k] * scalar;
                    total_dy[idx] += dys[k] * scalar;
                }
            }
        }
    }
    return applied;
}

}  // namespace

std::shared_ptr<const VariationTables> parse_variation(const Reader& file, const std::uint32_t (&offsets)[5], const std::uint32_t (&lengths)[5], std::uint16_t glyph_count) {
    // Table order: 0 fvar, 1 avar, 2 HVAR, 3 gvar, 4 trak
    auto out = std::make_shared<VariationTables>();
    if (lengths[0] > 0 && file.has(offsets[0], lengths[0])) {
        if (parse_fvar(file.slice(offsets[0], lengths[0]), out->axes)) {
            if (lengths[1] > 0 && file.has(offsets[1], lengths[1])) parse_avar(file.slice(offsets[1], lengths[1]), out->axes.size(), out->avar_maps);
            if (lengths[2] > 0 && file.has(offsets[2], lengths[2])) parse_hvar(file.slice(offsets[2], lengths[2]), offsets[2], lengths[2], *out);
            if (lengths[3] > 0 && file.has(offsets[3], lengths[3])) parse_gvar(file.slice(offsets[3], lengths[3]), offsets[3], lengths[3], out->axes.size(), glyph_count, *out);
        }
    }
    if (lengths[4] > 0 && file.has(offsets[4], lengths[4])) parse_trak(file.slice(offsets[4], lengths[4]), *out);
    if (out->axes.empty() && !out->has_trak()) return nullptr;
    return out;
}

void normalize_variation(const VariationTables& var, std::span<const VariationCoord> coords, std::vector<VariationCoord>& canonical_out, std::vector<float>& normalized_out, std::uint64_t& key_out) {
    canonical_out.clear();
    normalized_out.clear();
    key_out = 0;
    if (var.axes.empty()) return;
    std::vector<float> norm(var.axes.size(), 0.0f);
    bool any_non_zero = false;
    for (std::size_t i = 0; i < var.axes.size(); ++i) {
        const VariationAxis& a = var.axes[i];
        float v = a.default_value;
        for (const VariationCoord& c : coords) if (c.tag == a.tag && std::isfinite(c.value)) v = c.value;
        v = std::clamp(v, a.minimum, a.maximum);
        float n = 0.0f;
        if (v < a.default_value && a.default_value > a.minimum) n = (v - a.default_value) / (a.default_value - a.minimum);
        else if (v > a.default_value && a.maximum > a.default_value) n = (v - a.default_value) / (a.maximum - a.default_value);
        n = std::clamp(n, -1.0f, 1.0f);
        if (i < var.avar_maps.size() && var.avar_maps[i].size() >= 2) {
            const auto& pairs = var.avar_maps[i];
            if (n <= pairs.front().first) n = pairs.front().second;
            else if (n >= pairs.back().first) n = pairs.back().second;
            else {
                for (std::size_t k = 0; k + 1 < pairs.size(); ++k) {
                    const float x0 = pairs[k].first, y0 = pairs[k].second;
                    const float x1 = pairs[k + 1].first, y1 = pairs[k + 1].second;
                    if (n <= x1) {
                        n = x1 > x0 ? y0 + (y1 - y0) * ((n - x0) / (x1 - x0)) : y0;
                        break;
                    }
                }
            }
            n = std::clamp(n, -1.0f, 1.0f);
        }
        n = zero_canonical(n);
        norm[i] = n;
        if (n != 0.0f) {
            any_non_zero = true;
            canonical_out.push_back(VariationCoord{a.tag, zero_canonical(v)});
        }
    }
    if (!any_non_zero) return;
    normalized_out = std::move(norm);
    std::uint64_t h = 14695981039346656037ull;
    auto mix = [&](std::uint32_t w) {
        for (int s = 0; s < 32; s += 8) { h ^= (w >> s) & 0xFFu; h *= 1099511628211ull; }
    };
    for (std::size_t i = 0; i < var.axes.size(); ++i) {
        if (normalized_out[i] == 0.0f) continue;
        mix(var.axes[i].tag);
        mix(std::bit_cast<std::uint32_t>(normalized_out[i]));
    }
    key_out = h == 0 ? 1 : h;
}

float eval_item_variation_store(const Reader& ivs, std::uint16_t outer, std::uint16_t inner, std::span<const float> normalized, std::size_t& room) noexcept {
    if (ivs.n < 8 || ivs.u16(0) != 1 || normalized.empty()) return 0.0f;
    const std::uint32_t reg_off = ivs.u32(2);
    const std::uint16_t data_count = ivs.u16(6);
    if (outer >= data_count || !ivs.has(8u + static_cast<std::size_t>(outer) * 4u, 4u)) return 0.0f;
    const std::uint32_t data_off = ivs.u32(8u + static_cast<std::size_t>(outer) * 4u);
    if (data_off == 0 || !ivs.has(data_off, 6u) || !ivs.has(reg_off, 4u)) return 0.0f;

    const std::uint16_t item_count = ivs.u16(data_off);
    const std::uint16_t word_delta_field = ivs.u16(data_off + 2u);
    const std::uint16_t reg_idx_count = ivs.u16(data_off + 4u);
    const bool long_words = (word_delta_field & 0x8000u) != 0;
    const std::uint16_t word_count = word_delta_field & 0x7FFFu;
    if (inner >= item_count || word_count > reg_idx_count) return 0.0f;

    const std::size_t reg_idx_off = static_cast<std::size_t>(data_off) + 6u;
    const std::size_t row_bytes = long_words
        ? static_cast<std::size_t>(word_count) * 4u + static_cast<std::size_t>(reg_idx_count - word_count) * 2u
        : static_cast<std::size_t>(word_count) * 2u + static_cast<std::size_t>(reg_idx_count - word_count);
    const std::size_t delta_sets_off = reg_idx_off + static_cast<std::size_t>(reg_idx_count) * 2u;
    const std::size_t row_off = delta_sets_off + static_cast<std::size_t>(inner) * row_bytes;
    if (!ivs.has(row_off, row_bytes)) return 0.0f;

    const std::uint16_t axis_count = ivs.u16(reg_off);
    const std::uint16_t reg_count = ivs.u16(reg_off + 2u);
    if (static_cast<std::size_t>(reg_idx_count) * axis_count > kMaxItemDeltaWork) return 0.0f;
    if (axis_count == 0 || !core::in_bounds(ivs.n, std::size_t{reg_off} + 4u, std::size_t{reg_count}, std::size_t{axis_count} * 6u)) return 0.0f;
    if (!spend(room, static_cast<std::size_t>(reg_idx_count) * axis_count)) return 0.0f;

    float total = 0.0f;
    std::size_t cur = row_off;
    for (std::uint16_t k = 0; k < reg_idx_count; ++k) {
        float delta = 0.0f;
        if (long_words) {
            if (k < word_count) { delta = static_cast<float>(ivs.s32(cur)); cur += 4; }
            else { delta = static_cast<float>(ivs.s16(cur)); cur += 2; }
        } else {
            if (k < word_count) { delta = static_cast<float>(ivs.s16(cur)); cur += 2; }
            else { delta = static_cast<float>(ivs.s8(cur)); cur += 1; }
        }
        const std::uint16_t ridx = ivs.u16(reg_idx_off + static_cast<std::size_t>(k) * 2u);
        if (ridx >= reg_count || delta == 0.0f) continue;
        float scalar = 1.0f;
        const std::size_t rbase = static_cast<std::size_t>(reg_off) + 4u + static_cast<std::size_t>(ridx) * axis_count * 6u;
        for (std::uint16_t a = 0; a < axis_count; ++a) {
            const float start = f2_14(ivs.s16(rbase + static_cast<std::size_t>(a) * 6u));
            const float peak = f2_14(ivs.s16(rbase + static_cast<std::size_t>(a) * 6u + 2u));
            const float end = f2_14(ivs.s16(rbase + static_cast<std::size_t>(a) * 6u + 4u));
            const float c = a < normalized.size() ? normalized[a] : 0.0f;
            if (peak == 0.0f || c == peak) continue;
            if (start > peak || peak > end || (start < 0.0f && end > 0.0f)) continue;
            if (c <= start || c >= end) { scalar = 0.0f; break; }
            scalar *= c < peak ? (c - start) / (peak - start) : (end - c) / (end - peak);
        }
        total += delta * scalar;
    }
    return total;
}

bool hvar_advance_delta(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, float& delta, std::size_t& room) noexcept {
    delta = 0.0f;
    if (!var.has_hvar() || normalized.empty()) return false;
    const Reader hvar = file.slice(var.hvar_offset, var.hvar_length);
    if (hvar.empty()) return false;
    std::uint16_t outer = 0, inner = glyph;
    if (var.hvar_adv_map != 0 && !map_delta_set_index(hvar.sub(var.hvar_adv_map), glyph, outer, inner)) return false;
    delta = eval_item_variation_store(hvar.sub(var.hvar_ivs), outer, inner, normalized, room);
    return true;
}

bool hvar_lsb_delta(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, float& delta, std::size_t& room) noexcept {
    delta = 0.0f;
    if (!var.has_hvar() || var.hvar_lsb_map == 0 || normalized.empty()) return false;
    const Reader hvar = file.slice(var.hvar_offset, var.hvar_length);
    std::uint16_t outer = 0, inner = 0;
    if (hvar.empty() || !map_delta_set_index(hvar.sub(var.hvar_lsb_map), glyph, outer, inner)) return false;
    delta = eval_item_variation_store(hvar.sub(var.hvar_ivs), outer, inner, normalized, room);
    return true;
}

bool gvar_apply_simple(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, std::span<const std::uint16_t> contour_ends, std::vector<float>& xs, std::vector<float>& ys, float& pp0_dx, std::size_t& room) {
    const std::size_t npts = xs.size();
    pp0_dx = 0.0f;
    std::vector<float> total_dx, total_dy;
    if (!eval_gvar_deltas(file, var, glyph, normalized, npts, true, contour_ends, xs, ys, total_dx, total_dy, room)) return room > 0;
    pp0_dx = std::round(total_dx[npts]);
    for (std::size_t i = 0; i < npts; ++i) {
        xs[i] += std::round(total_dx[i]);
        ys[i] += std::round(total_dy[i]);
    }
    return true;
}

bool gvar_apply_composite(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, std::size_t component_count, std::vector<float>& comp_dx, std::vector<float>& comp_dy, float& pp0_dx, std::size_t& room) {
    comp_dx.assign(component_count, 0.0f);
    comp_dy.assign(component_count, 0.0f);
    pp0_dx = 0.0f;
    std::vector<float> total_dx, total_dy;
    if (!eval_gvar_deltas(file, var, glyph, normalized, component_count, false, {}, {}, {}, total_dx, total_dy, room)) return room > 0;
    pp0_dx = std::round(total_dx[component_count]);
    for (std::size_t i = 0; i < component_count; ++i) {
        comp_dx[i] = std::round(total_dx[i]);
        comp_dy[i] = std::round(total_dy[i]);
    }
    return true;
}

bool gvar_phantom_deltas(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::uint32_t glyph_points, std::span<const float> normalized, float& advance_delta, float& lsb_delta, std::size_t& room) noexcept {
    advance_delta = 0.0f;
    lsb_delta = 0.0f;
    std::vector<float> total_dx, total_dy;
    const std::size_t share = std::min(room, kMaxPhantomWork);
    std::size_t left = share;
    const bool read = eval_gvar_deltas(file, var, glyph, normalized, glyph_points, false, {}, {}, {}, total_dx, total_dy, left);
    room -= share - left;
    if (!read) return false;
    const float pp0 = total_dx[glyph_points];
    const float pp1 = total_dx[glyph_points + 1u];
    advance_delta = pp1 - pp0;
    lsb_delta = -pp0;
    return true;
}

float trak_value(const VariationTables& var, float point_size) noexcept {
    if (!var.has_trak() || !std::isfinite(point_size)) return 0.0f;
    const auto& sizes = var.trak_sizes;
    const auto& vals = var.trak_values;
    if (point_size <= sizes.front()) return vals.front();
    if (point_size >= sizes.back()) return vals.back();
    for (std::size_t i = 0; i + 1 < sizes.size(); ++i) {
        if (point_size <= sizes[i + 1]) {
            const float span = sizes[i + 1] - sizes[i];
            return span > 0.0f ? vals[i] + (vals[i + 1] - vals[i]) * ((point_size - sizes[i]) / span) : vals[i];
        }
    }
    return vals.back();
}

}  // namespace jage::assets::detail
