#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <string_view>

#include "jage/assets/assets.hpp"
#include "../intermediate.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using core::json::Value;

struct Writer {
    std::vector<std::uint8_t> bin;
    std::size_t stream(const void* data, std::size_t bytes) { const std::size_t off = bin.size(); if (bytes != 0 && data != nullptr) bin.insert(bin.end(), static_cast<const std::uint8_t*>(data), static_cast<const std::uint8_t*>(data) + bytes); while (bin.size() % 16 != 0) bin.push_back(0); return off; }
    template <typename T> Value ref(const std::vector<T>& v) { core::json::Object o; o.emplace_back("offset", Value(static_cast<std::int64_t>(stream(v.data(), v.size() * sizeof(T))))); o.emplace_back("count", Value(static_cast<std::int64_t>(v.size()))); return Value(std::move(o)); }
};
Value vec3(const Vec3& v) { return Value(core::json::Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }
Value vec4(const Vec4& v) { return Value(core::json::Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z)), Value(static_cast<double>(v.w))}); }
// A header number a float holds: a missing key keeps `out`, null (the writer's non-finite) and wider numbers are refused.
bool rnum(const Value* v, float& out) {
    if (v == nullptr) return true;
    if (!v->is_number() || !(std::fabs(v->as_double()) <= static_cast<double>(std::numeric_limits<float>::max()))) return false;
    out = static_cast<float>(v->as_double());
    return true;
}
bool rvec3(const Value* v, Vec3& out) { out = {}; if (v == nullptr || v->as_array().size() != 3) return true; const auto& a = v->as_array(); return rnum(&a[0], out.x) && rnum(&a[1], out.y) && rnum(&a[2], out.z); }
bool rvec4(const Value* v, Vec4& out) { out = {}; if (v == nullptr || v->as_array().size() != 4) return true; const auto& a = v->as_array(); return rnum(&a[0], out.x) && rnum(&a[1], out.y) && rnum(&a[2], out.z) && rnum(&a[3], out.w); }
Value vec2(const Vec2& v) { return Value(core::json::Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y))}); }
bool rvec2(const Value* v, Vec2 def, Vec2& out) { out = def; if (v == nullptr || v->as_array().size() != 2) return true; const auto& a = v->as_array(); return rnum(&a[0], out.x) && rnum(&a[1], out.y); }
Value texref(const TextureRef& t) {
    core::json::Object o;
    o.emplace_back("image", Value(t.image));
    o.emplace_back("texcoord", Value(static_cast<std::int64_t>(t.texcoord)));
    o.emplace_back("uv_offset", vec2(t.uv_offset));
    o.emplace_back("uv_rotation", Value(static_cast<double>(t.uv_rotation)));
    o.emplace_back("uv_scale", vec2(t.uv_scale));
    return Value(std::move(o));
}
bool rtexref(const Value* v, TextureRef& t) {
    t = TextureRef{};
    if (v == nullptr) return true;
    if (const Value* i = v->find("image")) t.image = i->as_string();
    if (const Value* c = v->find("texcoord")) t.texcoord = static_cast<int>(c->as_int());
    return rvec2(v->find("uv_offset"), Vec2{0, 0}, t.uv_offset) && rnum(v->find("uv_rotation"), t.uv_rotation) && rvec2(v->find("uv_scale"), Vec2{1, 1}, t.uv_scale);
}

template <typename T> bool read_stream(std::span<const std::uint8_t> bin, const Value* ref, std::vector<T>& out) {
    if (ref == nullptr) return true;
    const Value* o = ref->find("offset");
    const Value* c = ref->find("count");
    if (o == nullptr || c == nullptr) return false;
    const std::int64_t off64 = o->as_int(), n64 = c->as_int();
    if (off64 < 0 || n64 < 0 || static_cast<std::uint64_t>(off64) > bin.size()) return false;
    const auto off = static_cast<std::size_t>(off64);
    if (static_cast<std::uint64_t>(n64) > (bin.size() - off) / sizeof(T)) return false;
    const auto n = static_cast<std::size_t>(n64);
    out.resize(n);
    if (n > 0) std::memcpy(out.data(), bin.data() + off, n * sizeof(T));  // an empty accessor has no data pointer (UBSan on Linux)
    return true;
}

}  // namespace

std::vector<std::uint8_t> serialize_model(const Model& m) {
    Writer w;
    core::json::Object root;
    core::json::Array meshes;
    for (const MeshData& md : m.meshes) {
        core::json::Object mo;
        mo.emplace_back("name", Value(md.name));
        core::json::Array prims;
        for (const MeshPrimitive& p : md.primitives) {
            core::json::Object po;
            po.emplace_back("name", Value(p.name));
            if (!p.generate_lods) po.emplace_back("generate_lods", Value(false));
            po.emplace_back("material", Value(static_cast<std::int64_t>(p.material)));
            po.emplace_back("positions", w.ref(p.positions));
            po.emplace_back("normals", w.ref(p.normals));
            po.emplace_back("tangents", w.ref(p.tangents));
            po.emplace_back("uv0", w.ref(p.uv0));
            po.emplace_back("uv1", w.ref(p.uv1));
            if (!p.uv2.empty()) po.emplace_back("uv2", w.ref(p.uv2));
            if (!p.uv3.empty()) po.emplace_back("uv3", w.ref(p.uv3));
            po.emplace_back("colors", w.ref(p.colors));
            po.emplace_back("joints", w.ref(p.joints));
            if (!p.shapes.empty()) {
                core::json::Array shapes;
                for (const auto& frame : p.shapes) {
                    shapes.emplace_back(core::json::Object{{"name", Value(frame.name)}, {"threshold", Value(static_cast<double>(frame.threshold))},
                        {"initial", Value(static_cast<double>(frame.initial))}, {"deltas", w.ref(frame.deltas)}});
                }
                po.emplace_back("shapes", Value(std::move(shapes)));
            }
            po.emplace_back("weights", w.ref(p.weights));
            if (!p.joints1.empty()) { po.emplace_back("joints1", w.ref(p.joints1)); po.emplace_back("weights1", w.ref(p.weights1)); }
            po.emplace_back("indices", w.ref(p.indices));
            po.emplace_back("bounds_min", vec3(p.bounds_min));
            po.emplace_back("bounds_max", vec3(p.bounds_max));
            prims.emplace_back(std::move(po));
        }
        mo.emplace_back("primitives", Value(std::move(prims)));
        meshes.emplace_back(std::move(mo));
    }
    root.emplace_back("meshes", Value(std::move(meshes)));
    core::json::Array mats;
    for (const MaterialData& md : m.materials) {
        core::json::Object o;
        o.emplace_back("name", Value(md.name));
        o.emplace_back("base_color", vec4(md.base_color));
        o.emplace_back("metallic", Value(static_cast<double>(md.metallic)));
        o.emplace_back("roughness", Value(static_cast<double>(md.roughness)));
        o.emplace_back("emissive", vec3(md.emissive));
        o.emplace_back("normal_scale", Value(static_cast<double>(md.normal_scale)));
        o.emplace_back("occlusion_strength", Value(static_cast<double>(md.occlusion_strength)));
        o.emplace_back("alpha_cutoff", Value(static_cast<double>(md.alpha_cutoff)));
        o.emplace_back("alpha", Value(md.alpha == MaterialData::Alpha::Mask ? "mask" : md.alpha == MaterialData::Alpha::Blend ? "blend" : "opaque"));
        o.emplace_back("double_sided", Value(md.double_sided));
        if (md.unlit) o.emplace_back("unlit", Value(true));
        if (md.metallic_map_gray) o.emplace_back("metallic_map_gray", Value(true));
        if (md.vertex_colors) o.emplace_back("vertex_colors", Value(true));
        o.emplace_back("base_color_texture", texref(md.base_color_texture));
        o.emplace_back("metallic_roughness_texture", texref(md.metallic_roughness_texture));
        o.emplace_back("normal_texture", texref(md.normal_texture));
        o.emplace_back("occlusion_texture", texref(md.occlusion_texture));
        o.emplace_back("emissive_texture", texref(md.emissive_texture));
        mats.emplace_back(std::move(o));
    }
    root.emplace_back("materials", Value(std::move(mats)));
    core::json::Array nodes;
    for (const NodeData& nd : m.nodes) {
        core::json::Object o;
        o.emplace_back("name", Value(nd.name));
        o.emplace_back("parent", Value(static_cast<std::int64_t>(nd.parent)));
        core::json::Array ch;
        for (const int c : nd.children) ch.emplace_back(static_cast<std::int64_t>(c));
        o.emplace_back("children", Value(std::move(ch)));
        o.emplace_back("translation", vec3(nd.translation));
        o.emplace_back("rotation", vec4(nd.rotation));
        o.emplace_back("scale", vec3(nd.scale));
        o.emplace_back("mesh", Value(static_cast<std::int64_t>(nd.mesh)));
        o.emplace_back("skin", Value(static_cast<std::int64_t>(nd.skin)));
        if (nd.bone) o.emplace_back("bone", Value(true));
        nodes.emplace_back(std::move(o));
    }
    root.emplace_back("nodes", Value(std::move(nodes)));
    core::json::Array roots;
    for (const int r : m.roots) roots.emplace_back(static_cast<std::int64_t>(r));
    root.emplace_back("roots", Value(std::move(roots)));
    core::json::Array skins;
    for (const SkinData& sd : m.skins) {
        core::json::Object o;
        o.emplace_back("name", Value(sd.name));
        core::json::Array js;
        for (const int j : sd.joints) js.emplace_back(static_cast<std::int64_t>(j));
        o.emplace_back("joints", Value(std::move(js)));
        o.emplace_back("inverse_bind", w.ref(sd.inverse_bind));
        o.emplace_back("skeleton_root", Value(static_cast<std::int64_t>(sd.skeleton_root)));
        skins.emplace_back(std::move(o));
    }
    root.emplace_back("skins", Value(std::move(skins)));
    core::json::Array clips;
    for (const ClipData& cd : m.clips) {
        core::json::Object o;
        o.emplace_back("name", Value(cd.name));
        o.emplace_back("duration", Value(static_cast<double>(cd.duration)));
        core::json::Array chs;
        for (const AnimationChannel& c : cd.channels) {
            core::json::Object co;
            co.emplace_back("node", Value(static_cast<std::int64_t>(c.node)));
            co.emplace_back("path", Value(static_cast<std::int64_t>(c.path)));
            co.emplace_back("interpolation", Value(static_cast<std::int64_t>(c.interpolation)));
            if (!c.shape.empty()) co.emplace_back("shape", Value(c.shape));
            co.emplace_back("times", w.ref(c.times));
            co.emplace_back("values", w.ref(c.values));
            chs.emplace_back(std::move(co));
        }
        o.emplace_back("channels", Value(std::move(chs)));
        const TakeSettings& ts = cd.settings;
        o.emplace_back("settings", Value(core::json::Object{{"loop", Value(ts.loop)}, {"loop_pose", Value(ts.loop_pose)}, {"cycle_offset", Value(static_cast<double>(ts.cycle_offset))},
                                                            {"bake_rotation", Value(ts.bake_rotation)}, {"bake_height", Value(ts.bake_height)}, {"bake_xz", Value(ts.bake_xz)},
                                                            {"speed", Value(static_cast<double>(ts.speed))}, {"root_motion", Value(ts.root_motion)}}));
        if (ts.sample_rate) o.back().second.set("sample_rate", Value(*ts.sample_rate));
        if (ts.model_sample_rate != 0) o.back().second.set("model_sample_rate", Value(ts.model_sample_rate));
        if (!ts.warp.empty()) o.back().second.set("warp", warp_windows_to_json(ts.warp));
        if (!ts.markers.empty()) o.back().second.set("markers", take_markers_to_json(ts.markers));
        const TakeDecision& td = cd.decision;
        o.emplace_back("decision", Value(core::json::Object{{"reason", Value(td.reason)}, {"root", Value(static_cast<std::int64_t>(td.root))}, {"travel_removed", Value(td.travel_removed)},
                                                            {"travel", Value(core::json::Array{Value(static_cast<double>(td.travel.x)), Value(static_cast<double>(td.travel.y)), Value(static_cast<double>(td.travel.z))})}}));
        clips.emplace_back(std::move(o));
    }
    root.emplace_back("clips", Value(std::move(clips)));
    core::json::Array images;
    for (const std::string& i : m.images) images.emplace_back(i);
    root.emplace_back("images", Value(std::move(images)));
    core::json::Array embedded;
    for (const auto& e : m.embedded_images) embedded.emplace_back(w.ref(e));
    root.emplace_back("embedded_images", Value(std::move(embedded)));
    const std::string header = core::json::write(Value(std::move(root)));
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEMDL1"), reinterpret_cast<const std::uint8_t*>("JAGEMDL1") + 8);
    const std::uint32_t hlen = static_cast<std::uint32_t>(header.size());
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&hlen), reinterpret_cast<const std::uint8_t*>(&hlen) + 4);
    out.insert(out.end(), header.begin(), header.end());
    while (out.size() % 16 != 0) out.push_back(0);
    out.insert(out.end(), w.bin.begin(), w.bin.end());
    return out;
}

void remap_shapes(std::span<const ShapeFrame> shapes, std::span<const std::uint32_t> source, MeshPrimitive& out) {
    for (const ShapeFrame& frame : shapes) {
        ShapeFrame copy{frame.name, frame.threshold, frame.initial, {}};
        for (std::size_t i = 0; i < source.size(); ++i) {
            const auto it = std::lower_bound(frame.deltas.begin(), frame.deltas.end(), source[i],
                [](const ShapeDelta& d, std::uint32_t vertex) { return d.vertex < vertex; });
            if (it == frame.deltas.end() || it->vertex != source[i]) continue;
            copy.deltas.push_back(*it);
            copy.deltas.back().vertex = static_cast<std::uint32_t>(i);
        }
        out.shapes.push_back(std::move(copy));
    }
}

bool primitive_consistent(const MeshPrimitive& p) noexcept {
    const std::size_t n = p.positions.size();
    const auto per_vertex = [n](std::size_t size, std::size_t per) { return size == 0 || size == n * per; };
    if (!per_vertex(p.normals.size(), 1) || !per_vertex(p.tangents.size(), 1) || !per_vertex(p.uv0.size(), 1) || !per_vertex(p.uv1.size(), 1) || !per_vertex(p.uv2.size(), 1) || !per_vertex(p.uv3.size(), 1) || !per_vertex(p.colors.size(), 1)) return false;
    if (!per_vertex(p.joints.size(), 4) || !per_vertex(p.weights.size(), 4) || !per_vertex(p.joints1.size(), 4) || !per_vertex(p.weights1.size(), 4)) return false;
    const ShapeFrame* prev = nullptr;
    for (const auto& frame : p.shapes) {
        if (frame.name.empty() || !std::isfinite(frame.initial) || !std::isfinite(frame.threshold) || frame.threshold <= 0) return false;
        if (prev != nullptr && prev->name == frame.name && prev->threshold >= frame.threshold) return false;
        prev = &frame;
        std::size_t next = 0;
        for (const auto& d : frame.deltas) {
            if (d.vertex < next || d.vertex >= n) return false;
            next = static_cast<std::size_t>(d.vertex) + 1;
            for (const Vec3 v : {d.position, d.normal, d.tangent}) if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
        }
    }
    if (p.indices.size() % 3 != 0) return false;
    for (const std::uint32_t i : p.indices) if (i >= n) return false;
    return true;
}

bool serialize_model_checked(const Model& m, std::vector<std::uint8_t>& out, std::string& error) {
    out = serialize_model(m);
    Model back;
    if (deserialize_model(out, back, error)) return true;
    out.clear();
    return false;
}

bool deserialize_model(std::span<const std::uint8_t> b, Model& m) {
    std::string error;
    return deserialize_model(b, m, error);
}

bool deserialize_model(std::span<const std::uint8_t> b, Model& m, std::string& error) {
    const auto refuse = [&](const std::string& what) { error = what + " is not a finite float"; m = Model{}; return false; };
    if (b.size() < 12 || std::memcmp(b.data(), "JAGEMDL1", 8) != 0) return false;
    std::uint32_t hlen;
    std::memcpy(&hlen, b.data() + 8, 4);
    if (hlen > b.size() - 12) return false;
    std::size_t bin_start = std::size_t{12} + hlen;
    while (bin_start % 16 != 0) ++bin_start;
    const std::span<const std::uint8_t> bin = bin_start <= b.size() ? b.subspan(bin_start) : std::span<const std::uint8_t>{};
    Value root;
    core::json::ParseError err;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(b.data() + 12), hlen), root, err)) return false;
    m = Model{};
    if (const Value* meshes = root.find("meshes")) for (const Value& mv : meshes->as_array()) {
        MeshData md;
        md.name = mv.find("name") != nullptr ? mv.find("name")->as_string() : "";
        if (const Value* prims = mv.find("primitives")) for (const Value& pv : prims->as_array()) {
            MeshPrimitive p;
            p.name = pv.find("name") != nullptr ? pv.find("name")->as_string() : "";
            if (const Value* lods = pv.find("generate_lods")) p.generate_lods = lods->as_bool();
            p.material = pv.find("material") != nullptr ? static_cast<int>(pv.find("material")->as_int()) : -1;
            if (!read_stream(bin, pv.find("positions"), p.positions) || !read_stream(bin, pv.find("normals"), p.normals) || !read_stream(bin, pv.find("tangents"), p.tangents) || !read_stream(bin, pv.find("uv0"), p.uv0) || !read_stream(bin, pv.find("uv1"), p.uv1) || !read_stream(bin, pv.find("uv2"), p.uv2) || !read_stream(bin, pv.find("uv3"), p.uv3) || !read_stream(bin, pv.find("colors"), p.colors) || !read_stream(bin, pv.find("joints"), p.joints) || !read_stream(bin, pv.find("weights"), p.weights) || !read_stream(bin, pv.find("joints1"), p.joints1) || !read_stream(bin, pv.find("weights1"), p.weights1) || !read_stream(bin, pv.find("indices"), p.indices)) return false;
            if (const Value* shapes = pv.find("shapes")) for (const auto& f : shapes->as_array()) {
                ShapeFrame frame;
                if (!f.find("name") || !rnum(f.find("initial"), frame.initial) || !rnum(f.find("threshold"), frame.threshold)
                    || !read_stream(bin, f.find("deltas"), frame.deltas)) {
                    error = "mesh " + md.name + ": invalid shape frame";
                    m = Model{};
                    return false;
                }
                frame.name = f.find("name")->as_string();
                p.shapes.push_back(std::move(frame));
            }
            if (!rvec3(pv.find("bounds_min"), p.bounds_min) || !rvec3(pv.find("bounds_max"), p.bounds_max)) return refuse("mesh " + md.name + ": bounds");
            if (!primitive_consistent(p)) { error = "mesh " + md.name + ": inconsistent vertex, index or shape data"; m = Model{}; return false; }
            md.primitives.push_back(std::move(p));
        }
        m.meshes.push_back(std::move(md));
    }
    if (const Value* mats = root.find("materials")) for (const Value& v : mats->as_array()) {
        MaterialData md;
        md.name = v.find("name") != nullptr ? v.find("name")->as_string() : "";
        if (!rvec4(v.find("base_color"), md.base_color) || !rnum(v.find("metallic"), md.metallic) || !rnum(v.find("roughness"), md.roughness) || !rvec3(v.find("emissive"), md.emissive)) return refuse("material " + md.name + ": a factor");
        if (!rnum(v.find("normal_scale"), md.normal_scale) || !rnum(v.find("occlusion_strength"), md.occlusion_strength) || !rnum(v.find("alpha_cutoff"), md.alpha_cutoff)) return refuse("material " + md.name + ": a factor");
        if (const Value* a = v.find("alpha")) md.alpha = a->as_string() == "mask" ? MaterialData::Alpha::Mask : a->as_string() == "blend" ? MaterialData::Alpha::Blend : MaterialData::Alpha::Opaque;
        md.double_sided = v.find("double_sided") != nullptr && v.find("double_sided")->as_bool();
        md.unlit = v.find("unlit") != nullptr && v.find("unlit")->as_bool();
        md.metallic_map_gray = v.find("metallic_map_gray") != nullptr && v.find("metallic_map_gray")->as_bool();
        md.vertex_colors = v.find("vertex_colors") != nullptr && v.find("vertex_colors")->as_bool();
        if (!rtexref(v.find("base_color_texture"), md.base_color_texture) || !rtexref(v.find("metallic_roughness_texture"), md.metallic_roughness_texture) || !rtexref(v.find("normal_texture"), md.normal_texture)
            || !rtexref(v.find("occlusion_texture"), md.occlusion_texture) || !rtexref(v.find("emissive_texture"), md.emissive_texture)) return refuse("material " + md.name + ": a texture transform");
        m.materials.push_back(std::move(md));
    }
    if (const Value* nodes = root.find("nodes")) for (const Value& v : nodes->as_array()) {
        NodeData nd;
        nd.name = v.find("name") != nullptr ? v.find("name")->as_string() : "";
        nd.parent = v.find("parent") != nullptr ? static_cast<int>(v.find("parent")->as_int()) : -1;
        if (const Value* ch = v.find("children")) for (const Value& c : ch->as_array()) nd.children.push_back(static_cast<int>(c.as_int()));
        if (!rvec3(v.find("translation"), nd.translation) || !rvec4(v.find("rotation"), nd.rotation) || !rvec3(v.find("scale"), nd.scale)) return refuse("node " + nd.name + ": the transform");
        nd.mesh = v.find("mesh") != nullptr ? static_cast<int>(v.find("mesh")->as_int()) : -1;
        nd.skin = v.find("skin") != nullptr ? static_cast<int>(v.find("skin")->as_int()) : -1;
        nd.bone = v.find("bone") != nullptr && v.find("bone")->as_bool();
        m.nodes.push_back(std::move(nd));
    }
    if (const Value* roots = root.find("roots")) for (const Value& r : roots->as_array()) m.roots.push_back(static_cast<int>(r.as_int()));
    if (const Value* skins = root.find("skins")) for (const Value& v : skins->as_array()) {
        SkinData sd;
        sd.name = v.find("name") != nullptr ? v.find("name")->as_string() : "";
        if (const Value* js = v.find("joints")) for (const Value& j : js->as_array()) sd.joints.push_back(static_cast<int>(j.as_int()));
        if (!read_stream(bin, v.find("inverse_bind"), sd.inverse_bind)) return false;
        sd.skeleton_root = v.find("skeleton_root") != nullptr ? static_cast<int>(v.find("skeleton_root")->as_int()) : -1;
        m.skins.push_back(std::move(sd));
    }
    if (const Value* clips = root.find("clips")) for (const Value& v : clips->as_array()) {
        ClipData cd;
        cd.name = v.find("name") != nullptr ? v.find("name")->as_string() : "";
        if (!rnum(v.find("duration"), cd.duration)) return refuse("clip " + cd.name + ": the duration");
        if (const Value* chs = v.find("channels")) for (const Value& c : chs->as_array()) {
            AnimationChannel ac;
            ac.node = c.find("node") != nullptr ? static_cast<int>(c.find("node")->as_int()) : -1;
            ac.path = static_cast<AnimationChannel::Path>(c.find("path") != nullptr ? c.find("path")->as_int() : 0);
            ac.interpolation = static_cast<AnimationChannel::Interpolation>(c.find("interpolation") != nullptr ? c.find("interpolation")->as_int() : 0);
            if (const auto* name = c.find("shape")) ac.shape = name->as_string();
            if (!read_stream(bin, c.find("times"), ac.times) || !read_stream(bin, c.find("values"), ac.values)) return false;
            cd.channels.push_back(std::move(ac));
        }
        if (const Value* ts = v.find("settings"); ts != nullptr && ts->type() == core::json::Type::Object) {
            const auto flag = [&](const char* k) { const Value* x = ts->find(k); return x != nullptr && x->type() == core::json::Type::Bool && x->as_bool(); };
            cd.settings = TakeSettings{flag("loop"), flag("loop_pose"), 0, flag("bake_rotation"), flag("bake_height"), flag("bake_xz"), 1, flag("root_motion"), {}, {}};
            if (!rnum(ts->find("cycle_offset"), cd.settings.cycle_offset) || !rnum(ts->find("speed"), cd.settings.speed)) return refuse("clip " + cd.name + ": a take setting");
            for (const std::string_view key : {"sample_rate", "model_sample_rate"}) if (const Value* rate = ts->find(key)) {
                if (rate->type() != core::json::Type::Int || rate->as_int() < 0 || rate->as_int() > 240) return refuse("clip " + cd.name + ": invalid sample rate");
                if (key == "sample_rate") cd.settings.sample_rate = static_cast<int>(rate->as_int());
                else cd.settings.model_sample_rate = static_cast<int>(rate->as_int());
            }
            if (const Value* wv = ts->find("warp")) { std::string why; if (!warp_windows_from_json(*wv, cd.settings.warp, why)) { error = "clip " + cd.name + ": " + why; m = Model{}; return false; } }
            if (const Value* mv = ts->find("markers")) { std::string why; if (!take_markers_from_json(*mv, cd.settings.markers, why)) { error = "clip " + cd.name + ": " + why; m = Model{}; return false; } }
        }
        if (const Value* td = v.find("decision"); td != nullptr && td->type() == core::json::Type::Object) {
            if (const Value* x = td->find("reason"); x != nullptr && x->type() == core::json::Type::String) cd.decision.reason = x->as_string();
            if (const Value* x = td->find("root"); x != nullptr && x->is_number()) cd.decision.root = static_cast<int>(x->as_int());
            if (const Value* x = td->find("travel_removed"); x != nullptr && x->type() == core::json::Type::Bool) cd.decision.travel_removed = x->as_bool();
            if (!rvec3(td->find("travel"), cd.decision.travel)) return refuse("clip " + cd.name + ": the root travel");
        }
        m.clips.push_back(std::move(cd));
    }
    if (const Value* images = root.find("images")) for (const Value& i : images->as_array()) m.images.push_back(i.as_string());
    if (const Value* emb = root.find("embedded_images")) for (const Value& e : emb->as_array()) { std::vector<std::uint8_t> bytes; if (!read_stream(bin, &e, bytes)) return false; m.embedded_images.push_back(std::move(bytes)); }
    return true;
}

namespace {
bool zero_bad(float& f) { if (std::isfinite(f)) return false; f = 0; return true; }
bool zero_bad(Vec2& v) { const bool x = zero_bad(v.x), y = zero_bad(v.y); return x || y; }
bool zero_bad(Vec3& v) { const bool x = zero_bad(v.x), y = zero_bad(v.y), z = zero_bad(v.z); return x || y || z; }
bool zero_bad(Vec4& v) { const bool x = zero_bad(v.x), y = zero_bad(v.y), z = zero_bad(v.z), w = zero_bad(v.w); return x || y || z || w; }
}  // namespace

void keep_finite_numbers(Model& out, std::string_view reader) {
    const auto issue = [&](const std::string& what) { out.issues.push_back(what); core::emit(core::Severity::Warning, "assets", std::string(reader) + ": " + what); };
    const auto finite = [](std::initializer_list<float> v) { return std::all_of(v.begin(), v.end(), [](float x) { return std::isfinite(x); }); };
    const auto keep3 = [&](Vec3& v, Vec3 def, const std::string& what) { if (!finite({v.x, v.y, v.z})) { issue(what + " holds a value that is no finite float; the default stays"); v = def; } };
    const auto keep4 = [&](Vec4& v, Vec4 def, const std::string& what) { if (!finite({v.x, v.y, v.z, v.w})) { issue(what + " holds a value that is no finite float; the default stays"); v = def; } };
    const auto keep1 = [&](float& v, float def, const std::string& what) { if (!std::isfinite(v)) { issue(what + " is no finite float; the default stays"); v = def; } };
    const auto keep_tex = [&](TextureRef& t, const std::string& what) {
        if (!finite({t.uv_offset.x, t.uv_offset.y})) { issue(what + " offset holds a value that is no finite float; the default stays"); t.uv_offset = Vec2{0, 0}; }
        keep1(t.uv_rotation, 0, what + " rotation");
        if (!finite({t.uv_scale.x, t.uv_scale.y})) { issue(what + " scale holds a value that is no finite float; the default stays"); t.uv_scale = Vec2{1, 1}; }
    };
    // a stream's floats that are no finite float read as 0, one issue per stream
    const auto zero = [&](auto& stream, const std::string& what) {
        bool bad = false;
        for (auto& e : stream) bad = zero_bad(e) || bad;
        if (bad) issue(what + " holds a value that is no finite float; it reads as 0");
        return bad;
    };
    const NodeData node_default;
    for (NodeData& n : out.nodes) {
        const std::string where = "node " + n.name + ": ";
        keep3(n.translation, node_default.translation, where + "translation");
        keep4(n.rotation, node_default.rotation, where + "rotation");
        keep3(n.scale, node_default.scale, where + "scale");
    }
    const MaterialData material_default;
    for (MaterialData& m : out.materials) {
        const std::string where = "material " + m.name + ": ";
        keep4(m.base_color, material_default.base_color, where + "base colour");
        keep1(m.metallic, material_default.metallic, where + "metallic");
        keep1(m.roughness, material_default.roughness, where + "roughness");
        keep3(m.emissive, material_default.emissive, where + "emissive");
        keep1(m.normal_scale, material_default.normal_scale, where + "normal scale");
        keep1(m.occlusion_strength, material_default.occlusion_strength, where + "occlusion strength");
        keep1(m.alpha_cutoff, material_default.alpha_cutoff, where + "alpha cutoff");
        const std::pair<TextureRef*, const char*> maps[] = {{&m.base_color_texture, "base colour"}, {&m.metallic_roughness_texture, "metallic-roughness"}, {&m.normal_texture, "normal"},
                                                            {&m.occlusion_texture, "occlusion"}, {&m.emissive_texture, "emissive"},
                                                            {&m.roughness_texture, "roughness"}, {&m.opacity_texture, "opacity"}};
        for (const auto& [t, role] : maps) keep_tex(*t, where + role + " texture transform");
    }
    for (MeshData& md : out.meshes)
        for (MeshPrimitive& p : md.primitives) {
            const std::string where = "mesh " + md.name + ": ";
            const bool moved = zero(p.positions, where + "a vertex position");
            zero(p.normals, where + "a normal");
            zero(p.tangents, where + "a tangent");
            zero(p.uv0, where + "a texture coordinate");
            zero(p.uv1, where + "a second texture coordinate");
            zero(p.colors, where + "a vertex colour");
            zero(p.weights, where + "a skin weight");
            zero(p.weights1, where + "a skin weight");
            if (!moved && finite({p.bounds_min.x, p.bounds_min.y, p.bounds_min.z, p.bounds_max.x, p.bounds_max.y, p.bounds_max.z})) continue;
            if (!moved) issue(where + "bounds hold a value that is no finite float; they follow the vertex positions");
            p.bounds_min = p.bounds_max = Vec3{};
            for (std::size_t i = 0; i < p.positions.size(); ++i) {
                const Vec3& v = p.positions[i];
                p.bounds_min = i == 0 ? v : Vec3{std::min(p.bounds_min.x, v.x), std::min(p.bounds_min.y, v.y), std::min(p.bounds_min.z, v.z)};
                p.bounds_max = i == 0 ? v : Vec3{std::max(p.bounds_max.x, v.x), std::max(p.bounds_max.y, v.y), std::max(p.bounds_max.z, v.z)};
            }
        }
    for (SkinData& sk : out.skins)
        for (Mat4& ib : sk.inverse_bind)
            if (!std::all_of(std::begin(ib.m), std::end(ib.m), [](float x) { return std::isfinite(x); })) {
                issue("skin " + sk.name + ": an inverse bind holds a value that is no finite float; it reads as the identity");
                ib = Mat4{};
            }
    for (ClipData& c : out.clips) {
        const std::string where = "take " + c.name + ": ";
        keep1(c.duration, 0, where + "length");
        for (AnimationChannel& ch : c.channels) {
            const std::string what = where + "a key of node " + (ch.node >= 0 && static_cast<std::size_t>(ch.node) < out.nodes.size() ? out.nodes[static_cast<std::size_t>(ch.node)].name : std::string("?"));
            bool bad = false;
            for (std::size_t i = 0; i < ch.times.size(); ++i) if (!std::isfinite(ch.times[i])) { ch.times[i] = i == 0 ? 0.0f : ch.times[i - 1]; bad = true; }
            if (bad) issue(what + " has a time that is no finite float; it takes the key before");
            zero(ch.values, what);
        }
        keep3(c.decision.travel, Vec3{}, where + "root travel");
        keep1(c.settings.cycle_offset, 0, where + "cycle offset");
        keep1(c.settings.speed, 1, where + "speed");
    }
}

namespace {
using Transform = std::array<double, 16>;

Transform local_transform(const NodeData& n) {
    const double x = static_cast<double>(n.rotation.x), y = static_cast<double>(n.rotation.y),
                 z = static_cast<double>(n.rotation.z), w = static_cast<double>(n.rotation.w);
    Transform r{1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w), 0,
                2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w), 0,
                2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y), 0,
                static_cast<double>(n.translation.x), static_cast<double>(n.translation.y), static_cast<double>(n.translation.z), 1};
    for (std::size_t k = 0; k < 3; ++k) {
        r[k] *= static_cast<double>(n.scale.x);
        r[4 + k] *= static_cast<double>(n.scale.y);
        r[8 + k] *= static_cast<double>(n.scale.z);
    }
    return r;
}

Transform compose(const Transform& a, const Transform& b) {
    Transform c{};
    for (std::size_t col = 0; col < 4; ++col)
        for (std::size_t row = 0; row < 4; ++row)
            for (std::size_t k = 0; k < 4; ++k)
                c[col * 4 + row] += a[k * 4 + row] * b[col * 4 + k];
    return c;
}

using Point = std::array<double, 3>;

Point rest_point(const MeshPrimitive& p, std::size_t vertex, const Transform& rigid, const std::vector<Transform>& palette) {
    const Vec3 v = p.positions[vertex];
    Point result{};
    double sum = 0;
    const auto add = [&](const Transform& a, double weight) {
        for (std::size_t i = 0; i < 3; ++i)
            result[i] += weight * (a[i] * static_cast<double>(v.x) + a[4 + i] * static_cast<double>(v.y) + a[8 + i] * static_cast<double>(v.z) + a[12 + i]);
        sum += weight;
    };
    const auto blend = [&](const auto& joints, const auto& weights) {
        if (vertex >= joints.size() / 4 || vertex >= weights.size() / 4) return;
        for (std::size_t k = vertex * 4; k < vertex * 4 + 4; ++k) {
            const std::size_t j = joints[k];
            if (weights[k] > 0 && j < palette.size() && palette[j][15] != 0) add(palette[j], static_cast<double>(weights[k]));
        }
    };
    if (!palette.empty()) {
        blend(p.joints, p.weights);
        blend(p.joints1, p.weights1);
    }
    if (sum == 0) add(rigid, 1);
    for (double& x : result) x /= sum;
    return result;
}

void report_bounds(const Model& m, core::json::Object& report) {
    std::vector<Transform> world(m.nodes.size());
    std::vector<bool> visited(m.nodes.size());
    std::vector<std::size_t> path;
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        for (std::size_t j = i; j < m.nodes.size() && !visited[j]; j = static_cast<std::size_t>(m.nodes[j].parent)) {
            visited[j] = true;
            path.push_back(j);
        }
        while (!path.empty()) {
            const std::size_t j = path.back();
            path.pop_back();
            const auto& n = m.nodes[j];
            const auto parent = static_cast<std::size_t>(n.parent);
            if (n.parent < 0) world[j] = local_transform(n);
            else if (parent < world.size() && world[parent][15] != 0) world[j] = compose(world[parent], local_transform(n));
        }
    }
    bool any = false;
    Point lo{}, hi{};
    std::vector<Transform> palette;
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        const auto mesh = static_cast<std::size_t>(m.nodes[i].mesh);
        if (world[i][15] == 0 || mesh >= m.meshes.size()) continue;
        palette.clear();
        const auto skin = static_cast<std::size_t>(m.nodes[i].skin);
        if (skin < m.skins.size()) {
            const SkinData& sk = m.skins[skin];
            palette.resize(sk.joints.size());
            for (std::size_t j = 0; j < sk.joints.size(); ++j) {
                const auto joint = static_cast<std::size_t>(sk.joints[j]);
                if (joint >= world.size()) continue;
                palette[j] = world[joint];
                if (j < sk.inverse_bind.size()) {
                    Transform bind{};
                    std::copy_n(sk.inverse_bind[j].m, 16, bind.begin());
                    palette[j] = compose(world[joint], bind);
                }
            }
        }
        for (const MeshPrimitive& p : m.meshes[mesh].primitives) {
            for (std::size_t v = 0; v < p.positions.size(); ++v) {
                const Point point = rest_point(p, v, world[i], palette);
                if (!std::isfinite(point[0]) || !std::isfinite(point[1]) || !std::isfinite(point[2])) continue;
                if (!any) lo = hi = point;
                any = true;
                for (std::size_t k = 0; k < 3; ++k) {
                    lo[k] = std::min(lo[k], point[k]);
                    hi[k] = std::max(hi[k], point[k]);
                }
            }
        }
    }
    if (!any) return;
    const auto vec = [](const Point& v) { return Value(core::json::Array{Value(v[0]), Value(v[1]), Value(v[2])}); };
    report.emplace_back("bounds", Value(core::json::Object{{"min", vec(lo)}, {"max", vec(hi)},
        {"size", vec({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]})}}));
}

}  // namespace

static bool generates_lods(const Model& m) {
    for (const MeshData& md : m.meshes) for (const MeshPrimitive& p : md.primitives) if (!p.generate_lods) return false;
    return true;
}

core::json::Value model_report(const Model& m) {
    using core::json::Array;
    using core::json::Object;
    Object o;
    o.emplace_back("generate_lods", Value(generates_lods(m)));
    Array meshes, skins, clips;
    for (const MeshData& md : m.meshes) { std::size_t tris = 0; for (const MeshPrimitive& p : md.primitives) tris += p.indices.size() / 3; meshes.emplace_back(Object{{"name", Value(md.name)}, {"triangles", Value(static_cast<std::int64_t>(tris))}}); }
    for (const SkinData& sk : m.skins) skins.emplace_back(Object{{"name", Value(sk.name)}, {"bones", Value(static_cast<std::int64_t>(sk.joints.size()))}});
    for (const ClipData& c : m.clips) {
        // The shortest interval gives the key rate.
        double step = 0;
        for (const AnimationChannel& ch : c.channels) for (std::size_t i = 1; i < ch.times.size(); ++i) { const double d = static_cast<double>(ch.times[i] - ch.times[i - 1]); if (d > 1e-6 && (step == 0 || d < step)) step = d; }
        Object co{{"name", Value(c.name)}, {"length", Value(static_cast<double>(c.duration))}};
        if (step > 0) co.emplace_back("key_rate", Value(std::round(100.0 / step) / 100.0));
        clips.emplace_back(Value(std::move(co)));
    }
    o.emplace_back("meshes", Value(std::move(meshes)));
    o.emplace_back("skins", Value(std::move(skins)));
    o.emplace_back("clips", Value(std::move(clips)));
    if (m.dropped_polygons) o.emplace_back("dropped_polygons", Value(static_cast<std::int64_t>(m.dropped_polygons)));
    report_bounds(m, o);
    return Value(std::move(o));
}

core::json::Value model_summary(const Model& m) {
    core::json::Object o;
    o.emplace_back("generate_lods", Value(generates_lods(m)));
    std::size_t verts = 0, tris = 0;
    for (const MeshData& md : m.meshes) for (const MeshPrimitive& p : md.primitives) { verts += p.positions.size(); tris += p.indices.size() / 3; }
    o.emplace_back("meshes", Value(static_cast<std::int64_t>(m.meshes.size())));
    o.emplace_back("vertices", Value(static_cast<std::int64_t>(verts)));
    o.emplace_back("triangles", Value(static_cast<std::int64_t>(tris)));
    o.emplace_back("materials", Value(static_cast<std::int64_t>(m.materials.size())));
    o.emplace_back("nodes", Value(static_cast<std::int64_t>(m.nodes.size())));
    o.emplace_back("skins", Value(static_cast<std::int64_t>(m.skins.size())));
    o.emplace_back("clips", Value(static_cast<std::int64_t>(m.clips.size())));
    o.emplace_back("images", Value(static_cast<std::int64_t>(m.images.size())));
    return Value(std::move(o));
}

namespace {

// every file below the assets folder, relative and sorted: the by-name search of a texture
void list_assets(const std::string& root, const std::string& rel, std::vector<std::string>& out) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(rel.empty() ? root : platform::join(root, rel), entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (e.name.empty() || e.name[0] == '.') continue;
        const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.directory) list_assets(root, path, out); else out.push_back(path);
    }
}
// `path` (relative to assets/) as seen from the folder `dir`: "../" for each folder of `dir` the two do not share
std::string relative_from(std::string_view dir, std::string_view path) {
    std::vector<std::string_view> a, b;
    for (std::string_view x = dir; !x.empty();) { const std::size_t k = x.find('/'); a.push_back(x.substr(0, k)); x = k == std::string_view::npos ? std::string_view() : x.substr(k + 1); }
    for (std::string_view x = path; !x.empty();) { const std::size_t k = x.find('/'); b.push_back(x.substr(0, k)); x = k == std::string_view::npos ? std::string_view() : x.substr(k + 1); }
    std::size_t common = 0;
    while (common < a.size() && common + 1 < b.size() && a[common] == b[common]) ++common;
    std::string out;
    for (std::size_t k = common; k < a.size(); ++k) out += "../";
    for (std::size_t k = common; k < b.size(); ++k) out += std::string(b[k]) + (k + 1 < b.size() ? "/" : "");
    return out;
}
std::string lower(std::string_view s) { std::string o(s); for (char& c : o) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return o; }
// `rel` as the folder listings spell it, matched exact first and then in any case, so every volume finds and records the same file; empty when none
std::string disk_spelling(const std::string& root, const std::string& rel) {
    std::string out, dir = root;
    for (std::string_view rest = rel; !rest.empty();) {
        const std::size_t slash = rest.find('/');
        const std::string part(rest.substr(0, slash));
        rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(dir, entries)) return {};
        const auto exact = std::find_if(entries.begin(), entries.end(), [&](const platform::FileInfo& e) { return e.name == part; });
        const auto any = exact != entries.end() ? exact : std::find_if(entries.begin(), entries.end(), [&](const platform::FileInfo& e) { return lower(e.name) == lower(part); });
        if (any == entries.end()) return {};
        out += (out.empty() ? "" : "/") + any->name;
        dir = platform::join(dir, any->name);
    }
    return out;
}
}  // namespace

namespace {
void observe_presence(ImportOutput& out, const std::string& file, bool present);

std::string image_path(std::string_view assets_dir, std::string_view model_path, std::span<const std::string> recorded, std::vector<std::string>* searched, std::vector<std::string>* absent_searched, std::string* match_note, ImportOutput* observed) {
    if (match_note) match_note->clear();
    const std::string dir(platform::parent_path(model_path));
    std::string stem(platform::file_name(model_path));
    stem = stem.substr(0, stem.rfind('.'));
    const auto in_dir = [&](const std::string& p) { return platform::normalize(dir.empty() ? p : dir + "/" + p); };
    std::vector<std::string> tries;
    const auto add = [&](const std::string& p) { if (!p.empty() && !p.starts_with("../../") && std::find(tries.begin(), tries.end(), p) == tries.end()) tries.push_back(p); };
    std::vector<std::string> names;
    for (const std::string& r : recorded) {
        const bool absolute = r.starts_with("/") || (r.size() > 1 && r[1] == ':');
        if (!absolute) add(in_dir(r));
        const std::string name(platform::file_name(r));
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
    }
    const std::string folders[] = {std::string(), "Textures/", "textures/", stem + ".fbm/", "../Textures/", "../textures/"};
    for (const std::string& name : names)
        for (const std::string& folder : folders) add(in_dir(folder + name));
    if (searched != nullptr) *searched = tries;
    if (absent_searched != nullptr) absent_searched->clear();
    for (const std::string& t : tries) {
        if (t.starts_with("..")) continue;
        if (std::string on_disk = disk_spelling(std::string(assets_dir), t); !on_disk.empty()) return on_disk;
        if (absent_searched != nullptr) absent_searched->push_back(t);
    }
    if (names.empty()) return {};
    std::vector<std::string> everything;
    list_assets(std::string(assets_dir), std::string(), everything);
    // the match sharing the most folders with the model wins, then the first in sorted order; exact case before any case
    std::string found;
    for (int pass = 0; pass < 2 && found.empty(); ++pass) {
        std::size_t best = 0;
        for (const std::string& f : everything) {
            const std::string base(platform::file_name(f));
            if (!std::any_of(names.begin(), names.end(), [&](const std::string& n) { return pass == 0 ? base == n : lower(base) == lower(n); })) continue;
            std::size_t up = 0;
            const std::string rel = relative_from(dir, f);
            while (rel.compare(up * 3, 3, "../") == 0) ++up;
            if (found.empty() || up < best) { found = f; best = up; }
        }
    }
    if (!found.empty()) return found;
    const auto folded_name = [](std::string_view name) {
        std::string folded = lower(name);
        std::replace(folded.begin(), folded.end(), '-', '_');
        return folded;
    };
    for (std::string& name : names) name = folded_name(name);
    std::vector<std::string_view> hits;
    for (const std::string& f : everything)
        if (std::ranges::find(names, folded_name(platform::file_name(f))) != names.end()) hits.emplace_back(f);
    if (hits.empty()) return {};
    if (hits.size() > 1 && observed != nullptr)
        for (const auto hit : hits) observe_presence(*observed, std::string(hit), true);
    if (match_note) {
        *match_note = hits.size() == 1 ? "matched by separator, using" : "ambiguous by separator, no file selected from";
        for (const auto hit : hits) { *match_note += " "; *match_note += hit; }
    }
    return hits.size() == 1 ? std::string(hits.front()) : std::string{};
}

}  // namespace

std::string find_model_image(std::string_view assets_dir, std::string_view model_path, std::span<const std::string> recorded, std::vector<std::string>* searched, std::vector<std::string>* absent_searched, std::string* match_note) {
    return image_path(assets_dir, model_path, recorded, searched, absent_searched, match_note, nullptr);
}

namespace {
constexpr std::string_view kFolderSettings = "model.settings.json";

void merge_model_settings(Value& merged, const Value& overlay) {
    if (overlay.type() != core::json::Type::Object) return;
    for (const auto& [k, v] : overlay.as_object()) {
        if ((k == "texture_remap" || k == "clips") && v.type() == core::json::Type::Object) {
            if (const Value* prev = merged.find(k); prev != nullptr && prev->type() == core::json::Type::Object) {
                Value combined = *prev;
                for (const auto& [rk, rv] : v.as_object()) combined.set(rk, rv);
                merged.set(k, std::move(combined));
                continue;
            }
        }
        merged.set(k, v);
    }
}

std::string normalize_slashes(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c == '\\') c = '/';
    return out;
}

const TextureRemap* find_texture_remap(const ModelImportSettings& settings, std::span<const std::string> recorded) {
    if (settings.texture_remap.empty() || recorded.empty()) return nullptr;
    std::vector<std::string> norms;
    norms.reserve(recorded.size());
    for (const std::string& rec : recorded) norms.push_back(normalize_slashes(rec));
    for (int pass = 0; pass < 4; ++pass) {
        const bool by_name = pass >= 2;
        const bool icase = (pass % 2) == 1;
        for (const TextureRemap& r : settings.texture_remap) {
            const std::string key = normalize_slashes(r.from);
            if (by_name && key.find('/') != std::string::npos) continue;
            const std::string key_cmp = icase ? lower(key) : key;
            for (const std::string& rec : norms) {
                const std::string target = by_name ? std::string(platform::file_name(rec)) : rec;
                if ((icase ? lower(target) : target) == key_cmp) return &r;
            }
        }
    }
    return nullptr;
}

void clear_material_textures(Model& m, const ModelImportSettings& settings) {
    const auto skipped = [&](const std::string& image) {
        if (image.empty() || image.starts_with("embedded:")) return false;
        if (settings.textures == ModelTexturesMode::Skip) return true;
        const auto at = std::find(m.images.begin(), m.images.end(), image);
        const std::size_t i = static_cast<std::size_t>(at - m.images.begin());
        const std::vector<std::string> recorded = i < m.image_names.size() && !m.image_names[i].empty() ? m.image_names[i] : std::vector<std::string>{image};
        const TextureRemap* rm = find_texture_remap(settings, recorded);
        return rm != nullptr && rm->to.empty();
    };
    for (MaterialData& md : m.materials) {
        TextureRef* refs[] = {&md.base_color_texture, &md.metallic_roughness_texture, &md.normal_texture,
                              &md.occlusion_texture, &md.emissive_texture, &md.opacity_texture, &md.roughness_texture};
        for (TextureRef* ref : refs) if (skipped(ref->image)) *ref = TextureRef{};
    }
}

}  // namespace

std::vector<std::string> model_settings_files(std::string_view model_path) {
    std::vector<std::string> out{std::string(kFolderSettings)};
    for (std::size_t at = model_path.find('/'); at != std::string_view::npos; at = model_path.find('/', at + 1))
        out.push_back(std::string(model_path.substr(0, at)) + "/" + std::string(kFolderSettings));
    return out;
}

bool resolve_model_import_settings(std::string_view assets_dir, std::string_view model_path, const core::json::Value* entry_settings, ModelImportSettings& out, std::vector<DependencyObservation>* read, std::string& error) {
    Value merged{core::json::Object{}};
    for (const std::string& rel : model_settings_files(model_path)) {
        std::string text;
        const bool present = !assets_dir.empty() && platform::read_text(platform::join(std::string(assets_dir), rel), text);
        if (read != nullptr) read->push_back(DependencyObservation{rel, DependencyObservation::Mode::Content, present, present ? core::sha256(text) : core::Sha256{}});
        if (!present) continue;
        Value parsed;
        core::json::ParseError pe;
        if (!core::json::parse(text, parsed, pe)) { error = rel + ": malformed JSON at line " + std::to_string(pe.line) + ": " + pe.message; return false; }
        if (parsed.type() != core::json::Type::Object) { error = rel + ": must be a JSON object"; return false; }
        merge_model_settings(merged, parsed);
    }
    if (entry_settings != nullptr) merge_model_settings(merged, *entry_settings);
    return parse_model_import_settings(merged, out, error);
}

namespace {
void combine_material_maps_impl(Model& m, std::string_view assets_dir, std::string_view model_path, std::vector<std::string>& warnings, const ModelImportSettings* settings, ImportOutput* observed) {
    const auto load = [&](const std::string& image, Image& img, std::string& why) {
        std::vector<std::uint8_t> bytes;
        if (image.starts_with("embedded:")) {
            std::size_t slot = 0;
            for (std::size_t i = 0; i < m.images.size() && m.images[i] != image; ++i) if (m.images[i].starts_with("embedded:")) ++slot;
            if (slot >= m.embedded_images.size()) { why = "it is not in the file"; return false; }
            bytes = m.embedded_images[slot];
        } else {
            const auto at = std::find(m.images.begin(), m.images.end(), image);
            const std::size_t i = static_cast<std::size_t>(at - m.images.begin());
            const std::vector<std::string> recorded = i < m.image_names.size() && !m.image_names[i].empty() ? m.image_names[i] : std::vector<std::string>{image};
            std::vector<std::string> absent_tries;
            std::string found;
            if (settings != nullptr) {
                if (settings->textures == ModelTexturesMode::Skip) { why = "material textures are skipped"; return false; }
                if (const TextureRemap* rm = find_texture_remap(*settings, recorded)) {
                    if (rm->to.empty()) { why = "texture is skipped"; return false; }
                    found = rm->to;
                }
            }
            if (found.empty()) found = image_path(assets_dir, model_path, recorded, nullptr, observed != nullptr ? &absent_tries : nullptr, nullptr, observed);
            if (observed != nullptr) {
                for (const std::string& t : absent_tries) {
                    if (std::string folded; safe_relative(t, folded)) {
                        observed->dependencies.push_back(folded);
                        observed->dependency_hashes.push_back(DependencyObservation{folded, DependencyObservation::Mode::Presence, false, {}});
                    }
                }
            }
            if (found.empty()) { why = "it was not found"; return false; }
            if (!platform::read_file(platform::join(std::string(assets_dir), found), bytes)) {
                if (observed != nullptr) {
                    if (std::string folded; safe_relative(found, folded)) {
                        observed->dependencies.push_back(folded);
                        observed->dependency_hashes.push_back(DependencyObservation{folded, DependencyObservation::Mode::Content, false, {}});
                    }
                }
                why = "it was not found";
                return false;
            }
            if (observed != nullptr) {
                if (std::string folded; safe_relative(found, folded)) {
                    observed->dependencies.push_back(folded);
                    observed->dependency_hashes.push_back(DependencyObservation{folded, DependencyObservation::Mode::Content, true, core::sha256(bytes)});
                }
            }
        }
        return decode_image_rgba8(bytes, img, why);
    };
    // the pixel of `from` nearest to pixel (x, y) of an image of `w` by `h`
    const auto sample = [](const Image& from, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
        const std::uint64_t sx = static_cast<std::uint64_t>(x) * from.width / w, sy = static_cast<std::uint64_t>(y) * from.height / h;
        return from.pixels.data() + (sy * from.width + sx) * 4;
    };
    const auto embed = [&](const std::string& name, const Image& img) {
        m.images.push_back(name);
        if (m.image_names.size() + 1 < m.images.size()) m.image_names.resize(m.images.size() - 1);
        m.image_names.push_back({});
        std::size_t slot = 0;
        for (std::size_t i = 0; i + 1 < m.images.size(); ++i) if (m.images[i].starts_with("embedded:")) ++slot;
        if (m.embedded_images.size() < slot) m.embedded_images.resize(slot);
        m.embedded_images.insert(m.embedded_images.begin() + static_cast<std::ptrdiff_t>(slot), encode_png(img));
    };
    for (std::size_t mi = 0; mi < m.materials.size(); ++mi) {
        MaterialData& md = m.materials[mi];
        std::string why;
        if (!md.opacity_texture.image.empty()) {
            const TextureRef op_ref = md.opacity_texture;
            Image op, base;
            const bool same = op_ref.image == md.base_color_texture.image;
            if (!load(op_ref.image, op, why)) warnings.push_back("material " + md.name + ": its opacity map " + op_ref.image + " is left out: " + why);
            else if (same) {
                // one image for both: its own alpha, if it has one
                if (op.channels == 2 || op.channels == 4) { if (md.alpha == MaterialData::Alpha::Opaque) md.alpha = MaterialData::Alpha::Mask; }
            } else {
                const bool has_base = !md.base_color_texture.image.empty() && load(md.base_color_texture.image, base, why);
                if (!md.base_color_texture.image.empty() && !has_base) warnings.push_back("material " + md.name + ": its base colour map " + md.base_color_texture.image + " did not load for its opacity: " + why);
                if (!has_base) { base.width = op.width; base.height = op.height; base.format = PixelFormat::RGBA8; base.pixels.assign(static_cast<std::size_t>(op.width) * op.height * 4, 255); }
                // an image with an alpha channel gives its alpha, a grey or colour one its red
                const std::size_t channel = op.channels == 2 || op.channels == 4 ? 3 : 0;
                for (std::uint32_t y = 0; y < base.height; ++y)
                    for (std::uint32_t x = 0; x < base.width; ++x) base.pixels[(static_cast<std::size_t>(y) * base.width + x) * 4 + 3] = sample(op, x, y, base.width, base.height)[channel];
                base.channels = 4;
                const std::string name = "embedded:material" + std::to_string(mi) + ".base_color";
                embed(name, base);
                if (!has_base) md.base_color_texture = op_ref;
                md.base_color_texture.image = name;
                if (md.alpha == MaterialData::Alpha::Opaque) md.alpha = MaterialData::Alpha::Mask;
            }
        }
        if (!md.roughness_texture.image.empty()) {
            const TextureRef r_ref = md.roughness_texture;
            Image rough, metal;
            if (!load(r_ref.image, rough, why)) warnings.push_back("material " + md.name + ": its roughness map " + r_ref.image + " is left out: " + why);
            else {
                const bool has_metal = !md.metallic_roughness_texture.image.empty() && load(md.metallic_roughness_texture.image, metal, why);
                if (!md.metallic_roughness_texture.image.empty() && !has_metal) warnings.push_back("material " + md.name + ": its metallic map " + md.metallic_roughness_texture.image + " did not load: " + why);
                // glTF's layout: roughness in green, metallic in blue (a grey metallic map's grey, a packed map's blue)
                Image packed;
                packed.width = has_metal ? metal.width : rough.width;
                packed.height = has_metal ? metal.height : rough.height;
                packed.format = PixelFormat::RGBA8;
                packed.srgb = false;
                packed.pixels.assign(static_cast<std::size_t>(packed.width) * packed.height * 4, 255);
                for (std::uint32_t y = 0; y < packed.height; ++y)
                    for (std::uint32_t x = 0; x < packed.width; ++x) {
                        std::uint8_t* p = packed.pixels.data() + (static_cast<std::size_t>(y) * packed.width + x) * 4;
                        p[1] = sample(rough, x, y, packed.width, packed.height)[0];
                        if (has_metal) p[2] = sample(metal, x, y, packed.width, packed.height)[md.metallic_map_gray ? 0 : 2];
                    }
                if (has_metal && md.metallic_map_gray) md.metallic = 1;
                const std::string name = "embedded:material" + std::to_string(mi) + ".metallic_roughness";
                embed(name, packed);
                if (md.metallic_roughness_texture.image.empty() || !has_metal) md.metallic_roughness_texture = r_ref;
                md.metallic_roughness_texture.image = name;
                md.metallic_map_gray = false;
            }
        }
        md.opacity_texture = TextureRef{};
        md.roughness_texture = TextureRef{};
    }
}
}  // namespace

void combine_material_maps(Model& m, std::string_view assets_dir, std::string_view model_path, std::vector<std::string>& warnings, const ModelImportSettings* settings) {
    combine_material_maps_impl(m, assets_dir, model_path, warnings, settings, nullptr);
}

namespace {

void observe_presence(ImportOutput& out, const std::string& file, bool present) {
    std::string folded;
    if (!safe_relative(file, folded)) return;
    if (std::any_of(out.dependency_hashes.begin(), out.dependency_hashes.end(), [&](const DependencyObservation& o) { return o.path == folded; })) return;
    out.dependencies.push_back(folded);
    out.dependency_hashes.push_back(DependencyObservation{folded, DependencyObservation::Mode::Presence, present, {}});
}

// The intermediate keeps the recorded names; the record's metadata "textures" maps them to files, remaps or skips.
void resolve_images(const Model& m, const ImportInput& in, const ModelImportSettings& settings, ImportOutput& out, core::json::Array& report) {
    const std::string assets_dir = in.path.size() > in.relative.size() ? in.path.substr(0, in.path.size() - in.relative.size()) : std::string();
    const std::string dir(platform::parent_path(in.relative));
    for (std::size_t i = 0; i < m.images.size(); ++i) {
        const std::string& image = m.images[i];
        core::json::Object entry;
        entry.emplace_back("texture", Value(image));
        if (image.starts_with("embedded:")) { entry.emplace_back("file", Value(image)); entry.emplace_back("embedded", Value(true)); report.emplace_back(Value(std::move(entry))); continue; }
        if (settings.textures == ModelTexturesMode::Skip) {
            entry.emplace_back("file", Value(""));
            entry.emplace_back("skipped", Value(true));
            report.emplace_back(Value(std::move(entry)));
            continue;
        }
        const std::vector<std::string> recorded = i < m.image_names.size() && !m.image_names[i].empty() ? m.image_names[i] : std::vector<std::string>{image};
        if (const TextureRemap* remap = find_texture_remap(settings, recorded)) {
            if (remap->to.empty()) {
                entry.emplace_back("file", Value(""));
                entry.emplace_back("skipped", Value(true));
                report.emplace_back(Value(std::move(entry)));
                continue;
            }
            const bool present = !assets_dir.empty() && platform::exists(platform::join(assets_dir, remap->to));
            observe_presence(out, remap->to, present);
            if (present) {
                entry.emplace_back("file", Value(remap->to));
                entry.emplace_back("remapped", Value(true));
            } else {
                entry.emplace_back("file", Value(""));
                entry.emplace_back("remapped_to", Value(remap->to));
                out.warnings.push_back("texture " + image + " remapped to " + remap->to + " not found; place the file there or change texture_remap and rescan");
            }
            report.emplace_back(Value(std::move(entry)));
            continue;
        }
        std::vector<std::string> tries, absent_tries;
        std::string note;
        const std::string found = image_path(assets_dir, in.relative, recorded, &tries, &absent_tries, &note, &out);
        if (!note.empty()) out.warnings.push_back("texture " + image + " " + note);
        entry.emplace_back("file", Value(found));
        // a file found by its name elsewhere in assets/ says which folder it came from
        if (!found.empty() && std::none_of(tries.begin(), tries.end(), [&](const std::string& t) { return lower(t) == lower(found); })) entry.emplace_back("found_by_name", Value(std::string(platform::parent_path(found))));
        for (const std::string& t : absent_tries) {
            if (std::string folded; safe_relative(t, folded)) {
                out.dependencies.push_back(folded);
                out.dependency_hashes.push_back(DependencyObservation{folded, DependencyObservation::Mode::Presence, false, {}});
            }
        }
        if (found.empty()) {
            core::json::Array looked;
            for (const std::string& t : tries) looked.emplace_back(t);
            entry.emplace_back("searched", Value(std::move(looked)));
            std::string where;
            for (std::size_t k = 0; k < tries.size() && k < 4; ++k) where += (k == 0 ? "" : ", ") + tries[k];
            const std::string name(platform::file_name(recorded.front()));
            if (note.empty()) out.warnings.push_back("texture " + image + " not found: looked at " + where + (tries.size() > 4 ? " and " + std::to_string(tries.size() - 4) + " more" : std::string()) + " and for " + (name.empty() ? image : name) + " anywhere in assets/; put it beside the model or in " + platform::normalize(dir.empty() ? std::string("Textures") : dir + "/Textures") + " and rescan");
        } else {
            observe_presence(out, found, true);
        }
        report.emplace_back(Value(std::move(entry)));
    }
}

std::uint32_t model_key_version(const core::json::Value*, std::string_view) {
    std::uint32_t version = 0;
    (void)registered_model_rig_check(&version);
    return version;
}

void import_model(const ImportInput& in, ImportOutput& out) {
    Model m;
    std::string error;
    if (!load_model_source(in.bytes, in.path, m, error)) { out.error = error; return; }
    const std::string assets_dir = in.path.size() > in.relative.size() ? in.path.substr(0, in.path.size() - in.relative.size()) : std::string();
    ModelImportSettings settings;
    std::vector<DependencyObservation> folder_files;
    const bool resolved = resolve_model_import_settings(assets_dir, in.relative, in.settings, settings, &folder_files, error);
    for (DependencyObservation& f : folder_files) {
        out.dependencies.push_back(f.path);
        out.dependency_hashes.push_back(std::move(f));
    }
    if (!resolved) { out.error = error; return; }
    const ModelAxes declared = m.axes;
    const double declared_unit = m.unit_metres, declared_rate = m.frame_rate;
    if (ModelAxes axes; !model_axes_of(m, settings.axes, axes))
        out.warnings.push_back("the file declares up " + std::to_string(m.axes.up) + ", front " + std::to_string(m.axes.front) + " and coord axis " + std::to_string(m.axes.coord) + ", not three different axes: imported as stored; set the import setting axes to y_up or z_up");
    apply_model_import_settings(m, settings, &m.issues);
    keep_finite_numbers(m, in.relative);
    const std::size_t reversed = report_reversed_meshes(m, in.relative);
    ModelRigReport rig;
    const ModelRigCheck rig_check = m.skins.empty() || settings.rig == "none" ? nullptr : registered_model_rig_check();
    if (rig_check != nullptr) {
        rig_check(m, settings.rig, rig);
        if (!rig.ok && rig.body) out.warnings.push_back(rig.line);
    }
    clear_material_textures(m, settings);
    combine_material_maps_impl(m, assets_dir, in.relative, out.warnings, &settings, &out);
    core::json::Array textures;
    resolve_images(m, in, settings, out, textures);
    std::vector<std::uint8_t> bytes;
    if (!serialize_model_checked(m, bytes, error)) { out.error = error; return; }
    if (const std::string file = platform::join(in.intermediate_dir, "model.bin"); !platform::write_file(file, bytes)) { out.error = "cannot write the intermediate: " + platform::write_failure(file); return; }
    out.kind = Kind::Model;
    out.files = {"model.bin"};
    for (const MeshData& md : m.meshes) out.subassets.push_back("mesh:" + md.name);
    for (const MaterialData& md : m.materials) out.subassets.push_back("material:" + md.name);
    for (const SkinData& sd : m.skins) out.subassets.push_back("skeleton:" + sd.name);
    for (const ClipData& cd : m.clips) out.subassets.push_back("clip:" + cd.name);
    // an embedded image has no file of its own: it is the model's, and its maps ship with the model
    for (const std::string& img : m.images) if (img.starts_with("embedded:")) out.subassets.push_back("texture:" + img.substr(9));
    for (const auto& [before, now] : m.renamed_meshes) out.renamed.emplace_back("mesh:" + before, "mesh:" + now);
    const std::string dir(platform::parent_path(in.relative));
    for (const Model::ExternalFileHash& ef : m.external_file_hashes) {
        const std::string raw_rel = platform::normalize(dir.empty() ? ef.file : dir + "/" + ef.file);
        if (std::string folded; safe_relative(raw_rel, folded)) {
            out.dependencies.push_back(folded);
            out.dependency_hashes.push_back(DependencyObservation{folded, DependencyObservation::Mode::Content, ef.present, ef.hash});
        }
    }
    for (const std::string& file : m.external_files) {
        const std::string raw_rel = platform::normalize(dir.empty() ? file : dir + "/" + file);
        if (std::string folded; safe_relative(raw_rel, folded)) out.dependencies.push_back(folded);
    }
    std::vector<std::string> seen;
    std::erase_if(out.dependencies, [&](const std::string& d) { if (std::find(seen.begin(), seen.end(), d) != seen.end()) return true; seen.push_back(d); return false; });
    out.metadata = model_summary(m);
    out.metadata.set("generate_lods", Value(settings.generate_lods));
    if (!m.rebased.empty()) out.metadata.set("rebased", rebased_roots(m));
    Value report = model_report(m);
    report.set("generate_lods", Value(settings.generate_lods));
    out.metadata.set("report", std::move(report));
    if (reversed > 0) out.metadata.set("reversed_meshes", Value(static_cast<std::int64_t>(reversed)));
    core::json::Object applied;
    write_model_import_settings(settings, applied);
    out.metadata.set("applied", Value(std::move(applied)));
    const char* axis_names[] = {"x", "y", "z"};
    const auto axis = [&](int a, int sign) { return a >= 0 && a <= 2 ? std::string(sign < 0 ? "-" : "+") + axis_names[a] : std::string("?"); };
    out.metadata.set("declared", Value(core::json::Object{{"up", Value(axis(declared.up, declared.up_sign))}, {"front", Value(axis(declared.front, declared.front_sign))}, {"coord", Value(axis(declared.coord, declared.coord_sign))},
                                                           {"unit_metres", Value(declared_unit)}, {"frame_rate", Value(declared_rate)}}));
    out.metadata.set("textures", Value(std::move(textures)));
    if (rig_check != nullptr) out.metadata.set("rig", Value(core::json::Object{{"ok", Value(rig.ok)}, {"line", Value(rig.line)}, {"body", Value(rig.body)}}));
    for (const std::string& x : m.issues) out.warnings.push_back(x);
    if (!out.warnings.empty()) { core::json::Array w; for (const std::string& x : out.warnings) w.emplace_back(x); out.metadata.set("warnings", Value(std::move(w))); }
}

int cmd_model_info(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage model-info <file.gltf|file.glb|file.fbx|file.obj|model.bin>\n"); return 2; }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(args[0], bytes)) { std::printf("cannot read %s\n", std::string(args[0]).c_str()); return 1; }
    Model m;
    std::string error;
    const bool ok = bytes.size() > 8 && std::memcmp(bytes.data(), "JAGEMDL1", 8) == 0 ? deserialize_model(bytes, m, error) : load_model_source(bytes, args[0], m, error);
    if (!ok) { std::printf("%s\n", error.empty() ? "corrupt model intermediate" : error.c_str()); return 1; }
    std::printf("%s\n", core::json::write(model_summary(m)).c_str());
    for (const MeshData& md : m.meshes) for (const MeshPrimitive& p : md.primitives) std::printf("  mesh %s: %zu vertices %zu triangles material %d%s\n", p.name.c_str(), p.positions.size(), p.indices.size() / 3, p.material, p.joints.empty() ? "" : " skinned");
    for (const MaterialData& md : m.materials) std::printf("  material %s: base %.2f %.2f %.2f metallic %.2f roughness %.2f texture %s%s%s\n", md.name.c_str(), static_cast<double>(md.base_color.x), static_cast<double>(md.base_color.y), static_cast<double>(md.base_color.z), static_cast<double>(md.metallic), static_cast<double>(md.roughness), md.base_color_texture.image.c_str(), md.unlit ? " unlit" : "", md.metallic_map_gray ? " metallic-map-gray" : "");
    for (std::size_t i = 0; i < m.nodes.size(); ++i) std::printf("  node %zu %s parent %d mesh %d skin %d\n", i, m.nodes[i].name.c_str(), m.nodes[i].parent, m.nodes[i].mesh, m.nodes[i].skin);
    for (const ClipData& cd : m.clips) std::printf("  clip %s: %.2f s, %zu channels\n", cd.name.c_str(), static_cast<double>(cd.duration), cd.channels.size());
    return 0;
}

bool ends_with_icase(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    for (std::size_t i = 0; i < suffix.size(); ++i) { const char c = s[s.size() - suffix.size() + i]; if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c) != suffix[i]) return false; }
    return true;
}

int cmd_model_export(std::span<const std::string_view> args) {
    std::string_view in, out;
    ExportOptions options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--out" && i + 1 < args.size()) out = args[++i];
        else if (args[i] == "--no-tangents") options.tangents = false;
        else if (in.empty() && !args[i].starts_with("--")) in = args[i];
        else { in = {}; break; }
    }
    if (in.empty() || out.empty()) { std::printf("usage: jage model-export <file.gltf|file.glb|file.fbx|file.obj|model.bin> --out <file.glb|file.fbx> [--no-tangents]\n"); return 2; }
    const bool glb = ends_with_icase(out, ".glb"), fbx = ends_with_icase(out, ".fbx");
    if (!glb && !fbx) { std::printf("the output must end in .glb or .fbx: %s\n", std::string(out).c_str()); return 2; }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(in, bytes)) { std::printf("cannot read %s\n", std::string(in).c_str()); return 1; }
    Model m;
    std::string error;
    const bool ok = bytes.size() > 8 && std::memcmp(bytes.data(), "JAGEMDL1", 8) == 0 ? deserialize_model(bytes, m, error) : load_model_source(bytes, in, m, error);
    if (!ok) { std::printf("%s\n", error.empty() ? "corrupt model intermediate" : error.c_str()); return 1; }
    const std::vector<std::uint8_t> file = glb ? save_glb(m, options) : save_fbx(m, options);
    if (file.empty()) { std::printf("cannot export %s: the model is inconsistent\n", std::string(in).c_str()); return 1; }
    if (!platform::write_file(out, file)) { std::printf("cannot write %s: %s\n", std::string(out).c_str(), platform::write_failure(out).c_str()); return 1; }
    std::printf("wrote %s: %zu bytes\n%s", std::string(out).c_str(), file.size(), core::json::write(model_summary(m)).c_str());
    return 0;
}

}  // namespace


void register_model_importer() {
    Importer importer{"model", {".gltf", ".glb", ".fbx", ".obj"}, kModelImporterVersion, Kind::Model, &import_model};
    importer.dependencies = &model_settings_files;
    importer.path_in_key = true;
    importer.settings_files = {std::string(kFolderSettings)};
    importer.key_version = &model_key_version;
    register_importer(std::move(importer));
}

}  // namespace jage::assets

JAGE_COMMAND("model-info", "assets", "print the meshes, materials, nodes and clips of a glTF, FBX, OBJ or model intermediate", "<file>", &jage::assets::cmd_model_info, None);
JAGE_COMMAND("model-export", "assets", "write a glTF, FBX, OBJ or model intermediate as a glTF 2.0 binary (.glb) or a binary FBX 7.4 (.fbx)", "<file> --out <file.glb|file.fbx> [--no-tangents]", &jage::assets::cmd_model_export, None,
             {.paths = "out", .flags = "no-tangents", .first = 1});
