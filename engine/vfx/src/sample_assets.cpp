// The VFX graph's sample assets (manual 49, "Samplers"): point cache files, the bakes of point caches and signed distance fields, and
// the binding of meshes and point caches by asset id.
#include "jage/vfx/sample_assets.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/read_marks.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"

namespace jage::vfx {
namespace {

constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'P', 'C', 'H', '1'};
static_assert(sizeof(schema::Vec3) == 12 && sizeof(schema::Color) == 16, "a point cache copies Vec3 and Color as 12 and 16 bytes");
constexpr std::uint32_t kNormals = 1u, kColors = 2u;
std::atomic<GraphSampleBinder> g_sample_binder{nullptr};

std::uint32_t hash32(std::uint32_t x) noexcept { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }
float unit(std::uint32_t seed, std::uint32_t k, std::uint32_t channel) noexcept { return static_cast<float>(hash32(seed ^ hash32(k * 4u + channel + 0x9e3779b9u)) >> 8) * (1.0f / 16777216.0f); }
bool finite3(const schema::Vec3& v) noexcept { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool finite4(const schema::Color& c) noexcept { return std::isfinite(c.r) && std::isfinite(c.g) && std::isfinite(c.b) && std::isfinite(c.a); }

schema::Vec3 sub(schema::Vec3 a, schema::Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
schema::Vec3 add(schema::Vec3 a, schema::Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
schema::Vec3 mul(schema::Vec3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
float dot(schema::Vec3 a, schema::Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
schema::Vec3 cross(schema::Vec3 a, schema::Vec3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float len(schema::Vec3 a) noexcept { return std::sqrt(dot(a, a)); }
schema::Vec3 unit_of(schema::Vec3 a) noexcept { const float l = len(a); return l > 0.0f ? mul(a, 1.0f / l) : schema::Vec3{0, 1, 0}; }

// the squared distance from p to triangle abc (the closest-point regions of the triangle)
float triangle_distance2(schema::Vec3 p, schema::Vec3 a, schema::Vec3 b, schema::Vec3 c) noexcept {
    const schema::Vec3 ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    schema::Vec3 q;
    if (d1 <= 0.0f && d2 <= 0.0f) q = a;
    else {
        const schema::Vec3 bp = sub(p, b);
        const float d3 = dot(ab, bp), d4 = dot(ac, bp);
        const schema::Vec3 cp = sub(p, c);
        const float d5 = dot(ab, cp), d6 = dot(ac, cp);
        const float vc = d1 * d4 - d3 * d2, vb = d5 * d2 - d1 * d6, va = d3 * d6 - d5 * d4;
        if (d3 >= 0.0f && d4 <= d3) q = b;
        else if (d6 >= 0.0f && d5 <= d6) q = c;
        else if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) q = add(a, mul(ab, d1 / (d1 - d3)));
        else if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) q = add(a, mul(ac, d2 / (d2 - d6)));
        else if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) q = add(b, mul(sub(c, b), (d4 - d3) / ((d4 - d3) + (d5 - d6))));
        else {
            const float den = 1.0f / (va + vb + vc);
            q = add(a, add(mul(ab, vb * den), mul(ac, vc * den)));
        }
    }
    const schema::Vec3 d = sub(p, q);
    return dot(d, d);
}
// the solid angle triangle abc spans seen from p (Van Oosterom and Strackee), signed by its winding
double solid_angle(schema::Vec3 p, schema::Vec3 a, schema::Vec3 b, schema::Vec3 c) noexcept {
    const auto d3 = [](schema::Vec3 v) { return std::array<double, 3>{static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; };
    const auto dd = [](const std::array<double, 3>& u, const std::array<double, 3>& v) { return u[0] * v[0] + u[1] * v[1] + u[2] * v[2]; };
    const std::array<double, 3> x = d3(sub(a, p)), y = d3(sub(b, p)), z = d3(sub(c, p));
    const std::array<double, 3> yz{y[1] * z[2] - y[2] * z[1], y[2] * z[0] - y[0] * z[2], y[0] * z[1] - y[1] * z[0]};
    const double lx = std::sqrt(dd(x, x)), ly = std::sqrt(dd(y, y)), lz = std::sqrt(dd(z, z));
    const double den = lx * ly * lz + dd(x, y) * lz + dd(y, z) * lx + dd(z, x) * ly;
    return 2.0 * std::atan2(dd(x, yz), den);
}
}  // namespace

bool serialize_point_cache(const PointCache& c, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    const std::size_t n = c.positions.size();
    if (n == 0 || n > kPointCacheMaxPoints) { error = "point cache: " + std::to_string(n) + " points, not 1 to " + std::to_string(kPointCacheMaxPoints); return false; }
    if (!c.normals.empty() && c.normals.size() != n) { error = "point cache: normals that are not one a point"; return false; }
    if (!c.colors.empty() && c.colors.size() != n) { error = "point cache: colours that are not one a point"; return false; }
    if (!std::all_of(c.positions.begin(), c.positions.end(), finite3) || !std::all_of(c.normals.begin(), c.normals.end(), finite3) || !std::all_of(c.colors.begin(), c.colors.end(), finite4)) {
        error = "point cache: a value that is not a finite number";
        return false;
    }
    const std::uint32_t head[2] = {static_cast<std::uint32_t>(n), (c.normals.empty() ? 0u : kNormals) | (c.colors.empty() ? 0u : kColors)};
    out.insert(out.end(), kMagic, kMagic + 8);
    const auto put = [&out](const void* p, std::size_t bytes) { const auto* b = static_cast<const std::uint8_t*>(p); out.insert(out.end(), b, b + bytes); };
    put(head, sizeof head);
    for (const schema::Vec3& v : c.positions) put(&v, 12);
    for (const schema::Vec3& v : c.normals) put(&v, 12);
    for (const schema::Color& v : c.colors) put(&v, 16);
    return true;
}

bool deserialize_point_cache(std::span<const std::uint8_t> b, PointCache& out, std::string& error) {
    out = PointCache{};
    if (b.size() < 16 || std::memcmp(b.data(), kMagic, 8) != 0) { error = "point cache: not a JAGEPCH1 file"; return false; }
    std::uint32_t head[2];
    std::memcpy(head, b.data() + 8, sizeof head);
    const std::uint32_t n = head[0], flags = head[1];
    if (n == 0 || n > kPointCacheMaxPoints) { error = "point cache: " + std::to_string(n) + " points, not 1 to " + std::to_string(kPointCacheMaxPoints); return false; }
    if ((flags & ~(kNormals | kColors)) != 0) { error = "point cache: flags " + std::to_string(flags) + " beyond normals (1) and colours (2)"; return false; }
    const std::uint64_t floats = static_cast<std::uint64_t>(n) * (3u + ((flags & kNormals) != 0 ? 3u : 0u) + ((flags & kColors) != 0 ? 4u : 0u));
    if (static_cast<std::uint64_t>(b.size()) != 16u + floats * 4u) { error = "point cache: " + std::to_string(b.size()) + " bytes where the header names " + std::to_string(16u + floats * 4u); return false; }
    PointCache c;
    const std::uint8_t* at = b.data() + 16;
    c.positions.resize(n);
    std::memcpy(c.positions.data(), at, static_cast<std::size_t>(n) * 12);
    at += static_cast<std::size_t>(n) * 12;
    if ((flags & kNormals) != 0) { c.normals.resize(n); std::memcpy(c.normals.data(), at, static_cast<std::size_t>(n) * 12); at += static_cast<std::size_t>(n) * 12; }
    if ((flags & kColors) != 0) { c.colors.resize(n); std::memcpy(c.colors.data(), at, static_cast<std::size_t>(n) * 16); }
    if (!std::all_of(c.positions.begin(), c.positions.end(), finite3) || !std::all_of(c.normals.begin(), c.normals.end(), finite3) || !std::all_of(c.colors.begin(), c.colors.end(), finite4)) {
        error = "point cache: a value that is not a finite number";
        return false;
    }
    out = std::move(c);
    return true;
}

bool read_point_cache(std::string_view path, PointCache& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    const std::uint64_t most = 16u + static_cast<std::uint64_t>(kPointCacheMaxPoints) * 40u;
    if (!platform::read_file_bounded(path, most, bytes)) { error = "point cache " + std::string(path) + " did not read"; return false; }
    return deserialize_point_cache(bytes, out, error);
}

ShapeMesh point_cache_mesh(PointCache cache) {
    ShapeMesh m;
    m.positions = std::move(cache.positions);
    m.normals = std::move(cache.normals);
    m.colors = std::move(cache.colors);
    return m;
}

ShapeMesh shape_mesh_of(const assets::MeshPrimitive& p) {
    ShapeMesh m;
    m.positions.reserve(p.positions.size());
    for (const assets::Vec3& v : p.positions) m.positions.push_back({v.x, v.y, v.z});
    for (const assets::Vec3& v : p.normals) m.normals.push_back({v.x, v.y, v.z});
    for (const assets::Vec4& c : p.colors) m.colors.push_back({c.x, c.y, c.z, c.w});
    for (const assets::Vec2& t : p.uv0) m.uvs.push_back({t.x, t.y});
    m.indices = p.indices;
    if (p.joints.size() == p.positions.size() * 4 && p.weights.size() == p.positions.size() * 4) {
        m.joints = p.joints;
        m.weights = p.weights;
    }
    return m;
}

bool load_model_meshes(std::string_view path, ShapeMesh& out, std::string& error) {
    out = ShapeMesh{};
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "model " + std::string(path) + " did not read"; return false; }
    assets::Model model;
    if (!assets::load_model_source(bytes, path, model, error)) return false;
    // a mesh's primitives placed by a node's world matrix: positions by it, normals by its inverse transpose
    bool colors = false, uvs = false;
    for (const assets::MeshData& md : model.meshes)
        for (const assets::MeshPrimitive& p : md.primitives) { colors = colors || !p.colors.empty(); uvs = uvs || !p.uv0.empty(); }
    const auto place = [&](const assets::MeshData& md, const scene::Mat4& m) {
        const scene::Mat4 inv = m.inverse();
        for (const assets::MeshPrimitive& p : md.primitives) {
            const ShapeMesh part = shape_mesh_of(p);
            const auto base = static_cast<std::uint32_t>(out.positions.size());
            const std::size_t nv = part.positions.size();
            for (std::size_t v = 0; v < nv; ++v) {
                out.positions.push_back(m.transform_point(part.positions[v]));
                const schema::Vec3 n = part.normals.size() == nv ? part.normals[v] : schema::Vec3{0, 1, 0};
                const schema::Vec3 t{inv.at(0, 0) * n.x + inv.at(1, 0) * n.y + inv.at(2, 0) * n.z, inv.at(0, 1) * n.x + inv.at(1, 1) * n.y + inv.at(2, 1) * n.z,
                                     inv.at(0, 2) * n.x + inv.at(1, 2) * n.y + inv.at(2, 2) * n.z};
                out.normals.push_back(unit_of(t));
                if (colors) out.colors.push_back(part.colors.size() == nv ? part.colors[v] : schema::Color{1, 1, 1, 1});
                if (uvs) out.uvs.push_back(part.uvs.size() == nv ? part.uvs[v] : schema::Vec2{});
            }
            for (const std::uint32_t i : part.indices) out.indices.push_back(base + i);
        }
    };
    if (model.nodes.empty()) {
        for (const assets::MeshData& md : model.meshes) place(md, scene::Mat4{});
    } else {
        // every node that names a mesh, once per node, under its parents' matrices
        std::vector<std::pair<int, scene::Mat4>> open;
        for (const int r : model.roots) open.emplace_back(r, scene::Mat4{});
        for (std::size_t k = 0; k < open.size() && open.size() <= model.nodes.size() * 2 + 1; ++k) {
            const auto [index, parent] = open[k];
            if (index < 0 || static_cast<std::size_t>(index) >= model.nodes.size()) continue;
            const assets::NodeData& nd = model.nodes[static_cast<std::size_t>(index)];
            const scene::Mat4 m = parent * scene::Mat4::trs({nd.translation.x, nd.translation.y, nd.translation.z}, {nd.rotation.x, nd.rotation.y, nd.rotation.z, nd.rotation.w}, {nd.scale.x, nd.scale.y, nd.scale.z});
            if (nd.mesh >= 0 && static_cast<std::size_t>(nd.mesh) < model.meshes.size()) place(model.meshes[static_cast<std::size_t>(nd.mesh)], m);
            for (const int c : nd.children) open.emplace_back(c, m);
        }
    }
    if (out.positions.empty()) { error = "model " + std::string(path) + " has no vertices"; return false; }
    shape_mesh_areas(out);
    return true;
}

PointCache bake_point_cache(const ShapeMesh& in, std::uint32_t count, std::uint32_t seed) {
    PointCache c;
    ShapeMesh m = in;
    shape_mesh_areas(m);
    const std::size_t nv = m.positions.size(), nt = m.indices.size() / 3;
    if (nv == 0 || count == 0) return c;
    const bool normals = m.normals.size() == nv, colors = m.colors.size() == nv;
    for (std::uint32_t k = 0; k < count; ++k) {
        if (nt == 0 || m.area.empty() || m.area.back() <= 0.0f) {
            const std::size_t v = hash32(seed ^ hash32(k)) % nv;
            c.positions.push_back(m.positions[v]);
            c.normals.push_back(normals ? m.normals[v] : schema::Vec3{0, 1, 0});
            if (colors) c.colors.push_back(m.colors[v]);
            continue;
        }
        const float u = unit(seed, k, 0) * m.area.back();
        const std::size_t t = std::min<std::size_t>(static_cast<std::size_t>(std::upper_bound(m.area.begin(), m.area.end(), u) - m.area.begin()), nt - 1);
        const float s = std::sqrt(unit(seed, k, 1)), r2 = unit(seed, k, 2);
        const float b0 = 1.0f - s, b1 = s * (1.0f - r2), b2 = s * r2;
        const std::uint32_t i0 = m.indices[t * 3] % nv, i1 = m.indices[t * 3 + 1] % nv, i2 = m.indices[t * 3 + 2] % nv;
        c.positions.push_back(add(add(mul(m.positions[i0], b0), mul(m.positions[i1], b1)), mul(m.positions[i2], b2)));
        const schema::Vec3 face = unit_of(cross(sub(m.positions[i1], m.positions[i0]), sub(m.positions[i2], m.positions[i0])));
        c.normals.push_back(normals ? unit_of(add(add(mul(m.normals[i0], b0), mul(m.normals[i1], b1)), mul(m.normals[i2], b2))) : face);
        if (colors) {
            const schema::Color& x = m.colors[i0];
            const schema::Color& y = m.colors[i1];
            const schema::Color& z = m.colors[i2];
            c.colors.push_back({x.r * b0 + y.r * b1 + z.r * b2, x.g * b0 + y.g * b1 + z.g * b2, x.b * b0 + y.b * b1 + z.b * b2, x.a * b0 + y.a * b1 + z.a * b2});
        }
    }
    return c;
}

std::array<std::uint8_t, 4> encode_sdf_texel(float distance) noexcept {
    const float d = std::isfinite(distance) ? std::clamp(distance, -1.0f, 1.0f) : 1.0f;
    const auto u = static_cast<std::uint32_t>((d + 1.0f) * 0.5f * 65535.0f + 0.5f);  // in [0.5, 65535.5]: truncation rounds
    return {static_cast<std::uint8_t>(u >> 8), static_cast<std::uint8_t>(u & 255u), 0, 255};
}
float decode_sdf_texel(std::uint8_t red, std::uint8_t green) noexcept {
    return static_cast<float>(static_cast<std::uint32_t>(red) * 256u + green) * (2.0f / 65535.0f) - 1.0f;
}

bool bake_sdf(const ShapeMesh& m, std::uint32_t resolution, float padding, assets::TextureFile& out, SdfBox& box, std::string& error) {
    const std::size_t nv = m.positions.size(), nt = m.indices.size() / 3;
    if (nt == 0 || nv == 0) { error = "signed distance field: the mesh has no triangles"; return false; }
    if (resolution < 2 || resolution > 256) { error = "signed distance field: resolution " + std::to_string(resolution) + ", not 2 to 256"; return false; }
    if (!std::isfinite(padding) || padding < 0.0f) { error = "signed distance field: a padding below 0"; return false; }
    schema::Vec3 lo = m.positions[0], hi = m.positions[0];
    for (const schema::Vec3& p : m.positions) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    box.center = mul(add(lo, hi), 0.5f);
    box.size = {std::max(hi.x - lo.x + 2.0f * padding, 1e-3f), std::max(hi.y - lo.y + 2.0f * padding, 1e-3f), std::max(hi.z - lo.z + 2.0f * padding, 1e-3f)};
    const float largest = std::max(box.size.x, std::max(box.size.y, box.size.z));
    const auto side = [&](float s) { return std::max<std::uint32_t>(2u, static_cast<std::uint32_t>(static_cast<double>(resolution) * static_cast<double>(s) / static_cast<double>(largest) + 0.5)); };
    const std::uint32_t w = side(box.size.x), h = side(box.size.y), d = side(box.size.z);
    out = assets::TextureFile{};
    out.kind = assets::TextureFile::Kind::Texture3D;
    out.name = "sdf";
    out.width = w;
    out.height = h;
    out.depth = d;
    out.srgb = false;
    out.sampler.filter = assets::TextureFilter::Point;
    out.sampler.wrap_u = out.sampler.wrap_v = out.sampler.wrap_w = assets::TextureWrap::Clamp;
    out.rgba8.assign(static_cast<std::size_t>(w) * h * d * 4, 0);
    const auto slice = [&](std::size_t z) {
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const schema::Vec3 p{box.center.x + ((static_cast<float>(x) + 0.5f) / static_cast<float>(w) - 0.5f) * box.size.x,
                                     box.center.y + ((static_cast<float>(y) + 0.5f) / static_cast<float>(h) - 0.5f) * box.size.y,
                                     box.center.z + ((static_cast<float>(z) + 0.5f) / static_cast<float>(d) - 0.5f) * box.size.z};
                float best = 3.4e38f;
                double winding = 0.0;
                for (std::size_t t = 0; t < nt; ++t) {
                    const schema::Vec3 a = m.positions[m.indices[t * 3] % nv], b = m.positions[m.indices[t * 3 + 1] % nv], c = m.positions[m.indices[t * 3 + 2] % nv];
                    best = std::min(best, triangle_distance2(p, a, b, c));
                    winding += solid_angle(p, a, b, c);
                }
                const bool inside = std::abs(winding) > 2.0 * 3.14159265358979;
                const float dist = (inside ? -std::sqrt(best) : std::sqrt(best)) / largest;
                const std::array<std::uint8_t, 4> texel = encode_sdf_texel(dist);
                std::memcpy(&out.rgba8[((z * h + y) * w + x) * 4], texel.data(), 4);
            }
    };
    if (jobs::started() && d > 1) {
        jobs::Counter done;
        jobs::ParallelForDesc pd;
        pd.name = "vfx-bake-sdf";
        pd.subsystem = "vfx";
        pd.count = d;
        pd.batch = 1;
        pd.fn = [&slice](std::size_t b, std::size_t e) { for (std::size_t z = b; z < e; ++z) slice(z); };
        pd.signal = &done;
        jobs::parallel_for(std::move(pd));
        jobs::wait(done);
    } else {
        for (std::size_t z = 0; z < d; ++z) slice(z);
    }
    return assets::texture_file_valid(out, error);
}

namespace {
struct SampleRead { std::string how; assets::ReadMarks marks; std::uint64_t source = 0; };
std::mutex g_sample_reads_mutex;
std::map<std::uint64_t, SampleRead> g_sample_reads;
}  // namespace

bool bind_sample_asset(assets::Database& db, std::uint64_t id, std::string& error) {
    const std::shared_ptr<const assets::AssetRecord> rec = db.lookup(assets::AssetId{id});
    const std::string label = assets::AssetId{id}.str();
    const std::shared_ptr<const ShapeMesh> held = shape_mesh(id);
    const bool cached = rec != nullptr && rec->path.ends_with(".pointcache");
    const std::string how = cached ? db.checked_file(rec->path) : assets::import_mark(db, assets::AssetId{id});
    if (held != nullptr && held->source != 0 && !how.empty()) {
        std::optional<SampleRead> was;
        {
            const std::lock_guard<std::mutex> lock(g_sample_reads_mutex);
            if (const auto it = g_sample_reads.find(id); it != g_sample_reads.end() && it->second.how == how && it->second.source == held->source) was = it->second;
        }
        if (was && was->marks.hold()) { renew_shape_mesh(id, true); return true; }
    }
    assets::ReadMarks marks;
    const auto note = [&](std::uint64_t source) {
        if (cached) marks.add(how);
        const std::lock_guard<std::mutex> lock(g_sample_reads_mutex);
        g_sample_reads.insert_or_assign(id, SampleRead{how, std::move(marks), source});
    };
    // the same source bound again keeps its binding, its version and the GPU sets made of it
    const auto same = [&](std::uint64_t source) { return held != nullptr && held->source != 0 && held->source == source; };
    if (cached) {
        std::vector<std::uint8_t> bytes;
        const std::uint64_t most = 16u + static_cast<std::uint64_t>(kPointCacheMaxPoints) * 40u;
        if (!platform::read_file_bounded(db.checked_file(rec->path), most, bytes)) { error = "point cache " + label + " (" + rec->path + ") did not read"; return false; }
        const std::uint64_t source = core::xxh64(bytes.data(), bytes.size(), 0x70636863u) | 1u;
        if (same(source)) { renew_shape_mesh(id, true); note(source); return true; }
        PointCache c;
        std::string why;
        if (!deserialize_point_cache(bytes, c, why)) { error = "point cache " + label + " (" + rec->path + ") did not load: " + why; return false; }
        bytes = {};
        ShapeMesh m = point_cache_mesh(std::move(c));
        m.source = source;
        bind_shape_mesh(id, std::move(m), true);
        note(source);
        return true;
    }
    assets::MeshPrimitive prim;
    core::Sha256 hash;
    std::string why;
    if (!assets::load_model_primitive(db, assets::AssetId{id}, prim, hash, why)) { error = "mesh " + label + " did not load: " + why; return false; }
    std::uint64_t source = 0;
    std::memcpy(&source, hash.bytes.data(), sizeof source);
    source |= 1u;
    if (same(source)) { renew_shape_mesh(id, true); note(source); return true; }
    ShapeMesh m = shape_mesh_of(prim);
    if (!m.joints.empty()) {
        assets::MeshSkin skin;
        std::string skin_error;
        if (assets::load_model_skin(db, assets::AssetId{id}, skin, skin_error)) {
            m.inverse_bind.resize(skin.inverse_bind.size());
            for (std::size_t j = 0; j < skin.inverse_bind.size(); ++j) std::memcpy(m.inverse_bind[j].m, skin.inverse_bind[j].m, sizeof m.inverse_bind[j].m);
        }
    }
    m.source = source;
    bind_shape_mesh(id, std::move(m), true);
    note(source);
    return true;
}

void set_graph_sample_binder(GraphSampleBinder binder) noexcept { g_sample_binder.store(binder, std::memory_order_release); }
GraphSampleBinder graph_sample_binder() noexcept { return g_sample_binder.load(std::memory_order_acquire); }

}  // namespace jage::vfx
