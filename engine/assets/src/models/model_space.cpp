// A model's lengths and axes into JAGE's space (manual 10, "Model import settings").
#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

#include "model_float.hpp"
#include "jage/assets/model.hpp"

namespace jage::assets {
namespace {

struct Quat { double x = 0, y = 0, z = 0, w = 1; };

Quat mul(const Quat& a, const Quat& b) {
    return Quat{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// a proper rotation matrix (rows) whose entries are 0 and 1 in magnitude as a unit quaternion
Quat quat_of(const std::array<std::array<double, 3>, 3>& r) {
    const double trace = r[0][0] + r[1][1] + r[2][2];
    Quat q;
    if (trace > 0) {
        const double s = std::sqrt(trace + 1.0) * 2;
        q = Quat{(r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s, 0.25 * s};
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        const double s = std::sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2;
        q = Quat{0.25 * s, (r[0][1] + r[1][0]) / s, (r[0][2] + r[2][0]) / s, (r[2][1] - r[1][2]) / s};
    } else if (r[1][1] > r[2][2]) {
        const double s = std::sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2;
        q = Quat{(r[0][1] + r[1][0]) / s, 0.25 * s, (r[1][2] + r[2][1]) / s, (r[0][2] - r[2][0]) / s};
    } else {
        const double s = std::sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2;
        q = Quat{(r[0][2] + r[2][0]) / s, (r[1][2] + r[2][1]) / s, 0.25 * s, (r[1][0] - r[0][1]) / s};
    }
    if (q.w < 0) q = Quat{-q.x, -q.y, -q.z, -q.w};
    return q;
}

void bounds_of(MeshPrimitive& p) {
    if (p.positions.empty()) return;
    p.bounds_min = p.bounds_max = p.positions[0];
    for (const Vec3& v : p.positions) {
        p.bounds_min = Vec3{std::fmin(p.bounds_min.x, v.x), std::fmin(p.bounds_min.y, v.y), std::fmin(p.bounds_min.z, v.z)};
        p.bounds_max = Vec3{std::fmax(p.bounds_max.x, v.x), std::fmax(p.bounds_max.y, v.y), std::fmax(p.bounds_max.z, v.z)};
    }
}

// x' = s * (d x, y, z) on every length and direction of the model; d = -1 mirrors x, which flips the triangles' winding
void bake(Model& m, double s, double d) {
    const float fs = model_float(s), fd = model_float(d);
    for (MeshData& md : m.meshes)
        for (MeshPrimitive& p : md.primitives) {
            for (auto& frame : p.shapes) for (auto& delta : frame.deltas) {
                delta.position = {fs * fd * delta.position.x, fs * delta.position.y, fs * delta.position.z};
                delta.normal.x *= fd;
                delta.tangent.x *= fd;
            }
            for (Vec3& v : p.positions) v = Vec3{fs * fd * v.x, fs * v.y, fs * v.z};
            for (Vec3& n : p.normals) n.x *= fd;
            for (Vec4& t : p.tangents) { t.x *= fd; t.w *= fd; }
            if (d < 0) for (std::size_t i = 0; i + 2 < p.indices.size(); i += 3) std::swap(p.indices[i + 1], p.indices[i + 2]);
            bounds_of(p);
        }
    for (NodeData& n : m.nodes) {
        n.translation = Vec3{fs * fd * n.translation.x, fs * n.translation.y, fs * n.translation.z};
        if (d < 0) n.rotation = Vec4{n.rotation.x, -n.rotation.y, -n.rotation.z, n.rotation.w};
    }
    // A * M * A^-1 for A = diag(s d, s, s): the 3x3 part takes d_i d_j, the translation s d_i
    const float dv[3] = {fd, 1, 1};
    for (SkinData& sk : m.skins)
        for (Mat4& ib : sk.inverse_bind) {
            for (int c = 0; c < 3; ++c) for (int r = 0; r < 3; ++r) ib.m[c * 4 + r] *= dv[r] * dv[c];
            for (int r = 0; r < 3; ++r) ib.m[12 + r] *= fs * dv[r];
        }
    for (ClipData& c : m.clips)
        for (AnimationChannel& ch : c.channels) {
            if (ch.path == AnimationChannel::Path::Translation) for (std::size_t i = 0; i + 2 < ch.values.size(); i += 3) { ch.values[i] *= fs * fd; ch.values[i + 1] *= fs; ch.values[i + 2] *= fs; }
            else if (ch.path == AnimationChannel::Path::Rotation && d < 0) for (std::size_t i = 0; i + 3 < ch.values.size(); i += 4) { ch.values[i + 1] = -ch.values[i + 1]; ch.values[i + 2] = -ch.values[i + 2]; }
        }
}

using Rows = std::array<std::array<double, 3>, 3>;

Rows rows_of(const ModelAxes& a) {
    // rows: JAGE's x, y, z read from the file's coord, up and front axes
    Rows r{};
    r[0][static_cast<std::size_t>(a.coord)] = a.coord_sign;
    r[1][static_cast<std::size_t>(a.up)] = a.up_sign;
    r[2][static_cast<std::size_t>(a.front)] = a.front_sign;
    return r;
}
double det(const Rows& r) { return r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) + r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]); }
bool valid(const ModelAxes& a) {
    const auto axis = [](int v) { return v >= 0 && v <= 2; };
    const auto sign = [](int v) { return v == 1 || v == -1; };
    return axis(a.up) && axis(a.front) && axis(a.coord) && a.up != a.front && a.up != a.coord && a.front != a.coord && sign(a.up_sign) && sign(a.front_sign) && sign(a.coord_sign);
}
bool identity(const Rows& r) { return r[0][0] == 1.0 && r[1][1] == 1.0 && r[2][2] == 1.0; }

// A root's subtree lives in the basis A = s C: its vertices, nodes below it, inverse binds and keys go through it.
struct Basis { Rows c{}; double s = 1; };
bool operator==(const Basis& a, const Basis& b) { return a.s == b.s && a.c == b.c; }
Quat conj(const Quat& q) { return Quat{-q.x, -q.y, -q.z, q.w}; }

void apply(const Rows& r, double s, float& x, float& y, float& z) {
    const double a = static_cast<double>(x), b = static_cast<double>(y), d = static_cast<double>(z);
    x = model_float(s * (r[0][0] * a + r[0][1] * b + r[0][2] * d));
    y = model_float(s * (r[1][0] * a + r[1][1] * b + r[1][2] * d));
    z = model_float(s * (r[2][0] * a + r[2][1] * b + r[2][2] * d));
}
void spin(const Quat& left, const Quat& right, float& x, float& y, float& z, float& w) {
    const Quat q = mul(mul(left, Quat{static_cast<double>(x), static_cast<double>(y), static_cast<double>(z), static_cast<double>(w)}), right);
    x = model_float(q.x); y = model_float(q.y); z = model_float(q.z); w = model_float(q.w);
}
void permute(const Rows& c, double divide, float& x, float& y, float& z) {
    const float in[3] = {x, y, z};
    float out[3] = {x, y, z};
    for (std::size_t i = 0; i < 3; ++i) for (std::size_t j = 0; j < 3; ++j) if (c[i][j] != 0) out[i] = model_float(static_cast<double>(in[j]) / divide);
    x = out[0]; y = out[1]; z = out[2];
}

// Roots: F L A^-1 (t' = F t, q' = qF q qC^-1, scale permuted and divided by s); below them A L A^-1; vertices A v; inverse binds A_j B A_m^-1.
void turn(Model& m, const Rows& f, const std::vector<Basis>& node_basis) {
    const Quat qf = quat_of(f);
    const Basis declared{f, 1};
    std::vector<Basis> mesh_basis(m.meshes.size(), declared), skin_basis(m.skins.size(), declared);
    std::vector<char> mesh_set(m.meshes.size(), 0), skin_set(m.skins.size(), 0);
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        const NodeData& n = m.nodes[i];
        if (n.mesh >= 0 && static_cast<std::size_t>(n.mesh) < m.meshes.size() && !mesh_set[static_cast<std::size_t>(n.mesh)]) { mesh_basis[static_cast<std::size_t>(n.mesh)] = node_basis[i]; mesh_set[static_cast<std::size_t>(n.mesh)] = 1; }
        if (n.skin >= 0 && static_cast<std::size_t>(n.skin) < m.skins.size() && !skin_set[static_cast<std::size_t>(n.skin)]) { skin_basis[static_cast<std::size_t>(n.skin)] = node_basis[i]; skin_set[static_cast<std::size_t>(n.skin)] = 1; }
    }
    for (std::size_t k = 0; k < m.meshes.size(); ++k) {
        const Basis& a = mesh_basis[k];
        for (MeshPrimitive& p : m.meshes[k].primitives) {
            for (auto& frame : p.shapes) for (auto& delta : frame.deltas) {
                apply(a.c, a.s, delta.position.x, delta.position.y, delta.position.z);
                apply(a.c, 1, delta.normal.x, delta.normal.y, delta.normal.z);
                apply(a.c, 1, delta.tangent.x, delta.tangent.y, delta.tangent.z);
            }
            for (Vec3& v : p.positions) apply(a.c, a.s, v.x, v.y, v.z);
            for (Vec3& n : p.normals) apply(a.c, 1, n.x, n.y, n.z);
            for (Vec4& t : p.tangents) apply(a.c, 1, t.x, t.y, t.z);
            bounds_of(p);
        }
    }
    for (std::size_t k = 0; k < m.skins.size(); ++k) {
        const Basis& mb = skin_basis[k];
        SkinData& sk = m.skins[k];
        for (std::size_t j = 0; j < sk.inverse_bind.size() && j < sk.joints.size(); ++j) {
            const int jn = sk.joints[j];
            const Basis& jb = jn >= 0 && static_cast<std::size_t>(jn) < node_basis.size() ? node_basis[static_cast<std::size_t>(jn)] : declared;
            Mat4& ib = sk.inverse_bind[j];
            double a[3][3], b[3][3];
            for (std::size_t col = 0; col < 3; ++col) for (std::size_t row = 0; row < 3; ++row) a[row][col] = static_cast<double>(ib.m[col * 4 + row]);
            for (std::size_t i = 0; i < 3; ++i) for (std::size_t l = 0; l < 3; ++l) { double sum = 0; for (std::size_t x = 0; x < 3; ++x) for (std::size_t y = 0; y < 3; ++y) sum += jb.c[i][x] * a[x][y] * mb.c[l][y]; b[i][l] = sum * jb.s / mb.s; }
            for (std::size_t col = 0; col < 3; ++col) for (std::size_t row = 0; row < 3; ++row) ib.m[col * 4 + row] = model_float(b[row][col]);
            apply(jb.c, jb.s, ib.m[12], ib.m[13], ib.m[14]);
        }
    }
    std::vector<char> root(m.nodes.size(), 0);
    for (std::size_t i = 0; i < m.nodes.size(); ++i) root[i] = m.nodes[i].parent < 0 ? 1 : 0;
    const auto node_turn = [&](std::size_t i, AnimationChannel::Path path, float* v) {
        const Basis& a = node_basis[i];
        const Quat qc = quat_of(a.c);
        if (path == AnimationChannel::Path::Translation) apply(root[i] ? f : a.c, root[i] ? 1.0 : a.s, v[0], v[1], v[2]);
        else if (path == AnimationChannel::Path::Rotation) spin(root[i] ? qf : qc, conj(qc), v[0], v[1], v[2], v[3]);
        else if (path == AnimationChannel::Path::Scale) permute(a.c, root[i] ? a.s : 1.0, v[0], v[1], v[2]);
    };
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        NodeData& n = m.nodes[i];
        float t[3] = {n.translation.x, n.translation.y, n.translation.z}, q[4] = {n.rotation.x, n.rotation.y, n.rotation.z, n.rotation.w}, sc[3] = {n.scale.x, n.scale.y, n.scale.z};
        node_turn(i, AnimationChannel::Path::Translation, t);
        node_turn(i, AnimationChannel::Path::Rotation, q);
        node_turn(i, AnimationChannel::Path::Scale, sc);
        n.translation = Vec3{t[0], t[1], t[2]};
        n.rotation = Vec4{q[0], q[1], q[2], q[3]};
        n.scale = Vec3{sc[0], sc[1], sc[2]};
    }
    for (ClipData& clip : m.clips)
        for (AnimationChannel& ch : clip.channels) {
            if (ch.node < 0 || static_cast<std::size_t>(ch.node) >= m.nodes.size() || ch.path == AnimationChannel::Path::Weights) continue;
            const std::size_t stride = ch.path == AnimationChannel::Path::Rotation ? 4 : 3;
            for (std::size_t i = 0; i + stride - 1 < ch.values.size(); i += stride) node_turn(static_cast<std::size_t>(ch.node), ch.path, ch.values.data() + i);
        }
}

}  // namespace

bool model_axes_of(const Model& m, ModelAxesMode mode, ModelAxes& out) {
    if (mode == ModelAxesMode::YUp) { out = ModelAxes{}; return true; }
    if (mode == ModelAxesMode::ZUp) { out = ModelAxes{2, 1, 1, -1, 0, 1}; return true; }
    out = m.axes;
    return valid(m.axes);
}

void convert_model_space(Model& m, const ModelAxes& from, double metres) {
    Rows f = rows_of(from);
    // a left-handed file: mirror x first (baked), so what remains is a rotation, F = M diag(-1, 1, 1)
    const double d = det(f) < 0 ? -1.0 : 1.0;
    if (d < 0) for (auto& row : f) row[0] = -row[0];
    if (metres != 1.0 || d < 0) bake(m, metres, d);
    const Quat qf = quat_of(f);
    m.rebased.clear();
    // the frame a writer may keep below its roots (Blender's), decided per root by the root's own rotation and scale
    const bool candidate = m.content_axes.has_value() && d > 0 && valid(*m.content_axes) && det(rows_of(*m.content_axes)) > 0;
    const Rows k = candidate ? rows_of(*m.content_axes) : f;
    const Quat qk = quat_of(k);
    const Basis declared{f, 1};
    std::vector<int> root_of(m.nodes.size(), -1);
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        int r = static_cast<int>(i);
        for (std::size_t steps = 0; m.nodes[static_cast<std::size_t>(r)].parent >= 0 && steps < m.nodes.size(); ++steps) r = m.nodes[static_cast<std::size_t>(r)].parent;
        root_of[i] = r;
    }
    std::vector<Basis> root_basis(m.nodes.size(), declared);
    for (std::size_t i = 0; candidate && i < m.nodes.size(); ++i) {
        const NodeData& n = m.nodes[i];
        if (n.parent >= 0) continue;
        // the root keeps the smaller turn: the writer's turn into the declared axes is taken out, an authored rotation stays
        const Quat q{static_cast<double>(n.rotation.x), static_cast<double>(n.rotation.y), static_cast<double>(n.rotation.z), static_cast<double>(n.rotation.w)};
        if (std::fabs(mul(mul(qf, q), conj(qk)).w) > std::fabs(mul(mul(qf, q), conj(qf)).w) + 1e-6) root_basis[i].c = k;
        // a uniform root scale that undoes the file's unit (Blender's 100 on centimetres) goes into the content
        const auto undoes_unit = [&](float v) { return m.unit_metres > 0 && std::fabs(static_cast<double>(v) * m.unit_metres - 1.0) < 1e-4; };
        if (undoes_unit(n.scale.x) && undoes_unit(n.scale.y) && undoes_unit(n.scale.z)) root_basis[i].s = 1.0 / m.unit_metres;
    }
    // a mesh under roots of different bases keeps the declared conversion on all of them
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t k2 = 0; k2 < m.meshes.size(); ++k2) {
            std::vector<int> roots;
            for (std::size_t i = 0; i < m.nodes.size(); ++i) if (m.nodes[i].mesh == static_cast<int>(k2)) roots.push_back(root_of[i]);
            const bool differ = std::any_of(roots.begin(), roots.end(), [&](int r) { return !(root_basis[static_cast<std::size_t>(r)] == root_basis[static_cast<std::size_t>(roots.front())]); });
            if (!differ) continue;
            for (const int r : roots) root_basis[static_cast<std::size_t>(r)] = declared;
            changed = true;
        }
    }
    std::vector<Basis> node_basis(m.nodes.size(), declared);
    for (std::size_t i = 0; i < m.nodes.size(); ++i) node_basis[i] = root_basis[static_cast<std::size_t>(root_of[i])];
    bool any = !identity(f);
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        if (m.nodes[i].parent >= 0) continue;
        const Basis& a = root_basis[i];
        if (identity(a.c) && a.s == 1) continue;
        any = true;
        const Quat qc = quat_of(a.c);
        m.rebased.push_back(RootRebase{static_cast<int>(i), model_float(a.s), Vec4{model_float(qc.x), model_float(qc.y), model_float(qc.z), model_float(qc.w)}});
    }
    if (any) turn(m, f, node_basis);
}

}  // namespace jage::assets
