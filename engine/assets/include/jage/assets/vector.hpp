#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/lifetime.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// SVG stays vector in the intermediate (curves kept, transforms applied) and rasterises at display size.

struct VecPoint { float x = 0, y = 0; };
enum class VecSpread : std::uint8_t { Pad = 0, Reflect = 1, Repeat = 2 };
// A gradient stop: offset in 0..1 (clamped and monotonic), colour RGBA8 straight alpha with stop-opacity applied.
struct VecStop { float offset = 0; std::uint32_t rgba = 0x000000FF; };
// A resolved gradient; `matrix` (a b c d e f: x' = a x + c y + e, y' = b x + d y + f) maps gradient to document space.
struct VecGradient {
    bool radial = false;
    float x1 = 0, y1 = 0, x2 = 1, y2 = 0;                     // linear gradient vector
    float cx = 0.5f, cy = 0.5f, r = 0.5f, fx = 0.5f, fy = 0.5f, fr = 0;  // radial end circle and focal (start) circle
    float matrix[6] = {1, 0, 0, 1, 0, 0};
    VecSpread spread = VecSpread::Pad;
    std::vector<VecStop> stops;                                // at least one
};
// Straight-alpha RGBA 0..1 (sRGB, interpolated unpremultiplied) at a document-space point; false where it paints nothing.
[[nodiscard]] bool evaluate_gradient(const VecGradient& g, float x, float y, float rgba[4]);

// One segment from the previous end point: Line uses `end`, Quad `c1` and `end`, Cubic `c1`, `c2` and `end`.
enum class VecSegKind : std::uint8_t { Line = 0, Quad = 1, Cubic = 2 };
struct VecSegment { VecSegKind kind = VecSegKind::Line; VecPoint c1, c2, end; };
// A sub-path in document units (enclosing transforms applied); a closed contour has an implicit edge back to `start`.
struct VecContour { VecPoint start; std::vector<VecSegment> segments; bool closed = false; };

// The tolerance of flattening in device pixels: no point of a flattened polyline is farther than this from the curve.
inline constexpr float kVecFlattenTolerance = 0.1f;
// Flattened polylines; `corner` flags segment end points (empty: all), `curvature` is signed 1/unit, positive turning left.
struct VecCurvature { double in = 0, out = 0; double tin[2] = {0, 0}, tout[2] = {0, 0}; };
struct VecPolylines {
    std::vector<std::vector<VecPoint>> contours;
    std::vector<bool> closed;
    std::vector<std::vector<std::uint8_t>> corner;
    std::vector<std::vector<VecCurvature>> curvature;
};
// Flattens within `tolerance` of the curve (below 1024 steps per curve); `limit_points` is a shared point budget.
// Appends to `out`; `replace` makes `out` hold these contours alone, reusing its vectors' memory.
void flatten_contours(std::span<const VecContour> contours, float tolerance, VecPolylines& out, std::size_t* limit_points = nullptr, bool replace = false);

// SVG 2 painting 13.5; `MiterClip` and `Arcs` exist only in the editor's draft, not the 2018 TR (see the manual).
enum class VecCap : std::uint8_t { Butt = 0, Round = 1, Square = 2 };
enum class VecJoin : std::uint8_t { Miter = 0, MiterClip = 1, Round = 2, Bevel = 3, Arcs = 4 };

struct VecPath {
    std::vector<VecContour> contours;
    std::uint32_t fill = 0x000000FF;    // RGBA, alpha 0 = none
    std::uint32_t stroke = 0;
    float stroke_width = 1;
    bool even_odd = false;
    float opacity = 1;
    std::int32_t fill_gradient = -1;    // index into VectorDocument::gradients, replaces `fill` when >= 0
    std::int32_t stroke_gradient = -1;  // same for the stroke
    float fill_gradient_opacity = 1;    // fill-opacity, multiplies the gradient or pattern alpha
    float stroke_gradient_opacity = 1;  // stroke-opacity, multiplies the gradient or pattern alpha
    std::int32_t fill_pattern = -1;     // index into VectorDocument::patterns, replaces `fill` when >= 0 (and no gradient)
    std::int32_t stroke_pattern = -1;   // same for the stroke
    std::int32_t clip = -1;             // index into VectorDocument::clips: the path only paints inside that convex polygon
    // stroke shape (SVG 2 13.5); lengths in document units like `stroke_width`
    VecCap cap = VecCap::Butt;
    VecJoin join = VecJoin::Miter;
    float miter_limit = 4;
    std::vector<float> dashes;          // dash and gap lengths, an even count; empty = solid; pathLength and units already folded in
    float dash_offset = 0;
    // clip-path (CSS Masking 1): indices into VectorDocument::clip_paths, the path paints only where all of them contain the point
    std::vector<std::int32_t> clip_paths;
};
// A resolved clipPath (CSS Masking 1 6.1): the union of `shapes`; no shape clips everything; refers only to earlier ones.
struct VecClipPath {
    std::vector<VecPath> shapes;
    std::vector<std::int32_t> clip_paths;
};
// A group over the painter-order range [first, first + count), drawn alone: filter, clip paths, mask, opacity, composite.
struct VecLayer {
    std::uint32_t first = 0, count = 0;
    std::int32_t filter = -1;             // index into VectorDocument::filters
    std::int32_t mask = -1;               // index into VectorDocument::masks
    std::vector<std::int32_t> clip_paths;  // applied to the result of the filter
    float opacity = 1;
};

// A resolved mask (CSS Masking 1 section 9); its value is alpha, or luminance times alpha (linearRGB when `linear_rgb`).
struct VecMask {
    bool alpha = false;
    bool linear_rgb = false;
    std::vector<VecPath> paths;
    std::vector<VecLayer> layers;
};
// Filter Effects 1 section 9; inputs: -1 SourceGraphic, -2 SourceAlpha, -3 transparent black, n >= 0 an earlier primitive.
enum class VecFilterOp : std::uint8_t {
    Blur = 0,               // v: stdDeviation x, y; mode: edge mode 0 none, 1 duplicate, 2 wrap
    Offset = 1,             // v: dx, dy
    Flood = 2,              // rgba: flood-color with flood-opacity folded in
    Composite = 3,          // inputs in, in2; mode: 0 over, 1 in, 2 out, 3 atop, 4 xor, 5 lighter, 6 arithmetic; v: k1 k2 k3 k4
    Merge = 4,              // inputs: the merge nodes, bottom first
    ColorMatrix = 5,        // mode: 0 matrix (v: 20 numbers), 1 saturate (v: s), 2 hueRotate (v: degrees), 3 luminanceToAlpha
    Blend = 6,              // inputs in, in2; mode: 0 normal, 1 multiply, 2 screen, 3 overlay, 4 darken, 5 lighten, 6 color-dodge, 7 color-burn, 8 hard-light, 9 soft-light, 10 difference, 11 exclusion, 12 hue, 13 saturation, 14 color, 15 luminosity
    DropShadow = 7,         // v: stdDeviation x, y, dx, dy; rgba: flood colour
    ComponentTransfer = 8,  // v: for each of R, G, B, A: type (0 identity, 1 table, 2 discrete, 3 linear, 4 gamma), count n, then n numbers (table, discrete) or slope, intercept (linear) or amplitude, exponent, offset (gamma)
    Morphology = 9,         // mode: 0 erode, 1 dilate; v: radius x, y
    Tile = 10,
    ConvolveMatrix = 11,    // mode: edge mode; v: order x, order y, divisor, bias, target x, target y, preserveAlpha, then order x * order y kernel values
    DisplacementMap = 12,   // mode: x channel + 4 * y channel (0 R, 1 G, 2 B, 3 A); v: scale; inputs in, in2
    Turbulence = 13,        // mode: 0 turbulence, 1 fractalNoise, +2 when stitchTiles; v: baseFrequency x, y, numOctaves, seed
    DiffuseLighting = 14,   // input in; rgba: lighting-color; v: surfaceScale, kd, 0, kernelUnitLength x, y (user units, 0 for the default), light type, light (see below)
    SpecularLighting = 15,  // input in; rgba: lighting-color; v: surfaceScale, ks, specularExponent, kernelUnitLength x, y, light type, light
    Image = 16,             // no inputs; mode: preserveAspectRatio (alignment x + 3 * alignment y, 0 min, 1 mid, 2 max; +9 for slice, 18 for none); content: a masks entry that holds the referenced element, or data: PNG or JPEG bytes
};
// Light `v`: 0 distant (azimuth, elevation), 1 point (x, y, z), 2 spot (x, y, z, pointsAt xyz, exponent, cone or -1).
inline constexpr std::size_t kVecLightValues[3] = {2, 3, 8};
struct VecFilterPrimitive {
    VecFilterOp op = VecFilterOp::Flood;
    std::vector<std::int32_t> inputs;
    float x = 0, y = 0, width = 0, height = 0;  // the primitive subregion in user units; a missing edge defaults to the union of the inputs' (or the filter region)
    std::uint8_t set = 0;                       // bit 0: x given, 1: y, 2: width, 3: height
    bool linear_rgb = true;                     // color-interpolation-filters
    std::int32_t mode = 0;
    std::uint32_t rgba = 0;
    std::vector<float> v;
    std::int32_t content = -1;                  // Image: index into `VectorDocument::masks` of the content of the referenced element (its paths and layers), or -1
    std::vector<std::uint8_t> data;             // Image: the bytes of a PNG or JPEG file, decoded when the filter runs
};
struct VecFilter {
    float matrix[6] = {1, 0, 0, 1, 0, 0};
    float x = 0, y = 0, width = 0, height = 0;  // the filter region in user units
    std::vector<VecFilterPrimitive> primitives;
};
// A resolved pattern (SVG 2 14.3): a tile of `width` x `height` from its top-left corner; `matrix` maps tile space outwards.
struct VecPattern {
    float width = 1, height = 1;
    float matrix[6] = {1, 0, 0, 1, 0, 0};
    std::vector<VecPath> paths;
};
struct VectorDocument {
    float width = 0, height = 0;        // viewBox size in document units
    std::vector<VecPath> paths;
    std::vector<VecGradient> gradients;
    std::vector<VecPattern> patterns;
    std::vector<std::vector<VecPoint>> clips;  // convex polygons (nested svg and symbol viewports), in the space of the paths that use them
    std::vector<VecClipPath> clip_paths;
    std::vector<VecMask> masks;
    std::vector<VecFilter> filters;
    std::vector<VecLayer> layers;              // of `paths`, in document order
};

[[nodiscard]] bool parse_svg(std::string_view text, VectorDocument& out, std::string& error);
// "JAGEVEC5", the one form `deserialize_vector` reads.
[[nodiscard]] std::vector<std::uint8_t> serialize_vector(const VectorDocument& doc);
[[nodiscard]] bool deserialize_vector(std::span<const std::uint8_t> bytes, VectorDocument& out);
// Rasterises at the given pixel size (viewBox scaled uniformly), RGBA8 straight alpha, sRGB; curves flatten in device space.
[[nodiscard]] Image rasterize_vector(const VectorDocument& doc, std::uint32_t width, std::uint32_t height);
// Flattens one path for `scale_x` x `scale_y` pixels per path unit; polylines in path units within `tolerance_px` pixels.
[[nodiscard]] VecPolylines flatten_vector_path(const VecPath& path, float scale_x, float scale_y, float tolerance_px = kVecFlattenTolerance);
// Path data (the `d` attribute) to contours of segments (arcs become cubics), with the current transform.
[[nodiscard]] bool parse_path_data(std::string_view d, const float* matrix6, std::vector<VecContour>& contours);

// ---- the shared path tessellator (manual 13, "Vector paths"): the UI painter and world shapes build, flatten and tessellate here

// Contours with the HTML canvas path semantics; every point is offset by (dx, dy). Contours are reused across clear().
class VecPathBuilder {
public:
    void clear() noexcept { used_ = 0; open_ = false; has_point_ = false; }
    void set_offset(float dx, float dy) noexcept { dx_ = dx; dy_ = dy; }
    // arcs are split into cubics that stay within this distance of the circle, in path units
    void set_tolerance(float tolerance) noexcept { tolerance_ = tolerance > 0 ? tolerance : 0.1f; }
    void move_to(float x, float y);
    void line_to(float x, float y);  // without a current point: a move
    void quad_to(float cx, float cy, float x, float y);
    void cubic_to(float c1x, float c1y, float c2x, float c2y, float x, float y);
    // angles in radians, increasing clockwise on a y-down canvas; a sweep of a full turn or more is one circle
    void arc(float cx, float cy, float radius, float start, float end, bool counter_clockwise);
    void arc_to(float x1, float y1, float x2, float y2, float radius);
    void close();
    [[nodiscard]] std::span<const VecContour> contours() const noexcept JAGE_LIFETIMEBOUND { return {contours_.data(), used_}; }

private:
    VecContour& open_contour(float x, float y);
    void segment(const VecSegment& s);
    std::vector<VecContour> contours_;
    std::size_t used_ = 0;
    bool open_ = false, has_point_ = false;
    VecPoint point_, start_;  // the current point and the start of its subpath, offset applied
    float dx_ = 0, dy_ = 0, tolerance_ = 0.1f;
};

enum class VecFillRule : std::uint8_t { NonZero = 0, EvenOdd = 1 };
struct VecStrokeStyle { float width = 1; VecCap cap = VecCap::Butt; VecJoin join = VecJoin::Miter; float miter_limit = 10; };
// A tessellated path: triangles in path units, each vertex with its coverage 0..1 (the antialiasing fringe falls to 0).
struct VecMeshVertex { float x = 0, y = 0, coverage = 1; };
struct VecMesh {
    std::vector<VecMeshVertex> vertices;
    std::vector<std::uint32_t> indices;
    void clear() noexcept { vertices.clear(); indices.clear(); }
};
// More vertices than this in one path and the tessellation fails (draws nothing).
inline constexpr std::size_t kVecMeshVertexBudget = std::size_t{1} << 20;
// A tessellator that keeps more working memory than this after a call (a huge or refused path) lets it all go.
inline constexpr std::size_t kVecKeptBytes = std::size_t{8} << 20;

// Working memory of the sweep and the fringe, kept across calls (the SVG stroker allocates its own); one per thread. Results append to `out`.
class VecTessellator {
public:
    // Fills every contour as closed under `rule`; `fringe` > 0: an antialiasing fringe that wide (path units), 0: plain triangles.
    bool fill(std::span<const VecContour> contours, VecFillRule rule, float tolerance, float fringe, VecMesh& out);
    bool fill_polylines(const VecPolylines& polygons, VecFillRule rule, float fringe, VecMesh& out);
    // The stroke as one non-zero region; a stroke thinner than `fringe` is drawn one fringe wide and `alpha` gets width / fringe.
    bool stroke(std::span<const VecContour> contours, const VecStrokeStyle& style, float tolerance, float fringe, VecMesh& out, float& alpha);
    [[nodiscard]] std::size_t kept_bytes() const noexcept;

    struct Edge { double x0 = 0, y0 = 0, x1 = 0, y1 = 0, dxdy = 0; std::int32_t dir = 0; std::uint32_t id = 0; };
    struct Span { double xl0 = 0, xl1 = 0, xr0 = 0, xr1 = 0; std::uint32_t left = 0, right = 0; };
    struct Band { double y0 = 0, y1 = 0; std::uint32_t first = 0, count = 0; };
    struct Seg { double x0 = 0, y0 = 0, x1 = 0, y1 = 0; };

private:
    enum class Rule : std::uint8_t { NonZero, EvenOdd, Positive };
    bool sweep(Rule rule);
    bool emit_plain(float coverage, VecMesh& out);
    bool emit_antialiased(double fringe, VecMesh& out);
    bool edges_from(const VecPolylines& polygons);
    void ring_normals(const std::vector<VecPoint>& ring, double* normals) const;
    void emit_strip(const std::vector<VecPoint>& ring, const double* normals, const VecPoint* inset, const double* coverage, double half_fringe, VecMesh& out);
    void vanish_reversed(const std::vector<VecPoint>& ring, std::vector<VecPoint>& inset, double fringe) const;
    bool thin_widths(double fringe);
    std::size_t densify(double fringe, std::size_t total, std::size_t room);
    bool let_go(bool ok);  // drops all working memory past kVecKeptBytes
    bool fill_core(const VecPolylines& polygons, VecFillRule rule, float fringe, VecMesh& out);
    bool convex(const std::vector<VecPoint>& polygon, double fringe, VecMesh& out);
    bool capsule(const VecStrokeStyle& style, float width, float tolerance, float fringe, VecMesh& out);
    struct Open { std::uint32_t left = 0, right = 0; double y0 = 0, xl0 = 0, xr0 = 0, y1 = 0, xl1 = 0, xr1 = 0; };
    struct Cell { std::uint64_t key = 0; std::uint32_t seg = 0; };
    VecPolylines flat_, stroked_, loops_, rings_;
    bool negative_ = false;
    std::vector<Open> open_prev_, open_cur_;
    std::vector<double> above_, below_, diff_, inset_d_, inset_c_;
    std::vector<Cell> cells_;
    std::vector<std::uint32_t> ring_base_;
    double merge_gap_ = 0;
    std::vector<Edge> edges_;
    std::vector<double> ys_;
    std::vector<std::uint32_t> active_, order_;
    struct Key { double xa = 0, xb = 0; std::uint32_t id = 0; };
    std::vector<Key> keys_;
    std::vector<Span> spans_;
    std::vector<Band> bands_;
    std::vector<Seg> segs_;
    std::vector<std::uint32_t> seg_order_;
    std::vector<std::uint8_t> seg_used_;
    std::vector<VecPoint> ring_, outline_;
    std::vector<double> normals_;
};

// Clips triangles to the rectangle [x0, x1] x [y0, y1], coverage interpolated along cut edges; `out` is replaced.
void clip_mesh(const VecMesh& in, float x0, float y0, float x1, float y1, VecMesh& out);

}  // namespace jage::assets

JAGE_FP_STRICT_END
