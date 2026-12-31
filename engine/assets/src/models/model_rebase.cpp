// Placed copies of a model in scenes and prefabs onto the import whose conversion rebased its roots (manual 10, "Placed copies after a rebase").
#include <cmath>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/model.hpp"

namespace jage::assets {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

struct Q { double x = 0, y = 0, z = 0, w = 1; };
Q qmul(const Q& a, const Q& b) {
    return Q{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
             a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Q qconj(const Q& q) { return Q{-q.x, -q.y, -q.z, q.w}; }
struct V { double x = 0, y = 0, z = 0; };
V rotate(const Q& q, const V& v) {
    const Q r = qmul(qmul(q, Q{v.x, v.y, v.z, 0}), qconj(q));
    return V{r.x, r.y, r.z};
}
// the signed permutation a quarter-turn rotation is: row i reads axis perm[i]
struct Perm { int axis[3] = {0, 1, 2}; };
Perm perm_of(const Q& q) {
    Perm p;
    const V e[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    for (int j = 0; j < 3; ++j) {
        const V c = rotate(q, e[j]);
        const double a[3] = {std::fabs(c.x), std::fabs(c.y), std::fabs(c.z)};
        const int i = a[0] > 0.5 ? 0 : a[1] > 0.5 ? 1 : 2;
        p.axis[i] = j;
    }
    return p;
}
V permute(const Perm& p, const V& s) { const double in[3] = {s.x, s.y, s.z}; return V{in[p.axis[0]], in[p.axis[1]], in[p.axis[2]]}; }
V unpermute(const Perm& p, const V& s) { const double in[3] = {s.x, s.y, s.z}; double out[3] = {0, 0, 0}; for (int i = 0; i < 3; ++i) out[p.axis[i]] = in[i]; return V{out[0], out[1], out[2]}; }

struct Trs { V t; Q r; V s{1, 1, 1}; };
bool numbers(const Value* v, std::size_t n, double* out) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != n) return false;
    for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = v->as_array()[i].as_double(); }
    return true;
}
// a field a document leaves out holds its default
bool read_trs(const Value& t, Trs& out) {
    double p[3] = {0, 0, 0}, r[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
    if ((t.find("position") != nullptr && !numbers(t.find("position"), 3, p)) || (t.find("rotation") != nullptr && !numbers(t.find("rotation"), 4, r)) ||
        (t.find("scale") != nullptr && !numbers(t.find("scale"), 3, s))) return false;
    out = Trs{V{p[0], p[1], p[2]}, Q{r[0], r[1], r[2], r[3]}, V{s[0], s[1], s[2]}};
    return true;
}
Value triple(const V& v) { return Value(Array{Value(static_cast<double>(static_cast<float>(v.x))), Value(static_cast<double>(static_cast<float>(v.y))), Value(static_cast<double>(static_cast<float>(v.z)))}); }
void write_trs(Value& t, const Trs& v) {
    t.set("position", triple(v.t));
    t.set("rotation", Value(Array{Value(static_cast<double>(static_cast<float>(v.r.x))), Value(static_cast<double>(static_cast<float>(v.r.y))), Value(static_cast<double>(static_cast<float>(v.r.z))), Value(static_cast<double>(static_cast<float>(v.r.w)))}));
    t.set("scale", triple(v.s));
}
bool same_trs(const Trs& a, const Trs& b) {
    const auto near = [](double x, double y) { return std::fabs(x - y) <= 1e-4 * std::fmax(1.0, std::fmax(std::fabs(x), std::fabs(y))); };
    const double dot = a.r.x * b.r.x + a.r.y * b.r.y + a.r.z * b.r.z + a.r.w * b.r.w;
    return near(a.t.x, b.t.x) && near(a.t.y, b.t.y) && near(a.t.z, b.t.z) && std::fabs(dot) >= 1 - 1e-5 && near(a.s.x, b.s.x) && near(a.s.y, b.s.y) && near(a.s.z, b.s.z);
}
Value* transform_of(Value& entity) {
    Value* comps = entity.find("components");
    if (comps == nullptr || comps->type() != Type::Object) return nullptr;
    Value* t = comps->find("Transform");
    return t != nullptr && t->type() == Type::Object ? t : nullptr;
}
bool mentions(const Value& v, std::span<const std::string> ids) {
    if (v.type() == Type::String) { for (const std::string& id : ids) if (v.as_string() == id) return true; return false; }
    if (v.type() == Type::Array) { for (const Value& x : v.as_array()) if (mentions(x, ids)) return true; return false; }
    if (v.type() == Type::Object) { for (const auto& [k, x] : v.as_object()) if (mentions(x, ids)) return true; }
    return false;
}

struct Root { std::string name; double s = 1; Q c; Perm p; Trs now; };

// below a rebased root: A L A^-1
int rebase_below(Value& entity, const Root& r) {
    int n = 0;
    Value* kids = entity.find("children");
    if (kids == nullptr || kids->type() != Type::Array) return n;
    for (Value& child : kids->as_array()) {
        if (Value* t = transform_of(child)) {
            Trs v;
            if (read_trs(*t, v)) {
                const V ct = rotate(r.c, v.t);
                write_trs(*t, Trs{V{r.s * ct.x, r.s * ct.y, r.s * ct.z}, qmul(qmul(r.c, v.r), qconj(r.c)), permute(r.p, v.s)});
                ++n;
            }
        }
        n += rebase_below(child, r);
    }
    return n;
}

void walk(Value& entity, const std::vector<Root>& roots, std::span<const std::string> ids, PlacedRebase& out) {
    Value* kids = entity.find("children");
    if (kids == nullptr || kids->type() != Type::Array) return;
    const bool placement = mentions(*kids, ids);
    for (Value& child : kids->as_array()) {
        const Value* name = child.find("name");
        const Root* root = nullptr;
        if (placement && name != nullptr && name->type() == Type::String) for (const Root& r : roots) if (r.name == name->as_string()) root = &r;
        Value* t = root != nullptr ? transform_of(child) : nullptr;
        Trs have;
        if (t == nullptr || !read_trs(*t, have)) { walk(child, roots, ids, out); continue; }
        if (same_trs(have, root->now)) { walk(child, roots, ids, out); continue; }
        // version 15 held F L, the current root times A
        const Trs v15{root->now.t, qmul(root->now.r, root->c), unpermute(root->p, V{root->now.s.x * root->s, root->now.s.y * root->s, root->now.s.z * root->s})};
        const Q yaw = qmul(have.r, qconj(v15.r));
        const bool yaw_only = std::fabs(yaw.x) < 1e-4 && std::fabs(yaw.z) < 1e-4;
        const Trs old_with_yaw{rotate(yaw, v15.t), qmul(yaw, v15.r), v15.s};
        if (!same_trs(have, v15) && !(yaw_only && same_trs(have, old_with_yaw))) {
            const int before = out.nodes;
            walk(child, roots, ids, out);
            if (out.nodes == before) out.left.push_back(root->name);
            continue;
        }
        const Trs now_with_yaw{rotate(yaw, root->now.t), qmul(yaw, root->now.r), root->now.s};
        write_trs(*t, now_with_yaw);
        out.nodes += 1 + rebase_below(child, *root);
    }
}

}  // namespace

PlacedRebase rebase_placed_model(core::json::Value& entity, const core::json::Value& rebased, std::span<const std::string> subasset_ids) {
    PlacedRebase out;
    const Value* list = rebased.find("roots");
    if (list == nullptr || list->type() != Type::Array) return out;
    std::vector<Root> roots;
    for (const Value& r : list->as_array()) {
        const Value* name = r.find("node");
        const Value* now = r.find("transform");
        double b[5];
        Root root;
        if (name == nullptr || name->type() != Type::String || now == nullptr || !numbers(r.find("basis"), 5, b) || !read_trs(*now, root.now)) continue;
        root.name = name->as_string();
        root.s = b[0];
        root.c = Q{b[1], b[2], b[3], b[4]};
        root.p = perm_of(root.c);
        roots.push_back(std::move(root));
    }
    if (roots.empty()) return out;
    // the tree's own top entity may be the placement's root entity
    Value top(Object{});
    top.set("children", Value(Array{entity}));
    walk(top, roots, subasset_ids, out);
    if (out.nodes > 0) entity = top.find("children")->as_array()[0];
    return out;
}

core::json::Value rebased_roots(const Model& m) {
    if (m.rebased.empty()) return Value();
    Array roots;
    for (const RootRebase& r : m.rebased) {
        if (r.node < 0 || static_cast<std::size_t>(r.node) >= m.nodes.size()) continue;
        const NodeData& n = m.nodes[static_cast<std::size_t>(r.node)];
        Object o;
        o.emplace_back("node", Value(n.name.empty() ? "Node " + std::to_string(r.node) : n.name));  // the entity name model.place gives it
        o.emplace_back("basis", Value(Array{Value(static_cast<double>(r.scale)), Value(static_cast<double>(r.rotation.x)), Value(static_cast<double>(r.rotation.y)), Value(static_cast<double>(r.rotation.z)), Value(static_cast<double>(r.rotation.w))}));
        Value t(Object{});
        const auto d = [](float v) { return static_cast<double>(v); };
        write_trs(t, Trs{V{d(n.translation.x), d(n.translation.y), d(n.translation.z)}, Q{d(n.rotation.x), d(n.rotation.y), d(n.rotation.z), d(n.rotation.w)}, V{d(n.scale.x), d(n.scale.y), d(n.scale.z)}});
        o.emplace_back("transform", std::move(t));
        roots.emplace_back(Value(std::move(o)));
    }
    Object out;
    out.emplace_back("roots", Value(std::move(roots)));
    return Value(std::move(out));
}

}  // namespace jage::assets
