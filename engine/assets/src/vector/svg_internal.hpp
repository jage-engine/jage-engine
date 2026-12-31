#pragma once
// Internals of the SVG reader shared between svg.cpp and svg_css.cpp; not part of the public asset API.
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/vector.hpp"
#include "jage/core/exceptions.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/platform/thread.hpp"

namespace jage::assets::svgx {

inline constexpr std::size_t kMaxXmlDepth = 512;  // elements nest at most this deep; the tree is walked with explicit stacks, never by recursion

struct XmlNode {
    XmlNode() = default;
    XmlNode(const XmlNode&) = delete;
    XmlNode& operator=(const XmlNode&) = delete;
    XmlNode(XmlNode&&) noexcept = default;
    XmlNode& operator=(XmlNode&&) noexcept = default;
    ~XmlNode();  // iterative: a 512 deep tree is freed without 512 nested destructor frames
    std::string name;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::string text;  // character data and CDATA directly inside the element, entities decoded
    std::vector<XmlNode> children;
    const XmlNode* parent = nullptr;  // set by link_parents once the tree is complete
    [[nodiscard]] const std::string* attr(std::string_view k) const JAGE_LIFETIMEBOUND { for (const auto& a : attrs) if (a.first == k) return &a.second; return nullptr; }
};
// Sets `parent` on every descendant (iteratively). The tree must not be copied or moved afterwards.
void link_parents(XmlNode& root);
// The nodes of the tree under `root`, root first, parents before children, siblings in document order (an explicit stack, no recursion).
void preorder(const XmlNode& root, std::vector<const XmlNode*>& out);

// ---- stack safety: explicit heap stacks for tree passes, `stack_has(bytes)` before each bounded recursive level.
inline constexpr std::size_t kStackMargin = std::size_t{24} << 10;  // left for the leaf work below the deepest checked level (stroking, filters, number parsing) and the runtime
[[nodiscard]] bool stack_has(std::size_t bytes) noexcept;
// The least stack seen at any check on this thread since the last reset (SIZE_MAX when none), and the checks made.
[[nodiscard]] std::size_t stack_low_water() noexcept;
[[nodiscard]] std::uint64_t stack_checks() noexcept;
void stack_reset_probe() noexcept;
// Per-level budgets in bytes between two checks, with a safety margin over the largest measured preset:
inline constexpr std::size_t kSelectorLevelBytes = std::size_t{16} << 10;   // one level of :is(), :not(), :where(), :has() or nth-child of S, parsing or matching
inline constexpr std::size_t kConditionLevelBytes = std::size_t{24} << 10;  // one level of media, supports or colour nesting
inline constexpr std::size_t kBuildLevelBytes = std::size_t{48} << 10;      // one pattern, clipPath, mask or filter built inside another (the tree walk itself is iterative)
inline constexpr std::size_t kRasterLevelBytes = std::size_t{96} << 10;     // one feImage content drawn inside a filter (the filter itself is the big frame)
inline constexpr std::size_t kSampleLevelBytes = std::size_t{8} << 10;      // one pattern sampled inside a pattern, or eight clip path tests

// The most stack every checked nesting of the format can use together, each level at its budget, plus the margin and slack.
inline constexpr std::size_t kStackWorstCase = 48 * kBuildLevelBytes + 8 * kRasterLevelBytes + 33 * kSampleLevelBytes + 17 * kSelectorLevelBytes + 17 * kConditionLevelBytes + kStackMargin + (std::size_t{256} << 10);
// Tests of the last-resort guard turn the hop off for the calling thread.
inline constinit thread_local bool g_stack_hop_disabled = false;
// Runs `f` on this thread if it has kStackWorstCase of stack, else on a new one; std::bad_alloc is carried to the caller.
template <class F>
void on_full_stack(F&& f) {
    if (g_stack_hop_disabled || platform::current_thread_stack_remaining() >= kStackWorstCase) { f(); return; }
#if JAGE_HAS_EXCEPTIONS
    struct Hop { F* f; std::exception_ptr error; } hop{&f, nullptr};
    const bool hopped = platform::run_on_thread_with_stack(kStackWorstCase, [](void* a) {
        auto* h = static_cast<Hop*>(a);
        try { (*h->f)(); } catch (...) { h->error = std::current_exception(); }
    }, &hop);
    if (!hopped) { f(); return; }
    if (hop.error) std::rethrow_exception(hop.error);
#else
    const bool hopped = platform::run_on_thread_with_stack(kStackWorstCase, [](void* a) { (*static_cast<F*>(a))(); }, &f);
    if (!hopped) f();
#endif
}

[[nodiscard]] std::string_view trim(std::string_view s JAGE_LIFETIMEBOUND);
// The number at the start of `s` in the C locale; returns the characters consumed, 0 when `s` starts with no number.
[[nodiscard]] std::size_t parse_number(std::string_view s, float& out);
// <style type="..."> is CSS when the type is empty or text/css (parameters after `;` ignored).
[[nodiscard]] bool style_type_is_css(std::string_view type);
// ---- CSS Conditional 3 and Media Queries 4 against the viewport of the root svg (viewBox size, else width and height).
struct MediaEnv {
    float width = 100, height = 100;
    bool dark = false;  // prefers-color-scheme: dark
    // @supports (name: value): whether the reader knows the property and accepts the value; null means nothing is supported
    bool (*declaration_supported)(std::string_view name, std::string_view value) = nullptr;
};
[[nodiscard]] bool media_matches(std::string_view list, const MediaEnv& env);

// ---- CSS Color 4 and 5; a colour containing currentcolor keeps its text in `expr` for `resolve_css_color` to evaluate.
struct CssColor { std::uint32_t rgba = 0x000000FF; bool current = false; std::string expr; };
[[nodiscard]] bool parse_css_color(std::string_view text, CssColor& out);
[[nodiscard]] std::uint32_t resolve_css_color(const CssColor& c, std::uint32_t current_rgba);

// ---- CSS declarations and style sheets
struct Declaration { std::string name; std::string value; bool important = false; };
// "a: b; c: d !important": comments removed, names lower-cased, `;` inside strings and parentheses kept.
[[nodiscard]] std::vector<Declaration> parse_declarations(std::string_view block);

struct MatchedDeclaration { const Declaration* decl = nullptr; std::uint32_t specificity = 0; std::uint64_t order = 0; };

// Rules of all `<style>` elements in document order (selectors and at-rules as in the manual).
class Stylesheet {
public:
    Stylesheet();
    ~Stylesheet();
    Stylesheet(const Stylesheet&) = delete;
    Stylesheet& operator=(const Stylesheet&) = delete;
    void add(std::string_view css, const MediaEnv& env = MediaEnv{});
    // Declarations of every rule matching `n`; `scope` is a <use> instance root that selectors cannot see beyond, or null.
    void matching(const XmlNode& n, const XmlNode* scope, std::vector<MatchedDeclaration>& out) const;
    // How many compound selectors were tested against elements so far (a bound on selector matching work, for tests).
    [[nodiscard]] std::uint64_t compound_match_count() const { return compound_matches_; }
private:
    mutable std::uint64_t compound_matches_ = 0;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};


// ---- the stroke shape (svg_stroke.cpp)
struct StrokeParams {
    float width = 1;
    VecCap cap = VecCap::Butt;
    VecJoin join = VecJoin::Miter;
    float miter_limit = 4;
    const float* dashes = nullptr;  // an even count of lengths, or none
    std::size_t dash_count = 0;
    float dash_offset = 0;
    float tolerance = 0.1f;         // round joins and caps stay within this distance of the circle (in the units of the polylines)
};
// Appends the stroke of `flat` to `out` as same-winding polygons (nonzero union); `budget` caps the polygon vertices produced.
void stroke_polylines(const VecPolylines& flat, const StrokeParams& params, std::size_t* budget, VecPolylines& out);

// ---- filters (svg_filter.cpp)
inline constexpr std::size_t kMaxFilterPrimitives = 64;  // per filter; more and the filter is not applied (the element is not drawn)
inline constexpr double kMaxBlurSigmaPx = 1024.0;        // the standard deviation of a blur is capped at this many device pixels
inline constexpr std::uint64_t kMaxFilterRegionPixels = std::uint64_t{1} << 24;  // a filter region of more device pixels (after clipping to the canvas) is not filtered: the element is not drawn
struct PixelRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // device pixels [x0, x1) x [y0, y1)
    [[nodiscard]] bool empty() const { return x1 <= x0 || y1 <= y0; }
};
// A premultiplied RGBA float image over a rectangle of device pixels (the buffer of a layer or of a filter result).
struct FloatImage {
    PixelRect r;
    std::vector<float> px;  // row-major, four floats per pixel
    [[nodiscard]] int w() const { return r.x1 - r.x0; }
    [[nodiscard]] int h() const { return r.y1 - r.y0; }
    float* at(int x, int y) JAGE_LIFETIMEBOUND { return px.data() + (static_cast<std::size_t>(y - r.y0) * static_cast<std::size_t>(w()) + static_cast<std::size_t>(x - r.x0)) * 4; }
    [[nodiscard]] const float* at(int x, int y) const JAGE_LIFETIMEBOUND { return px.data() + (static_cast<std::size_t>(y - r.y0) * static_cast<std::size_t>(w()) + static_cast<std::size_t>(x - r.x0)) * 4; }
};
// What one rasterisation may still spend: `work` in units of about one pixel operation, `bytes` of live float buffers.
struct FilterLimits {
    std::uint64_t work = 0;
    std::uint64_t bytes = 0;
    std::uint64_t filter_work = 0;  // counter, not a budget: the work every filter primitive charged so far (see RasterStats)
};
// sRGB to linearRGB of one component in 0..1 (the table the filters use).
[[nodiscard]] float srgb_to_linear(float v);
// The filter region under `m` in device pixels, rounded outwards, inside `canvas`; false when empty or not finite.
[[nodiscard]] bool filter_region_pixels(const VecFilter& f, const double m[6], const PixelRect& canvas, PixelRect& out);
// What a filter needs from the rasteriser that runs it: the content of an feImage that shows a document element.
struct FilterHost {
    virtual ~FilterHost() = default;
    // Draws masks entry `index` (the element an feImage refers to) into `img`; false when a budget is spent.
    virtual bool render_content(std::int32_t index, FloatImage& img) = 0;
};
// Runs the primary chain of `f` on `source` (premultiplied sRGB RGBA); false when a budget is spent or the filter is malformed.
[[nodiscard]] bool apply_filter(const VecFilter& f, const double m[6], const FloatImage& source, FloatImage& out, FilterLimits& limits, FilterHost* host = nullptr);

// What a rasterisation spent: `work` in total (the budgets' charges), `filter_work` the filter primitives' part.
struct RasterStats {
    std::uint64_t work = 0;
    std::uint64_t filter_work = 0;
};
// The rasteriser with explicit budgets, for tests (rasterize_vector: 2^30 units, 512 MiB).
[[nodiscard]] Image rasterize_vector_limited(const VectorDocument& doc, std::uint32_t width, std::uint32_t height, std::uint64_t layer_work, std::uint64_t layer_bytes, RasterStats* stats = nullptr);

}  // namespace jage::assets::svgx
