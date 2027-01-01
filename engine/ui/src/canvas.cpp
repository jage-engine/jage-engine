#include "jage/core/saturate.hpp"
#include "jage/ui/canvas.hpp"

#include <algorithm>
#include <cmath>

namespace jage::ui {
namespace {
CanvasVertex v(float x, float y, float u, float w, std::uint32_t color, DrawMode mode, float p0 = 0, float p1 = 0, float p2 = 0, float p3 = 0) { return CanvasVertex{x, y, u, w, color, p0, p1, p2, p3, static_cast<std::uint32_t>(mode), 0, 0, 0, 0, 0, 0, 0, 0}; }
bool same_clips(const DrawBatch& b, const Scissor& s, std::uint32_t count, const RoundedClip rounded[2]) noexcept {
    if (!(b.scissor == s) || b.rounded_clip_count != count) return false;
    for (std::uint32_t i = 0; i < count; ++i) if (!(b.rounded_clips[i] == rounded[i])) return false;
    return true;
}
// an image quad's corners cut to the rounded box: each vertex's offset from the box's centre and the box's resolved radii
void cut_to_rounded_box(CanvasVertex q[4], const Rect& box, const float radii[4]) {
    if (radii == nullptr || box.width <= 0 || box.height <= 0) return;
    float cr[4];
    resolve_corner_radii(radii, box.width, box.height, cr);
    if (std::max({cr[0], cr[1], cr[2], cr[3]}) <= 0) return;
    const float hw = box.width * 0.5f, hh = box.height * 0.5f, cx = box.x + hw, cy = box.y + hh;
    for (int i = 0; i < 4; ++i) {
        q[i].p0 = q[i].x - cx; q[i].p1 = q[i].y - cy; q[i].p2 = hw; q[i].p3 = hh;
        q[i].r0 = cr[0]; q[i].r1 = cr[1]; q[i].r2 = cr[2]; q[i].r3 = cr[3];
    }
}
// opposite insets wider than the texture's `extent` shrink by one factor to share it, so the middle's coordinates never invert
void fit_insets(float& a, float& b, float extent) {
    a = std::max(0.0f, a); b = std::max(0.0f, b);
    if (a + b > extent && a + b > 0) { const float f = extent / (a + b); a *= f; b *= f; }
}

std::uint64_t hash_gradient_ramp(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const char ch : std::string_view("jage-ui-gradient-ramp-v1")) {
        h ^= static_cast<std::uint8_t>(ch);
        h *= 1099511628211ULL;
    }
    for (const std::uint8_t b : bytes) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    h |= std::uint64_t{1} << 63;
    return h == 0 ? (std::uint64_t{1} << 63) : h;
}

void build_gradient_ramp(const std::vector<std::pair<float, Color>>& stops, std::array<std::uint8_t, 256 * 4>& out) {
    const auto to_byte = [](float v) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    for (std::size_t i = 0; i < 256; ++i) {
        const float t = static_cast<float>(i) / 255.0f;
        Color col = stops.front().second;
        if (t <= stops.front().first) {
            col = stops.front().second;
        } else if (t >= stops.back().first) {
            col = stops.back().second;
        } else {
            for (std::size_t k = 1; k < stops.size(); ++k) {
                if (t <= stops[k].first) {
                    const float span = stops[k].first - stops[k - 1].first;
                    const float u = span > 1e-6f ? (t - stops[k - 1].first) / span : 1.0f;
                    const Color& a = stops[k - 1].second;
                    const Color& b = stops[k].second;
                    const float pa_r = a.r * a.a, pa_g = a.g * a.a, pa_b = a.b * a.a;
                    const float pb_r = b.r * b.a, pb_g = b.g * b.a, pb_b = b.b * b.a;
                    const float ma = a.a + (b.a - a.a) * u;
                    const float mr = pa_r + (pb_r - pa_r) * u;
                    const float mg = pa_g + (pb_g - pa_g) * u;
                    const float mb = pa_b + (pb_b - pa_b) * u;
                    if (ma > 1e-5f) col = Color{mr / ma, mg / ma, mb / ma, ma};
                    else col = Color{0, 0, 0, 0};
                    break;
                }
            }
        }
        out[i * 4 + 0] = to_byte(col.r);
        out[i * 4 + 1] = to_byte(col.g);
        out[i * 4 + 2] = to_byte(col.b);
        out[i * 4 + 3] = to_byte(col.a);
    }
}
}  // namespace

void DrawList::clear() { vertices_.clear(); indices_.clear(); batches_.clear(); gradient_ramps_.clear(); clips_.clear(); opacity_.clear(); transforms_.clear(); vector_stats_ = {}; text_waiting_ = false; }

void DrawList::push_transform(float degrees, float sx, float sy, float cx, float cy) {
    const float r = degrees * 0.017453292f, cs = std::cos(r), sn = std::sin(r);
    // about (cx, cy): translate to the origin, scale, rotate, translate back; y points down, so a positive angle turns clockwise on screen
    const float a = cs * sx, b = sn * sx, c = -sn * sy, d = cs * sy;
    Affine m{a, b, c, d, cx - a * cx - c * cy, cy - b * cx - d * cy};
    if (!transforms_.empty()) {
        const Affine& p = transforms_.back();
        m = Affine{p.a * m.a + p.c * m.b, p.b * m.a + p.d * m.b, p.a * m.c + p.c * m.d, p.b * m.c + p.d * m.d, p.a * m.tx + p.c * m.ty + p.tx, p.b * m.tx + p.d * m.ty + p.ty};
    }
    transforms_.push_back(m);
}
void DrawList::pop_transform() { if (!transforms_.empty()) transforms_.pop_back(); }
void DrawList::place(CanvasVertex& v) const noexcept {
    if (transforms_.empty()) return;
    const Affine& m = transforms_.back();
    const float x = v.x, y = v.y;
    v.x = m.a * x + m.c * y + m.tx;
    v.y = m.b * x + m.d * y + m.ty;
    // a scaled glyph's distance field and its edge offset span more pixels: the edge stays as sharp and as far out
    if (v.mode == static_cast<std::uint32_t>(DrawMode::Text)) {
        const float k = std::sqrt(std::fabs(m.a * m.d - m.b * m.c));
        v.p0 *= k; v.p1 *= k; v.p3 *= k;
    }
}

void DrawList::push_clip(const Rect& r) {
    const float zero[4] = {0, 0, 0, 0};
    push_clip(r, zero, zero);
}

void DrawList::push_clip(const Rect& r, const float rx[4], const float ry[4], ClipLimit* limit) {
    if (limit != nullptr) *limit = ClipLimit::None;
    ClipState st;
    if (!clips_.empty()) {
        st.rounded_count = clips_.back().rounded_count;
        st.rounded[0] = clips_.back().rounded[0];
        st.rounded[1] = clips_.back().rounded[1];
    }
    float x0 = r.x, y0 = r.y, x1 = r.x + r.width, y1 = r.y + r.height;
    bool has_round = false;
    if (rx != nullptr && ry != nullptr && r.width > 0 && r.height > 0)
        for (int i = 0; i < 4; ++i) if (rx[i] > 0 && ry[i] > 0) has_round = true;
    RoundedClip rc;
    if (has_round) {
        rc.hw = r.width * 0.5f; rc.hh = r.height * 0.5f;
        rc.cx = r.x + rc.hw; rc.cy = r.y + rc.hh;
        for (int i = 0; i < 4; ++i) { rc.rx[i] = std::max(0.0f, rx[i]); rc.ry[i] = std::max(0.0f, ry[i]); }
    }
    if (!transforms_.empty()) {
        // the transformed rect's bounds: exact under scale, the enclosing box under rotation
        const Affine& m = transforms_.back();
        const float xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1};
        x0 = y0 = 3.4e38f;
        x1 = y1 = -3.4e38f;
        for (int i = 0; i < 4; ++i) {
            const float tx = m.a * xs[i] + m.c * ys[i] + m.tx, ty = m.b * xs[i] + m.d * ys[i] + m.ty;
            x0 = std::min(x0, tx); y0 = std::min(y0, ty); x1 = std::max(x1, tx); y1 = std::max(y1, ty);
        }
        if (has_round) {
            if (std::fabs(m.b) < 1e-5f && std::fabs(m.c) < 1e-5f) {
                const float sx = std::fabs(m.a), sy = std::fabs(m.d);
                rc.cx = m.a * rc.cx + m.tx; rc.cy = m.d * rc.cy + m.ty;
                rc.hw *= sx; rc.hh *= sy;
                for (int i = 0; i < 4; ++i) { rc.rx[i] *= sx; rc.ry[i] *= sy; }
            } else {
                has_round = false;
                if (limit != nullptr) *limit = ClipLimit::Rotated;
            }
        }
    }
    if (has_round) {
        if (st.rounded_count < 2) st.rounded[st.rounded_count++] = rc;
        else {
            st.rounded[0] = st.rounded[1]; st.rounded[1] = rc;
            if (limit != nullptr) *limit = ClipLimit::Depth;
        }
    }
    if (!clips_.empty()) {
        const Scissor& c = clips_.back().scissor;
        x0 = std::max(x0, static_cast<float>(c.x)); y0 = std::max(y0, static_cast<float>(c.y));
        x1 = std::min(x1, static_cast<float>(c.x) + static_cast<float>(c.width)); y1 = std::min(y1, static_cast<float>(c.y) + static_cast<float>(c.height));
    }
    st.scissor.x = jage::core::saturate_cast<std::int32_t>(std::floor(x0)); st.scissor.y = jage::core::saturate_cast<std::int32_t>(std::floor(y0));
    st.scissor.width = static_cast<std::uint32_t>(std::max(0.0f, std::ceil(x1) - std::floor(x0))); st.scissor.height = static_cast<std::uint32_t>(std::max(0.0f, std::ceil(y1) - std::floor(y0)));
    clips_.push_back(st);
}
void DrawList::pop_clip() { if (!clips_.empty()) clips_.pop_back(); }
void DrawList::push_opacity(float o) { opacity_.push_back(opacity() * o); }
void DrawList::pop_opacity() { if (!opacity_.empty()) opacity_.pop_back(); }

std::uint32_t DrawList::premultiply(const Color& c) const noexcept { Color o = c; o.a *= opacity(); return o.packed(); }

bool DrawList::clips_out(float x0, float y0, float x1, float y1) const noexcept {
    if (clips_.empty() || !transforms_.empty()) return false;
    const Scissor& c = clips_.back().scissor;
    const float left = static_cast<float>(c.x), top = static_cast<float>(c.y);
    return x1 <= left || y1 <= top || x0 >= left + static_cast<float>(c.width) || y0 >= top + static_cast<float>(c.height);
}

DrawBatch& DrawList::batch_for(std::uint64_t texture) JAGE_LIFETIMEBOUND {
    const Scissor s = clips_.empty() ? Scissor{} : clips_.back().scissor;
    const std::uint32_t rcount = clips_.empty() ? 0u : clips_.back().rounded_count;
    const RoundedClip none[2] = {};
    const RoundedClip* rclips = clips_.empty() ? none : clips_.back().rounded;
    if (!batches_.empty() && batches_.back().index_count != 0 && same_clips(batches_.back(), s, rcount, rclips)) {
        DrawBatch& last = batches_.back();
        if (texture == 0) last.untextured = true;
        else if (last.texture == 0) last.texture = texture;
        if (texture == 0 || last.texture == texture) return last;
    }
    if (!batches_.empty() && batches_.back().index_count == 0) {
        batches_.back().texture = texture; batches_.back().scissor = s;
        batches_.back().untextured = texture == 0;
        batches_.back().rounded_clip_count = rcount;
        batches_.back().rounded_clips[0] = rclips[0]; batches_.back().rounded_clips[1] = rclips[1];
        return batches_.back();
    }
    DrawBatch b;
    b.texture = texture;
    b.untextured = texture == 0;
    b.scissor = s;
    b.rounded_clip_count = rcount;
    b.rounded_clips[0] = rclips[0];
    b.rounded_clips[1] = rclips[1];
    b.first_index = static_cast<std::uint32_t>(indices_.size());
    batches_.push_back(b);
    return batches_.back();
}

void DrawList::quad(const CanvasVertex& a, const CanvasVertex& b, const CanvasVertex& c, const CanvasVertex& d, std::uint64_t texture, bool split_bd) {
    if (!clips_.empty() && (clips_.back().scissor.width == 0 || clips_.back().scissor.height == 0)) return;
    DrawBatch& batch = batch_for(texture);
    const std::uint32_t base = static_cast<std::uint32_t>(vertices_.size());
    vertices_.push_back(a); vertices_.push_back(b); vertices_.push_back(c); vertices_.push_back(d);
    for (std::size_t i = vertices_.size() - 4; i < vertices_.size(); ++i) place(vertices_[i]);
    const std::uint32_t ac[6] = {base, base + 1, base + 2, base, base + 2, base + 3}, bd[6] = {base, base + 1, base + 3, base + 1, base + 2, base + 3};
    indices_.insert(indices_.end(), split_bd ? bd : ac, (split_bd ? bd : ac) + 6);
    batch.index_count += 6;
}


void DrawList::box_shadow(const Rect& r, const BoxShadow& shadow, const Color& fallback_color, const float radii[4]) {
    const Color col = shadow.has_color ? shadow.color : fallback_color;
    if (col.a <= 0.0f || r.width <= 0.0f || r.height <= 0.0f) return;
    const float hw = r.width * 0.5f, hh = r.height * 0.5f;
    const float cx = r.x + hw, cy = r.y + hh;
    float cr[4];
    resolve_corner_radii(radii, r.width, r.height, cr);
    const float sigma = std::max(0.0f, shadow.blur) * 0.5f;
    float qx0 = r.x, qy0 = r.y, qx1 = r.x + r.width, qy1 = r.y + r.height;
    if (!shadow.inset) {
        const float sh_hw = std::max(0.0f, hw + shadow.spread);
        const float sh_hh = std::max(0.0f, hh + shadow.spread);
        if (sh_hw <= 0.0f || sh_hh <= 0.0f) return;
        const float pad = std::ceil(3.0f * sigma + 1.5f);
        qx0 = cx + shadow.offset_x - sh_hw - pad;
        qy0 = cy + shadow.offset_y - sh_hh - pad;
        qx1 = cx + shadow.offset_x + sh_hw + pad;
        qy1 = cy + shadow.offset_y + sh_hh + pad;
    }
    if (clips_out(qx0, qy0, qx1, qy1)) return;
    const std::uint32_t c = premultiply(col);
    const float encoded_sigma = shadow.inset ? -(sigma + 1.0f) : sigma;
    auto make = [&](float x, float y) {
        CanvasVertex out = v(x, y, x - cx, y - cy, c, DrawMode::BoxShadow, hw, hh, 0, encoded_sigma);
        out.s0 = shadow.offset_x; out.s1 = shadow.offset_y; out.s2 = shadow.spread;
        out.r0 = cr[0]; out.r1 = cr[1]; out.r2 = cr[2]; out.r3 = cr[3];
        return out;
    };
    quad(make(qx0, qy0), make(qx1, qy0), make(qx1, qy1), make(qx0, qy1), 0);
}

void DrawList::gradient(const Rect& r, const BackgroundGradient& grad, const float radii[4]) {
    if (!grad.valid() || r.width <= 0.0f || r.height <= 0.0f || clips_out(r)) return;
    const float hw = r.width * 0.5f, hh = r.height * 0.5f;
    float cr[4];
    resolve_corner_radii(radii, r.width, r.height, cr);
    float s0 = 0, s1 = 0, s2 = 0, s3 = 0, line_len = 1.0f, radial_start = 0.0f;
    const DrawMode mode = grad.kind == GradientKind::Linear ? DrawMode::LinearGradient : DrawMode::RadialGradient;
    if (grad.kind == GradientKind::Linear) {
        float dx = 0.0f, dy = 1.0f;
        if (grad.to_x != 0 && grad.to_y != 0) {
            const float vx = static_cast<float>(grad.to_x) * hh;
            const float vy = static_cast<float>(grad.to_y) * hw;
            const float inv = 1.0f / std::max(1e-6f, std::hypot(vx, vy));
            dx = vx * inv;
            dy = vy * inv;
        } else {
            const float rad = grad.angle_deg * 0.017453292519943295f;
            dx = std::sin(rad);
            dy = -std::cos(rad);
        }
        const float half_len = std::fabs(dx) * hw + std::fabs(dy) * hh;
        line_len = std::max(1e-4f, 2.0f * half_len);
        s0 = dx / line_len;
        s1 = dy / line_len;
        s2 = 0.5f;
        s3 = 0.0f;
    } else {
        const float px = grad.center_x.resolve(r.width, hw);
        const float py = grad.center_y.resolve(r.height, hh);
        const float dl = std::fabs(px), dr = std::fabs(r.width - px);
        const float dt = std::fabs(py), db = std::fabs(r.height - py);
        const bool circle = grad.radial_shape == RadialShape::Circle;
        float rx = 1.0f, ry = 1.0f;
        switch (grad.radial_extent) {
            case RadialExtent::ClosestSide:
                rx = std::min(dl, dr); ry = std::min(dt, db);
                if (circle) rx = ry = std::min(rx, ry);
                break;
            case RadialExtent::FarthestSide:
                rx = std::max(dl, dr); ry = std::max(dt, db);
                if (circle) rx = ry = std::max(rx, ry);
                break;
            case RadialExtent::ClosestCorner: {
                const float ex = std::min(dl, dr), ey = std::min(dt, db);
                if (circle) rx = ry = std::hypot(ex, ey);
                else { rx = ex * 1.41421356f; ry = ey * 1.41421356f; }
                break;
            }
            case RadialExtent::FarthestCorner: {
                const float ex = std::max(dl, dr), ey = std::max(dt, db);
                if (circle) rx = ry = std::hypot(ex, ey);
                else { rx = ex * 1.41421356f; ry = ey * 1.41421356f; }
                break;
            }
        }
        line_len = std::max(1e-4f, rx);  // CSS measures a radial stop to the right of the centre
        s0 = px - hw;
        s1 = py - hh;
        s2 = rx > 1e-4f ? 1.0f / rx : 0.0f;
        s3 = ry > 1e-4f ? 1.0f / ry : 0.0f;
    }

    std::vector<std::pair<float, Color>> resolved;
    resolved.reserve(grad.stops.size());
    std::vector<bool> has_pos(grad.stops.size(), false);
    for (std::size_t i = 0; i < grad.stops.size(); ++i) {
        const GradientStop& st = grad.stops[i];
        float p = -1.0f;
        if (st.has_position) {
            p = st.is_px ? (st.position / line_len) : st.position;
            has_pos[i] = true;
        }
        resolved.emplace_back(p, st.color);
    }
    if (!has_pos.front()) { resolved.front().first = 0.0f; has_pos.front() = true; }
    if (!has_pos.back()) { resolved.back().first = 1.0f; has_pos.back() = true; }
    for (std::size_t i = 1; i < resolved.size(); ++i) {
        if (has_pos[i] && has_pos[i - 1] && resolved[i].first < resolved[i - 1].first) resolved[i].first = resolved[i - 1].first;
    }
    for (std::size_t i = 0; i < resolved.size();) {
        if (!has_pos[i]) {
            std::size_t j = i;
            while (j < resolved.size() && !has_pos[j]) ++j;
            const float a = resolved[i - 1].first, b = std::max(a, resolved[j].first);
            const std::size_t span = j - (i - 1);
            for (std::size_t k = i; k < j; ++k) {
                resolved[k].first = a + (b - a) * static_cast<float>(k - (i - 1)) / static_cast<float>(span);
                has_pos[k] = true;
            }
            i = j;
        } else {
            ++i;
        }
    }
    for (std::size_t i = 1; i < resolved.size(); ++i) if (resolved[i].first < resolved[i - 1].first) resolved[i].first = resolved[i - 1].first;

    bool repeat_shader = false;
    if (grad.repeating) {
        const float first_p = resolved.front().first, last_p = resolved.back().first;
        const float span = last_p - first_p;
        if (span > 1e-4f) {
            repeat_shader = true;
            for (auto& [p, col] : resolved) p = (p - first_p) / span;
            if (grad.kind == GradientKind::Linear) {
                s0 /= span;
                s1 /= span;
                s2 = (s2 - first_p) / span;
            } else {
                s2 /= span;
                s3 /= span;
                radial_start = first_p / span;
            }
        }
    }

    GradientRamp ramp;
    build_gradient_ramp(resolved, ramp.rgba);
    ramp.key = hash_gradient_ramp(ramp.rgba);
    bool seen = false;
    for (const GradientRamp& existing : gradient_ramps_) if (existing.key == ramp.key) { seen = true; break; }
    if (!seen) gradient_ramps_.push_back(ramp);

    const std::uint32_t c = premultiply(Color::rgba(1, 1, 1, 1));
    const float rep_flag = repeat_shader ? 1.0f : 0.0f;
    auto make = [&](float x, float y, float u, float w) {
        CanvasVertex out = v(x, y, u, w, c, mode, hw, hh, radial_start, rep_flag);
        out.s0 = s0; out.s1 = s1; out.s2 = s2; out.s3 = s3;
        out.r0 = cr[0]; out.r1 = cr[1]; out.r2 = cr[2]; out.r3 = cr[3];
        return out;
    };
    quad(make(r.x, r.y, -hw, -hh), make(r.x + r.width, r.y, hw, -hh), make(r.x + r.width, r.y + r.height, hw, hh), make(r.x, r.y + r.height, -hw, hh), ramp.key);
}

void DrawList::rect(const Rect& r, const Color& fill, const float radii[4]) {
    if (fill.a <= 0 || r.width <= 0 || r.height <= 0 || clips_out(r)) return;
    const std::uint32_t c = premultiply(fill);
    float cr[4];
    resolve_corner_radii(radii, r.width, r.height, cr);
    const float max_r = std::max({cr[0], cr[1], cr[2], cr[3]});
    if (max_r <= 0) { quad(v(r.x, r.y, 0, 0, c, DrawMode::Solid), v(r.x + r.width, r.y, 1, 0, c, DrawMode::Solid), v(r.x + r.width, r.y + r.height, 1, 1, c, DrawMode::Solid), v(r.x, r.y + r.height, 0, 1, c, DrawMode::Solid), 0); return; }
    const float hw = r.width / 2, hh = r.height / 2;
    auto rv = [&](float x, float y, float u, float w) {
        CanvasVertex out = v(x, y, u, w, c, DrawMode::RoundedRect, hw, hh, max_r, 0);
        out.r0 = cr[0]; out.r1 = cr[1]; out.r2 = cr[2]; out.r3 = cr[3];
        return out;
    };
    quad(rv(r.x, r.y, -hw, -hh), rv(r.x + r.width, r.y, hw, -hh), rv(r.x + r.width, r.y + r.height, hw, hh), rv(r.x, r.y + r.height, -hw, hh), 0);
}

void DrawList::border(const Rect& r, const Color& color, const float widths[4], const float radii[4]) {
    const Color colors[4] = {color, color, color, color};
    border(r, colors, widths, radii);
}

void DrawList::border(const Rect& r, const Color colors[4], const float widths[4], const float radii[4]) {
    const float w = std::max({widths[0], widths[1], widths[2], widths[3]});
    if (w <= 0 || r.width <= 0 || r.height <= 0 || clips_out(r)) return;
    const bool one_colour = colors[0] == colors[1] && colors[1] == colors[2] && colors[2] == colors[3];
    const bool uniform = widths[0] == widths[1] && widths[1] == widths[2] && widths[2] == widths[3];
    float cr[4];
    resolve_corner_radii(radii, r.width, r.height, cr);
    const float max_r = std::max({cr[0], cr[1], cr[2], cr[3]});
    const bool uniform_r = cr[0] == cr[1] && cr[1] == cr[2] && cr[2] == cr[3];
    if (one_colour && max_r <= 0) {
        // four plain strips
        rect(Rect{r.x, r.y, r.width, widths[0]}, colors[0]);
        rect(Rect{r.x, r.y + r.height - widths[2], r.width, widths[2]}, colors[0]);
        rect(Rect{r.x, r.y + widths[0], widths[3], r.height - widths[0] - widths[2]}, colors[0]);
        rect(Rect{r.x + r.width - widths[1], r.y + widths[0], widths[1], r.height - widths[0] - widths[2]}, colors[0]);
        return;
    }
    const float hw = r.width / 2, hh = r.height / 2, cx = r.x + hw, cy = r.y + hh;
    const float band = (uniform && uniform_r) ? w : 0;  // 0: the shader insets each side and corner elliptically
    const DrawMode mode = max_r > 0 ? DrawMode::RoundedBorder : DrawMode::Solid;
    auto corner = [&](float x, float y, std::uint32_t c) {
        CanvasVertex out = mode == DrawMode::Solid ? v(x, y, 0, 0, c, mode) : v(x, y, x - cx, y - cy, c, mode, hw, hh, max_r, band);
        out.s0 = widths[0]; out.s1 = widths[1]; out.s2 = widths[2]; out.s3 = widths[3];
        out.r0 = cr[0]; out.r1 = cr[1]; out.r2 = cr[2]; out.r3 = cr[3];
        return out;
    };
    if (one_colour) {
        if (colors[0].a <= 0) return;
        const std::uint32_t c = premultiply(colors[0]);
        quad(corner(r.x, r.y, c), corner(r.x + r.width, r.y, c), corner(r.x + r.width, r.y + r.height, c), corner(r.x, r.y + r.height, c), 0);
        return;
    }
    // the padding box's corners; widths wider than the box meet where their shares of it split it
    const float across = widths[1] + widths[3], down = widths[0] + widths[2];
    const float il = across > r.width ? r.width * widths[3] / across : widths[3], ir = across > r.width ? r.width * widths[1] / across : widths[1];
    const float it = down > r.height ? r.height * widths[0] / down : widths[0], ib = down > r.height ? r.height * widths[2] / down : widths[2];
    const float ox[4] = {r.x, r.x + r.width, r.x + r.width, r.x}, oy[4] = {r.y, r.y, r.y + r.height, r.y + r.height};
    // sides meet on the line from the outer through the padding box's corner, drawn past each corner's own radius; the shader cuts the inside
    float px[4], py[4];
    for (int j = 0; j < 4; ++j) {
        const int hx = j ^ 1, vy = 3 - j;
        const float dx = j == 0 || j == 3 ? il : ir, dy = j < 2 ? it : ib;
        const float other_dx = hx == 0 || hx == 3 ? il : ir, other_dy = vy < 2 ? it : ib;
        const float cap_x = std::max(dx, r.width - std::max(other_dx, cr[hx]));
        const float cap_y = std::max(dy, r.height - std::max(other_dy, cr[vy]));
        const float reach_x = std::min(std::max(cr[j], dx), cap_x), reach_y = std::min(std::max(cr[j], dy), cap_y);
        float k = 0;
        if (dx > 0 && dy > 0) k = std::min(reach_x / dx, reach_y / dy);
        else if (dx > 0) k = reach_x / dx;
        else if (dy > 0) k = reach_y / dy;
        px[j] = ox[j] + (j == 0 || j == 3 ? dx : -dx) * k;
        py[j] = oy[j] + (j < 2 ? dy : -dy) * k;
    }
    // side k runs from outer corner k to corner k + 1 (top, right, bottom, left)
    for (int k = 0; k < 4; ++k) {
        if (widths[k] <= 0 || colors[k].a <= 0) continue;
        const int n = (k + 1) % 4;
        const std::uint32_t c = premultiply(colors[k]);
        // a corner of unequal widths makes the quad concave: split it on the diagonal through the reflex corner
        const float ex = px[n] - ox[k], ey = py[n] - oy[k];
        const float side_b = ex * (oy[n] - oy[k]) - ey * (ox[n] - ox[k]), side_d = ex * (py[k] - oy[k]) - ey * (px[k] - ox[k]);
        quad(corner(ox[k], oy[k], c), corner(ox[n], oy[n], c), corner(px[n], py[n], c), corner(px[k], py[k], c), 0, side_b * side_d >= 0);
    }
}

void DrawList::image(const Rect& r, const TextureRef& tex, const Color& tint, float u0, float v0, float u1, float v1, const float radii[4], const Rect* box) {
    if (tex.key == 0 || tint.a <= 0 || r.width <= 0 || r.height <= 0 || clips_out(r)) return;
    const std::uint32_t c = premultiply(tint);
    CanvasVertex q[4] = {v(r.x, r.y, u0, v0, c, DrawMode::Image), v(r.x + r.width, r.y, u1, v0, c, DrawMode::Image), v(r.x + r.width, r.y + r.height, u1, v1, c, DrawMode::Image), v(r.x, r.y + r.height, u0, v1, c, DrawMode::Image)};
    cut_to_rounded_box(q, box != nullptr ? *box : r, radii);
    quad(q[0], q[1], q[2], q[3], tex.key);
}

void DrawList::image_sliced(const Rect& r, const TextureRef& tex, const Color& tint, const float slice[4], float scale, const float radii[4], const Rect* box, SliceRepeat repeat_x, SliceRepeat repeat_y) {
    if (tex.width == 0 || tex.height == 0) return;
    image_sliced(r, tex, tint, slice, scale, Rect{0, 0, static_cast<float>(tex.width), static_cast<float>(tex.height)}, radii, box, repeat_x, repeat_y);
}

void DrawList::image_sliced(const Rect& r, const TextureRef& tex, const Color& tint, const float slice[4], float scale, const Rect& sub, const float radii[4], const Rect* box, SliceRepeat repeat_x, SliceRepeat repeat_y) {
    if (tex.width == 0 || tex.height == 0 || r.width <= 0 || r.height <= 0 || sub.width <= 0 || sub.height <= 0 || clips_out(r)) return;
    const float tw = static_cast<float>(tex.width), th = static_cast<float>(tex.height);
    float t = slice[0], rt = slice[1], b = slice[2], l = slice[3];
    fit_insets(l, rt, sub.width);
    fit_insets(t, b, sub.height);
    const Rect& cut = box != nullptr ? *box : r;
    if (t + rt + b + l <= 0) { image(r, tex, tint, sub.x / tw, sub.y / th, (sub.x + sub.width) / tw, (sub.y + sub.height) / th, radii, &cut); return; }
    // opposite slices that exceed the box shrink on their own axis until they meet; the other axis keeps its scale
    const float fx = l + rt > 0 && scale > 0 ? r.width / ((l + rt) * scale) : 1.0f, fy = t + b > 0 && scale > 0 ? r.height / ((t + b) * scale) : 1.0f;
    const float kx = scale * std::min(1.0f, fx), ky = scale * std::min(1.0f, fy);
    const bool meet_x = l + rt > 0 && scale > 0 && fx <= 1.0f, meet_y = t + b > 0 && scale > 0 && fy <= 1.0f;
    const float xs[4] = {r.x, r.x + l * kx, meet_x ? r.x + l * kx : r.x + r.width - rt * kx, r.x + r.width};
    const float ys[4] = {r.y, r.y + t * ky, meet_y ? r.y + t * ky : r.y + r.height - b * ky, r.y + r.height};
    const float us[4] = {sub.x / tw, (sub.x + l) / tw, (sub.x + std::max(l, sub.width - rt)) / tw, (sub.x + sub.width) / tw};
    const float vs[4] = {sub.y / th, (sub.y + t) / th, (sub.y + std::max(t, sub.height - b)) / th, (sub.y + sub.height) / th};
    const float base_tile_w = std::max(0.0f, sub.width - l - rt) * kx;
    const float base_tile_h = std::max(0.0f, sub.height - t - b) * ky;
    const std::uint32_t c = premultiply(tint);
    for (int j = 0; j < 3; ++j) for (int i = 0; i < 3; ++i) {
        const Rect cell{xs[i], ys[j], xs[i + 1] - xs[i], ys[j + 1] - ys[j]};
        if (cell.width <= 0 || cell.height <= 0) continue;
        const bool tile_x = i == 1 && repeat_x != SliceRepeat::Stretch && base_tile_w > 0 && us[2] > us[1];
        const bool tile_y = j == 1 && repeat_y != SliceRepeat::Stretch && base_tile_h > 0 && vs[2] > vs[1];
        if (!tile_x && !tile_y) {
            image(cell, tex, tint, us[i], vs[j], us[i + 1], vs[j + 1], radii, &cut);
            continue;
        }
        if (tex.key == 0 || tint.a <= 0 || clips_out(cell)) continue;
        const float count_x = tile_x ? (repeat_x == SliceRepeat::Round ? std::max(1.0f, std::floor(cell.width / base_tile_w + 0.5f)) : cell.width / base_tile_w) : 1.0f;
        const float count_y = tile_y ? (repeat_y == SliceRepeat::Round ? std::max(1.0f, std::floor(cell.height / base_tile_h + 0.5f)) : cell.height / base_tile_h) : 1.0f;
        const float u_a = tile_x ? 0.0f : us[i], u_b = tile_x ? count_x : us[i + 1];
        const float v_a = tile_y ? 0.0f : vs[j], v_b = tile_y ? count_y : vs[j + 1];
        CanvasVertex q[4] = {
            v(cell.x, cell.y, u_a, v_a, c, DrawMode::Image),
            v(cell.x + cell.width, cell.y, u_b, v_a, c, DrawMode::Image),
            v(cell.x + cell.width, cell.y + cell.height, u_b, v_b, c, DrawMode::Image),
            v(cell.x, cell.y + cell.height, u_a, v_b, c, DrawMode::Image),
        };
        for (CanvasVertex& vx : q) {
            vx.s0 = us[i];
            vx.s1 = vs[j];
            vx.s2 = tile_x ? us[i + 1] : -us[i + 1];
            vx.s3 = tile_y ? vs[j + 1] : -vs[j + 1];
        }
        cut_to_rounded_box(q, cut, radii);
        quad(q[0], q[1], q[2], q[3], tex.key);
    }
}

bool pixel_glyphs_ready(const TextBlock& block, const FontSet& fonts, float font_size, float outline, float pixels_per_unit) {
    if (pixels_per_unit <= 0 || block.glyphs.empty()) return true;
    const float rim_f = outline * pixels_per_unit;
    const int rim_px = outline > 0 ? static_cast<int>(jage::core::saturate_cast<long>(std::round(rim_f))) : 0;
    if (outline > 0 && (rim_px < 1 || std::fabs(rim_f - static_cast<float>(rim_px)) >= 0.02f)) return true;
    bool ready = true;
    for (const GlyphQuad& g : block.glyphs) {
        if (g.pending || g.w <= 0 || g.h <= 0 || g.color || g.face >= fonts.count()) continue;
        const FontFace& f = fonts.face(g.face);
        const float em = f.pixel_cell_em();
        if (em <= 0) continue;
        const float cell_f = font_size * pixels_per_unit * em;
        const int cell_px = static_cast<int>(jage::core::saturate_cast<long>(std::round(cell_f)));
        if (cell_px < 1 || std::fabs(cell_f - static_cast<float>(cell_px)) >= 0.02f) continue;
        PixelGlyph pg;
        bool waits = false;
        (void)f.pixel_glyph(g.glyph, cell_px, rim_px, pg, &waits);
        ready = ready && !waits;
    }
    return ready;
}

void DrawList::text(const TextBlock& block, const FontSet& fonts, float x, float y, const Color& color, float font_size, float outline, const Color& outline_color, bool shadow, const Color& shadow_color, float shadow_dx, float shadow_dy, float pixels_per_unit) {
    if (block.face_pending || block.pending_glyphs != 0) { wait_for_text(); return; }  // whole or not at all
    text_glyphs(block.glyphs, fonts, x, y, color, font_size, outline, outline_color, shadow, shadow_color, shadow_dx, shadow_dy, pixels_per_unit);
}

// source: own, manual 13 "Canvas shaders"
void DrawList::text_glyphs(std::span<const GlyphQuad> glyphs, const FontSet& fonts, float x, float y, const Color& color, float font_size, float outline, const Color& outline_color, bool shadow, const Color& shadow_color, float shadow_dx, float shadow_dy, float pixels_per_unit) {
    // a pixel face whose cell and outline are whole screen pixels
    std::vector<PixelGlyph> pixel;
    std::vector<std::uint8_t> is_pixel;
    if (pixels_per_unit > 0 && transforms_.empty() && !glyphs.empty()) {
        const float rim_f = outline * pixels_per_unit;
        const int rim_px = outline > 0 ? static_cast<int>(jage::core::saturate_cast<long>(std::round(rim_f))) : 0;
        if (outline <= 0 || (rim_px >= 1 && std::fabs(rim_f - static_cast<float>(rim_px)) < 0.02f)) {
            for (std::size_t i = 0; i < glyphs.size(); ++i) {
                const GlyphQuad& g = glyphs[i];
                if (g.pending || g.w <= 0 || g.h <= 0) continue;
                const FontFace& f = fonts.face(g.face);
                const float em = g.color ? 0.0f : f.pixel_cell_em();
                if (em <= 0) continue;
                const float cell_f = font_size * pixels_per_unit * em;
                const int cell_px = static_cast<int>(jage::core::saturate_cast<long>(std::round(cell_f)));
                PixelGlyph pg;
                bool waits = false;
                if (cell_px < 1 || std::fabs(cell_f - static_cast<float>(cell_px)) >= 0.02f) continue;
                if (!f.pixel_glyph(g.glyph, cell_px, rim_px, pg, &waits)) {
                    if (!waits) continue;
                    pg = PixelGlyph{};  // on its way: nothing of it drawn (the painter draws a text whole, pixel_glyphs_ready)
                }
                if (pixel.empty()) { pixel.resize(glyphs.size()); is_pixel.assign(glyphs.size(), 0); }
                pixel[i] = pg;
                is_pixel[i] = 1;
            }
        }
    }
    const auto pixel_part = [&](const GlyphQuad& g, const PixelPart& p, float dx, float dy, std::uint32_t c) {
        if (p.width == 0 || p.height == 0) return;
        const float s = pixels_per_unit;
        const float px = std::round((x + g.pen_x) * s) + std::round(dx * s) + static_cast<float>(p.left);
        const float py = std::round((y + g.base_y) * s) + std::round(dy * s) + static_cast<float>(p.top);
        const float tw = static_cast<float>(p.texture_width), th = static_cast<float>(p.texture_height);
        const float u0 = static_cast<float>(p.x) / tw, v0 = static_cast<float>(p.y) / th, u1 = static_cast<float>(p.x + p.width) / tw, v1 = static_cast<float>(p.y + p.height) / th;
        const float x0 = px / s, y0 = py / s, x1 = (px + static_cast<float>(p.width)) / s, y1 = (py + static_cast<float>(p.height)) / s;
        quad(v(x0, y0, u0, v0, c, DrawMode::Image), v(x1, y0, u1, v0, c, DrawMode::Image), v(x1, y1, u1, v1, c, DrawMode::Image), v(x0, y1, u0, v1, c, DrawMode::Image), p.texture_key);
    };
    // every rim before any face, so a wide rim never covers a neighbour
    const auto pixel_layer = [&](bool rim_layer, float dx, float dy, const Color& col) {
        if (pixel.empty()) return;
        const std::uint32_t c = premultiply(col);
        for (std::size_t i = 0; i < glyphs.size(); ++i) if (is_pixel[i] != 0) pixel_part(glyphs[i], rim_layer ? pixel[i].rim : pixel[i].fill, dx, dy, c);
    };
    const float rim = std::max(0.0f, outline);
    const float alpha = rim > 0 ? std::clamp(outline_color.a, 0.0f, 1.0f) : 0.0f;
    const float rim_alpha = alpha * opacity();
    auto emit = [&](float dx, float dy, const Color& col, bool main_pass) {
        const std::uint32_t c = premultiply(col);
        const std::uint32_t tint = premultiply(Color::rgba(1, 1, 1, col.a));
        const float pass = !main_pass ? 1.0f : rim_alpha > 0 ? 2.0f : 0.0f;
        const float band = main_pass ? rim : rim * alpha;
        for (std::size_t gi = 0; gi < glyphs.size(); ++gi) {
            const GlyphQuad& g = glyphs[gi];
            if (g.pending || g.w <= 0 || g.h <= 0) continue;
            if (!is_pixel.empty() && is_pixel[gi] != 0) continue;
            const float gx = x + g.x + dx, gy = y + g.y + dy;
            if (g.color) {
                // colour glyphs (emoji) are bitmaps: drawn once as images, tinted white so only the opacity applies
                if (main_pass) quad(v(gx, gy, g.u0, g.v0, tint, DrawMode::Image), v(gx + g.w, gy, g.u1, g.v0, tint, DrawMode::Image), v(gx + g.w, gy + g.h, g.u1, g.v1, tint, DrawMode::Image), v(gx, gy + g.h, g.u0, g.v1, tint, DrawMode::Image), g.texture_key);
                continue;
            }
            const FontFace& f = fonts.face(g.face);
            const float px_per_unit = f.atlas.pixel_size > 0 ? font_size / f.atlas.pixel_size : 1.0f;  // layout pixels per atlas pixel
            const float sdf_scale = f.atlas.radius > 0 ? px_per_unit * f.atlas.radius : 1.0f;        // layout pixels per unit distance
            // distance units per texture coordinate unit, so the shader takes its ramp from the coordinates, which are linear across the quad
            const float per_u = g.u1 != g.u0 ? g.w / (g.u1 - g.u0) / sdf_scale : 0.0f, per_v = g.v1 != g.v0 ? g.h / (g.v1 - g.v0) / sdf_scale : 0.0f;
            const auto tv = [&](float x, float y, float u, float w) {
                CanvasVertex t = v(x, y, u, w, c, DrawMode::Text, sdf_scale, g.embolden, pass, band);
                t.s0 = std::fabs(per_u); t.s1 = std::fabs(per_v);
                t.r0 = outline_color.r * rim_alpha; t.r1 = outline_color.g * rim_alpha;
                t.r2 = outline_color.b * rim_alpha; t.r3 = rim_alpha;
                return t;
            };
            quad(tv(gx, gy, g.u0, g.v0), tv(gx + g.w, gy, g.u1, g.v0), tv(gx + g.w, gy + g.h, g.u1, g.v1), tv(gx, gy + g.h, g.u0, g.v1), g.texture_key);
        }
    };
    if (shadow) {
        emit(shadow_dx, shadow_dy, shadow_color, false);
        Color pixel_shadow = shadow_color;
        pixel_shadow.a *= 0.8f;  // the distance field's shadow pass weighs coverage 0.8 (canvas.slang)
        pixel_layer(true, shadow_dx, shadow_dy, pixel_shadow);
        pixel_layer(false, shadow_dx, shadow_dy, pixel_shadow);
    }
    pixel_layer(true, 0, 0, outline_color);
    emit(0, 0, color, true);
    pixel_layer(false, 0, 0, color);
}

void DrawList::line(float x0, float y0, float x1, float y1, float width, const Color& color) {
    const float dx = x1 - x0, dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len <= 0 || width <= 0 || color.a <= 0) return;
    if (clips_out(std::min(x0, x1) - width, std::min(y0, y1) - width, std::max(x0, x1) + width, std::max(y0, y1) + width)) return;
    const float nx = -dy / len * width / 2, ny = dx / len * width / 2;
    const std::uint32_t c = premultiply(color);
    quad(v(x0 + nx, y0 + ny, 0, 0, c, DrawMode::Solid), v(x1 + nx, y1 + ny, 1, 0, c, DrawMode::Solid), v(x1 - nx, y1 - ny, 1, 1, c, DrawMode::Solid), v(x0 - nx, y0 - ny, 0, 1, c, DrawMode::Solid), 0);
}

void DrawList::polyline(std::span<const float> points, float width, const Color& color, bool closed) {
    const std::size_t n = points.size() / 2;
    for (std::size_t i = 0; i + 1 < n; ++i) line(points[i * 2], points[i * 2 + 1], points[i * 2 + 2], points[i * 2 + 3], width, color);
    if (closed && n > 2) line(points[(n - 1) * 2], points[(n - 1) * 2 + 1], points[0], points[1], width, color);
}

void DrawList::mesh(std::span<const MeshVertex> vertices, std::span<const std::uint32_t> indices, std::uint64_t texture) {
    if (vertices.empty() || indices.size() < 3 || (!clips_.empty() && (clips_.back().scissor.width == 0 || clips_.back().scissor.height == 0))) return;
    for (const std::uint32_t i : indices) if (i >= vertices.size()) return;
    float x0 = vertices[0].x, y0 = vertices[0].y, x1 = x0, y1 = y0;
    for (const MeshVertex& m : vertices) { x0 = std::min(x0, m.x); x1 = std::max(x1, m.x); y0 = std::min(y0, m.y); y1 = std::max(y1, m.y); }
    if (clips_out(x0, y0, x1, y1)) return;
    DrawBatch& batch = batch_for(texture);
    const std::uint32_t base = static_cast<std::uint32_t>(vertices_.size());
    const DrawMode mode = texture != 0 ? DrawMode::Image : DrawMode::Solid;
    for (const MeshVertex& m : vertices) { vertices_.push_back(v(m.x, m.y, m.u, m.v, premultiply(m.tint), mode)); place(vertices_.back()); }
    const std::size_t count = indices.size() - indices.size() % 3;
    for (std::size_t i = 0; i < count; ++i) indices_.push_back(base + indices[i]);
    batch.index_count += static_cast<std::uint32_t>(count);
}

void DrawList::polygon(std::span<const float> points, const Color& color) {
    const std::size_t n = points.size() / 2;
    if (n < 3 || color.a <= 0) return;
    float x0 = points[0], y0 = points[1], x1 = x0, y1 = y0;
    for (std::size_t i = 1; i < n; ++i) { x0 = std::min(x0, points[i * 2]); x1 = std::max(x1, points[i * 2]); y0 = std::min(y0, points[i * 2 + 1]); y1 = std::max(y1, points[i * 2 + 1]); }
    if (clips_out(x0, y0, x1, y1)) return;
    // ear clipping on a simple polygon (either winding)
    std::vector<std::size_t> idx(n);
    for (std::size_t i = 0; i < n; ++i) idx[i] = i;
    float area = 0;
    for (std::size_t i = 0; i < n; ++i) { const std::size_t j = (i + 1) % n; area += points[i * 2] * points[j * 2 + 1] - points[j * 2] * points[i * 2 + 1]; }
    if (area < 0) std::reverse(idx.begin(), idx.end());
    auto cross = [&](std::size_t a, std::size_t b, std::size_t c) { return (points[b * 2] - points[a * 2]) * (points[c * 2 + 1] - points[a * 2 + 1]) - (points[b * 2 + 1] - points[a * 2 + 1]) * (points[c * 2] - points[a * 2]); };
    auto inside = [&](std::size_t p, std::size_t a, std::size_t b, std::size_t c) { return cross(a, b, p) >= 0 && cross(b, c, p) >= 0 && cross(c, a, p) >= 0; };
    const std::uint32_t col = premultiply(color);
    DrawBatch& batch = batch_for(0);
    const std::uint32_t base = static_cast<std::uint32_t>(vertices_.size());
    for (std::size_t i = 0; i < n; ++i) { vertices_.push_back(v(points[i * 2], points[i * 2 + 1], 0, 0, col, DrawMode::Solid)); place(vertices_.back()); }
    int guard = 0;
    while (idx.size() > 3 && guard++ < 10000) {
        bool clipped = false;
        for (std::size_t i = 0; i < idx.size(); ++i) {
            const std::size_t a = idx[(i + idx.size() - 1) % idx.size()], b = idx[i], c = idx[(i + 1) % idx.size()];
            if (cross(a, b, c) <= 0) continue;
            bool ear = true;
            for (const std::size_t p : idx) if (p != a && p != b && p != c && inside(p, a, b, c)) { ear = false; break; }
            if (!ear) continue;
            indices_.push_back(base + static_cast<std::uint32_t>(a)); indices_.push_back(base + static_cast<std::uint32_t>(b)); indices_.push_back(base + static_cast<std::uint32_t>(c));
            batch.index_count += 3;
            idx.erase(idx.begin() + static_cast<std::ptrdiff_t>(i));
            clipped = true;
            break;
        }
        if (!clipped) break;
    }
    if (idx.size() == 3) { for (const std::size_t i : idx) indices_.push_back(base + static_cast<std::uint32_t>(i)); batch.index_count += 3; }
}

void DrawList::device_scale(float& smallest, float& largest) const noexcept {
    smallest = largest = pixels_per_unit_;
    if (transforms_.empty()) return;
    // the singular values of the transform's linear part
    const Affine& m = transforms_.back();
    const double a = static_cast<double>(m.a), b = static_cast<double>(m.b), c = static_cast<double>(m.c), d = static_cast<double>(m.d);
    const double sum = a * a + b * b + c * c + d * d, det = a * d - b * c;
    const double root = std::sqrt(std::max(0.0, sum * sum - 4 * det * det));
    const double hi = std::sqrt((sum + root) / 2), lo = std::sqrt(std::max(0.0, (sum - root) / 2));
    largest = static_cast<float>(hi) * pixels_per_unit_;
    smallest = static_cast<float>(lo) * pixels_per_unit_;
}

float DrawList::vector_tolerance() const noexcept {
    float lo = 1, hi = 1;
    device_scale(lo, hi);
    return hi > 1e-6f ? assets::kVecFlattenTolerance / hi : assets::kVecFlattenTolerance;
}

bool DrawList::fill_path(std::span<const assets::VecContour> contours, assets::VecFillRule rule, const Color& color, const Rect* clip) {
    if (color.a <= 0 || contours.empty()) return true;
    float lo = 1, hi = 1;
    device_scale(lo, hi);
    if (!(lo > 1e-6f)) return true;  // a transform that flattens the path to a line
    vector_mesh_.clear();
    // the fringe is one pixel along the larger scale: never wider than a pixel in any direction
    if (!tessellator_.fill(contours, rule, assets::kVecFlattenTolerance / hi, 1.0f / hi, vector_mesh_)) return false;
    return draw_vector(color, 1, clip);
}

bool DrawList::stroke_path(std::span<const assets::VecContour> contours, const assets::VecStrokeStyle& style, const Color& color, const Rect* clip) {
    if (color.a <= 0 || contours.empty() || !(style.width > 0)) return true;
    float lo = 1, hi = 1;
    device_scale(lo, hi);
    if (!(lo > 1e-6f)) return true;
    vector_mesh_.clear();
    float alpha = 1;
    if (!tessellator_.stroke(contours, style, assets::kVecFlattenTolerance / hi, 1.0f / hi, vector_mesh_, alpha)) return false;
    return draw_vector(color, alpha, clip);
}

bool DrawList::draw_vector(const Color& color, float alpha, const Rect* clip) {
    ++vector_stats_.paths;
    const assets::VecMesh* mesh = &vector_mesh_;
    if (clip != nullptr && !vector_mesh_.vertices.empty()) {
        bool outside = false;
        for (const assets::VecMeshVertex& p : vector_mesh_.vertices) {
            if (p.x < clip->x || p.y < clip->y || p.x > clip->x + clip->width || p.y > clip->y + clip->height) { outside = true; break; }
        }
        if (outside) {
            assets::clip_mesh(vector_mesh_, clip->x, clip->y, clip->x + clip->width, clip->y + clip->height, vector_clipped_);
            mesh = &vector_clipped_;
        }
    }
    if (mesh->indices.empty() || (!clips_.empty() && (clips_.back().scissor.width == 0 || clips_.back().scissor.height == 0))) return true;
    DrawBatch& batch = batch_for(0);
    const std::uint32_t base = static_cast<std::uint32_t>(vertices_.size());
    for (const assets::VecMeshVertex& p : mesh->vertices) {
        Color c = color;
        c.a *= alpha * p.coverage;
        vertices_.push_back(v(p.x, p.y, 0, 0, premultiply(c), DrawMode::Solid));
        place(vertices_.back());
    }
    for (const std::uint32_t i : mesh->indices) indices_.push_back(base + i);
    batch.index_count += static_cast<std::uint32_t>(mesh->indices.size());
    vector_stats_.vertices += mesh->vertices.size();
    return true;
}

}  // namespace jage::ui
