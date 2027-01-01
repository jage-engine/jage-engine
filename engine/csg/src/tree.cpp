#include <algorithm>
#include <cstring>
#include <iterator>

#include "jage/csg/csg.hpp"
#include "jage/platform/file.hpp"

namespace jage::csg {
namespace {

using core::json::Type;
using core::json::Value;

bool numbers(const Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != n) return false;
    for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = v->as_array()[i].as_double(); }
    return true;
}
double number(const Value& node, std::string_view key, double fallback) { const Value* v = node.find(key); return v != nullptr && v->is_number() ? v->as_double() : fallback; }

bool placed(const Value& node, Solid& s, std::string& error) {
    double t[3] = {0, 0, 0}, q[4] = {0, 0, 0, 1}, k[3] = {1, 1, 1};
    const Value* at = node.find("at");
    const Value* rotate = node.find("rotate");
    const Value* scale = node.find("scale");
    if ((at != nullptr && !numbers(at, t, 3)) || (rotate != nullptr && !numbers(rotate, q, 4)) || (scale != nullptr && !numbers(scale, k, 3))) { error = "at, rotate and scale are [x, y, z], [x, y, z, w] and [x, y, z]"; return false; }
    if (at != nullptr || rotate != nullptr || scale != nullptr)
        s = s.transformed(Mat4d::trs({t[0], t[1], t[2]}, Vec4{static_cast<float>(q[0]), static_cast<float>(q[1]), static_cast<float>(q[2]), static_cast<float>(q[3])}, {k[0], k[1], k[2]}));
    return s.valid(error);
}

bool children(const Value& list, std::vector<Solid>& out, std::string& error, int depth);

bool node_solid(const Value& node, Solid& out, std::string& error, int depth) {
    if (depth > 64) { error = "the tree nests deeper than 64 levels"; return false; }
    if (node.type() != Type::Object) { error = "a node is an object"; return false; }
    const auto material = static_cast<std::uint32_t>(number(node, "material", 0));
    const int segments = static_cast<int>(number(node, "segments", 24));
    double v[3];
    if (numbers(node.find("box"), v, 3)) out = Solid::box({v[0], v[1], v[2]}, material);
    else if (const Value* r = node.find("sphere"); r != nullptr && r->is_number()) out = Solid::sphere(r->as_double(), segments, material);
    else if (double hr[2]; numbers(node.find("cylinder"), hr, 2)) out = Solid::cylinder(hr[0], hr[1], segments, material);
    else if (double cr[2]; numbers(node.find("cone"), cr, 2)) out = Solid::cone(cr[0], cr[1], segments, material);
    else if (numbers(node.find("wedge"), v, 3)) out = Solid::wedge({v[0], v[1], v[2]}, material);
    else if (numbers(node.find("stairs"), v, 3)) out = Solid::stairs({v[0], v[1], v[2]}, static_cast<int>(number(node, "steps", 4)), material);
    else if (const Value* rings = node.find("extrude"); rings != nullptr) {
        std::vector<std::vector<std::array<double, 2>>> rr;
        if (rings->type() != Type::Array) { error = "extrude is a list of rings of [x, z] points"; return false; }
        for (const Value& ring : rings->as_array()) {
            if (ring.type() != Type::Array) { error = "extrude is a list of rings of [x, z] points"; return false; }
            std::vector<std::array<double, 2>> pts;
            for (const Value& p : ring.as_array()) { double xz[2]; if (!numbers(&p, xz, 2)) { error = "a ring point is [x, z]"; return false; } pts.push_back({xz[0], xz[1]}); }
            rr.push_back(std::move(pts));
        }
        if (!Solid::extrusion(rr, number(node, "height", 1), material, out, error)) return false;
    } else if (const Value* pts = node.find("hull"); pts != nullptr && pts->type() == Type::Array && (pts->as_array().empty() || pts->as_array()[0].type() == Type::Array)) {
        std::vector<Vec3d> points;
        for (const Value& p : pts->as_array()) { double xyz[3]; if (!numbers(&p, xyz, 3)) { error = "a hull point is [x, y, z]"; return false; } points.push_back({xyz[0], xyz[1], xyz[2]}); }
        if (!Solid::hull(points, out, error)) return false;
    } else if (const Value* h = node.find("hull"); h != nullptr && h->type() == Type::Object) {
        Solid inner;
        if (!node_solid(*h, inner, error, depth + 1)) return false;
        out = inner.hull();
    } else if (const Value* file = node.find("mesh"); file != nullptr && file->type() == Type::String) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(file->as_string(), bytes)) { error = "cannot read " + file->as_string(); return false; }
        assets::Model model;
        const std::string& path = file->as_string();
        if (!assets::load_model_source(bytes, path, model, error)) return false;
        if (model.meshes.empty() || model.meshes[0].primitives.empty()) { error = path + " has no mesh"; return false; }
        if (!Solid::from_primitive(model.meshes[0].primitives[0], material, out, error)) { error = path + ": " + error; return false; }
    } else {
        std::vector<Solid> parts;
        Op op = Op::Union;
        const Value* list = nullptr;
        if ((list = node.find("union")) != nullptr) op = Op::Union;
        else if ((list = node.find("subtract")) != nullptr) op = Op::Subtract;
        else if ((list = node.find("intersect")) != nullptr) op = Op::Intersect;
        if (list == nullptr) {
            if (const Value* trim = node.find("trim"); trim != nullptr) {
                double n[3];
                const Value* of = node.find("of");
                if (!numbers(trim, n, 3) || of == nullptr) { error = "trim is a plane normal [x, y, z] with offset and of"; return false; }
                Solid inner;
                if (!node_solid(*of, inner, error, depth + 1)) return false;
                out = inner.trimmed({n[0], n[1], n[2]}, number(node, "offset", 0));
                return placed(node, out, error);
            }
            error = "a node is box, sphere, cylinder, cone, wedge, stairs, extrude, hull, mesh, union, subtract, intersect or trim";
            return false;
        }
        if (!children(*list, parts, error, depth)) return false;
        out = parts.size() == 2 ? boolean(parts[0], parts[1], op) : batch(parts, op);
    }
    return placed(node, out, error);
}

bool children(const Value& list, std::vector<Solid>& out, std::string& error, int depth) {
    if (list.type() != Type::Array || list.as_array().empty()) { error = "an operation lists its operands"; return false; }
    for (const Value& c : list.as_array()) {
        Solid s;
        if (!node_solid(c, s, error, depth + 1)) return false;
        out.push_back(std::move(s));
    }
    return true;
}

// `node`: the value stands where a tree holds a node, else only an operation makes its operands nodes
void mesh_files(const Value& v, bool node, std::vector<std::string>& out) {
    if (v.type() == Type::Array) { for (const Value& x : v.as_array()) mesh_files(x, node, out); return; }
    if (v.type() != Type::Object) return;
    if (const Value* file = v.find("mesh"); node && file != nullptr && file->type() == Type::String) out.push_back(file->as_string());
    for (const auto& [key, x] : v.as_object())
        mesh_files(x, ((key == "union" || key == "subtract" || key == "intersect") && x.type() == Type::Array) || (key == "of" && v.find("trim") != nullptr) || (key == "hull" && x.type() == Type::Object), out);
}

}  // namespace

void tree_mesh_files(const Value& document, std::vector<std::string>& out) {
    if (document.type() != Type::Object || document.find("format") != nullptr) return;
    // a document that is one mesh node: every other member belongs to a node too
    constexpr std::string_view kOfMesh[] = {"mesh", "at", "rotate", "scale", "material", "segments"};
    bool mesh = true;
    for (const auto& member : document.as_object()) mesh = mesh && std::ranges::find(kOfMesh, std::string_view(member.first)) != std::end(kOfMesh);
    mesh_files(document, mesh, out);
}

bool solid_from_json(const core::json::Value& node, Solid& out, std::string& error) { return node_solid(node, out, error, 0); }

}  // namespace jage::csg
