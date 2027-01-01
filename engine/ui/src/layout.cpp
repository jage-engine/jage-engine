// source: w3c-flexbox, w3c-sizing, own, manual 13 "Layout"
#include "jage/ui/layout.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include <limits>

#include "jage/core/hash.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/document.hpp"

namespace jage::ui {
namespace {
constexpr float kUndefined = std::numeric_limits<float>::quiet_NaN();
bool defined(float v) noexcept { return !std::isnan(v); }

// A leaf is measured once per distinct request in a layout pass; content_size repeats requests on virtual passes.
struct MeasureKey {
    const Element* element;
    std::uint32_t width, height;  // float bit patterns, NaN folded to one pattern
    bool width_definite, height_definite;
    bool operator==(const MeasureKey&) const noexcept = default;
};
// Keys are hashed by their fields' bytes (the structs have padding): XXH64 mixes every bit into the high bits the table indexes by.
std::uint64_t key_hash(const Element* element, std::uint32_t width, std::uint32_t height, std::uint32_t flags) noexcept {
    std::uint32_t bytes[5];
    const auto address = reinterpret_cast<std::uintptr_t>(element);
    bytes[0] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(address));
    bytes[1] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(address) >> 32);
    bytes[2] = width;
    bytes[3] = height;
    bytes[4] = flags;
    return core::xxh64(bytes, sizeof bytes);
}
struct MeasureKeyHash {
    std::uint64_t operator()(const MeasureKey& k) const noexcept { return key_hash(k.element, k.width, k.height, (k.width_definite ? 2u : 0u) | (k.height_definite ? 1u : 0u)); }
};
std::uint32_t bits_of(float v) noexcept {
    if (std::isnan(v)) return 0x7FC00000u;
    std::uint32_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}
// A container's virtual layout in one pass: its content extent for one available box (nested probes repeat them)
struct ExtentKey {
    const Element* element;
    std::uint32_t width, height;
    std::uint32_t padding_x, padding_y;  // a percentage padding differs with the containing block
    bool operator==(const ExtentKey&) const noexcept = default;
};
struct ExtentKeyHash {
    std::uint64_t operator()(const ExtentKey& k) const noexcept { return key_hash(k.element, k.width, k.height, k.padding_x ^ ((k.padding_y << 1) | (k.padding_y >> 31))); }
};
// An open-addressing table that a layout clears in O(1) (a generation per slot) and that allocates only when it grows;
// it indexes by the hash's high bits and counts its lookups and the slots they visit since the last clear.
template <typename Key, typename Value, typename Hash>
class FlatCache {
public:
    void clear() noexcept {
        size_ = 0;
        lookups_ = probes_ = 0;
        if (++generation_ != 0) return;
        for (Slot& slot : slots_) slot.generation = 0;
        generation_ = 1;
    }
    [[nodiscard]] Value* find(const Key& key) noexcept {
        if (slots_.empty()) return nullptr;
        ++lookups_;
        const std::size_t mask = slots_.size() - 1;
        for (std::size_t i = index(key);; i = (i + 1) & mask) {
            ++probes_;
            Slot& slot = slots_[i];
            if (slot.generation != generation_) return nullptr;
            if (slot.key == key) return &slot.value;
        }
    }
    Value& insert(const Key& key, const Value& value) {
        if ((size_ + 1) * 2 > slots_.size()) grow();
        ++lookups_;
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = index(key);
        for (++probes_; slots_[i].generation == generation_; ++probes_) i = (i + 1) & mask;
        slots_[i] = Slot{key, value, generation_};
        ++size_;
        return slots_[i].value;
    }
    [[nodiscard]] std::size_t bytes() const noexcept { return slots_.capacity() * sizeof(Slot); }
    [[nodiscard]] std::uint64_t lookups() const noexcept { return lookups_; }
    [[nodiscard]] std::uint64_t probes() const noexcept { return probes_; }

private:
    struct Slot { Key key{}; Value value{}; std::uint32_t generation = 0; };
    [[nodiscard]] std::size_t index(const Key& key) const noexcept { return static_cast<std::size_t>(Hash{}(key) >> shift_); }
    void grow() {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(std::max<std::size_t>(64, old.size() * 2), Slot{});
        shift_ = 64;
        for (std::size_t n = slots_.size(); n > 1; n >>= 1) --shift_;
        size_ = 0;
        const std::uint32_t live = generation_;
        generation_ = 1;
        const std::uint64_t lookups = lookups_, probes = probes_;
        for (const Slot& slot : old) if (slot.generation == live) (void)insert(slot.key, slot.value);
        lookups_ = lookups;
        probes_ = probes;
    }
    std::vector<Slot> slots_;
    std::uint32_t generation_ = 1;
    unsigned shift_ = 64;
    std::size_t size_ = 0;
    std::uint64_t lookups_ = 0, probes_ = 0;
};
struct Ctx;
// the available width that asks a measure for the min-content size (zero would mean "no width", i.e. unconstrained)
constexpr float kMinContentProbe = 0.01f;

MeasureResult default_measure(const MeasureRequest& r, std::vector<char32_t>& cps) {
    MeasureResult m;
    const std::string_view type = r.element->type();
    if (type == "Image") { m.width = 32; m.height = 32; return m; }
    if (type == "InputGlyph") {
        if (const Document* doc = r.element->document()) return doc->measure_input_glyph(*r.element, nullptr, r.available_height, r.height_definite);
        return m;
    }
    const float size = r.element->style().font_size;
    const float char_w = size * 0.6f, line_h = r.element->style().line_height > 0 ? r.element->style().line_height : size * 1.25f;
    cps.clear();
    text::utf8_decode(r.element->display_text(), cps);
    // greedy wrap at spaces when the width is definite and white-space allows it
    const bool wrap = r.width_definite && r.element->style().white_space == WhiteSpace::Normal && r.available_width > 0;
    const std::size_t per_line = wrap ? std::max<std::size_t>(1, static_cast<std::size_t>(r.available_width / char_w)) : std::numeric_limits<std::size_t>::max();
    std::size_t lines = 1, line_len = 0, longest = 0, word = 0;
    for (std::size_t i = 0; i <= cps.size(); ++i) {
        const bool end = i == cps.size();
        const char32_t c = end ? ' ' : cps[i];
        if (c == '\n') { longest = std::max(longest, line_len + word); ++lines; line_len = 0; word = 0; continue; }
        if (c == ' ') {
            if (line_len + word > per_line && line_len > 0) { longest = std::max(longest, line_len - 1); ++lines; line_len = 0; }
            line_len += word + (end ? 0 : 1);
            word = 0;
            continue;
        }
        ++word;
    }
    longest = std::max(longest, line_len);  // the last line carries no trailing space (the end adds none)
    if (cps.empty()) longest = 0;
    m.width = static_cast<float>(longest) * char_w;
    m.height = static_cast<float>(cps.empty() ? 1 : lines) * line_h;
    m.baseline = size;
    if (r.element->text_field()) { m.width = std::max(m.width, 60.0f); }
    return m;
}

float resolve_len(const Length& l, float reference, float fallback) { return l.is_auto() ? fallback : (l.unit == LengthUnit::Percent && !defined(reference)) ? fallback : l.resolve(reference, fallback); }
float clamp_size(const ComputedStyle& s, bool horizontal, float value, float reference) {
    const Length& min = horizontal ? s.min_width : s.min_height;
    const Length& max = horizontal ? s.max_width : s.max_height;
    if (!max.is_auto()) { const float m = resolve_len(max, reference, value); value = std::min(value, m); }
    if (!min.is_auto()) { const float m = resolve_len(min, reference, 0); value = std::max(value, m); }
    return std::max(value, 0.0f);
}
float margin_of(const ComputedStyle& s, int side, float reference) { return resolve_len(s.margin[side], reference, 0); }
// CSS: a percentage padding on any side resolves against the containing block's width, an undefined one as 0; on the grid as pixel padding
void resolve_padding(Element& e, float reference, float grid) {
    ComputedStyle& s = e.style();
    for (int i = 0; i < 4; ++i) {
        if (s.padding_declared[i].unit != LengthUnit::Percent) { e.box().padding[i] = 0; continue; }
        float v = std::max(0.0f, s.padding_declared[i].resolve(defined(reference) ? reference : 0));
        if (e.parent() == nullptr && e.document() != nullptr) {
            const Insets& a = e.document()->safe_insets();
            const float sides[] = {a.top, a.right, a.bottom, a.left};
            v += sides[i];
        }
        if (grid > 0) v = std::round(v * grid) / grid;
        s.padding[i] = v;
        e.box().padding[i] = v;
    }
}

struct Item {
    Element* e;
    float main_margin_start, main_margin_end, cross_margin_start, cross_margin_end;
    bool auto_main_start, auto_main_end, auto_cross_start, auto_cross_end;
    float base, hypothetical, target, min_main, max_main;
    float cross;
    bool frozen;
    float baseline;
    bool auto_min, min_ready, content_base;  // CSS automatic minimum size (Flexbox 4.5), computed on demand
    float measure_cross;                     // the cross space the content was measured in (kUndefined: none)
    float fit_cross;                         // a column item's fit-content width a min or max changed (kUndefined: none)
};

// A container's flex lines as ranges of one flat array of item indices.
struct Lines {
    std::vector<std::size_t> items;
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    void clear() noexcept { items.clear(); ranges.clear(); }
    [[nodiscard]] std::size_t size() const noexcept { return ranges.size(); }
    [[nodiscard]] std::span<const std::size_t> operator[](std::size_t i) const noexcept { return {items.data() + ranges[i].first, ranges[i].second - ranges[i].first}; }
};
// One nesting level's arrays: layout_node recurses, so each depth keeps its own.
struct Frame {
    std::vector<Item> items;
    std::vector<Element*> absolutes;
    Lines lines;
    std::vector<float> line_cross;
};
using MeasureCache = FlatCache<MeasureKey, MeasureResult, MeasureKeyHash>;
using ExtentCache = FlatCache<ExtentKey, std::pair<float, float>, ExtentKeyHash>;
}  // namespace

struct LayoutScratch::Impl {
    MeasureCache measured;
    ExtentCache extents;
    std::vector<std::unique_ptr<Frame>> frames;  // stable addresses while a deeper level grows the list
    std::vector<char32_t> code_points;           // the default measure's decoded text
};

namespace {
struct Ctx {
    const MeasureFunction* measure;
    float grid;
    LayoutStats stats;
    LayoutScratch::Impl& scratch;
    std::size_t depth = 0;
    Frame& frame() {
        while (scratch.frames.size() <= depth) scratch.frames.push_back(std::make_unique<Frame>());
        return *scratch.frames[depth];
    }
};
struct Deeper {
    Ctx& ctx;
    explicit Deeper(Ctx& c) : ctx(c) { ++ctx.depth; }
    ~Deeper() { --ctx.depth; }
    Deeper(const Deeper&) = delete;
    Deeper& operator=(const Deeper&) = delete;
};

void layout_node(Ctx& ctx, Element& e, float width, float height, float parent_x, float parent_y);

// a leaf the measure function sizes: text, an image, a label or a text field
bool measured_leaf(const Element& e) {
    const bool leaf = e.children().empty() || (element_type_info(e.type()) != nullptr && element_type_info(e.type())->leaf && !e.text_field());
    return leaf && (!e.display_text().empty() || e.type() == "Image" || e.type() == "InputGlyph" || e.type() == "Label" || e.text_field());
}

// The intrinsic main size of a child given the available cross space (measures leaves, lays out containers virtually).
float content_size(Ctx& ctx, Element& e, bool horizontal, float avail_w, float avail_h, bool w_def, bool h_def) {
    const ComputedStyle& s = e.style();
    // a virtual list never measures as the rows it holds: its extent under a ScrollView, else its padding and borders (manual 13)
    if (!horizontal && e.virtual_list()) {
        const float extent = enclosing_scroll_view(e) != nullptr ? static_cast<float>(static_cast<double>(e.item_count()) * static_cast<double>(e.fixed_row_height())) : 0.0f;
        return extent + s.vertical_padding_border();
    }
    if (measured_leaf(e)) {
        const float inner_w = w_def ? std::max(0.0f, avail_w - s.horizontal_padding_border()) : avail_w;
        const float inner_h = h_def ? std::max(0.0f, avail_h - s.vertical_padding_border()) : avail_h;
        ++ctx.stats.measures;
        // text measures by width alone: every available height shares one entry (fractional line heights vary it)
        const bool by_height = e.type() == "Image" || e.type() == "InputGlyph";
        const MeasureKey key{&e, bits_of(inner_w), by_height ? bits_of(inner_h) : 0u, w_def, by_height && h_def};
        const MeasureResult* cached = ctx.scratch.measured.find(key);
        if (cached == nullptr) {
            ++ctx.stats.evaluations;
            const MeasureRequest req{&e, inner_w, inner_h, w_def, h_def};
            cached = &ctx.scratch.measured.insert(key, ctx.measure && *ctx.measure ? (*ctx.measure)(req) : default_measure(req, ctx.scratch.code_points));
        }
        MeasureResult m = *cached;
        // on a pixel grid a measured text or image takes whole pixels, so its last one is never cut
        if (ctx.grid > 0) { m.width = std::ceil(m.width * ctx.grid) / ctx.grid; m.height = std::ceil(m.height * ctx.grid) / ctx.grid; }
        e.box().measured_width = m.width; e.box().measured_height = m.height; e.box().baseline = m.baseline + s.padding[0] + s.border_width[0];
        return (horizontal ? m.width + s.horizontal_padding_border() : m.height + s.vertical_padding_border());
    }
    if (e.children().empty()) {
        if (s.aspect_ratio > 0.0f) {
            if (horizontal && h_def && defined(avail_h)) return clamp_size(s, true, avail_h * s.aspect_ratio, kUndefined);
            if (!horizontal && w_def && defined(avail_w)) return clamp_size(s, false, avail_w / s.aspect_ratio, kUndefined);
        }
        return horizontal ? s.horizontal_padding_border() : s.vertical_padding_border();
    }
    // lay the children out into the available box and take the extent
    const float w = w_def ? avail_w : (horizontal ? kUndefined : avail_w);
    const float h = h_def ? avail_h : (horizontal ? avail_h : kUndefined);
    // once per available box and pass: each nesting level probes its children several times, which multiplied with depth
    const ExtentKey key{&e, bits_of(w), bits_of(h), bits_of(s.horizontal_padding_border()), bits_of(s.vertical_padding_border())};
    const std::pair<float, float>* known = ctx.scratch.extents.find(key);
    if (known == nullptr) {
        layout_node(ctx, e, w, h, 0, 0);
        known = &ctx.scratch.extents.insert(key, std::pair<float, float>{e.box().content_width, e.box().content_height});
    }
    return horizontal ? known->first + s.horizontal_padding_border() : known->second + s.vertical_padding_border();
}

// Against the parent's padding box at (box_x, box_y); with no offset, at the padding's start (pad_x, pad_y).
void position_absolute(Ctx& ctx, Element& child, float inner_w, float inner_h, float box_x, float box_y, float pad_x, float pad_y) {
    resolve_padding(child, inner_w, ctx.grid);
    const ComputedStyle& s = child.style();
    float w = resolve_len(s.width, inner_w, kUndefined), h = resolve_len(s.height, inner_h, kUndefined);
    const float left = resolve_len(s.left, inner_w, kUndefined), right = resolve_len(s.right, inner_w, kUndefined), top = resolve_len(s.top, inner_h, kUndefined), bottom = resolve_len(s.bottom, inner_h, kUndefined);
    const float ml = margin_of(s, 3, inner_w), mr = margin_of(s, 1, inner_w), mt = margin_of(s, 0, inner_h), mb = margin_of(s, 2, inner_h);
    if (!defined(w) && defined(left) && defined(right)) w = std::max(0.0f, inner_w - left - right - ml - mr);
    if (!defined(h) && defined(top) && defined(bottom)) h = std::max(0.0f, inner_h - top - bottom - mt - mb);
    if (s.aspect_ratio > 0.0f) {
        if (defined(w) && !defined(h)) { w = clamp_size(s, true, w, inner_w); h = w / s.aspect_ratio; }
        else if (!defined(w) && defined(h)) { h = clamp_size(s, false, h, inner_h); w = h * s.aspect_ratio; }
    }
    if (!defined(w)) w = content_size(ctx, child, true, inner_w, defined(h) ? h : inner_h, false, defined(h));
    w = clamp_size(s, true, w, inner_w);
    if (!defined(h)) h = s.aspect_ratio > 0.0f && w > 0.0f ? w / s.aspect_ratio : content_size(ctx, child, false, w, inner_h, true, false);
    h = clamp_size(s, false, h, inner_h);
    float x = defined(left) ? left + ml : defined(right) ? inner_w - right - mr - w : pad_x + ml;
    float y = defined(top) ? top + mt : defined(bottom) ? inner_h - bottom - mb - h : pad_y + mt;
    float* used = child.box().margin;
    used[0] = mt;
    used[1] = mr;
    used[2] = mb;
    used[3] = ml;
    layout_node(ctx, child, w, h, box_x + x, box_y + y);
}


float resolve_gap(const Length& len, float ref) noexcept {
    if (len.unit == LengthUnit::Px) return std::max(0.0f, len.value);
    if (len.unit == LengthUnit::Percent && defined(ref)) return std::max(0.0f, ref * len.value / 100.0f);
    return 0.0f;
}

struct GridTrackState {
    GridTrack spec;
    float base = 0;
    float limit = std::numeric_limits<float>::infinity();
    float fr = 0;
    bool collapsed = false;
    bool auto_repeated = false;
    bool has_intrinsic_min = false;
    bool has_intrinsic_max = false;
    bool fr_auto_min = false;  // a flexible track with an automatic minimum: at least its items' min-content
};

float fixed_breadth(const GridBreadth& b, float ref) noexcept {
    if (b.unit == GridTrackUnit::Px) return std::max(0.0f, b.value);
    if (b.unit == GridTrackUnit::Percent && defined(ref)) return std::max(0.0f, ref * b.value / 100.0f);
    return kUndefined;
}

float track_min_for_repeat(const GridTrack& t, float ref) noexcept {
    const float mn = fixed_breadth(t.min_breadth, ref);
    if (defined(mn)) return mn;
    const float mx = fixed_breadth(t.max_breadth, ref);
    if (defined(mx)) return mx;
    return 0.0f;
}

void expand_grid_tracks(const GridTrackList& list, float avail, float gap, std::vector<GridTrackState>& out) {
    out.clear();
    for (const GridTrack& t : list.before) out.push_back(GridTrackState{t});
    if (list.auto_repeat != GridRepeatMode::None && !list.repeat_tracks.empty()) {
        std::size_t reps = 1;
        if (defined(avail)) {
            float fixed = 0;
            std::size_t fixed_count = list.before.size() + list.after.size();
            for (const GridTrack& t : list.before) fixed += track_min_for_repeat(t, avail);
            for (const GridTrack& t : list.after) fixed += track_min_for_repeat(t, avail);
            float rep_sum = 0;
            for (const GridTrack& t : list.repeat_tracks) rep_sum += track_min_for_repeat(t, avail);
            const std::size_t rep_n = list.repeat_tracks.size();
            const float rep_unit = rep_sum + static_cast<float>(rep_n) * gap;
            const float avail_rem = avail - fixed - static_cast<float>(fixed_count) * gap + gap;
            if (rep_unit > 0.001f && avail_rem > 0.0f) {
                const float fit = std::floor(avail_rem / rep_unit);
                reps = static_cast<std::size_t>(std::clamp(fit, 1.0f, 256.0f));
            }
        }
        for (std::size_t r = 0; r < reps; ++r) {
            for (const GridTrack& t : list.repeat_tracks) {
                GridTrackState st{t};
                st.auto_repeated = true;
                out.push_back(st);
            }
        }
    }
    for (const GridTrack& t : list.after) out.push_back(GridTrackState{t});
}

GridTrack implicit_track_for(const std::vector<GridTrack>& autos, std::size_t index) {
    if (autos.empty()) return GridTrack{};
    return autos[index % autos.size()];
}

struct GridResolvedAxis {
    bool definite = false;
    std::size_t start = 0;
    std::size_t span = 1;
};

GridResolvedAxis resolve_grid_axis(const GridLine& a, const GridLine& b, std::size_t explicit_count) {
    const auto resolve_line = [&](std::int32_t v) -> std::size_t {
        if (v > 0) return static_cast<std::size_t>(v - 1);
        const std::int32_t pos = static_cast<std::int32_t>(explicit_count) + 1 + v;
        return static_cast<std::size_t>(std::max<std::int32_t>(0, pos));
    };
    const bool a_line = a.kind == GridLineKind::Line, b_line = b.kind == GridLineKind::Line;
    const bool a_span = a.kind == GridLineKind::Span, b_span = b.kind == GridLineKind::Span;
    if (a_line && b_line) {
        const std::size_t la = resolve_line(a.value), lb = resolve_line(b.value);
        const std::size_t lo = std::min(la, lb), hi = std::max(la, lb);
        return GridResolvedAxis{true, lo, std::max<std::size_t>(1, hi - lo)};
    }
    if (a_line && b_span) return GridResolvedAxis{true, resolve_line(a.value), static_cast<std::size_t>(std::max<std::int32_t>(1, b.value))};
    if (a_span && b_line) {
        const std::size_t sp = static_cast<std::size_t>(std::max<std::int32_t>(1, a.value));
        const std::size_t lb = resolve_line(b.value);
        return GridResolvedAxis{true, lb > sp ? lb - sp : 0, sp};
    }
    if (a_line) return GridResolvedAxis{true, resolve_line(a.value), 1};
    if (b_line) {
        const std::size_t lb = resolve_line(b.value);
        return GridResolvedAxis{true, lb > 0 ? lb - 1 : 0, 1};
    }
    if (a_span) return GridResolvedAxis{false, 0, static_cast<std::size_t>(std::max<std::int32_t>(1, a.value))};
    if (b_span) return GridResolvedAxis{false, 0, static_cast<std::size_t>(std::max<std::int32_t>(1, b.value))};
    return GridResolvedAxis{false, 0, 1};
}

void init_grid_track(GridTrackState& st, float avail) {
    st.base = 0.0f;
    st.limit = std::numeric_limits<float>::infinity();
    st.fr = 0.0f;
    st.has_intrinsic_min = false;
    st.has_intrinsic_max = false;
    st.fr_auto_min = false;
    if (st.collapsed) { st.limit = 0.0f; return; }
    const GridBreadth& mn = st.spec.min_breadth;
    const GridBreadth& mx = st.spec.max_breadth;
    if (!st.spec.is_minmax) {
        if (mn.unit == GridTrackUnit::Px) st.base = st.limit = std::max(0.0f, mn.value);
        else if (mn.unit == GridTrackUnit::Percent) {
            if (defined(avail)) st.base = st.limit = std::max(0.0f, avail * mn.value / 100.0f);
            else { st.has_intrinsic_min = true; st.has_intrinsic_max = true; }
        } else if (mn.unit == GridTrackUnit::Fr) {
            st.fr = mn.value;
            st.fr_auto_min = true;
        } else {
            st.has_intrinsic_min = true;
            st.has_intrinsic_max = true;
        }
        return;
    }
    const float fmin = fixed_breadth(mn, avail);
    if (defined(fmin)) st.base = fmin;
    else if (mx.unit == GridTrackUnit::Fr && mn.unit != GridTrackUnit::MaxContent) st.fr_auto_min = true;
    else st.has_intrinsic_min = true;
    if (mx.unit == GridTrackUnit::Fr) {
        st.fr = mx.value;
    } else {
        const float fmax = fixed_breadth(mx, avail);
        if (defined(fmax)) st.limit = std::max(st.base, fmax);
        else st.has_intrinsic_max = true;
    }
}

float total_grid_gaps(const std::vector<GridTrackState>& tracks, float gap) {
    std::size_t active = 0;
    for (const GridTrackState& t : tracks) if (!t.collapsed) ++active;
    return active > 1 ? gap * static_cast<float>(active - 1) : 0.0f;
}

float grid_span_size(const std::vector<GridTrackState>& tracks, std::size_t start, std::size_t span, float gap) {
    float sum = 0.0f;
    std::size_t active = 0;
    for (std::size_t i = start; i < start + span && i < tracks.size(); ++i) {
        if (!tracks[i].collapsed) { sum += tracks[i].base; ++active; }
    }
    if (active > 1) sum += gap * static_cast<float>(active - 1);
    return sum;
}

// One item's minimum size on the flexible tracks it spans, shared by their factors
void raise_flexible_tracks(std::vector<GridTrackState>& tracks, std::size_t start, std::size_t span, float gap, float need) {
    float fr_sum = 0.0f;
    for (std::size_t i = start; i < start + span; ++i) if (tracks[i].fr_auto_min && !tracks[i].collapsed) fr_sum += tracks[i].fr;
    const float extra = need - grid_span_size(tracks, start, span, gap);
    if (extra <= 0.0f || fr_sum <= 0.0f) return;
    for (std::size_t i = start; i < start + span; ++i) if (tracks[i].fr_auto_min && !tracks[i].collapsed) tracks[i].base += extra * tracks[i].fr / fr_sum;
}

bool spans_flexible(const std::vector<GridTrackState>& tracks, std::size_t start, std::size_t span) {
    for (std::size_t i = start; i < start + span; ++i) if (tracks[i].fr_auto_min && !tracks[i].collapsed) return true;
    return false;
}

void resolve_grid_fr_and_maximize(std::vector<GridTrackState>& tracks, float avail, float gap) {
    if (!defined(avail)) return;
    const float gaps = total_grid_gaps(tracks, gap);
    // Maximize non-fr tracks with finite growth limits up to their limit
    {
        float used = gaps;
        std::size_t growable = 0;
        for (const GridTrackState& t : tracks) {
            used += t.base;
            if (!t.collapsed && t.fr == 0.0f && std::isfinite(t.limit) && t.limit > t.base + 0.001f) ++growable;
        }
        float free = std::max(0.0f, avail - used);
        for (int iter = 0; iter < 8 && free > 0.001f && growable > 0; ++iter) {
            const float share = free / static_cast<float>(growable);
            growable = 0;
            float consumed = 0;
            for (GridTrackState& t : tracks) {
                if (t.collapsed || t.fr != 0.0f || !std::isfinite(t.limit) || t.limit <= t.base + 0.001f) continue;
                const float add = std::min(share, t.limit - t.base);
                t.base += add;
                consumed += add;
                if (t.limit > t.base + 0.001f) ++growable;
            }
            if (consumed <= 0.0001f) break;
            free = std::max(0.0f, free - consumed);
        }
    }
    // Expand fr tracks iteratively while respecting minimum base sizes
    std::vector<bool> frozen(tracks.size(), false);
    for (std::size_t i = 0; i < tracks.size(); ++i) if (tracks[i].collapsed || tracks[i].fr <= 0.0f) frozen[i] = true;
    for (int iter = 0; iter < 16; ++iter) {
        float used = gaps, fr_sum = 0.0f;
        bool any = false;
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            if (frozen[i]) used += tracks[i].base;
            else { fr_sum += tracks[i].fr; any = true; }
        }
        if (!any || fr_sum <= 0.0f) break;
        const float free = std::max(0.0f, avail - used);
        const float flex_unit = fr_sum < 1.0f ? free : (free / fr_sum);
        bool froze_any = false;
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            if (frozen[i]) continue;
            if (flex_unit * tracks[i].fr < tracks[i].base) { frozen[i] = true; froze_any = true; }
        }
        if (!froze_any) {
            for (std::size_t i = 0; i < tracks.size(); ++i) if (!frozen[i]) tracks[i].base = flex_unit * tracks[i].fr;
            break;
        }
    }
}

void layout_grid(Ctx& ctx, Element& e, float width, float height) {
    const ComputedStyle& s = e.style();
    LayoutBox& box = e.box();
    const float inner_x = s.padding[3] + s.border_width[3], inner_y = s.padding[0] + s.border_width[0];
    const float inner_w = defined(width) ? std::max(0.0f, width - s.horizontal_padding_border()) : kUndefined;
    const float inner_h = defined(height) ? std::max(0.0f, height - s.vertical_padding_border()) : kUndefined;
    const float col_gap = resolve_gap(s.column_gap, inner_w);
    const float row_gap = resolve_gap(s.row_gap, inner_h);

    struct GridItem {
        Element* e = nullptr;
        std::size_t col = 0, col_span = 1, row = 0, row_span = 1;
        bool col_def = false, row_def = false;
    };
    std::vector<GridItem> items;
    std::vector<Element*> absolutes;
    for (const ElementPtr& c : e.children()) {
        if (c->style().display == Display::None) { c->box().rect = Rect{}; c->box().world = Rect{}; continue; }
        if (c->style().position == Position::Absolute) { absolutes.push_back(c.get()); continue; }
        items.push_back(GridItem{c.get()});
    }

    std::vector<GridTrackState> cols, rows;
    expand_grid_tracks(s.grid_template_columns, inner_w, col_gap, cols);
    expand_grid_tracks(s.grid_template_rows, inner_h, row_gap, rows);
    const std::size_t explicit_cols = cols.size();
    const std::size_t explicit_rows = rows.size();
    if (cols.empty() && !items.empty()) cols.push_back(GridTrackState{implicit_track_for(s.grid_auto_columns, 0)});

    for (GridItem& it : items) {
        const ComputedStyle& cs = it.e->style();
        const GridResolvedAxis ca = resolve_grid_axis(cs.grid_column_start, cs.grid_column_end, explicit_cols);
        const GridResolvedAxis ra = resolve_grid_axis(cs.grid_row_start, cs.grid_row_end, explicit_rows);
        it.col_def = ca.definite; it.col = ca.start; it.col_span = ca.span;
        it.row_def = ra.definite; it.row = ra.start; it.row_span = ra.span;
    }

    const bool col_flow = s.grid_auto_flow == GridAutoFlow::Column || s.grid_auto_flow == GridAutoFlow::ColumnDense;
    const bool dense = s.grid_auto_flow == GridAutoFlow::RowDense || s.grid_auto_flow == GridAutoFlow::ColumnDense;
    std::size_t grid_cols = std::max<std::size_t>(1, cols.size());
    std::size_t grid_rows = std::max<std::size_t>(1, rows.size());
    for (const GridItem& it : items) {
        if (it.col_def) grid_cols = std::max(grid_cols, it.col + it.col_span);
        else grid_cols = std::max(grid_cols, it.col_span);
        if (it.row_def) grid_rows = std::max(grid_rows, it.row + it.row_span);
        else grid_rows = std::max(grid_rows, it.row_span);
    }

    std::vector<std::vector<std::uint8_t>> occ(grid_rows, std::vector<std::uint8_t>(grid_cols, 0));
    auto ensure_occ = [&](std::size_t r_end, std::size_t c_end) {
        if (c_end > grid_cols) {
            grid_cols = c_end;
            for (auto& line : occ) line.resize(grid_cols, 0);
        }
        if (r_end > grid_rows) {
            grid_rows = r_end;
            occ.resize(grid_rows, std::vector<std::uint8_t>(grid_cols, 0));
        }
    };
    auto fits = [&](std::size_t r, std::size_t c, std::size_t rs, std::size_t cs) {
        ensure_occ(r + rs, c + cs);
        for (std::size_t rr = r; rr < r + rs; ++rr)
            for (std::size_t cc = c; cc < c + cs; ++cc) {
                ++ctx.stats.grid_cells;
                if (occ[rr][cc] != 0) return false;
            }
        return true;
    };
    auto mark = [&](std::size_t r, std::size_t c, std::size_t rs, std::size_t cs) {
        ensure_occ(r + rs, c + cs);
        for (std::size_t rr = r; rr < r + rs; ++rr)
            for (std::size_t cc = c; cc < c + cs; ++cc)
                occ[rr][cc] = 1;
    };

    // The place the last item of the same spans (and the same fixed line) took: cells only fill, so the next one finds none before it.
    std::map<std::array<std::size_t, 3>, std::pair<std::size_t, std::size_t>> taken;
    const auto last_place = [&](std::size_t line, const GridItem& it) -> std::pair<std::size_t, std::size_t>& { return taken[{line, it.row_span, it.col_span}]; };

    // Pass 1: definite row and column
    for (const GridItem& it : items) if (it.col_def && it.row_def) mark(it.row, it.col, it.row_span, it.col_span);
    // Pass 2: locked to primary axis
    for (GridItem& it : items) {
        if (!col_flow && it.row_def && !it.col_def) {
            std::size_t& c = last_place(it.row, it).second;
            while (!fits(it.row, c, it.row_span, it.col_span)) ++c;
            it.col = c;
            mark(it.row, it.col, it.row_span, it.col_span);
        } else if (col_flow && it.col_def && !it.row_def) {
            std::size_t& r = last_place(it.col, it).first;
            while (!fits(r, it.col, it.row_span, it.col_span)) ++r;
            it.row = r;
            mark(it.row, it.col, it.row_span, it.col_span);
        }
    }
    // Pass 3: auto-placement cursor
    taken.clear();
    constexpr std::size_t kNoLine = ~std::size_t{0};
    std::size_t cur_r = 0, cur_c = 0;
    for (GridItem& it : items) {
        if (it.col_def && it.row_def) continue;
        if (!col_flow && it.row_def) continue;
        if (col_flow && it.col_def) continue;
        std::pair<std::size_t, std::size_t>* const place = dense ? &last_place(it.col_def ? it.col : it.row_def ? it.row : kNoLine, it) : nullptr;
        if (!col_flow) {
            std::size_t r = dense ? place->first : cur_r;
            std::size_t c = dense ? place->second : cur_c;
            if (it.col_def) {
                c = it.col;
                if (!dense && c < cur_c) ++r;
                while (!fits(r, c, it.row_span, it.col_span)) ++r;
            } else {
                const std::size_t max_c = std::max(grid_cols, it.col_span);
                for (;;) {
                    if (c + it.col_span > max_c) { c = 0; ++r; continue; }
                    if (fits(r, c, it.row_span, it.col_span)) break;
                    ++c;
                }
            }
            it.row = r; it.col = c;
            mark(r, c, it.row_span, it.col_span);
            if (!dense) { cur_r = r; cur_c = c + it.col_span; }
        } else {
            std::size_t r = dense ? place->first : cur_r;
            std::size_t c = dense ? place->second : cur_c;
            if (it.row_def) {
                r = it.row;
                if (!dense && r < cur_r) ++c;
                while (!fits(r, c, it.row_span, it.col_span)) ++c;
            } else {
                const std::size_t max_r = std::max(grid_rows, it.row_span);
                for (;;) {
                    if (r + it.row_span > max_r) { r = 0; ++c; continue; }
                    if (fits(r, c, it.row_span, it.col_span)) break;
                    ++r;
                }
            }
            it.row = r; it.col = c;
            mark(r, c, it.row_span, it.col_span);
            if (!dense) { cur_c = c; cur_r = r + it.row_span; }
        }
        if (dense) *place = {it.row, it.col};
    }

    // Grow implicit track arrays to cover all placed items
    std::size_t used_cols = cols.size(), used_rows = rows.size();
    for (const GridItem& it : items) {
        used_cols = std::max(used_cols, it.col + it.col_span);
        used_rows = std::max(used_rows, it.row + it.row_span);
    }
    while (cols.size() < used_cols) cols.push_back(GridTrackState{implicit_track_for(s.grid_auto_columns, cols.size() - explicit_cols)});
    while (rows.size() < used_rows) rows.push_back(GridTrackState{implicit_track_for(s.grid_auto_rows, rows.size() - explicit_rows)});

    // Collapse empty auto-fit tracks
    if (s.grid_template_columns.auto_repeat == GridRepeatMode::AutoFit) {
        std::vector<bool> occupied(cols.size(), false);
        for (const GridItem& it : items) for (std::size_t c = it.col; c < it.col + it.col_span; ++c) occupied[c] = true;
        for (std::size_t c = 0; c < cols.size(); ++c) if (cols[c].auto_repeated && !occupied[c]) cols[c].collapsed = true;
    }
    if (s.grid_template_rows.auto_repeat == GridRepeatMode::AutoFit) {
        std::vector<bool> occupied(rows.size(), false);
        for (const GridItem& it : items) for (std::size_t r = it.row; r < it.row + it.row_span; ++r) occupied[r] = true;
        for (std::size_t r = 0; r < rows.size(); ++r) if (rows[r].auto_repeated && !occupied[r]) rows[r].collapsed = true;
    }

    // Size column tracks
    for (GridTrackState& t : cols) init_grid_track(t, inner_w);
    auto item_intrinsic_w = [&](const GridItem& it) -> float {
        const ComputedStyle& cs = it.e->style();
        const float ref_w = defined(inner_w) ? inner_w : 0.0f;
        const float ml = margin_of(cs, 3, ref_w), mr = margin_of(cs, 1, ref_w);
        // a percentage of the track being sized counts as auto
        float w = cs.width.unit == LengthUnit::Percent ? kUndefined : resolve_len(cs.width, ref_w, kUndefined);
        if (!defined(w) && cs.aspect_ratio > 0.0f) {
            const float h = resolve_len(cs.height, defined(inner_h) ? inner_h : 0.0f, kUndefined);
            if (defined(h)) w = h * cs.aspect_ratio;
        }
        if (!defined(w)) w = content_size(ctx, *it.e, true, kUndefined, kUndefined, false, false);
        w = clamp_size(cs, true, w, ref_w);
        return w + ml + mr;
    };
    for (const GridItem& it : items) {
        if (it.col_span == 1 && (cols[it.col].has_intrinsic_min || cols[it.col].has_intrinsic_max)) {
            const float need = item_intrinsic_w(it);
            cols[it.col].base = std::min(cols[it.col].limit, std::max(cols[it.col].base, need));
        }
    }
    for (const GridItem& it : items) {
        if (it.col_span > 1) {
            std::size_t flex_cnt = 0;
            for (std::size_t c = it.col; c < it.col + it.col_span; ++c)
                if (!cols[c].collapsed && (cols[c].has_intrinsic_min || cols[c].has_intrinsic_max)) ++flex_cnt;
            if (flex_cnt > 0) {
                const float cur = grid_span_size(cols, it.col, it.col_span, col_gap);
                const float extra = item_intrinsic_w(it) - cur;
                if (extra > 0.0f) {
                    const float add = extra / static_cast<float>(flex_cnt);
                    for (std::size_t c = it.col; c < it.col + it.col_span; ++c)
                        if (!cols[c].collapsed && (cols[c].has_intrinsic_min || cols[c].has_intrinsic_max))
                            cols[c].base = std::min(cols[c].limit, cols[c].base + add);
                }
            }
        }
    }
    if (defined(inner_w)) {
        const auto item_min_w = [&](const GridItem& it) -> float {
            const ComputedStyle& cs = it.e->style();
            const float edges = cs.horizontal_padding_border();
            float w = cs.width.unit == LengthUnit::Percent ? kUndefined : resolve_len(cs.width, inner_w, kUndefined);
            if (!defined(w) && cs.overflow != Overflow::Visible) w = edges;
            if (!defined(w)) {
                const float saved[3] = {it.e->box().measured_width, it.e->box().measured_height, it.e->box().baseline};
                w = content_size(ctx, *it.e, true, edges + kMinContentProbe, kUndefined, true, false);
                it.e->box().measured_width = saved[0]; it.e->box().measured_height = saved[1]; it.e->box().baseline = saved[2];
            }
            return clamp_size(cs, true, w, inner_w) + margin_of(cs, 3, inner_w) + margin_of(cs, 1, inner_w);
        };
        for (const bool wide : {false, true})
            for (const GridItem& it : items)
                if ((it.col_span > 1) == wide && spans_flexible(cols, it.col, it.col_span)) raise_flexible_tracks(cols, it.col, it.col_span, col_gap, item_min_w(it));
        resolve_grid_fr_and_maximize(cols, inner_w, col_gap);
    } else {
        float flex_factor = 0.0f;
        for (const GridItem& it : items) {
            float fr_sum = 0.0f, fixed_sum = 0.0f;
            for (std::size_t c = it.col; c < it.col + it.col_span; ++c) {
                if (cols[c].fr > 0.0f) fr_sum += cols[c].fr;
                else fixed_sum += cols[c].base;
            }
            if (fr_sum > 0.0f) {
                const float need = std::max(0.0f, item_intrinsic_w(it) - fixed_sum - col_gap * static_cast<float>(it.col_span - 1));
                flex_factor = std::max(flex_factor, need / std::max(1.0f, fr_sum));
            }
        }
        for (GridTrackState& t : cols) if (!t.collapsed && t.fr > 0.0f) t.base = std::max(t.base, flex_factor * t.fr);
    }

    // Size row tracks using resolved column widths
    for (GridTrackState& t : rows) init_grid_track(t, inner_h);
    auto item_intrinsic_h = [&](const GridItem& it) -> float {
        const ComputedStyle& cs = it.e->style();
        const float cell_w = grid_span_size(cols, it.col, it.col_span, col_gap);
        const float ref_h = defined(inner_h) ? inner_h : 0.0f;
        const float ml = margin_of(cs, 3, cell_w), mr = margin_of(cs, 1, cell_w);
        const float mt = margin_of(cs, 0, ref_h), mb = margin_of(cs, 2, ref_h);
        const Align just = cs.justify_self == Align::Auto ? s.justify_items : cs.justify_self;
        float iw = resolve_len(cs.width, cell_w, kUndefined);
        if (!defined(iw) && just == Align::Stretch) iw = std::max(0.0f, cell_w - ml - mr);
        if (defined(iw)) iw = clamp_size(cs, true, iw, cell_w);
        float h = cs.height.unit == LengthUnit::Percent ? kUndefined : resolve_len(cs.height, ref_h, kUndefined);
        if (!defined(h) && cs.aspect_ratio > 0.0f && defined(iw)) h = iw / cs.aspect_ratio;
        if (!defined(h)) h = content_size(ctx, *it.e, false, defined(iw) ? iw : cell_w, kUndefined, true, false);
        h = clamp_size(cs, false, h, ref_h);
        return h + mt + mb;
    };
    for (const GridItem& it : items) {
        if (it.row_span == 1 && (rows[it.row].has_intrinsic_min || rows[it.row].has_intrinsic_max)) {
            const float need = item_intrinsic_h(it);
            rows[it.row].base = std::min(rows[it.row].limit, std::max(rows[it.row].base, need));
        }
    }
    for (const GridItem& it : items) {
        if (it.row_span > 1) {
            std::size_t flex_cnt = 0;
            for (std::size_t r = it.row; r < it.row + it.row_span; ++r)
                if (!rows[r].collapsed && (rows[r].has_intrinsic_min || rows[r].has_intrinsic_max)) ++flex_cnt;
            if (flex_cnt > 0) {
                const float cur = grid_span_size(rows, it.row, it.row_span, row_gap);
                const float extra = item_intrinsic_h(it) - cur;
                if (extra > 0.0f) {
                    const float add = extra / static_cast<float>(flex_cnt);
                    for (std::size_t r = it.row; r < it.row + it.row_span; ++r)
                        if (!rows[r].collapsed && (rows[r].has_intrinsic_min || rows[r].has_intrinsic_max))
                            rows[r].base = std::min(rows[r].limit, rows[r].base + add);
                }
            }
        }
    }
    if (defined(inner_h)) {
        for (const bool tall : {false, true})
            for (const GridItem& it : items) {
                if ((it.row_span > 1) != tall || !spans_flexible(rows, it.row, it.row_span)) continue;
                const ComputedStyle& cs = it.e->style();
                const bool open_height = cs.height.is_auto() || cs.height.unit == LengthUnit::Percent;
                const float need = open_height && cs.overflow != Overflow::Visible ? clamp_size(cs, false, cs.vertical_padding_border(), inner_h) + margin_of(cs, 0, inner_h) + margin_of(cs, 2, inner_h) : item_intrinsic_h(it);
                raise_flexible_tracks(rows, it.row, it.row_span, row_gap, need);
            }
        resolve_grid_fr_and_maximize(rows, inner_h, row_gap);
    } else {
        float flex_factor = 0.0f;
        for (const GridItem& it : items) {
            float fr_sum = 0.0f, fixed_sum = 0.0f;
            for (std::size_t r = it.row; r < it.row + it.row_span; ++r) {
                if (rows[r].fr > 0.0f) fr_sum += rows[r].fr;
                else fixed_sum += rows[r].base;
            }
            if (fr_sum > 0.0f) {
                const float need = std::max(0.0f, item_intrinsic_h(it) - fixed_sum - row_gap * static_cast<float>(it.row_span - 1));
                flex_factor = std::max(flex_factor, need / std::max(1.0f, fr_sum));
            }
        }
        for (GridTrackState& t : rows) if (!t.collapsed && t.fr > 0.0f) t.base = std::max(t.base, flex_factor * t.fr);
    }

    // Track offsets with justify-content and align-content
    float total_w = total_grid_gaps(cols, col_gap), total_h = total_grid_gaps(rows, row_gap);
    std::size_t active_cols = 0, active_rows = 0;
    for (const GridTrackState& t : cols) if (!t.collapsed) { total_w += t.base; ++active_cols; }
    for (const GridTrackState& t : rows) if (!t.collapsed) { total_h += t.base; ++active_rows; }

    float x_off = 0.0f, x_extra_gap = 0.0f;
    if (defined(inner_w) && active_cols > 0) {
        const float free = std::max(0.0f, inner_w - total_w);
        switch (s.justify_content) {
            case Justify::FlexStart: break;
            case Justify::FlexEnd: x_off = free; break;
            case Justify::Center: x_off = free / 2.0f; break;
            case Justify::SpaceBetween: x_extra_gap = active_cols > 1 ? free / static_cast<float>(active_cols - 1) : 0.0f; break;
            case Justify::SpaceAround: x_extra_gap = free / static_cast<float>(active_cols); x_off = x_extra_gap / 2.0f; break;
            case Justify::SpaceEvenly: x_extra_gap = free / static_cast<float>(active_cols + 1); x_off = x_extra_gap; break;
        }
    }
    float y_off = 0.0f, y_extra_gap = 0.0f;
    if (defined(inner_h) && active_rows > 0) {
        const float free = std::max(0.0f, inner_h - total_h);
        switch (s.align_content) {
            case AlignContent::FlexStart: break;
            case AlignContent::FlexEnd: y_off = free; break;
            case AlignContent::Center: y_off = free / 2.0f; break;
            case AlignContent::SpaceBetween: y_extra_gap = active_rows > 1 ? free / static_cast<float>(active_rows - 1) : 0.0f; break;
            case AlignContent::SpaceAround: y_extra_gap = free / static_cast<float>(active_rows); y_off = y_extra_gap / 2.0f; break;
            case AlignContent::SpaceEvenly: y_extra_gap = free / static_cast<float>(active_rows + 1); y_off = y_extra_gap; break;
            case AlignContent::Stretch: {
                std::size_t auto_cnt = 0;
                for (const GridTrackState& t : rows) if (!t.collapsed && !t.spec.is_minmax && t.spec.min_breadth.unit == GridTrackUnit::Auto) ++auto_cnt;
                if (auto_cnt > 0 && free > 0.0f) {
                    const float add = free / static_cast<float>(auto_cnt);
                    for (GridTrackState& t : rows) if (!t.collapsed && !t.spec.is_minmax && t.spec.min_breadth.unit == GridTrackUnit::Auto) t.base += add;
                    total_h += free;
                }
                break;
            }
        }
    }

    std::vector<float> col_x(cols.size(), x_off), row_y(rows.size(), y_off);
    {
        float p = x_off;
        bool seen = false;
        for (std::size_t c = 0; c < cols.size(); ++c) {
            if (!cols[c].collapsed && seen) p += col_gap + x_extra_gap;
            col_x[c] = p;
            if (!cols[c].collapsed) { p += cols[c].base; seen = true; }
        }
    }
    {
        float p = y_off;
        bool seen = false;
        for (std::size_t r = 0; r < rows.size(); ++r) {
            if (!rows[r].collapsed && seen) p += row_gap + y_extra_gap;
            row_y[r] = p;
            if (!rows[r].collapsed) { p += rows[r].base; seen = true; }
        }
    }

    // Place each item inside its grid area
    for (const GridItem& it : items) {
        const ComputedStyle& cs = it.e->style();
        const float ax = col_x[it.col];
        const float ay = row_y[it.row];
        const std::size_t last_c = it.col + it.col_span - 1;
        const std::size_t last_r = it.row + it.row_span - 1;
        const float aw = (col_x[last_c] + (cols[last_c].collapsed ? 0.0f : cols[last_c].base)) - ax;
        const float ah = (row_y[last_r] + (rows[last_r].collapsed ? 0.0f : rows[last_r].base)) - ay;
        const float ml = margin_of(cs, 3, aw), mr = margin_of(cs, 1, aw);
        const float mt = margin_of(cs, 0, ah), mb = margin_of(cs, 2, ah);
        const bool aml = cs.margin[3].is_auto(), amr = cs.margin[1].is_auto();
        const bool amt = cs.margin[0].is_auto(), amb = cs.margin[2].is_auto();
        const Align just = cs.justify_self == Align::Auto ? s.justify_items : cs.justify_self;
        const Align al = cs.align_self == Align::Auto ? s.align_items : cs.align_self;

        float iw = resolve_len(cs.width, aw, kUndefined);
        float ih = resolve_len(cs.height, ah, kUndefined);
        if (cs.aspect_ratio > 0.0f) {
            if (defined(iw) && !defined(ih)) ih = clamp_size(cs, false, clamp_size(cs, true, iw, aw) / cs.aspect_ratio, ah);
            else if (!defined(iw) && defined(ih)) iw = clamp_size(cs, true, clamp_size(cs, false, ih, ah) * cs.aspect_ratio, aw);
            else if (!defined(iw) && !defined(ih)) {
                if (just == Align::Stretch && !aml && !amr) {
                    iw = clamp_size(cs, true, std::max(0.0f, aw - ml - mr), aw);
                    ih = clamp_size(cs, false, iw / cs.aspect_ratio, ah);
                } else if (al == Align::Stretch && !amt && !amb) {
                    ih = clamp_size(cs, false, std::max(0.0f, ah - mt - mb), ah);
                    iw = clamp_size(cs, true, ih * cs.aspect_ratio, aw);
                }
            }
        }
        if (!defined(iw)) iw = (just == Align::Stretch && !aml && !amr) ? std::max(0.0f, aw - ml - mr) : content_size(ctx, *it.e, true, aw, defined(ih) ? ih : ah, false, defined(ih));
        iw = clamp_size(cs, true, iw, aw);
        if (!defined(ih)) ih = (al == Align::Stretch && !amt && !amb) ? std::max(0.0f, ah - mt - mb) : content_size(ctx, *it.e, false, iw, ah, true, false);
        ih = clamp_size(cs, false, ih, ah);

        const float free_x = aw - iw - ml - mr;
        float ix = ax + ml;
        if (aml && amr) ix = ax + ml + std::max(0.0f, free_x) / 2.0f;
        else if (aml) ix = ax + ml + std::max(0.0f, free_x);
        else if (!amr) {
            if (just == Align::Center) ix = ax + ml + free_x / 2.0f;
            else if (just == Align::FlexEnd) ix = ax + ml + free_x;
        }
        const float free_y = ah - ih - mt - mb;
        float iy = ay + mt;
        if (amt && amb) iy = ay + mt + std::max(0.0f, free_y) / 2.0f;
        else if (amt) iy = ay + mt + std::max(0.0f, free_y);
        else if (!amb) {
            if (al == Align::Center) iy = ay + mt + free_y / 2.0f;
            else if (al == Align::FlexEnd) iy = ay + mt + free_y;
        }
        float* used = it.e->box().margin;
        used[0] = amt ? iy - ay : mt;
        used[1] = amr ? std::max(0.0f, aw - (ix - ax) - iw) : mr;
        used[2] = amb ? std::max(0.0f, ah - (iy - ay) - ih) : mb;
        used[3] = aml ? ix - ax : ml;
        layout_node(ctx, *it.e, iw, ih, inner_x + ix, inner_y + iy);
    }

    box.content_width = total_w;
    box.content_height = total_h;
    if (!defined(width) && defined(height) && s.aspect_ratio > 0.0f) box.rect.width = clamp_size(s, true, height * s.aspect_ratio, kUndefined);
    else if (!defined(width)) box.rect.width = clamp_size(s, true, box.content_width + s.horizontal_padding_border(), kUndefined);
    if (!defined(height) && defined(width) && s.aspect_ratio > 0.0f) box.rect.height = clamp_size(s, false, width / s.aspect_ratio, kUndefined);
    else if (!defined(height)) box.rect.height = clamp_size(s, false, box.content_height + s.vertical_padding_border(), kUndefined);
    const float iw = defined(inner_w) ? inner_w : std::max(0.0f, box.rect.width - s.horizontal_padding_border());
    const float ih = defined(inner_h) ? inner_h : std::max(0.0f, box.rect.height - s.vertical_padding_border());
    const float pw = std::max(0.0f, box.rect.width - s.border_width[1] - s.border_width[3]);
    const float ph = std::max(0.0f, box.rect.height - s.border_width[0] - s.border_width[2]);
    for (Element* a : absolutes) {
        if (a->control_part()) position_absolute(ctx, *a, iw, ih, inner_x, inner_y, 0, 0);
        else position_absolute(ctx, *a, pw, ph, s.border_width[3], s.border_width[0], s.padding[3], s.padding[0]);
    }
    if (items.empty() && box.baseline == 0) box.baseline = box.rect.height;
}

void layout_node(Ctx& ctx, Element& e, float width, float height, float x, float y) {
    ++ctx.stats.elements;
    const ComputedStyle& s = e.style();
    LayoutBox& box = e.box();
    box.rect = Rect{x, y, defined(width) ? width : 0, defined(height) ? height : 0};
    box.text_width = -1;
    const bool horizontal = s.flex_direction == FlexDirection::Row || s.flex_direction == FlexDirection::RowReverse;
    const bool reverse = s.flex_direction == FlexDirection::RowReverse || s.flex_direction == FlexDirection::ColumnReverse;
    const float inner_x = s.padding[3] + s.border_width[3], inner_y = s.padding[0] + s.border_width[0];
    const float inner_w = defined(width) ? std::max(0.0f, width - s.horizontal_padding_border()) : kUndefined;
    const float inner_h = defined(height) ? std::max(0.0f, height - s.vertical_padding_border()) : kUndefined;
    const float main_avail = horizontal ? inner_w : inner_h;
    const float cross_avail = horizontal ? inner_h : inner_w;
    for (const ElementPtr& c : e.children()) resolve_padding(*c, inner_w, ctx.grid);

    if (e.virtual_list()) {
        const float row_width = defined(inner_w) ? inner_w : 0;
        box.content_width = row_width;
        box.content_height = static_cast<float>(e.item_count()) * e.fixed_row_height();
        for (const ElementPtr& row : e.children())
            layout_node(ctx, *row, row_width, e.fixed_row_height(), inner_x, inner_y + static_cast<float>(row->row_index()) * e.fixed_row_height());
        return;
    }
    if (s.display == Display::Grid) {
        layout_grid(ctx, e, width, height);
        return;
    }
    const float main_gap = horizontal ? resolve_gap(s.column_gap, inner_w) : resolve_gap(s.row_gap, inner_h);
    const float cross_gap_base = horizontal ? resolve_gap(s.row_gap, inner_h) : resolve_gap(s.column_gap, inner_w);

    // a wrapping container is multi-line even with one line: its items stretch to their line, not to the container
    const bool multi_line = s.flex_wrap != FlexWrap::NoWrap;
    // CSS Flexbox 4.5: the content-based minimum, capped by a definite main size and by the maximum
    auto ensure_min = [&](Item& it) {
        if (it.min_ready) return;
        it.min_ready = true;
        const ComputedStyle& cs = it.e->style();
        const bool has_cross = defined(it.measure_cross);
        // a leaf keeps the measurement of its base size: the probe at zero width must not replace it
        const float saved_w = it.e->box().measured_width, saved_h = it.e->box().measured_height, saved_baseline = it.e->box().baseline;
        float min_content = horizontal ? content_size(ctx, *it.e, true, it.e->style().horizontal_padding_border() + kMinContentProbe, it.measure_cross, true, has_cross) : (it.content_base ? it.base : content_size(ctx, *it.e, false, it.measure_cross, kUndefined, has_cross, false));
        const Length& main_len = horizontal ? cs.width : cs.height;
        const float main_ref = horizontal ? inner_w : inner_h;
        it.e->box().measured_width = saved_w; it.e->box().measured_height = saved_h; it.e->box().baseline = saved_baseline;
        if (!main_len.is_auto() && !(main_len.unit == LengthUnit::Percent && !defined(main_ref))) min_content = std::min(min_content, main_len.resolve(defined(main_ref) ? main_ref : 0, 0));
        it.min_main = std::min(min_content, it.max_main);
    };
    const Deeper level(ctx);
    Frame& frame = ctx.frame();
    std::vector<Item>& items = frame.items;
    std::vector<Element*>& absolutes = frame.absolutes;
    items.clear();
    absolutes.clear();
    for (const ElementPtr& c : e.children()) {
        if (c->style().display == Display::None) { c->box().rect = Rect{}; c->box().world = Rect{}; continue; }
        if (c->style().position == Position::Absolute) { absolutes.push_back(c.get()); continue; }
        const ComputedStyle& cs = c->style();
        Item it{};
        it.e = c.get();
        const float ref_w = defined(inner_w) ? inner_w : 0;
        it.main_margin_start = margin_of(cs, horizontal ? 3 : 0, ref_w); it.main_margin_end = margin_of(cs, horizontal ? 1 : 2, ref_w);
        it.cross_margin_start = margin_of(cs, horizontal ? 0 : 3, ref_w); it.cross_margin_end = margin_of(cs, horizontal ? 2 : 1, ref_w);
        it.auto_main_start = cs.margin[horizontal ? 3 : 0].is_auto(); it.auto_main_end = cs.margin[horizontal ? 1 : 2].is_auto();
        it.auto_cross_start = cs.margin[horizontal ? 0 : 3].is_auto(); it.auto_cross_end = cs.margin[horizontal ? 2 : 1].is_auto();
        // flex base size: flex-basis, else the main size property, else the content size
        const Length& main_len = horizontal ? cs.width : cs.height;
        const float main_ref = horizontal ? inner_w : inner_h;
        const float cross_ref = horizontal ? inner_h : inner_w;
        const Length& cross_len = horizontal ? cs.height : cs.width;
        float cross_def = resolve_len(cross_len, cross_ref, kUndefined);
        const bool ratio_locks_cross = cs.aspect_ratio > 0.0f && !main_len.is_auto() && cs.align_self == Align::Auto;
        const bool stretch_cross = !multi_line && !ratio_locks_cross && (cs.align_self == Align::Auto ? s.align_items : cs.align_self) == Align::Stretch && cross_len.is_auto() && defined(cross_avail);
        if (!defined(cross_def) && stretch_cross) cross_def = std::max(0.0f, cross_avail - it.cross_margin_start - it.cross_margin_end);
        // a set or stretched cross size obeys the item's min and max, as the size it is laid out at
        if (defined(cross_def)) cross_def = clamp_size(cs, !horizontal, cross_def, cross_ref);
        // the cross space inside the item's margins: a text measured wider than it is laid out wraps to fewer lines than it paints
        float child_cross = horizontal && c->type() == "InputGlyph"
            ? (defined(cross_def) ? cross_def : kUndefined)
            : (defined(cross_def) ? cross_def : (defined(cross_avail) ? std::max(0.0f, cross_avail - it.cross_margin_start - it.cross_margin_end) : kUndefined));
        // CSS Flexbox 9.2.3: a column item's height is measured at its fit-content width within its min and max width
        it.fit_cross = kUndefined;
        if (!horizontal && !defined(cross_def) && (!cs.min_width.is_auto() || !cs.max_width.is_auto())) {
            const float probe = defined(child_cross) && !measured_leaf(*c) ? content_size(ctx, *c, true, kUndefined, kUndefined, false, false) : kUndefined;
            const float fit = defined(probe) && probe <= child_cross ? probe : content_size(ctx, *c, true, child_cross, kUndefined, defined(child_cross), false);
            const float clamped = clamp_size(cs, true, fit, cross_ref);
            if (clamped != fit) child_cross = it.fit_cross = clamped;
        }
        if (!cs.flex_basis.is_auto() && !(cs.flex_basis.unit == LengthUnit::Percent && !defined(main_ref))) it.base = cs.flex_basis.resolve(defined(main_ref) ? main_ref : 0, 0);
        else if (!main_len.is_auto() && !(main_len.unit == LengthUnit::Percent && !defined(main_ref))) it.base = main_len.resolve(defined(main_ref) ? main_ref : 0, 0);
        else if (cs.aspect_ratio > 0.0f && defined(cross_def)) it.base = horizontal ? cross_def * cs.aspect_ratio : cross_def / cs.aspect_ratio;
        else { it.content_base = true; it.base = content_size(ctx, *c, horizontal, horizontal ? (defined(main_avail) ? main_avail : kUndefined) : child_cross, horizontal ? child_cross : (defined(main_avail) ? main_avail : kUndefined), horizontal ? false : defined(child_cross), horizontal ? defined(child_cross) : false); }
        it.max_main = (horizontal ? cs.max_width : cs.max_height).is_auto() ? std::numeric_limits<float>::infinity() : resolve_len(horizontal ? cs.max_width : cs.max_height, main_ref, std::numeric_limits<float>::infinity());
        it.measure_cross = child_cross;
        // automatic minimum size: an explicit flex-basis or size needs it now, a content-based base only when shrinking
        it.auto_min = (horizontal ? cs.min_width : cs.min_height).is_auto() && cs.overflow == Overflow::Visible;
        it.min_main = it.auto_min ? 0 : resolve_len(horizontal ? cs.min_width : cs.min_height, main_ref, 0);
        it.min_ready = !it.auto_min;
        if (it.auto_min && !it.content_base) ensure_min(it);
        it.hypothetical = std::clamp(it.base, it.min_main, it.max_main);
        it.cross = cross_def;
        items.push_back(it);
    }

    // flex lines
    Lines& lines = frame.lines;
    lines.clear();
    const bool wrap = s.flex_wrap != FlexWrap::NoWrap && defined(main_avail);
    {
        std::size_t begin = 0;
        float used = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const float outer = items[i].hypothetical + items[i].main_margin_start + items[i].main_margin_end;
            const float add_gap = lines.items.size() > begin ? main_gap : 0.0f;
            if (wrap && lines.items.size() > begin && used + add_gap + outer > main_avail + 0.001f) { lines.ranges.emplace_back(begin, lines.items.size()); begin = lines.items.size(); used = 0; }
            used += (lines.items.size() > begin ? main_gap : 0.0f) + outer;
            lines.items.push_back(i);
        }
        if (lines.items.size() > begin || items.empty()) lines.ranges.emplace_back(begin, lines.items.size());
    }
    if (s.flex_wrap == FlexWrap::WrapReverse) std::reverse(lines.ranges.begin(), lines.ranges.end());

    // resolve flexible lengths per line
    std::vector<float>& line_cross = frame.line_cross;
    line_cross.assign(lines.size(), 0);
    float max_main_extent = 0;
    for (std::size_t li = 0; li < lines.size(); ++li) {
        const std::span<const std::size_t> line = lines[li];
        const float line_gaps = line.size() > 1 ? main_gap * static_cast<float>(line.size() - 1) : 0.0f;
        float outer_sum = line_gaps;
        for (const std::size_t i : line) outer_sum += items[i].hypothetical + items[i].main_margin_start + items[i].main_margin_end;
        const float container_main = defined(main_avail) ? main_avail : outer_sum;
        const bool grow = outer_sum < container_main;
        if (!grow) for (const std::size_t i : line) ensure_min(items[i]);
        for (const std::size_t i : line) { items[i].target = items[i].hypothetical; items[i].frozen = (grow ? items[i].e->style().flex_grow : items[i].e->style().flex_shrink) == 0 || (grow ? items[i].base > items[i].hypothetical : items[i].base < items[i].hypothetical); if (items[i].frozen) items[i].target = items[i].hypothetical; }
        for (int iteration = 0; iteration < 32; ++iteration) {
            float free = container_main - line_gaps;
            float factor_sum = 0, scaled_sum = 0;
            for (const std::size_t i : line) { free -= items[i].main_margin_start + items[i].main_margin_end + (items[i].frozen ? items[i].target : items[i].base); if (!items[i].frozen) { const float f = grow ? items[i].e->style().flex_grow : items[i].e->style().flex_shrink; factor_sum += f; scaled_sum += f * items[i].base; } }
            bool any = false;
            for (const std::size_t i : line) if (!items[i].frozen) any = true;
            if (!any) break;
            if (grow && factor_sum < 1 && factor_sum > 0) free *= factor_sum;
            float total_violation = 0;
            for (const std::size_t i : line) {
                if (items[i].frozen) continue;
                const float f = grow ? items[i].e->style().flex_grow : items[i].e->style().flex_shrink;
                float size;
                if (grow) size = factor_sum > 0 ? items[i].base + free * (f / factor_sum) : items[i].base;
                else size = scaled_sum > 0 ? items[i].base + free * (f * items[i].base / scaled_sum) : items[i].base;
                const float clamped = std::clamp(size, items[i].min_main, items[i].max_main);
                total_violation += clamped - size;
                items[i].target = clamped;
                items[i].baseline = size;  // scratch: the unclamped size
            }
            if (std::fabs(total_violation) < 0.001f) { for (const std::size_t i : line) items[i].frozen = true; break; }
            for (const std::size_t i : line) { if (items[i].frozen) continue; const float v = items[i].target - items[i].baseline; if ((total_violation > 0 && v > 0) || (total_violation < 0 && v < 0)) items[i].frozen = true; }
        }
        // main axis positions: justify-content and auto margins
        float used = line_gaps;
        int auto_margins = 0;
        for (const std::size_t i : line) { used += items[i].target + items[i].main_margin_start + items[i].main_margin_end; auto_margins += (items[i].auto_main_start ? 1 : 0) + (items[i].auto_main_end ? 1 : 0); }
        const float free = std::max(0.0f, container_main - used);
        // centred or end-packed items that overflow the line overflow both edges or the start (CSS Flexbox 1, 8.2)
        const float overflow = std::min(0.0f, container_main - used);
        float offset = 0, gap = 0;
        if (auto_margins > 0) { const float share = free / static_cast<float>(auto_margins); for (const std::size_t i : line) { if (items[i].auto_main_start) items[i].main_margin_start += share; if (items[i].auto_main_end) items[i].main_margin_end += share; } }
        else {
            const std::size_t n = line.size();
            switch (s.justify_content) {
                case Justify::FlexStart: break;
                case Justify::FlexEnd: offset = free + overflow; break;
                case Justify::Center: offset = (free + overflow) / 2; break;
                case Justify::SpaceBetween: gap = n > 1 ? free / static_cast<float>(n - 1) : 0; break;
                case Justify::SpaceAround: gap = n > 0 ? free / static_cast<float>(n) : 0; offset = gap / 2; break;
                case Justify::SpaceEvenly: gap = free / static_cast<float>(n + 1); offset = gap; break;
            }
        }
        float pos = offset;
        float extent = 0;
        for (std::size_t k = 0; k < line.size(); ++k) {
            const std::size_t i = line[reverse ? line.size() - 1 - k : k];
            Item& it = items[i];
            pos += it.main_margin_start;
            it.base = pos;  // reuse: main position
            pos += it.target + it.main_margin_end + main_gap + gap;
            extent = pos;
        }
        max_main_extent = std::max(max_main_extent, extent - (line.empty() ? 0 : main_gap + gap));
        // cross size of the line: lay the children out at their target main size to learn their cross size
        float cross_max = 0;
        for (const std::size_t i : line) {
            Item& it = items[i];
            float cross = it.cross;
            // a content height kept at its main size was measured at this width
            if (!defined(cross) && defined(it.fit_cross) && it.content_base && it.target == it.hypothetical) cross = it.fit_cross;
            if (!defined(cross)) {
                if (it.e->style().aspect_ratio > 0.0f) {
                    cross = horizontal ? (it.target / it.e->style().aspect_ratio) : (it.target * it.e->style().aspect_ratio);
                } else {
                    const float cw = horizontal ? it.target : (defined(cross_avail) ? cross_avail - it.cross_margin_start - it.cross_margin_end : kUndefined);
                    // an unstretched container is as wide as its content: laid out at the full width, its centred or end-packed children would count their offset
                    const float fit = !horizontal && defined(cw) && !measured_leaf(*it.e) ? content_size(ctx, *it.e, true, kUndefined, it.target, false, true) : kUndefined;
                    if (defined(fit) && fit <= cw) cross = fit;
                    else cross = content_size(ctx, *it.e, !horizontal, horizontal ? it.target : (defined(cw) ? cw : kUndefined), horizontal ? (defined(cross_avail) ? cross_avail : kUndefined) : it.target, horizontal ? true : defined(cw), horizontal ? false : true);
                }
                cross = clamp_size(it.e->style(), !horizontal, cross, cross_avail);
            }
            it.cross = cross;
            cross_max = std::max(cross_max, cross + it.cross_margin_start + it.cross_margin_end);
        }
        line_cross[li] = cross_max;
    }
    // single line without wrap: the line is the container's cross size, so a larger item centres or ends past both edges (CSS Flexbox 1, 9.4)
    const float cross_gaps_total = lines.size() > 1 ? cross_gap_base * static_cast<float>(lines.size() - 1) : 0.0f;
    float lines_total = cross_gaps_total;
    for (const float c : line_cross) lines_total += c;
    if (lines.size() == 1 && defined(cross_avail) && !multi_line) lines_total = std::max(line_cross[0], cross_avail), line_cross[0] = cross_avail;
    float cross_offset = 0, cross_gap = 0;
    if (defined(cross_avail) && multi_line && lines.size() > 0) {
        const float free = std::max(0.0f, cross_avail - lines_total);
        switch (s.align_content) {
            case AlignContent::FlexStart: break;
            case AlignContent::FlexEnd: cross_offset = free; break;
            case AlignContent::Center: cross_offset = free / 2; break;
            case AlignContent::SpaceBetween: cross_gap = lines.size() > 1 ? free / static_cast<float>(lines.size() - 1) : 0; break;
            case AlignContent::SpaceAround: cross_gap = free / static_cast<float>(lines.size()); cross_offset = cross_gap / 2; break;
            case AlignContent::SpaceEvenly: cross_gap = free / static_cast<float>(lines.size() + 1); cross_offset = cross_gap; break;
            case AlignContent::Stretch: for (float& c : line_cross) c += free / static_cast<float>(lines.size()); break;
        }
    }
    // place
    float line_pos = cross_offset;
    float content_main = 0, content_cross = 0;
    for (std::size_t li = 0; li < lines.size(); ++li) {
        const float lc = line_cross[li];
        for (const std::size_t i : lines[li]) {
            Item& it = items[i];
            const ComputedStyle& cs = it.e->style();
            Align align = cs.align_self == Align::Auto ? s.align_items : cs.align_self;
            float cross_size = it.cross;
            float cross_pos = line_pos;
            const float free = lc - cross_size - it.cross_margin_start - it.cross_margin_end;
            if (it.auto_cross_start && it.auto_cross_end) cross_pos += it.cross_margin_start + free / 2;
            else if (it.auto_cross_start) cross_pos += it.cross_margin_start + free;
            else {
                switch (align) {
                    case Align::Stretch: if ((horizontal ? cs.height : cs.width).is_auto() && !(cs.aspect_ratio > 0.0f && !(horizontal ? cs.width : cs.height).is_auto() && cs.align_self == Align::Auto)) cross_size = clamp_size(cs, !horizontal, lc - it.cross_margin_start - it.cross_margin_end, cross_avail); cross_pos += it.cross_margin_start; break;
                    case Align::FlexEnd: cross_pos += it.cross_margin_start + free; break;
                    case Align::Center: cross_pos += it.cross_margin_start + free / 2; break;
                    default: cross_pos += it.cross_margin_start; break;
                }
            }
            const float cw = horizontal ? it.target : cross_size, ch = horizontal ? cross_size : it.target;
            const float cx = inner_x + (horizontal ? it.base : cross_pos), cy = inner_y + (horizontal ? cross_pos : it.base);
            float* used = it.e->box().margin;
            used[horizontal ? 3 : 0] = it.main_margin_start;
            used[horizontal ? 1 : 2] = it.main_margin_end;
            used[horizontal ? 0 : 3] = it.auto_cross_start ? cross_pos - line_pos : it.cross_margin_start;
            used[horizontal ? 2 : 1] = it.auto_cross_end ? std::max(0.0f, lc - (cross_pos - line_pos) - cross_size) : it.cross_margin_end;
            layout_node(ctx, *it.e, cw, ch, cx, cy);
            content_main = std::max(content_main, (horizontal ? cx + cw : cy + ch) - (horizontal ? inner_x : inner_y) + it.main_margin_end);
            content_cross = std::max(content_cross, (horizontal ? cy + ch : cx + cw) - (horizontal ? inner_y : inner_x) + it.cross_margin_end);
        }
        line_pos += lc + cross_gap_base + cross_gap;
    }
    box.content_width = horizontal ? content_main : content_cross;
    box.content_height = horizontal ? content_cross : content_main;
    if (items.empty() && (!e.children().empty() || !e.display_text().empty())) {
        // a leaf with text: its measured size is its content
        if (e.box().measured_width > 0 || e.box().measured_height > 0) { box.content_width = e.box().measured_width; box.content_height = e.box().measured_height; }
    }
    // a container without a definite size takes its content
    if (!defined(width) && defined(height) && s.aspect_ratio > 0.0f) box.rect.width = clamp_size(s, true, height * s.aspect_ratio, kUndefined);
    else if (!defined(width)) box.rect.width = clamp_size(s, true, box.content_width + s.horizontal_padding_border(), kUndefined);
    if (!defined(height) && defined(width) && s.aspect_ratio > 0.0f) box.rect.height = clamp_size(s, false, width / s.aspect_ratio, kUndefined);
    else if (!defined(height)) box.rect.height = clamp_size(s, false, box.content_height + s.vertical_padding_border(), kUndefined);
    const float iw = defined(inner_w) ? inner_w : std::max(0.0f, box.rect.width - s.horizontal_padding_border());
    const float ih = defined(inner_h) ? inner_h : std::max(0.0f, box.rect.height - s.vertical_padding_border());
    const float pw = std::max(0.0f, box.rect.width - s.border_width[1] - s.border_width[3]);
    const float ph = std::max(0.0f, box.rect.height - s.border_width[0] - s.border_width[2]);
    for (Element* a : absolutes) {
        if (a->control_part()) position_absolute(ctx, *a, iw, ih, inner_x, inner_y, 0, 0);
        else position_absolute(ctx, *a, pw, ph, s.border_width[3], s.border_width[0], s.padding[3], s.padding[0]);
    }
    // leaf baseline default
    if (items.empty() && box.baseline == 0) box.baseline = box.rect.height;
}

enum class ToPixel { Nearest, Up, Down };

// a value at a whole pixel: a ten-thousandth of a pixel is no distance, and a half rounds up
double whole_pixel(double pixels, ToPixel to) noexcept {
    constexpr double none = 1e-4;
    if (to == ToPixel::Up) return std::ceil(pixels - none);
    if (to == ToPixel::Down) return std::floor(pixels + none);
    return std::floor(pixels + 0.5 + none);
}

// every edge stands on a pixel, a size is the distance of its edges; a text's box covers every pixel it touches, so no glyph is cut
void round_to_grid(Element& e, double parent_left, double parent_top, double pixels) {
    Rect& r = e.box().rect;
    const bool text = measured_leaf(e);
    // the width the text was measured with, kept before the edges move to whole pixels
    if (text) e.box().text_width = std::max(0.0f, r.width - e.style().horizontal_padding_border());
    const ToPixel near_edge = text ? ToPixel::Down : ToPixel::Nearest;
    const auto snap_axis = [&](double parent, float& start, float& size) {
        const double from = parent + static_cast<double>(start), extent = static_cast<double>(size) * pixels;
        const ToPixel far_edge = !text ? ToPixel::Nearest : std::fabs(extent - std::round(extent)) < 1e-4 ? ToPixel::Down : ToPixel::Up;
        const float end = static_cast<float>(whole_pixel((from + static_cast<double>(size)) * pixels, far_edge) / pixels);
        size = end - static_cast<float>(whole_pixel(from * pixels, near_edge) / pixels);
        start = static_cast<float>(whole_pixel(static_cast<double>(start) * pixels, near_edge) / pixels);
        return from;
    };
    const double left = snap_axis(parent_left, r.x, r.width), top = snap_axis(parent_top, r.y, r.height);
    for (const ElementPtr& c : e.children()) if (c->style().display != Display::None) round_to_grid(*c, left, top, pixels);
}

void resolve_world(Element& e, float px, float py) {
    LayoutBox& b = e.box();
    const ComputedStyle& s = e.style();
    const float tx = s.translate_x.resolve(b.rect.width), ty = s.translate_y.resolve(b.rect.height);  // translate moves paint and picking, not the layout
    b.world = Rect{px + b.rect.x + tx, py + b.rect.y + ty, b.rect.width, b.rect.height};
    if (const auto* placement = e.placement()) {
        b.world.x = placement->x;
        b.world.y = placement->y;
    }
    // a scroll view's offset moves its content, not its scrollers
    for (const ElementPtr& c : e.children()) {
        const bool fixed = c->has_class("jage-scroller");
        resolve_world(*c, b.world.x - (fixed ? 0 : b.scroll_x), b.world.y - (fixed ? 0 : b.scroll_y));
    }
}
}  // namespace

void Element::set_placement(Placement value) noexcept {
    if (placed_ && placement_ == value) return;
    placed_ = true;
    placement_ = value;
    resolve_world(*this, 0, 0);
    mark_paint_dirty();
}

void Element::clear_placement() noexcept {
    if (!placed_) return;
    placed_ = false;
    const auto* p = parent();
    const float x = p ? p->box().world.x - p->box().scroll_x : 0;
    const float y = p ? p->box().world.y - p->box().scroll_y : 0;
    resolve_world(*this, x, y);
    mark_paint_dirty();
}

float round_to_pixel_grid(double value, double pixels_per_point) noexcept { return static_cast<float>(whole_pixel(value * pixels_per_point, ToPixel::Nearest) / pixels_per_point); }

float text_wrap_width(const Element& element) noexcept {
    const float own = element.box().text_width;
    return own >= 0.0f ? own : std::max(0.0f, element.box().rect.width - element.style().horizontal_padding_border());
}

Element* enclosing_scroll_view(const Element& element) noexcept {
    for (Element* p = element.parent(); p != nullptr; p = p->parent()) {
        if (p->type() == "ScrollView") return p;
        if (p->virtual_list() || p->multiline() || p->style().overflow == Overflow::Scroll) return nullptr;
    }
    return nullptr;
}

LayoutScratch::LayoutScratch() : impl_(std::make_unique<Impl>()) {}
LayoutScratch::~LayoutScratch() = default;
LayoutScratch::LayoutScratch(LayoutScratch&&) noexcept = default;
LayoutScratch& LayoutScratch::operator=(LayoutScratch&&) noexcept = default;
std::size_t LayoutScratch::bytes() const noexcept {
    std::size_t n = impl_->measured.bytes() + impl_->extents.bytes() + impl_->code_points.capacity() * sizeof(char32_t) + impl_->frames.capacity() * sizeof(void*);
    for (const auto& f : impl_->frames)
        n += sizeof(Frame) + f->items.capacity() * sizeof(Item) + f->absolutes.capacity() * sizeof(Element*) + f->lines.items.capacity() * sizeof(std::size_t) +
             f->lines.ranges.capacity() * sizeof(std::pair<std::size_t, std::size_t>) + f->line_cross.capacity() * sizeof(float);
    return n;
}

std::uint64_t LayoutScratch::cache_lookups() const noexcept { return impl_->measured.lookups() + impl_->extents.lookups(); }
std::uint64_t LayoutScratch::cache_probes() const noexcept { return impl_->measured.probes() + impl_->extents.probes(); }

LayoutStats layout(Element& root, float width, float height, const MeasureFunction& measure, float pixels_per_point) {
    LayoutScratch scratch;
    return layout(root, width, height, measure, pixels_per_point, scratch);
}

LayoutStats layout(Element& root, float width, float height, const MeasureFunction& measure, float pixels_per_point, LayoutScratch& scratch) {
    scratch.impl_->measured.clear();
    scratch.impl_->extents.clear();
    Ctx ctx{&measure, pixels_per_point, {}, *scratch.impl_};
    resolve_padding(root, width, ctx.grid);
    layout_node(ctx, root, width, height, 0, 0);
    if (pixels_per_point > 0) round_to_grid(root, 0, 0, static_cast<double>(pixels_per_point));
    resolve_world(root, 0, 0);
    root.visit([](Element& e) { e.clear_layout_dirty(); });
    return ctx.stats;
}

bool point_in_rounded_rect(const Rect& r, const float rx[4], const float ry[4], float px, float py) noexcept {
    if (!r.contains(px, py)) return false;
    if (rx == nullptr || ry == nullptr) return true;
    const auto outside_corner = [](float dx, float dy, float a, float b) {
        if (dx <= 0 || dy <= 0 || a <= 0 || b <= 0) return false;
        const float u = dx / a, v = dy / b;
        return u * u + v * v > 1.0f;
    };
    if (outside_corner((r.x + rx[0]) - px, (r.y + ry[0]) - py, rx[0], ry[0])) return false;
    if (outside_corner(px - (r.x + r.width - rx[1]), (r.y + ry[1]) - py, rx[1], ry[1])) return false;
    if (outside_corner(px - (r.x + r.width - rx[2]), py - (r.y + r.height - ry[2]), rx[2], ry[2])) return false;
    if (outside_corner((r.x + rx[3]) - px, py - (r.y + r.height - ry[3]), rx[3], ry[3])) return false;
    return true;
}

namespace {
bool in_pick_margin(const Element& e, float x, float y) {
    if (!e.picking() || e.style().display == Display::None || e.style().visibility == Visibility::Hidden) return false;
    const Rect& w = e.box().world;
    const float m = e.pick_margin();
    return w.width > 0 && w.height > 0 && Rect{w.x - m, w.y - m, w.width + 2 * m, w.height + 2 * m}.contains(x, y);
}
}  // namespace

bool creates_stacking_context(const Element& e) noexcept {
    const ComputedStyle& s = e.style();
    return e.parent() == nullptr || e.placement() || !s.z_index_auto || s.opacity < 1.0f ||
           s.rotate != 0.0f || s.scale_x != 1.0f || s.scale_y != 1.0f ||
           (s.translate_x.unit != LengthUnit::Auto && s.translate_x.value != 0.0f) ||
           (s.translate_y.unit != LengthUnit::Auto && s.translate_y.value != 0.0f) ||
           s.overflow != Overflow::Visible || e.text_field();
}

bool needs_stacking_sort(const Element& sc) noexcept {
    for (const ElementPtr& child : sc.children()) {
        const ComputedStyle& cs = child->style();
        if (cs.display == Display::None) continue;
        if (!cs.z_index_auto && cs.z_index != 0) return true;
        if (!creates_stacking_context(*child) && needs_stacking_sort(*child)) return true;
    }
    return false;
}

void collect_stacking_context(const Element& sc, std::vector<StackingEntry>& out) {
    out.clear();
    std::vector<StackingEntry> neg, zero, pos;
    const auto walk = [&](auto&& self, const Element& node) -> void {
        for (const ElementPtr& child : node.children()) {
            const ComputedStyle& cs = child->style();
            if (cs.display == Display::None) continue;
            if (creates_stacking_context(*child)) {
                const std::int32_t z = cs.z_index_auto ? 0 : cs.z_index;
                const StackingEntry entry{child.get(), true, z};
                if (!cs.z_index_auto && z < 0) neg.push_back(entry);
                else if (!cs.z_index_auto && z > 0) pos.push_back(entry);
                else zero.push_back(entry);
            } else {
                zero.push_back(StackingEntry{child.get(), false, 0});
                self(self, *child);
            }
        }
    };
    walk(walk, sc);
    if (neg.size() > 1) std::stable_sort(neg.begin(), neg.end(), [](const StackingEntry& a, const StackingEntry& b) { return a.z_index < b.z_index; });
    if (pos.size() > 1) std::stable_sort(pos.begin(), pos.end(), [](const StackingEntry& a, const StackingEntry& b) { return a.z_index < b.z_index; });
    out.reserve(neg.size() + zero.size() + pos.size());
    out.insert(out.end(), neg.begin(), neg.end());
    out.insert(out.end(), zero.begin(), zero.end());
    out.insert(out.end(), pos.begin(), pos.end());
}

namespace {

// `sorted`: the context around `root` needs no order by z-index, so nor does what `root` adds to it.
Element* pick_in(Element& root JAGE_LIFETIMEBOUND, float x, float y, bool sorted) {
    if (!root.placement_visible() || root.style().display == Display::None || root.style().visibility == Visibility::Hidden) return nullptr;
    const ComputedStyle& s = root.style();
    const Rect& w = root.box().world;
    if (s.rotate != 0 || s.scale_x != 1 || s.scale_y != 1) {
        // the point in the element's own frame: rotated back, then scaled back, about its transform origin
        if (s.scale_x == 0 || s.scale_y == 0) return nullptr;
        const float cx = w.x + s.transform_origin_x.resolve(w.width), cy = w.y + s.transform_origin_y.resolve(w.height), a = -s.rotate * 0.017453292f;
        const float dx = x - cx, dy = y - cy;
        x = cx + (dx * std::cos(a) - dy * std::sin(a)) / s.scale_x;
        y = cy + (dx * std::sin(a) + dy * std::cos(a)) / s.scale_y;
    }
    float outer_r[4];
    resolve_corner_radii(s.border_radius, w.width, w.height, outer_r);
    const bool inside = point_in_rounded_rect(w, outer_r, outer_r, x, y);
    bool descend = true;
    if (s.overflow != Overflow::Visible) {
        if (!inside) return nullptr;
        const Rect pad{w.x + s.border_width[3], w.y + s.border_width[0], std::max(0.0f, w.width - s.border_width[1] - s.border_width[3]), std::max(0.0f, w.height - s.border_width[0] - s.border_width[2])};
        float irx[4], iry[4];
        inner_corner_radii(outer_r, s.border_width, w.width, w.height, irx, iry);
        descend = point_in_rounded_rect(pad, irx, iry, x, y);
    }
    if (descend) for (const ElementPtr& child : root.children()) if (child->placement_visible() && child->pick_margin() > 0 && in_pick_margin(*child, x, y)) return child.get();
    if (descend && ((sorted && !creates_stacking_context(root)) || !needs_stacking_sort(root))) {
        for (std::size_t i = root.children().size(); i-- > 0;) if (Element* hit = pick_in(*root.children()[i], x, y, true)) return hit;
    } else if (descend) {
        std::vector<StackingEntry> entries;
        collect_stacking_context(root, entries);
        for (std::size_t i = entries.size(); i-- > 0;) {
            const StackingEntry& entry = entries[i];
            Element* target = const_cast<Element*>(entry.element);
            if (target->pick_margin() > 0 && in_pick_margin(*target, x, y)) return target;
            if (entry.is_stacking_context) {
                if (Element* hit = pick_in(*target, x, y, false)) return hit;
                continue;
            }
            if (target->style().visibility != Visibility::Visible || !target->picking()) continue;
            const Rect& tw = target->box().world;
            float tr[4];
            resolve_corner_radii(target->style().border_radius, tw.width, tw.height, tr);
            if (point_in_rounded_rect(tw, tr, tr, x, y)) return target;
        }
    }
    return inside && root.picking() ? &root : nullptr;
}

}  // namespace

Element* pick(Element& root JAGE_LIFETIMEBOUND, float x, float y) { return pick_in(root, x, y, false); }

}  // namespace jage::ui
