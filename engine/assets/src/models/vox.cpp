// MagicaVoxel .vox: the reader, the mesher and the model of the importer (manual chapter 10, "Voxel models").
#include "jage/assets/vox.hpp"
#include "jage/core/saturate.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <numeric>
#include <set>

namespace jage::assets {
namespace {

using core::json::Value;

// ---- reading ----------------------------------------------------------------------------------------------------

struct Cursor {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;
    bool failed = false;
    [[nodiscard]] std::size_t left() const noexcept { return bytes.size() - pos; }
    std::uint32_t u32() {
        if (left() < 4) { failed = true; pos = bytes.size(); return 0; }
        const std::uint32_t v = static_cast<std::uint32_t>(bytes[pos]) | (static_cast<std::uint32_t>(bytes[pos + 1]) << 8) | (static_cast<std::uint32_t>(bytes[pos + 2]) << 16) | (static_cast<std::uint32_t>(bytes[pos + 3]) << 24);
        pos += 4;
        return v;
    }
    std::int32_t i32() { return static_cast<std::int32_t>(u32()); }
    bool string(std::string& out) {
        const std::uint32_t n = u32();
        if (failed || n > left()) { failed = true; return false; }
        out.assign(reinterpret_cast<const char*>(bytes.data() + pos), n);
        pos += n;
        return true;
    }
    bool dict(std::vector<std::pair<std::string, std::string>>& out) {
        out.clear();
        const std::uint32_t n = u32();
        if (failed || n > left() / 8) { failed = true; return false; }  // a pair is two strings of at least four bytes
        for (std::uint32_t i = 0; i < n; ++i) {
            std::string k, v;
            if (!string(k) || !string(v)) return false;
            out.emplace_back(std::move(k), std::move(v));
        }
        return true;
    }
};

using Dict = std::vector<std::pair<std::string, std::string>>;
const std::string* dict_find(const Dict& d, std::string_view key) {
    for (const auto& [k, v] : d) if (k == key) return &v;
    return nullptr;
}
bool parse_int(std::string_view s, std::int64_t& out) {
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}
// The rotation byte of the format: two row indices and three signs.
bool decode_rotation(std::int64_t r, std::int32_t out[9]) {
    if (r < 0 || r > 127) return false;
    const unsigned i1 = static_cast<unsigned>(r) & 3u, i2 = (static_cast<unsigned>(r) >> 2) & 3u;
    if (i1 > 2 || i2 > 2 || i1 == i2) return false;
    const unsigned i3 = 3 - i1 - i2;
    std::fill(out, out + 9, 0);
    out[i1] = (r & 16) != 0 ? -1 : 1;
    out[3 + i2] = (r & 32) != 0 ? -1 : 1;
    out[6 + i3] = (r & 64) != 0 ? -1 : 1;
    return true;
}
bool decode_translation(std::string_view s, std::int32_t out[3]) {
    for (int i = 0; i < 3; ++i) {
        while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
        const std::size_t end = std::min(s.find(' '), s.size());
        std::int64_t v = 0;
        if (end == 0 || !parse_int(s.substr(0, end), v) || v < -(std::int64_t{1} << 24) || v > (std::int64_t{1} << 24)) return false;
        out[i] = static_cast<std::int32_t>(v);
        s.remove_prefix(end);
    }
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    return s.empty();
}

enum class NodeKind : std::uint8_t { Transform, Group, Shape };
struct RawNode {
    NodeKind kind = NodeKind::Transform;
    std::string name;
    bool hidden = false;
    std::int32_t layer = -1;
    std::int32_t child = -1;
    std::int32_t model = -1;
    std::vector<std::int32_t> children;
    std::int32_t rotation[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    std::int32_t translation[3] = {0, 0, 0};
};
struct Parse {
    VoxFile* file = nullptr;
    std::map<std::int32_t, RawNode> nodes;
    std::set<std::int32_t> hidden_layers;
    bool have_size = false;
    std::uint32_t size[3] = {1, 1, 1};
    std::uint64_t volume = 0;
};

bool chunk_fail(std::string& error, std::string_view id, std::size_t offset, const std::string& message) {
    error = std::string(id) + " chunk at offset " + std::to_string(offset) + ": " + message;
    return false;
}

bool read_node_id(Cursor& c, std::int32_t& id) {
    id = c.i32();
    return !c.failed && id >= 0 && static_cast<std::uint32_t>(id) < kVoxMaxNodes;
}

bool read_chunk(Parse& p, std::string_view id, std::span<const std::uint8_t> data, std::size_t offset, std::string& error) {
    VoxFile& f = *p.file;
    Cursor c{data};
    if (id == "SIZE") {
        if (p.have_size) return chunk_fail(error, id, offset, "a second SIZE before the XYZI of the first");
        if (data.size() < 12) return chunk_fail(error, id, offset, "shorter than 12 bytes");
        for (std::uint32_t& s : p.size) {
            s = c.u32();
            if (s < 1 || s > kVoxMaxSize) return chunk_fail(error, id, offset, "a size of " + std::to_string(s) + " is outside 1 to " + std::to_string(kVoxMaxSize));
        }
        if (f.models.size() >= kVoxMaxModels) return chunk_fail(error, id, offset, "more than " + std::to_string(kVoxMaxModels) + " models");
        p.volume += static_cast<std::uint64_t>(p.size[0]) * p.size[1] * p.size[2];
        if (p.volume > kVoxMaxVolume) return chunk_fail(error, id, offset, "the models' volumes add up to more than " + std::to_string(kVoxMaxVolume) + " voxels");
        p.have_size = true;
    } else if (id == "XYZI") {
        if (!p.have_size) return chunk_fail(error, id, offset, "no SIZE before it");
        const std::uint32_t n = c.u32();
        if (c.failed || n > (data.size() - 4) / 4) return chunk_fail(error, id, offset, "claims " + std::to_string(n) + " voxels in " + std::to_string(data.size()) + " bytes");
        VoxModel m;
        std::copy(p.size, p.size + 3, m.size);
        m.voxels.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            const VoxVoxel v{data[4 + 4 * i], data[5 + 4 * i], data[6 + 4 * i], data[7 + 4 * i]};
            if (v.x >= m.size[0] || v.y >= m.size[1] || v.z >= m.size[2]) return chunk_fail(error, id, offset, "voxel " + std::to_string(i) + " at (" + std::to_string(v.x) + ", " + std::to_string(v.y) + ", " + std::to_string(v.z) + ") is outside the " + std::to_string(m.size[0]) + "x" + std::to_string(m.size[1]) + "x" + std::to_string(m.size[2]) + " model");
            if (v.index == 0) return chunk_fail(error, id, offset, "voxel " + std::to_string(i) + " has colour index 0");
            m.voxels.push_back(v);
        }
        f.models.push_back(std::move(m));
        p.have_size = false;
    } else if (id == "RGBA") {
        if (data.size() < 1024) return chunk_fail(error, id, offset, "shorter than 1024 bytes");
        for (std::size_t i = 0; i < 255; ++i) f.palette[i + 1] = c.u32();
        f.palette[0] = 0;
        f.custom_palette = true;
    } else if (id == "nTRN") {
        RawNode n;
        std::int32_t nid = 0;
        Dict attrs, frame;
        if (!read_node_id(c, nid) || !c.dict(attrs)) return chunk_fail(error, id, offset, "a node id outside 0 to " + std::to_string(kVoxMaxNodes - 1) + " or a truncated attribute list");
        n.child = c.i32();
        const std::int32_t reserved = c.i32();
        n.layer = c.i32();
        const std::int32_t frames = c.i32();
        if (c.failed || frames < 1 || reserved != -1 || !c.dict(frame)) return chunk_fail(error, id, offset, "truncated, or without a frame");
        if (const std::string* h = dict_find(attrs, "_hidden")) n.hidden = *h == "1";
        if (const std::string* nm = dict_find(attrs, "_name")) n.name = *nm;
        if (const std::string* r = dict_find(frame, "_r")) {
            std::int64_t v = 0;
            if (!parse_int(*r, v) || !decode_rotation(v, n.rotation)) return chunk_fail(error, id, offset, "the rotation \"" + *r + "\" is not a MagicaVoxel rotation byte");
        }
        if (const std::string* t = dict_find(frame, "_t")) {
            if (!decode_translation(*t, n.translation)) return chunk_fail(error, id, offset, "the translation \"" + *t + "\" is not three whole numbers");
        }
        if (p.nodes.size() >= kVoxMaxNodes || !p.nodes.emplace(nid, std::move(n)).second) return chunk_fail(error, id, offset, "node " + std::to_string(nid) + " twice, or more than " + std::to_string(kVoxMaxNodes) + " nodes");
    } else if (id == "nGRP") {
        RawNode n;
        n.kind = NodeKind::Group;
        std::int32_t nid = 0;
        Dict attrs;
        if (!read_node_id(c, nid) || !c.dict(attrs)) return chunk_fail(error, id, offset, "a node id outside 0 to " + std::to_string(kVoxMaxNodes - 1) + " or a truncated attribute list");
        const std::uint32_t count = c.u32();
        if (c.failed || count > c.left() / 4) return chunk_fail(error, id, offset, "claims " + std::to_string(count) + " children in " + std::to_string(data.size()) + " bytes");
        for (std::uint32_t i = 0; i < count; ++i) n.children.push_back(c.i32());
        if (p.nodes.size() >= kVoxMaxNodes || !p.nodes.emplace(nid, std::move(n)).second) return chunk_fail(error, id, offset, "node " + std::to_string(nid) + " twice, or more than " + std::to_string(kVoxMaxNodes) + " nodes");
    } else if (id == "nSHP") {
        RawNode n;
        n.kind = NodeKind::Shape;
        std::int32_t nid = 0;
        Dict attrs, model_attrs;
        if (!read_node_id(c, nid) || !c.dict(attrs)) return chunk_fail(error, id, offset, "a node id outside 0 to " + std::to_string(kVoxMaxNodes - 1) + " or a truncated attribute list");
        const std::int32_t count = c.i32();
        n.model = c.i32();
        if (c.failed || count < 1 || !c.dict(model_attrs)) return chunk_fail(error, id, offset, "truncated, or without a model");
        if (p.nodes.size() >= kVoxMaxNodes || !p.nodes.emplace(nid, std::move(n)).second) return chunk_fail(error, id, offset, "node " + std::to_string(nid) + " twice, or more than " + std::to_string(kVoxMaxNodes) + " nodes");
    } else if (id == "MATL") {
        const std::int32_t mid = c.i32();
        Dict props;
        if (c.failed || !c.dict(props)) return chunk_fail(error, id, offset, "truncated");
        if (mid >= 0 && mid < 256) if (const std::string* t = dict_find(props, "_type")) f.emit[static_cast<std::size_t>(mid)] = *t == "_emit";
    } else if (id == "LAYR") {
        const std::int32_t lid = c.i32();
        Dict attrs;
        if (c.failed || !c.dict(attrs)) return chunk_fail(error, id, offset, "truncated");
        if (const std::string* h = dict_find(attrs, "_hidden")) if (*h == "1") p.hidden_layers.insert(lid);
    }
    return true;
}

bool read_chunks(Parse& p, std::span<const std::uint8_t> bytes, std::size_t pos, std::size_t end, int depth, std::string& error) {
    while (pos < end) {
        if (end - pos < 12) { error = "truncated chunk header at offset " + std::to_string(pos); return false; }
        const std::string id(reinterpret_cast<const char*>(bytes.data() + pos), 4);
        Cursor head{bytes.subspan(pos + 4, 8)};
        const std::uint32_t n = head.u32(), m = head.u32();
        const std::size_t body = pos + 12;
        if (n > end - body) return chunk_fail(error, id, pos, "claims " + std::to_string(n) + " content bytes, " + std::to_string(end - body) + " are left");
        if (m > end - body - n) return chunk_fail(error, id, pos, "claims " + std::to_string(m) + " bytes of children, " + std::to_string(end - body - n) + " are left");
        if (!read_chunk(p, id, bytes.subspan(body, n), pos, error)) return false;
        if (m > 0) {
            if (depth >= 8) return chunk_fail(error, id, pos, "chunks nested deeper than 8");
            if (!read_chunks(p, bytes, body + n, body + n + m, depth + 1, error)) return false;
        }
        pos = body + n + m;
    }
    return true;
}

bool fold(Parse& p, std::int32_t id, int parent, bool hidden, bool direct, int depth, std::set<std::int32_t>& seen, std::string& error) {
    VoxFile& f = *p.file;
    if (depth > 64) { error = "the scene graph is nested deeper than 64 nodes"; return false; }
    const auto it = p.nodes.find(id);
    if (it == p.nodes.end()) { error = "scene graph node " + std::to_string(id) + " is not in the file"; return false; }
    if (!seen.insert(id).second) { error = "scene graph node " + std::to_string(id) + " is referenced twice"; return false; }
    const RawNode& n = it->second;
    if (n.kind == NodeKind::Group) {
        for (const std::int32_t c : n.children) if (!fold(p, c, parent, hidden, false, depth + 1, seen, error)) return false;
        return true;
    }
    if (n.kind == NodeKind::Shape) {
        if (n.model < 0 || static_cast<std::size_t>(n.model) >= f.models.size()) { error = "scene graph node " + std::to_string(id) + " names model " + std::to_string(n.model) + " of " + std::to_string(f.models.size()); return false; }
        if (direct && parent >= 0) { f.nodes[static_cast<std::size_t>(parent)].model = n.model; return true; }
        if (f.nodes.size() >= kVoxMaxNodes) { error = "more than " + std::to_string(kVoxMaxNodes) + " scene graph nodes"; return false; }
        VoxNode vn;
        vn.parent = parent;
        vn.hidden = hidden;
        vn.model = n.model;
        f.nodes.push_back(std::move(vn));
        return true;
    }
    hidden = hidden || n.hidden || (n.layer >= 0 && p.hidden_layers.contains(n.layer));
    if (f.nodes.size() >= kVoxMaxNodes) { error = "more than " + std::to_string(kVoxMaxNodes) + " scene graph nodes"; return false; }
    VoxNode vn;
    vn.parent = parent;
    vn.hidden = hidden;
    vn.name = n.name;
    std::copy(n.rotation, n.rotation + 9, vn.rotation);
    std::copy(n.translation, n.translation + 3, vn.translation);
    f.nodes.push_back(std::move(vn));
    return fold(p, n.child, static_cast<int>(f.nodes.size()) - 1, hidden, true, depth + 1, seen, error);
}

// ---- colour -----------------------------------------------------------------------------------------------------

// The sRGB curve from basic IEEE operations alone (no libm pow), so a palette derives to the same bits on every machine.
double det_log(double x) {
    int e = 0;
    double m = std::frexp(x, &e);
    if (m < 0.70710678118654752) { m *= 2; --e; }
    const double t = (m - 1) / (m + 1), t2 = t * t;
    double sum = 0, term = t;
    for (int k = 1; k <= 41; k += 2) { sum += term / k; term *= t2; }
    return 2 * sum + e * 0.693147180559945309417232121458;
}
double det_exp(double y) {
    const double ln2 = 0.693147180559945309417232121458;
    const int n = jage::core::saturate_cast<int>(std::floor(y / ln2 + 0.5));
    const double r = y - n * ln2;
    double sum = 1, term = 1;
    for (int k = 1; k <= 24; ++k) { term *= r / k; sum += term; }
    return std::ldexp(sum, n);
}
const std::array<float, 256>& linear_table() {
    static const std::array<float, 256> table = [] {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i) {
            const double c = i / 255.0;
            t[static_cast<std::size_t>(i)] = static_cast<float>(c <= 0.04045 ? c / 12.92 : det_exp(2.4 * det_log((c + 0.055) / 1.055)));
        }
        return t;
    }();
    return table;
}
constexpr float kAoLevel[4] = {136.0f / 255.0f, 178.0f / 255.0f, 218.0f / 255.0f, 255.0f / 255.0f};

// ---- meshing ----------------------------------------------------------------------------------------------------

struct Face { int n_axis, n_sign, u_axis, v_axis; };
// u x v = n for every face, so the corners in order run counter-clockwise seen from outside
constexpr Face kFaces[6] = {{0, 1, 1, 2}, {0, -1, 2, 1}, {1, 1, 2, 0}, {1, -1, 0, 2}, {2, 1, 0, 1}, {2, -1, 1, 0}};

using Entry = VoxFaceEntry;

struct Mesher {
    const VoxGrid& grid;
    std::span<const std::uint32_t> palette;
    const VoxMeshOptions& o;
    std::vector<MeshPrimitive>& prims;
    std::vector<Entry>& entries;
    MeshPrimitive& surface;
    float px, py, factor;
    std::uint64_t quads = 0, visited = 0;

    [[nodiscard]] MeshPrimitive& primitive(std::uint8_t index) { return o.glow[index] ? prims[index] : surface; }
    void position(MeshPrimitive& p, const std::int32_t (&c)[3]) const {
        const float x = static_cast<float>(c[0]) * factor, y = static_cast<float>(c[1]) * factor, z = static_cast<float>(c[2]) * factor;
        p.positions.push_back(Vec3{(x - px) * o.voxel_size, z * o.voxel_size, -((y - py) * o.voxel_size)});
    }
    [[nodiscard]] float occlusion(std::uint8_t level) const noexcept { return o.ao_strength >= 1.0f ? kAoLevel[level] : 1.0f - o.ao_strength * (1.0f - kAoLevel[level]); }
    [[nodiscard]] bool quad(const Face& face, const std::int32_t (&cell)[3], int w, int h, const Entry& s) {
        if (++quads > o.max_quads) return false;
        MeshPrimitive& p = primitive(s.index);
        const std::uint32_t rgba = palette[s.index];
        const auto& lin = linear_table();
        const float rgb[3] = {lin[rgba & 255u], lin[(rgba >> 8) & 255u], lin[(rgba >> 16) & 255u]};
        std::int32_t base[3] = {cell[0], cell[1], cell[2]};
        if (face.n_sign > 0) base[face.n_axis] += 1;
        const int du[4] = {0, w, w, 0}, dv[4] = {0, 0, h, h};
        const auto first = static_cast<std::uint32_t>(p.positions.size());
        const float nx = face.n_axis == 0 ? static_cast<float>(face.n_sign) : 0.0f, ny = face.n_axis == 2 ? static_cast<float>(face.n_sign) : 0.0f, nz = face.n_axis == 1 ? -static_cast<float>(face.n_sign) : 0.0f;
        for (int k = 0; k < 4; ++k) {
            std::int32_t corner[3] = {base[0], base[1], base[2]};
            corner[face.u_axis] += du[k];
            corner[face.v_axis] += dv[k];
            position(p, corner);
            p.normals.push_back(Vec3{nx, ny, nz});
            const float a = occlusion(s.ao[k]);
            p.colors.push_back(Vec4{rgb[0] * a, rgb[1] * a, rgb[2] * a, 1.0f});
        }
        const bool flip = s.ao[0] + s.ao[2] < s.ao[1] + s.ao[3];
        const std::uint32_t order[6] = {flip ? 1u : 0u, flip ? 2u : 1u, flip ? 3u : 2u, flip ? 1u : 0u, flip ? 3u : 2u, flip ? 0u : 3u};
        for (const std::uint32_t i : order) p.indices.push_back(first + i);
        return true;
    }
    [[nodiscard]] bool solid(const std::int32_t (&c)[3]) {
        ++visited;
        return grid.at(c[0], c[1], c[2]) != 0;
    }

    // the work is the voxel list: a cell no voxel names is never looked at except as a neighbour of one
    [[nodiscard]] bool run() {
        const std::int32_t dims[3] = {static_cast<std::int32_t>(grid.sx), static_cast<std::int32_t>(grid.sy), static_cast<std::int32_t>(grid.sz)};
        for (const Face& face : kFaces) {
            entries.clear();
            for (const VoxVoxel& v : grid.voxels) {
                ++visited;
                const std::int32_t c[3] = {v.x, v.y, v.z};
                std::int32_t out[3] = {c[0], c[1], c[2]};
                out[face.n_axis] += face.n_sign;
                if (solid(out)) continue;
                Entry e;
                e.key = (static_cast<std::uint32_t>(c[face.n_axis]) << 16) | (static_cast<std::uint32_t>(c[face.v_axis]) << 8) | static_cast<std::uint32_t>(c[face.u_axis]);
                e.index = v.index;
                if (o.ao && !o.glow[v.index]) {
                    for (int k = 0; k < 4; ++k) {
                        const int su = (k == 1 || k == 2) ? 1 : -1, sv = k >= 2 ? 1 : -1;
                        std::int32_t a[3] = {out[0], out[1], out[2]}, b[3] = {out[0], out[1], out[2]}, d[3] = {out[0], out[1], out[2]};
                        a[face.u_axis] += su;
                        b[face.v_axis] += sv;
                        d[face.u_axis] += su;
                        d[face.v_axis] += sv;
                        const int s1 = solid(a) ? 1 : 0, s2 = solid(b) ? 1 : 0, corner = solid(d) ? 1 : 0;
                        e.ao[k] = static_cast<std::uint8_t>(s1 + s2 == 2 ? 0 : 3 - (s1 + s2 + corner));
                    }
                }
                entries.push_back(e);
            }
            std::sort(entries.begin(), entries.end(), [](const Entry& x, const Entry& y) { return x.key < y.key; });
            const std::int32_t du_n = dims[face.u_axis], dv_n = dims[face.v_axis];
            const auto find = [&](std::int32_t slice, std::int32_t x, std::int32_t y) -> Entry* {
                if (x >= du_n || y >= dv_n) return nullptr;
                const std::uint32_t key = (static_cast<std::uint32_t>(slice) << 16) | (static_cast<std::uint32_t>(y) << 8) | static_cast<std::uint32_t>(x);
                const auto it = std::lower_bound(entries.begin(), entries.end(), key, [](const Entry& e, std::uint32_t k) { return e.key < k; });
                return it != entries.end() && it->key == key ? &*it : nullptr;
            };
            for (std::size_t at = 0; at < entries.size(); ++at) {
                if (entries[at].done) continue;
                const Entry slot = entries[at];
                const std::int32_t slice = static_cast<std::int32_t>(slot.key >> 16), j = static_cast<std::int32_t>((slot.key >> 8) & 255u), i = static_cast<std::int32_t>(slot.key & 255u);
                int w = 1, h = 1;
                if (o.greedy && slot.flat()) {
                    const auto same = [&](std::int32_t x, std::int32_t y) {
                        const Entry* t = find(slice, x, y);
                        return t != nullptr && !t->done && t->index == slot.index && t->flat() && t->ao[0] == slot.ao[0];
                    };
                    while (same(i + w, j)) ++w;
                    for (bool grow = true; grow && j + h < dv_n;) {
                        for (int x = 0; x < w && grow; ++x) grow = same(i + x, j + h);
                        if (grow) ++h;
                    }
                }
                for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) find(slice, i + x, j + y)->done = true;
                std::int32_t c[3];
                c[face.n_axis] = slice;
                c[face.u_axis] = i;
                c[face.v_axis] = j;
                if (!quad(face, c, w, h, slot)) return false;
            }
        }
        return true;
    }
};

void set_bounds(MeshPrimitive& p, float pad) {
    if (p.positions.empty()) return;
    p.bounds_min = p.bounds_max = p.positions.front();
    for (const Vec3& v : p.positions) {
        p.bounds_min = Vec3{std::min(p.bounds_min.x, v.x), std::min(p.bounds_min.y, v.y), std::min(p.bounds_min.z, v.z)};
        p.bounds_max = Vec3{std::max(p.bounds_max.x, v.x), std::max(p.bounds_max.y, v.y), std::max(p.bounds_max.z, v.z)};
    }
    if (pad <= 0) return;
    p.bounds_min = Vec3{p.bounds_min.x - pad, p.bounds_min.y - pad, p.bounds_min.z - pad};
    p.bounds_max = Vec3{p.bounds_max.x + pad, p.bounds_max.y + pad, p.bounds_max.z + pad};
}

// ---- the model ----------------------------------------------------------------------------------------------------

// A name of at most 64 bytes of valid UTF-8 without control characters; every other byte becomes an underscore.
std::string clean_name(std::string_view s) {
    std::string out;
    std::size_t i = 0;
    while (i < s.size() && out.size() < 64) {
        const auto lead = static_cast<unsigned char>(s[i]);
        std::size_t len = lead < 0x80 ? 1 : lead >= 0xF0 && lead < 0xF8 ? 4 : lead >= 0xE0 && lead < 0xF0 ? 3 : lead >= 0xC2 && lead < 0xE0 ? 2 : 0;
        std::uint32_t cp = len == 1 ? lead : len == 2 ? lead & 0x1Fu : len == 3 ? lead & 0x0Fu : lead & 0x07u;
        bool valid = len != 0 && i + len <= s.size();
        for (std::size_t k = 1; valid && k < len; ++k) {
            const auto cont = static_cast<unsigned char>(s[i + k]);
            valid = (cont & 0xC0u) == 0x80u;
            cp = (cp << 6) | (cont & 0x3Fu);
        }
        valid = valid && (len != 3 || cp >= 0x800) && (len != 4 || (cp >= 0x10000 && cp <= 0x10FFFF)) && !(cp >= 0xD800 && cp <= 0xDFFF) && cp >= 0x20 && cp != 0x7f && !(cp >= 0x80 && cp < 0xA0);
        if (!valid) { out.push_back('_'); ++i; continue; }
        if (out.size() + len > 64) break;
        out.append(s.substr(i, len));
        i += len;
    }
    return out;
}

struct Mat3 { std::int32_t m[9]; };
Mat3 mul(const Mat3& a, const Mat3& b) {
    Mat3 r{};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) { std::int32_t s = 0; for (int k = 0; k < 3; ++k) s += a.m[i * 3 + k] * b.m[k * 3 + j]; r.m[i * 3 + j] = s; }
    return r;
}
std::int32_t det(const Mat3& a) {
    const auto& m = a.m;
    return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
}
Vec4 quaternion_of(const Mat3& a) {
    const auto& m = a.m;
    const float tr = static_cast<float>(m[0] + m[4] + m[8]);
    Vec4 q;
    if (tr > 0) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q = Vec4{static_cast<float>(m[7] - m[5]) / s, static_cast<float>(m[2] - m[6]) / s, static_cast<float>(m[3] - m[1]) / s, s / 4.0f};
    } else if (m[0] > m[4] && m[0] > m[8]) {
        const float s = std::sqrt(1.0f + static_cast<float>(m[0] - m[4] - m[8])) * 2.0f;
        q = Vec4{s / 4.0f, static_cast<float>(m[1] + m[3]) / s, static_cast<float>(m[2] + m[6]) / s, static_cast<float>(m[7] - m[5]) / s};
    } else if (m[4] > m[8]) {
        const float s = std::sqrt(1.0f + static_cast<float>(m[4] - m[0] - m[8])) * 2.0f;
        q = Vec4{static_cast<float>(m[1] + m[3]) / s, s / 4.0f, static_cast<float>(m[5] + m[7]) / s, static_cast<float>(m[2] - m[6]) / s};
    } else {
        const float s = std::sqrt(1.0f + static_cast<float>(m[8] - m[0] - m[4])) * 2.0f;
        q = Vec4{static_cast<float>(m[2] + m[6]) / s, static_cast<float>(m[5] + m[7]) / s, s / 4.0f, static_cast<float>(m[3] - m[1]) / s};
    }
    return q;
}

}  // namespace

std::array<std::uint32_t, 256> vox_default_palette() {
    std::array<std::uint32_t, 256> p{};
    for (std::uint32_t n = 0; n < 215; ++n) {
        const std::uint32_t r = 0xffu - 0x33u * (n / 36), g = 0xffu - 0x33u * ((n / 6) % 6), b = 0xffu - 0x33u * (n % 6);
        p[n + 1] = 0xff000000u | (b << 16) | (g << 8) | r;
    }
    constexpr std::uint32_t ramp[10] = {0xee, 0xdd, 0xbb, 0xaa, 0x88, 0x77, 0x55, 0x44, 0x22, 0x11};
    for (std::size_t k = 0; k < 10; ++k) {
        p[216 + k] = 0xff000000u | ramp[k];
        p[226 + k] = 0xff000000u | (ramp[k] << 8);
        p[236 + k] = 0xff000000u | (ramp[k] << 16);
        p[246 + k] = 0xff000000u | (ramp[k] << 16) | (ramp[k] << 8) | ramp[k];
    }
    return p;
}

bool load_vox(std::span<const std::uint8_t> bytes, VoxFile& out, std::string& error) {
    out = VoxFile{};
    if (bytes.size() < 20) { error = "not a MagicaVoxel file: " + std::to_string(bytes.size()) + " bytes"; return false; }
    if (std::string_view(reinterpret_cast<const char*>(bytes.data()), 4) != "VOX ") { error = "not a MagicaVoxel file: no \"VOX \" signature"; return false; }
    Cursor head{bytes.subspan(4, 4)};
    out.version = head.u32();
    if (out.version < 150 || out.version > 999) { error = "unsupported .vox version " + std::to_string(out.version); return false; }
    if (std::string_view(reinterpret_cast<const char*>(bytes.data() + 8), 4) != "MAIN") { error = "the first chunk is not MAIN"; return false; }
    out.palette = vox_default_palette();
    Parse p;
    p.file = &out;
    if (!read_chunks(p, bytes, 8, bytes.size(), 0, error)) return false;
    if (p.have_size) { error = "a SIZE chunk without its XYZI"; return false; }
    if (out.models.empty()) { error = "the file has no model"; return false; }
    if (!p.nodes.empty()) {
        std::set<std::int32_t> referenced;
        for (const auto& [id, n] : p.nodes) {
            if (n.kind == NodeKind::Transform) referenced.insert(n.child);
            for (const std::int32_t c : n.children) referenced.insert(c);
        }
        std::int32_t root = -1;
        if (p.nodes.contains(0)) root = 0;
        else for (const auto& [id, n] : p.nodes) if (!referenced.contains(id)) { root = id; break; }
        if (root < 0) { error = "the scene graph has no root"; return false; }
        std::set<std::int32_t> seen;
        if (!fold(p, root, -1, false, false, 0, seen, error)) return false;
    }
    return true;
}

namespace {
[[nodiscard]] std::uint32_t cell_key(const VoxVoxel& v) noexcept { return static_cast<std::uint32_t>(v.x) | (static_cast<std::uint32_t>(v.y) << 8) | (static_cast<std::uint32_t>(v.z) << 16); }
}  // namespace

std::uint8_t VoxGrid::at(std::int64_t x, std::int64_t y, std::int64_t z) const noexcept {
    if (x < 0 || y < 0 || z < 0 || x >= static_cast<std::int64_t>(sx) || y >= static_cast<std::int64_t>(sy) || z >= static_cast<std::int64_t>(sz)) return 0;
    const std::uint32_t key = static_cast<std::uint32_t>(x) | (static_cast<std::uint32_t>(y) << 8) | (static_cast<std::uint32_t>(z) << 16);
    const auto it = std::lower_bound(voxels.begin(), voxels.end(), key, [](const VoxVoxel& v, std::uint32_t k) { return cell_key(v) < k; });
    return it != voxels.end() && cell_key(*it) == key ? it->index : std::uint8_t{0};
}

VoxGrid vox_grid(const VoxModel& model) {
    VoxGrid g;
    VoxScratch scratch;
    vox_grid(model, g, scratch);
    return g;
}

void vox_grid(const VoxModel& model, VoxGrid& out, VoxScratch& scratch) {
    out.sx = model.size[0];
    out.sy = model.size[1];
    out.sz = model.size[2];
    out.voxels.clear();
    std::vector<VoxVoxel>& sorted = scratch.sorted;
    sorted.clear();
    for (const VoxVoxel& v : model.voxels) if (v.x < out.sx && v.y < out.sy && v.z < out.sz && v.index != 0) sorted.push_back(v);
    std::stable_sort(sorted.begin(), sorted.end(), [](const VoxVoxel& a, const VoxVoxel& b) { return cell_key(a) < cell_key(b); });
    for (std::size_t i = 0; i < sorted.size(); ++i) if (i + 1 == sorted.size() || cell_key(sorted[i + 1]) != cell_key(sorted[i])) out.voxels.push_back(sorted[i]);
}

VoxGrid vox_downsample(const VoxGrid& grid, std::uint32_t factor) {
    VoxGrid out;
    VoxScratch scratch;
    vox_downsample(grid, factor, out, scratch);
    return out;
}

void vox_downsample(const VoxGrid& grid, std::uint32_t factor, VoxGrid& out, VoxScratch& scratch) {
    if (factor != 2 && factor != 4) { out = grid; return; }
    out.sx = (grid.sx + factor - 1) / factor;
    out.sy = (grid.sy + factor - 1) / factor;
    out.sz = (grid.sz + factor - 1) / factor;
    out.voxels.clear();
    // (block, colour) pairs, sorted: a block's voxels are one run, its colours runs inside it
    auto& cells = scratch.cells;
    cells.clear();
    for (const VoxVoxel& v : grid.voxels) cells.emplace_back((v.x / factor) | ((v.y / factor) << 8) | ((v.z / factor) << 16), v.index);
    std::sort(cells.begin(), cells.end());
    const std::size_t keep = factor == 2 ? 2 : 12;
    for (std::size_t i = 0; i < cells.size();) {
        std::size_t end = i;
        while (end < cells.size() && cells[end].first == cells[i].first) ++end;
        if (end - i >= keep) {
            std::size_t best = i, best_run = 0;
            for (std::size_t j = i; j < end;) {
                std::size_t k = j;
                while (k < end && cells[k].second == cells[j].second) ++k;
                if (k - j > best_run) { best_run = k - j; best = j; }
                j = k;
            }
            const std::uint32_t block = cells[i].first;
            out.voxels.push_back(VoxVoxel{static_cast<std::uint8_t>(block & 255u), static_cast<std::uint8_t>((block >> 8) & 255u), static_cast<std::uint8_t>(block >> 16), cells[best].second});
        }
        i = end;
    }
}

bool parse_vox_settings(const Value& settings, VoxSettings& out, std::string& error) {
    if (settings.is_null()) return true;
    if (settings.type() != core::json::Type::Object) { error = "the vox settings are not an object"; return false; }
    const auto number = [&](const char* key, double lo, double hi, double& v) {
        const Value* x = settings.find(key);
        if (x == nullptr) return true;
        if (!x->is_number() || !(x->as_double() >= lo) || !(x->as_double() <= hi)) { error = std::string("vox setting ") + key + " is not a number from " + std::to_string(lo) + " to " + std::to_string(hi); return false; }
        v = x->as_double();
        return true;
    };
    const auto flag = [&](const char* key, bool& v) {
        const Value* x = settings.find(key);
        if (x == nullptr) return true;
        if (x->type() != core::json::Type::Bool) { error = std::string("vox setting ") + key + " is not true or false"; return false; }
        v = x->as_bool();
        return true;
    };
    double size = static_cast<double>(out.voxel_size), strength = static_cast<double>(out.emissive_strength);
    double ao_strength = static_cast<double>(out.ao_strength), padding = static_cast<double>(out.bounds_padding);
    if (!number("voxel_size", 1e-6, 1e4, size) || !number("emissive_strength", 0, 1e6, strength) || !number("ao_strength", 0, 1, ao_strength) || !number("bounds_padding", 0, 256, padding)) return false;
    if (const Value* x = settings.find("lods")) {
        if (x->type() != core::json::Type::Int || x->as_int() < 1 || x->as_int() > 3) { error = "vox setting lods is not 1, 2 or 3"; return false; }
        out.lods = static_cast<std::uint32_t>(x->as_int());
    }
    if (!flag("ao", out.ao) || !flag("greedy", out.greedy) || !flag("emissive_from_alpha", out.emissive_from_alpha)) return false;
    out.voxel_size = static_cast<float>(size);
    out.emissive_strength = static_cast<float>(strength);
    out.ao_strength = static_cast<float>(ao_strength);
    out.bounds_padding = static_cast<float>(padding);
    return true;
}

namespace {
void clear_primitive(MeshPrimitive& p) {
    p.name.clear();
    p.positions.clear();
    p.normals.clear();
    p.tangents.clear();
    p.uv0.clear();
    p.uv1.clear();
    p.uv2.clear();
    p.uv3.clear();
    p.colors.clear();
    p.joints.clear();
    p.weights.clear();
    p.joints1.clear();
    p.weights1.clear();
    p.indices.clear();
    p.material = -1;
    p.bounds_min = p.bounds_max = Vec3{};
}
}  // namespace

bool mesh_vox_grid(const VoxGrid& grid, std::span<const std::uint32_t> palette, const VoxMeshOptions& options, MeshPrimitive& surface, std::vector<std::pair<std::uint8_t, MeshPrimitive>>& glowing, VoxMeshStats* stats, VoxScratch* scratch) {
    VoxScratch local;
    VoxScratch& work = scratch != nullptr ? *scratch : local;
    work.prims.resize(256);
    for (auto& g : glowing) std::swap(work.prims[g.first], g.second);
    glowing.clear();
    for (MeshPrimitive& p : work.prims) clear_primitive(p);
    clear_primitive(surface);
    if (palette.size() < 256) return false;
    Mesher m{grid, palette, options, work.prims, work.entries, surface, static_cast<float>(options.full[0]) / 2.0f, static_cast<float>(options.full[1]) / 2.0f, static_cast<float>(options.factor)};
    const bool whole = m.run();
    if (stats != nullptr) stats->cells += m.visited;
    if (!whole) { clear_primitive(surface); return false; }
    const float pad = options.bounds_padding * options.voxel_size;
    set_bounds(surface, pad);
    for (std::size_t i = 1; i < 256; ++i) {
        if (work.prims[i].positions.empty()) continue;
        set_bounds(work.prims[i], pad);
        glowing.emplace_back(static_cast<std::uint8_t>(i), MeshPrimitive{});
        std::swap(glowing.back().second, work.prims[i]);
    }
    return true;
}

std::vector<std::uint8_t> vox_glowing(const VoxFile& file, const VoxSettings& settings) {
    std::array<bool, 256> used{};
    for (const VoxModel& m : file.models) for (const VoxVoxel& v : m.voxels) used[v.index] = true;
    std::vector<std::uint8_t> out;
    for (std::size_t i = 1; i < 256; ++i) {
        const bool glow = file.emit[i] || (settings.emissive_from_alpha && (file.palette[i] >> 24) < 255);
        if (used[i] && glow) out.push_back(static_cast<std::uint8_t>(i));
    }
    return out;
}

bool build_vox_model(const VoxFile& file, const VoxSettings& settings, std::string_view stem, Model& out, std::string& error, VoxMeshStats* stats) {
    out = Model{};
    const std::vector<std::uint8_t> glowing = vox_glowing(file, settings);
    VoxMeshOptions options;
    options.voxel_size = settings.voxel_size;
    options.ao = settings.ao;
    options.ao_strength = settings.ao_strength;
    options.bounds_padding = settings.bounds_padding;
    options.greedy = settings.greedy;
    for (const std::uint8_t i : glowing) options.glow[i] = true;
    const auto& lin = linear_table();

    MaterialData surface;
    surface.name = "vox";
    surface.metallic = 0;
    surface.roughness = 1;
    surface.vertex_colors = true;
    out.materials.push_back(surface);
    for (const std::uint8_t i : glowing) {
        const std::uint32_t c = file.palette[i];
        MaterialData m = surface;
        m.name = "glow-" + std::to_string(i);
        m.emissive = Vec3{lin[c & 255u] * settings.emissive_strength, lin[(c >> 8) & 255u] * settings.emissive_strength, lin[(c >> 16) & 255u] * settings.emissive_strength};
        out.materials.push_back(m);
    }

    // the name of a model: its transform node's, else the file's for a lone model, else its number; unique across meshes
    std::set<std::string> taken;
    std::map<std::string, std::size_t> tried;
    const auto unique = [&](const std::string& name) {
        std::size_t& n = tried[name];
        for (;;) {
            const std::string candidate = ++n == 1 ? name : name + "_" + std::to_string(n);
            if (taken.insert(candidate).second) return candidate;
        }
    };
    std::vector<std::string> node_names(file.models.size());
    for (const VoxNode& n : file.nodes) if (n.model >= 0 && !n.name.empty() && node_names[static_cast<std::size_t>(n.model)].empty()) node_names[static_cast<std::size_t>(n.model)] = clean_name(n.name);
    std::vector<std::string> model_names(file.models.size());
    for (std::size_t i = 0; i < file.models.size(); ++i) {
        std::string name = node_names[i];
        if (name.empty()) name = file.models.size() == 1 && !stem.empty() ? clean_name(stem) : "model" + std::to_string(i);
        model_names[i] = unique(name);
    }

    // the scene graph in the y-up frame: MagicaVoxel's z-up point (x, y, z) becomes (x, z, -y), and the pivot of a mesh is the bottom centre of its footprint.
    // A mirroring rotation is never a negative scale: a shape's mesh is mirrored in its vertices (a second mesh with the winding flipped), a group hands the mirror to its children.
    const Mat3 to_y_up{{1, 0, 0, 0, 0, 1, 0, -1, 0}};
    const Mat3 from_y_up{{1, 0, 0, 0, 0, -1, 0, 1, 0}};
    struct Placed { Mat3 rs; double t[3]; bool mirror; };
    std::vector<Placed> placed(file.nodes.size());
    std::vector<bool> handed(file.nodes.size(), false);
    std::vector<bool> referenced(file.models.size(), false), shown(file.models.size(), file.nodes.empty()), mirrored_model(file.models.size(), false);
    const double voxel = static_cast<double>(settings.voxel_size);
    for (std::size_t i = 0; i < file.nodes.size(); ++i) {
        const VoxNode& vn = file.nodes[i];
        const Mat3 rv{{vn.rotation[0], vn.rotation[1], vn.rotation[2], vn.rotation[3], vn.rotation[4], vn.rotation[5], vn.rotation[6], vn.rotation[7], vn.rotation[8]}};
        double w[3] = {static_cast<double>(vn.translation[0]), static_cast<double>(vn.translation[1]), static_cast<double>(vn.translation[2])};
        if (vn.model >= 0) {
            const VoxModel& model = file.models[static_cast<std::size_t>(vn.model)];
            const double d[3] = {model.size[0] / 2.0 - model.size[0] / 2, model.size[1] / 2.0 - model.size[1] / 2, -static_cast<double>(model.size[2] / 2)};
            for (int k = 0; k < 3; ++k) w[k] += rv.m[k * 3] * d[0] + rv.m[k * 3 + 1] * d[1] + rv.m[k * 3 + 2] * d[2];
        }
        Placed& pl = placed[i];
        pl.rs = mul(mul(to_y_up, rv), from_y_up);
        pl.t[0] = w[0] * voxel;
        pl.t[1] = w[2] * voxel;
        pl.t[2] = -w[1] * voxel;
        if (vn.parent >= 0 && handed[static_cast<std::size_t>(vn.parent)]) {
            for (int k = 0; k < 3; ++k) pl.rs.m[k] = -pl.rs.m[k];
            pl.t[0] = -pl.t[0];
        }
        pl.mirror = det(pl.rs) < 0;
        if (pl.mirror) {
            for (int k = 0; k < 3; ++k) pl.rs.m[k * 3] = -pl.rs.m[k * 3];
            if (vn.model < 0) handed[i] = true;
        }
        if (vn.model >= 0) {
            referenced[static_cast<std::size_t>(vn.model)] = true;
            if (!vn.hidden) {
                shown[static_cast<std::size_t>(vn.model)] = true;
                if (pl.mirror) mirrored_model[static_cast<std::size_t>(vn.model)] = true;
            }
        }
    }
    for (std::size_t i = 0; i < file.models.size(); ++i) if (!referenced[i]) shown[i] = true;

    std::vector<std::vector<int>> lod_mesh(file.models.size());
    std::uint64_t quads_left = kVoxMaxQuads;
    for (std::size_t i = 0; i < file.models.size(); ++i) {
        if (!shown[i]) continue;
        const VoxModel& model = file.models[i];
        const VoxGrid full = vox_grid(model);
        options.full = {model.size[0], model.size[1], model.size[2]};
        for (std::uint32_t lod = 0; lod < settings.lods; ++lod) {
            const std::uint32_t factor = 1u << lod;
            options.factor = factor;
            const VoxGrid grid = lod == 0 ? full : vox_downsample(full, factor);
            MeshPrimitive top;
            std::vector<std::pair<std::uint8_t, MeshPrimitive>> glow;
            options.max_quads = quads_left;
            if (!mesh_vox_grid(grid, file.palette, options, top, glow, stats)) { error = "the meshes of the file have more than " + std::to_string(kVoxMaxQuads) + " faces"; return false; }
            quads_left -= (top.positions.size() + std::accumulate(glow.begin(), glow.end(), std::size_t{0}, [](std::size_t a, const auto& g) { return a + g.second.positions.size(); })) / 4;
            MeshData md;
            md.name = lod == 0 ? model_names[i] : unique(model_names[i] + ".lod" + std::to_string(lod));
            if (!top.positions.empty()) {
                top.name = md.name;
                top.material = 0;
                md.primitives.push_back(std::move(top));
            }
            for (auto& [index, prim] : glow) {
                prim.name = md.name + ".glow" + std::to_string(index);
                prim.material = 1 + static_cast<int>(std::find(glowing.begin(), glowing.end(), index) - glowing.begin());
                md.primitives.push_back(std::move(prim));
            }
            for (const MeshPrimitive& p : md.primitives) if (!primitive_consistent(p)) { error = "the mesh of model " + std::to_string(i) + " is inconsistent"; return false; }
            lod_mesh[i].push_back(static_cast<int>(out.meshes.size()));
            out.meshes.push_back(std::move(md));
        }
    }
    // the mirrored copies: x negated about the pivot, the normals with it, two indices of every triangle swapped
    std::vector<int> mirror_mesh(file.models.size(), -1);
    for (std::size_t i = 0; i < file.models.size(); ++i) {
        if (!mirrored_model[i]) continue;
        for (std::size_t lod = 0; lod < lod_mesh[i].size(); ++lod) {
            const MeshData source = out.meshes[static_cast<std::size_t>(lod_mesh[i][lod])];
            MeshData md;
            md.name = unique(model_names[i] + ".mirror" + (lod == 0 ? std::string() : ".lod" + std::to_string(lod)));
            for (MeshPrimitive prim : source.primitives) {
                prim.name = md.name + prim.name.substr(std::min(prim.name.size(), source.name.size()));
                for (Vec3& v : prim.positions) v.x = -v.x;
                for (Vec3& v : prim.normals) v.x = -v.x;
                for (std::size_t t = 0; t + 2 < prim.indices.size(); t += 3) std::swap(prim.indices[t + 1], prim.indices[t + 2]);
                const float low = -prim.bounds_max.x;
                prim.bounds_max.x = -prim.bounds_min.x;
                prim.bounds_min.x = low;
                md.primitives.push_back(std::move(prim));
            }
            if (lod == 0) mirror_mesh[i] = static_cast<int>(out.meshes.size());
            out.meshes.push_back(std::move(md));
        }
    }

    const auto node_for = [&](const VoxNode& vn, std::size_t at) {
        NodeData n;
        n.parent = vn.parent;
        n.name = !vn.name.empty() ? clean_name(vn.name) : vn.model >= 0 ? model_names[static_cast<std::size_t>(vn.model)] : "group-" + std::to_string(at);
        const Placed& pl = placed[at];
        if (vn.model >= 0 && !vn.hidden) n.mesh = pl.mirror ? mirror_mesh[static_cast<std::size_t>(vn.model)] : lod_mesh[static_cast<std::size_t>(vn.model)].front();
        n.translation = Vec3{static_cast<float>(pl.t[0]), static_cast<float>(pl.t[1]), static_cast<float>(pl.t[2])};
        n.rotation = quaternion_of(pl.rs);
        return n;
    };
    if (file.nodes.empty()) {
        for (std::size_t i = 0; i < file.models.size(); ++i) {
            NodeData n;
            n.name = model_names[i];
            n.mesh = lod_mesh[i].front();
            out.roots.push_back(static_cast<int>(out.nodes.size()));
            out.nodes.push_back(std::move(n));
        }
    } else {
        for (std::size_t i = 0; i < file.nodes.size(); ++i) {
            out.nodes.push_back(node_for(file.nodes[i], i));
            if (file.nodes[i].parent >= 0) out.nodes[static_cast<std::size_t>(file.nodes[i].parent)].children.push_back(static_cast<int>(i));
            else out.roots.push_back(static_cast<int>(i));
        }
    }
    return true;
}

Value vox_summary(const VoxFile& file, const VoxSettings& settings, const Model& model) {
    core::json::Object o = model_summary(model).as_object();
    std::int64_t voxels = 0;
    for (const VoxModel& m : file.models) voxels += static_cast<std::int64_t>(m.voxels.size());
    o.emplace_back("vox_version", Value(static_cast<std::int64_t>(file.version)));
    o.emplace_back("models", Value(static_cast<std::int64_t>(file.models.size())));
    o.emplace_back("voxels", Value(voxels));
    o.emplace_back("palette", Value(file.custom_palette ? "file" : "default"));
    core::json::Array sizes;
    for (const VoxModel& m : file.models) sizes.emplace_back(core::json::Array{Value(static_cast<std::int64_t>(m.size[0])), Value(static_cast<std::int64_t>(m.size[1])), Value(static_cast<std::int64_t>(m.size[2]))});
    o.emplace_back("sizes", Value(std::move(sizes)));
    core::json::Array glow;
    for (const std::uint8_t i : vox_glowing(file, settings)) glow.emplace_back(static_cast<std::int64_t>(i));
    o.emplace_back("glowing", Value(std::move(glow)));
    o.emplace_back("voxel_size", Value(static_cast<double>(settings.voxel_size)));
    o.emplace_back("ao", Value(settings.ao));
    o.emplace_back("ao_strength", Value(static_cast<double>(settings.ao_strength)));
    o.emplace_back("bounds_padding", Value(static_cast<double>(settings.bounds_padding)));
    o.emplace_back("greedy", Value(settings.greedy));
    o.emplace_back("lods", Value(static_cast<std::int64_t>(settings.lods)));
    return Value(std::move(o));
}

}  // namespace jage::assets
