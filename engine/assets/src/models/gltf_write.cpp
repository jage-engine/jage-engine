// glTF 2.0 binary writer, own code: the bytes depend only on the model, and load_gltf and Blender's importer read them back.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>

#include "export_common.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"

namespace jage::assets {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(Vec2) == 8 && sizeof(Vec3) == 12 && sizeof(Vec4) == 16 && sizeof(Mat4) == 64);

constexpr int kArrayBuffer = 34962, kElementArrayBuffer = 34963;
constexpr int kUnsignedShort = 5123, kUnsignedInt = 5125, kFloat = 5126;

Value jsz(std::size_t v) { return Value(static_cast<std::int64_t>(v)); }
Value jf(float f) { return Value(detail::short_float(f)); }
Value jfloats(std::initializer_list<float> list) { Array a; for (const float f : list) a.push_back(jf(f)); return Value(std::move(a)); }
void warn(const std::string& message) { core::emit(core::Severity::Warning, "assets", "glb export: " + message); }

struct Bin {
    std::vector<std::uint8_t> bytes;
    Array views, accessors;

    int view(const void* data, std::size_t size, int target) {
        Object o;
        o.emplace_back("buffer", Value(0));
        o.emplace_back("byteOffset", jsz(bytes.size()));
        o.emplace_back("byteLength", jsz(size));
        if (target != 0) o.emplace_back("target", Value(target));
        const auto* p = static_cast<const std::uint8_t*>(data);
        bytes.insert(bytes.end(), p, p + size);
        while (bytes.size() % 4 != 0) bytes.push_back(0);
        views.emplace_back(std::move(o));
        return static_cast<int>(views.size() - 1);
    }
    int accessor(int view_index, int component_type, std::size_t count, const char* type, Value min = {}, Value max = {}) {
        Object o;
        if (view_index >= 0) o.emplace_back("bufferView", Value(view_index));
        o.emplace_back("componentType", Value(component_type));
        o.emplace_back("count", jsz(count));
        o.emplace_back("type", Value(type));
        if (!min.is_null()) { o.emplace_back("max", std::move(max)); o.emplace_back("min", std::move(min)); }
        accessors.emplace_back(std::move(o));
        return static_cast<int>(accessors.size() - 1);
    }
    template <typename V> int attribute(const std::vector<V>& v, const char* type) { return accessor(view(v.data(), v.size() * sizeof(V), kArrayBuffer), kFloat, v.size(), type); }
};

// The clips' channels a file can carry: glTF animates only targets the mesh declares, all of a node's in one channel.
struct ClipPlan {
    std::vector<std::vector<const AnimationChannel*>> channels;               // per clip, without the weights
    std::vector<std::map<int, std::vector<const AnimationChannel*>>> weights;  // per clip and node, one per target, null where none moves it
};

// glTF 2.0 section 3.7.2.2: every primitive uses the same target order.
using Targets = std::vector<const ShapeFrame*>;
Targets mesh_targets(const MeshData& mesh) {
    std::map<std::string, std::size_t> channels;
    std::vector<std::map<float, const ShapeFrame*>> frames;
    for (const MeshPrimitive& p : mesh.primitives) {
        if (detail::triangle_count(p) == 0) continue;
        for (const ShapeFrame& s : p.shapes) {
            auto [it, fresh] = channels.try_emplace(s.name, frames.size());
            if (fresh) frames.emplace_back();
            frames[it->second].try_emplace(s.threshold, &s);
        }
    }
    Targets out;
    for (const auto& channel : frames) for (const auto& frame : channel) out.push_back(frame.second);
    return out;
}

std::size_t frame_end(const Targets& targets, std::size_t first) {
    std::size_t end = first + 1;
    while (end < targets.size() && targets[end]->name == targets[first]->name) ++end;
    return end;
}

// The coefficients on the surrounding frames, or their derivatives on the requested side of a key.
void frame_weights(const Targets& targets, std::size_t first, std::size_t end, float weight, float value, int side, std::vector<float>& out) {
    if (end == first + 1 && targets[first]->threshold == 1) { out.push_back(value); return; }
    std::size_t high = first;
    while (high + 1 < end && (weight > targets[high]->threshold || (weight == targets[high]->threshold && static_cast<float>(side) * value > 0))) ++high;
    const float lower = high == first ? 0 : targets[high - 1]->threshold;
    const float sum = side == 0 ? 1.0f : 0.0f;
    const float t = (value - lower * sum) / (targets[high]->threshold - lower);
    for (std::size_t i = first; i < end; ++i) out.push_back(i == high ? t : i + 1 == high ? sum - t : 0);
}

const char* path_name(AnimationChannel::Path p) {
    switch (p) {
        case AnimationChannel::Path::Rotation: return "rotation";
        case AnimationChannel::Path::Scale: return "scale";
        case AnimationChannel::Path::Weights: return "weights";
        case AnimationChannel::Path::Translation: break;
    }
    return "translation";
}

std::size_t values_per_key(const AnimationChannel& c) {
    const std::size_t per_key = c.times.empty() || c.values.size() % c.times.size() != 0 ? 0 : c.values.size() / c.times.size();
    if (c.interpolation != AnimationChannel::Interpolation::CubicSpline) return per_key;
    return per_key % 3 == 0 ? per_key / 3 : 0;
}

ClipPlan plan_clips(const Model& m, const std::vector<int>& mesh_out, const std::vector<std::vector<const ShapeFrame*>>& targets, std::vector<std::string>* lost) {
    ClipPlan plan;
    plan.channels.resize(m.clips.size());
    plan.weights.resize(m.clips.size());
    const auto finite = [](const std::vector<float>& v) { return std::all_of(v.begin(), v.end(), [](float f) { return std::isfinite(f); }); };
    for (std::size_t i = 0; i < m.clips.size(); ++i) {
        const std::string where = "clip '" + m.clips[i].name + "'";
        std::size_t kept = 0;
        for (const AnimationChannel& c : m.clips[i].channels) {
            const bool weights = c.path == AnimationChannel::Path::Weights, on_node = c.node >= 0 && static_cast<std::size_t>(c.node) < m.nodes.size();
            const int mesh = on_node ? m.nodes[static_cast<std::size_t>(c.node)].mesh : -1;
            const char* why = nullptr;
            const AnimationChannel** slot = nullptr;
            if (!on_node) why = "names no node";
            else if (values_per_key(c) != (weights ? 1u : c.path == AnimationChannel::Path::Rotation ? 4u : 3u)) why = "has a value count that does not fit its keys";
            else if (!finite(c.times) || !finite(c.values)) why = "has a number that is not finite";
            else if (std::adjacent_find(c.times.begin(), c.times.end(), std::greater_equal<>{}) != c.times.end()) why = "has key times that do not rise";
            else if (weights && (mesh < 0 || mesh_out[static_cast<std::size_t>(mesh)] < 0)) why = "weights a node without a mesh";
            else if (weights) {
                const auto& shapes = targets[static_cast<std::size_t>(mesh)];
                const auto it = std::find_if(shapes.begin(), shapes.end(), [&](const ShapeFrame* s) { return s->name == c.shape; });
                if (it == shapes.end()) why = "weights a shape its mesh does not have";
                else {
                    auto& row = plan.weights[i][c.node];
                    row.resize(shapes.size());
                    slot = &row[static_cast<std::size_t>(it - shapes.begin())];
                    if (*slot != nullptr) why = "weights a shape another channel weights";
                }
            }
            if (why != nullptr) { warn(where + ": the " + path_name(c.path) + " channel of " + (on_node ? "node '" + m.nodes[static_cast<std::size_t>(c.node)].name + "'" : "node " + std::to_string(c.node)) + " " + why + ", left out"); continue; }
            if (slot != nullptr) *slot = &c;
            else plan.channels[i].push_back(&c);
            ++kept;
        }
        if (lost != nullptr && (kept == 0 || kept < m.clips[i].channels.size())) lost->push_back(m.clips[i].name);
        if (kept == 0) warn(where + " has no channel to write, left out");
    }
    return plan;
}

// A sparse accessor of a target's deltas; without one it has no view and reads as zeros.
int target_accessor(const ShapeFrame* shape, Vec3 ShapeDelta::*field, std::size_t vertices, bool bounds, Bin& bin) {
    std::vector<std::pair<std::uint32_t, Vec3>> moved;
    if (shape != nullptr) for (const ShapeDelta& d : shape->deltas) {
        const Vec3 v = d.*field;
        if (d.vertex < vertices && (v.x != 0 || v.y != 0 || v.z != 0)) moved.emplace_back(d.vertex, v);
    }
    std::stable_sort(moved.begin(), moved.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    moved.erase(std::unique(moved.begin(), moved.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), moved.end());
    std::vector<std::uint32_t> indices;
    std::vector<Vec3> values;
    Vec3 lo{}, hi{};
    if (moved.size() == vertices && !moved.empty()) lo = hi = moved.front().second;
    for (const auto& [index, v] : moved) {
        indices.push_back(index);
        values.push_back(v);
        lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
        hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
    }
    const int out = bounds ? bin.accessor(-1, kFloat, vertices, "VEC3", jfloats({lo.x, lo.y, lo.z}), jfloats({hi.x, hi.y, hi.z})) : bin.accessor(-1, kFloat, vertices, "VEC3");
    if (moved.empty()) return out;
    const int at = bin.view(indices.data(), indices.size() * sizeof(std::uint32_t), 0), data = bin.view(values.data(), values.size() * sizeof(Vec3), 0);
    Object with = bin.accessors[static_cast<std::size_t>(out)].as_object();
    with.emplace_back("sparse", Value(Object{{"count", jsz(moved.size())},
                                            {"indices", Value(Object{{"bufferView", Value(at)}, {"componentType", Value(kUnsignedInt)}})},
                                            {"values", Value(Object{{"bufferView", Value(data)}})}}));
    bin.accessors[static_cast<std::size_t>(out)] = Value(std::move(with));
    return out;
}

Array targets_json(const MeshPrimitive& p, const std::vector<const ShapeFrame*>& targets, Bin& bin) {
    Array out;
    const auto moves = [&](Vec3 ShapeDelta::*field) {
        return std::any_of(p.shapes.begin(), p.shapes.end(), [&](const ShapeFrame& s) { return std::any_of(s.deltas.begin(), s.deltas.end(), [&](const ShapeDelta& d) { return (d.*field).x != 0 || (d.*field).y != 0 || (d.*field).z != 0; }); });
    };
    const bool normals = moves(&ShapeDelta::normal), tangents = moves(&ShapeDelta::tangent);
    for (const ShapeFrame* target : targets) {
        const ShapeFrame* own = nullptr;
        for (const ShapeFrame& s : p.shapes) if (s.name == target->name && target->threshold == s.threshold) own = &s;
        Object o{{"POSITION", Value(target_accessor(own, &ShapeDelta::position, p.positions.size(), true, bin))}};
        if (normals) o.emplace_back("NORMAL", Value(target_accessor(own, &ShapeDelta::normal, p.positions.size(), false, bin)));
        if (tangents) o.emplace_back("TANGENT", Value(target_accessor(own, &ShapeDelta::tangent, p.positions.size(), false, bin)));
        out.emplace_back(std::move(o));
    }
    return out;
}

// A scalar curve at t with its slopes before and after, as a cubic key.
struct CurveKey { float in = 0, value = 0, out = 0; };

CurveKey curve_key(const AnimationChannel& c, float t) {
    using Mode = AnimationChannel::Interpolation;
    const bool cubic = c.interpolation == Mode::CubicSpline;
    const auto key = [&](std::size_t k) { return cubic ? CurveKey{c.values[k * 3], c.values[k * 3 + 1], c.values[k * 3 + 2]} : CurveKey{0, c.values[k], 0}; };
    const auto slope = [&](std::size_t k) { return c.interpolation == Mode::Linear ? (c.values[k + 1] - c.values[k]) / (c.times[k + 1] - c.times[k]) : 0.0f; };
    const std::size_t after = static_cast<std::size_t>(std::upper_bound(c.times.begin(), c.times.end(), t) - c.times.begin());
    if (after == 0) return {0, key(0).value, 0};
    const std::size_t k = after - 1;
    if (c.times[k] == t) {
        CurveKey at = key(k);
        if (!cubic) { at.in = k > 0 ? slope(k - 1) : 0; at.out = after < c.times.size() ? slope(k) : 0; }
        if (k == 0) at.in = 0;
        if (after == c.times.size()) at.out = 0;
        return at;
    }
    if (after == c.times.size()) return {0, key(k).value, 0};
    const float span = c.times[after] - c.times[k], s = (t - c.times[k]) / span;
    const CurveKey a = key(k), b = key(after);
    if (!cubic) return {slope(k), c.interpolation == Mode::Step ? a.value : a.value + (b.value - a.value) * s, slope(k)};
    const float s2 = s * s, s3 = s2 * s;
    const float value = (2 * s3 - 3 * s2 + 1) * a.value + (s3 - 2 * s2 + s) * span * a.out + (3 * s2 - 2 * s3) * b.value + (s3 - s2) * span * b.in;
    const float rate = (6 * s2 - 6 * s) / span * (a.value - b.value) + (3 * s2 - 4 * s + 1) * a.out + (3 * s2 - 2 * s) * b.in;
    return {rate, value, rate};
}

// The weights of a node's targets as glTF has them: one key list and one interpolation for all.
AnimationChannel joined_weights(int node, const std::vector<const AnimationChannel*>& curves, const std::vector<const ShapeFrame*>& targets) {
    using Mode = AnimationChannel::Interpolation;
    AnimationChannel out;
    out.node = node;
    out.path = AnimationChannel::Path::Weights;
    bool first = true, mixed = false, same_keys = true;
    for (const AnimationChannel* c : curves) {
        if (c == nullptr) continue;
        if (first) { out.interpolation = c->interpolation; out.times = c->times; }
        mixed |= c->interpolation != out.interpolation;
        same_keys &= c->times == out.times;
        first = false;
    }
    if (mixed) {
        out.interpolation = Mode::CubicSpline;
        out.times.clear();
    }
    if (mixed || !same_keys) {
        for (const AnimationChannel* c : curves) {
            if (c == nullptr) continue;
            out.times.insert(out.times.end(), c->times.begin(), c->times.end());
            // a jump inside a curve: a key of the value before it, right ahead
            if (mixed && c->interpolation == Mode::Step) for (std::size_t k = 1; k < c->times.size(); ++k) out.times.push_back(std::nextafter(c->times[k], -INFINITY));
        }
        std::sort(out.times.begin(), out.times.end());
        out.times.erase(std::unique(out.times.begin(), out.times.end()), out.times.end());
    }
    const bool cubic = out.interpolation == Mode::CubicSpline;
    for (std::size_t row = 0; row < out.times.size(); ++row) {
        const auto put = [&](int side) {
            for (std::size_t j = 0; j < curves.size();) {
                const std::size_t end = frame_end(targets, j);
                const AnimationChannel* c = curves[j];
                CurveKey key{0, targets[j]->initial, 0};
                if (c != nullptr) {
                    if (mixed || !same_keys) key = curve_key(*c, out.times[row]);
                    else if (cubic) key = {c->values[row * 3], c->values[row * 3 + 1], c->values[row * 3 + 2]};
                    else key.value = c->values[row];
                }
                frame_weights(targets, j, end, key.value, side == 0 ? key.value : side < 0 ? key.in : key.out, side, out.values);
                j = end;
            }
        };
        if (cubic) put(-1);
        put(0);
        if (cubic) put(1);
    }
    return out;
}

Array animations_json(const Model& m, const ClipPlan& plan, const std::vector<std::vector<const ShapeFrame*>>& targets, Bin& bin) {
    std::map<std::vector<float>, int> key_times;
    Array animations;
    for (std::size_t i = 0; i < m.clips.size(); ++i) {
        std::vector<AnimationChannel> joined;
        for (const auto& [node, curves] : plan.weights[i])
            if (std::any_of(curves.begin(), curves.end(), [](const AnimationChannel* c) { return c != nullptr; })) joined.push_back(joined_weights(node, curves, targets[static_cast<std::size_t>(m.nodes[static_cast<std::size_t>(node)].mesh)]));
        std::vector<const AnimationChannel*> all = plan.channels[i];
        for (const AnimationChannel& c : joined) all.push_back(&c);
        if (all.empty()) continue;
        Array channels, samplers;
        for (const AnimationChannel* c : all) {
            const auto [at, fresh] = key_times.try_emplace(c->times, -1);
            if (fresh) {
                const auto [lo, hi] = std::minmax_element(c->times.begin(), c->times.end());
                at->second = bin.accessor(bin.view(c->times.data(), c->times.size() * sizeof(float), 0), kFloat, c->times.size(), "SCALAR", jfloats({*lo}), jfloats({*hi}));
            }
            const bool weights = c->path == AnimationChannel::Path::Weights, rotation = c->path == AnimationChannel::Path::Rotation;
            const std::size_t width = weights ? 1 : rotation ? 4 : 3;
            const int output = bin.accessor(bin.view(c->values.data(), c->values.size() * sizeof(float), 0), kFloat, c->values.size() / width, weights ? "SCALAR" : rotation ? "VEC4" : "VEC3");
            const char* interpolation = c->interpolation == AnimationChannel::Interpolation::Step ? "STEP" : c->interpolation == AnimationChannel::Interpolation::CubicSpline ? "CUBICSPLINE" : "LINEAR";
            channels.emplace_back(Value(Object{{"sampler", jsz(samplers.size())}, {"target", Value(Object{{"node", Value(c->node)}, {"path", Value(path_name(c->path))}})}}));
            samplers.emplace_back(Value(Object{{"input", Value(at->second)}, {"interpolation", Value(interpolation)}, {"output", Value(output)}}));
        }
        Object o;
        if (!m.clips[i].name.empty()) o.emplace_back("name", Value(m.clips[i].name));
        o.emplace_back("channels", Value(std::move(channels)));
        o.emplace_back("samplers", Value(std::move(samplers)));
        animations.emplace_back(Value(std::move(o)));
    }
    return animations;
}

std::string encode_uri(std::string path) {
    std::string out;
    for (char& c : path) if (c == '\\') c = '/';
    for (const char c : path) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '-' || u == '_' || u == '.' || u == '~' || u == '/') { out += c; continue; }
        static constexpr char kHex[] = "0123456789ABCDEF";
        out += '%';
        out += kHex[u >> 4];
        out += kHex[u & 15];
    }
    return out;
}

bool is_relative(const std::string& path) {
    if (path.empty() || path[0] == '/' || path[0] == '\\') return false;
    if (path.size() > 1 && path[1] == ':') return false;
    return path.find("://") == std::string::npos;
}

const char* mime_of(const std::vector<std::uint8_t>& b) {
    static constexpr std::uint8_t kPng[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (b.size() >= sizeof kPng && std::memcmp(b.data(), kPng, sizeof kPng) == 0) return "image/png";
    if (b.size() >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return "image/jpeg";
    return nullptr;
}

struct Textures {
    const Model& model;
    Bin& bin;
    Array textures, images;
    std::map<std::string, int> texture_of;  // image name to texture index, -1 when the image cannot be written
    std::map<std::string, std::size_t> embedded_slot;
    bool transform_used = false;

    Textures(const Model& m, Bin& b) : model(m), bin(b) {
        std::size_t ordinal = 0;
        for (const std::string& name : m.images) if (name.compare(0, 9, "embedded:") == 0) embedded_slot[name] = ordinal++;
    }
    int texture(const std::string& image, const std::string& owner) {
        const auto found = texture_of.find(image);
        if (found != texture_of.end()) return found->second;
        int index = -1;
        Object img;
        if (image.compare(0, 9, "embedded:") == 0) {
            const auto slot = embedded_slot.find(image);
            const std::vector<std::uint8_t>* bytes = slot != embedded_slot.end() && slot->second < model.embedded_images.size() ? &model.embedded_images[slot->second] : nullptr;
            const char* mime = bytes != nullptr ? mime_of(*bytes) : nullptr;
            if (mime == nullptr) warn("material '" + owner + "': image '" + image + "' is not an embedded PNG or JPEG, texture left out");
            else {
                img.emplace_back("bufferView", Value(bin.view(bytes->data(), bytes->size(), 0)));
                img.emplace_back("mimeType", Value(mime));
            }
        } else if (!is_relative(image)) {
            warn("material '" + owner + "': image '" + image + "' is not a relative path, texture left out");
        } else {
            img.emplace_back("uri", Value(encode_uri(image)));
        }
        if (!img.empty()) {
            images.emplace_back(std::move(img));
            Object t;
            t.emplace_back("source", jsz(images.size() - 1));
            textures.emplace_back(std::move(t));
            index = static_cast<int>(textures.size() - 1);
        }
        texture_of[image] = index;
        return index;
    }
    // the textureInfo of a reference; false when it names no image or one that cannot be written
    bool info(const TextureRef& t, const std::string& owner, Object& out) {
        if (t.image.empty()) return false;
        const int index = texture(t.image, owner);
        if (index < 0) return false;
        out.emplace_back("index", Value(index));
        if (t.texcoord != 0) out.emplace_back("texCoord", Value(t.texcoord));
        if (t.uv_offset.x != 0 || t.uv_offset.y != 0 || t.uv_rotation != 0 || t.uv_scale.x != 1 || t.uv_scale.y != 1) {
            Object tt;
            tt.emplace_back("offset", jfloats({t.uv_offset.x, t.uv_offset.y}));
            tt.emplace_back("rotation", jf(t.uv_rotation));
            tt.emplace_back("scale", jfloats({t.uv_scale.x, t.uv_scale.y}));
            Object ext;
            ext.emplace_back("KHR_texture_transform", Value(std::move(tt)));
            out.emplace_back("extensions", Value(std::move(ext)));
            transform_used = true;
        }
        return true;
    }
};

Value material_json(const MaterialData& md, Textures& tex, bool& strength_used, bool& unlit_used) {
    Object o;
    if (!md.name.empty()) o.emplace_back("name", Value(md.name));
    Object pbr;
    pbr.emplace_back("baseColorFactor", jfloats({md.base_color.x, md.base_color.y, md.base_color.z, md.base_color.w}));
    pbr.emplace_back("metallicFactor", jf(md.metallic));
    pbr.emplace_back("roughnessFactor", jf(md.roughness));
    Object info;
    if (tex.info(md.base_color_texture, md.name, info)) { pbr.emplace_back("baseColorTexture", Value(std::move(info))); info = {}; }
    if (tex.info(md.metallic_roughness_texture, md.name, info)) { pbr.emplace_back("metallicRoughnessTexture", Value(std::move(info))); info = {}; }
    o.emplace_back("pbrMetallicRoughness", Value(std::move(pbr)));
    if (tex.info(md.normal_texture, md.name, info)) { if (md.normal_scale != 1) info.emplace_back("scale", jf(md.normal_scale)); o.emplace_back("normalTexture", Value(std::move(info))); info = {}; }
    if (tex.info(md.occlusion_texture, md.name, info)) { if (md.occlusion_strength != 1) info.emplace_back("strength", jf(md.occlusion_strength)); o.emplace_back("occlusionTexture", Value(std::move(info))); info = {}; }
    if (tex.info(md.emissive_texture, md.name, info)) { o.emplace_back("emissiveTexture", Value(std::move(info))); info = {}; }
    const float strength = std::max({md.emissive.x, md.emissive.y, md.emissive.z, 1.0f});
    if (md.emissive.x != 0 || md.emissive.y != 0 || md.emissive.z != 0) o.emplace_back("emissiveFactor", jfloats({md.emissive.x / strength, md.emissive.y / strength, md.emissive.z / strength}));
    if (md.alpha == MaterialData::Alpha::Mask) { o.emplace_back("alphaMode", Value("MASK")); o.emplace_back("alphaCutoff", jf(md.alpha_cutoff)); }
    else if (md.alpha == MaterialData::Alpha::Blend) o.emplace_back("alphaMode", Value("BLEND"));
    if (md.double_sided) o.emplace_back("doubleSided", Value(true));
    Object ext;
    if (strength > 1.0f) {
        Object es;
        es.emplace_back("emissiveStrength", jf(strength));
        ext.emplace_back("KHR_materials_emissive_strength", Value(std::move(es)));
        strength_used = true;
    }
    if (md.unlit) { ext.emplace_back("KHR_materials_unlit", Value(Object{})); unlit_used = true; }
    if (!ext.empty()) o.emplace_back("extensions", Value(std::move(ext)));
    return Value(std::move(o));
}

// false when the primitive has no triangle to write
bool primitive_json(const MeshPrimitive& p, const ExportOptions& opt, Bin& bin, Object& out) {
    if (detail::triangle_count(p) == 0) return false;
    const std::size_t n = p.positions.size();
    Vec3 lo = p.positions[0], hi = p.positions[0];
    for (const Vec3& v : p.positions) { lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)}; hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)}; }
    Object attrs;
    const int position = bin.accessor(bin.view(p.positions.data(), n * sizeof(Vec3), kArrayBuffer), kFloat, n, "VEC3", jfloats({lo.x, lo.y, lo.z}), jfloats({hi.x, hi.y, hi.z}));
    attrs.emplace_back("POSITION", Value(position));
    if (detail::has_per_vertex(p.normals.size(), n)) attrs.emplace_back("NORMAL", Value(bin.attribute(p.normals, "VEC3")));
    if (opt.tangents && detail::has_per_vertex(p.tangents.size(), n)) attrs.emplace_back("TANGENT", Value(bin.attribute(p.tangents, "VEC4")));
    if (detail::has_per_vertex(p.uv0.size(), n)) attrs.emplace_back("TEXCOORD_0", Value(bin.attribute(p.uv0, "VEC2")));
    if (detail::has_per_vertex(p.uv1.size(), n)) attrs.emplace_back("TEXCOORD_1", Value(bin.attribute(p.uv1, "VEC2")));
    if (detail::has_per_vertex(p.uv2.size(), n)) attrs.emplace_back("TEXCOORD_2", Value(bin.attribute(p.uv2, "VEC2")));
    if (detail::has_per_vertex(p.uv3.size(), n)) attrs.emplace_back("TEXCOORD_3", Value(bin.attribute(p.uv3, "VEC2")));
    if (detail::has_per_vertex(p.colors.size(), n)) attrs.emplace_back("COLOR_0", Value(bin.attribute(p.colors, "VEC4")));
    const auto influences = [&](const std::vector<std::uint16_t>& joints, const std::vector<float>& weights, const char* j, const char* w) {
        if (joints.size() != n * 4 || weights.size() != n * 4) return;
        attrs.emplace_back(j, Value(bin.accessor(bin.view(joints.data(), joints.size() * sizeof(std::uint16_t), kArrayBuffer), kUnsignedShort, n, "VEC4")));
        attrs.emplace_back(w, Value(bin.accessor(bin.view(weights.data(), weights.size() * sizeof(float), kArrayBuffer), kFloat, n, "VEC4")));
    };
    influences(p.joints, p.weights, "JOINTS_0", "WEIGHTS_0");
    if (p.joints.size() == n * 4) influences(p.joints1, p.weights1, "JOINTS_1", "WEIGHTS_1");
    const std::uint32_t top = *std::max_element(p.indices.begin(), p.indices.end());
    int indices;
    if (top < 65535) {
        std::vector<std::uint16_t> narrow(p.indices.begin(), p.indices.end());
        indices = bin.accessor(bin.view(narrow.data(), narrow.size() * sizeof(std::uint16_t), kElementArrayBuffer), kUnsignedShort, narrow.size(), "SCALAR");
    } else {
        indices = bin.accessor(bin.view(p.indices.data(), p.indices.size() * sizeof(std::uint32_t), kElementArrayBuffer), kUnsignedInt, p.indices.size(), "SCALAR");
    }
    out.emplace_back("attributes", Value(std::move(attrs)));
    out.emplace_back("indices", Value(indices));
    if (p.material >= 0) out.emplace_back("material", Value(p.material));
    return true;
}

Value node_json(const NodeData& nd, int mesh, const std::vector<int>& children, int skin = -1) {
    Object o;
    if (!nd.name.empty()) o.emplace_back("name", Value(nd.name));
    if (mesh >= 0) o.emplace_back("mesh", Value(mesh));
    if (mesh >= 0 && skin >= 0) o.emplace_back("skin", Value(skin));
    if (!children.empty()) { Array c; for (const int i : children) c.emplace_back(Value(i)); o.emplace_back("children", Value(std::move(c))); }
    if (nd.translation.x != 0 || nd.translation.y != 0 || nd.translation.z != 0) o.emplace_back("translation", jfloats({nd.translation.x, nd.translation.y, nd.translation.z}));
    Vec4 q = nd.rotation;
    const float len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (len2 < 1e-12f) q = Vec4{0, 0, 0, 1};
    else if (std::fabs(len2 - 1.0f) > 1e-6f) { const float inv = 1.0f / std::sqrt(len2); q = Vec4{q.x * inv, q.y * inv, q.z * inv, q.w * inv}; }
    if (q.x != 0 || q.y != 0 || q.z != 0 || q.w != 1) o.emplace_back("rotation", jfloats({q.x, q.y, q.z, q.w}));
    if (nd.scale.x != 1 || nd.scale.y != 1 || nd.scale.z != 1) o.emplace_back("scale", jfloats({nd.scale.x, nd.scale.y, nd.scale.z}));
    return Value(std::move(o));
}

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }

}  // namespace

std::vector<std::uint8_t> save_glb(const Model& m, const ExportOptions& opt) {
    detail::ExportPlan plan;
    std::string error;
    if (!detail::plan_export(m, plan, error)) { core::emit(core::Severity::Error, "assets", "glb export: " + error); return {}; }
    Bin bin;
    Textures tex(m, bin);
    bool strength_used = false, unlit_used = false;
    Array materials;
    for (const MaterialData& md : m.materials) materials.push_back(material_json(md, tex, strength_used, unlit_used));
    Array meshes;
    std::vector<int> mesh_out(m.meshes.size(), -1);
    for (std::size_t i = 0, next = 0; i < m.meshes.size(); ++i)
        if (std::any_of(m.meshes[i].primitives.begin(), m.meshes[i].primitives.end(), [](const MeshPrimitive& p) { return detail::triangle_count(p) != 0; })) mesh_out[i] = static_cast<int>(next++);
    std::vector<std::vector<const ShapeFrame*>> targets;
    for (const MeshData& mesh : m.meshes) targets.push_back(mesh_targets(mesh));
    const ClipPlan clips = plan_clips(m, mesh_out, targets, opt.lost_clips);
    for (std::size_t i = 0; i < m.meshes.size(); ++i) {
        Array prims;
        for (const MeshPrimitive& p : m.meshes[i].primitives) {
            Object po;
            if (!primitive_json(p, opt, bin, po)) continue;
            if (!targets[i].empty()) po.emplace_back("targets", Value(targets_json(p, targets[i], bin)));
            prims.emplace_back(Value(std::move(po)));
        }
        if (prims.empty()) continue;
        Object mo;
        if (!m.meshes[i].name.empty()) mo.emplace_back("name", Value(m.meshes[i].name));
        mo.emplace_back("primitives", Value(std::move(prims)));
        if (!targets[i].empty()) {
            const auto& frames = targets[i];
            Array names, weights, layout;
            std::vector<float> initial;
            const bool grouped = std::any_of(frames.begin(), frames.end(), [](const auto* f) { return f->threshold != 1; });
            for (std::size_t j = 0; j < frames.size();) {
                const auto end = frame_end(frames, j);
                frame_weights(frames, j, end, frames[j]->initial, frames[j]->initial, 0, initial);
                for (std::size_t k = j; k < end; ++k) {
                    const auto& frame = *frames[k];
                    names.emplace_back(end == j + 1 ? frame.name : frame.name + "_" + std::to_string(k - j + 1));
                    if (grouped) layout.emplace_back(Object{{"channel", Value(frame.name)}, {"threshold", jf(frame.threshold)}});
                }
                j = end;
            }
            if (std::any_of(initial.begin(), initial.end(), [](float w) { return w != 0; })) {
                for (const float w : initial) weights.push_back(jf(w));
                mo.emplace_back("weights", Value(std::move(weights)));
            }
            Object extras{{"targetNames", Value(std::move(names))}};
            if (grouped) extras.emplace_back("jageShapeFrames", Value(std::move(layout)));
            mo.emplace_back("extras", Value(std::move(extras)));
        }
        meshes.emplace_back(Value(std::move(mo)));
    }
    Array nodes, scene_nodes, skins;
    std::vector<int> skin_out(m.skins.size(), -1);
    for (std::size_t i = 0; i < m.skins.size() && !m.nodes.empty(); ++i) {
        const SkinData& sd = m.skins[i];
        const bool joints_valid = !sd.joints.empty() && std::all_of(sd.joints.begin(), sd.joints.end(), [&](int j) { return j >= 0 && static_cast<std::size_t>(j) < m.nodes.size(); });
        if (!joints_valid || sd.inverse_bind.size() != sd.joints.size()) { warn("skin " + std::to_string(i) + " '" + sd.name + "' names a node that does not exist or lacks inverse binds, left out"); continue; }
        Object so;
        if (!sd.name.empty()) so.emplace_back("name", Value(sd.name));
        so.emplace_back("inverseBindMatrices", Value(bin.accessor(bin.view(sd.inverse_bind.data(), sd.inverse_bind.size() * sizeof(Mat4), 0), kFloat, sd.inverse_bind.size(), "MAT4")));
        if (sd.skeleton_root >= 0 && static_cast<std::size_t>(sd.skeleton_root) < m.nodes.size()) so.emplace_back("skeleton", Value(sd.skeleton_root));
        Array joints;
        for (const int j : sd.joints) joints.emplace_back(Value(j));
        so.emplace_back("joints", Value(std::move(joints)));
        skin_out[i] = static_cast<int>(skins.size());
        skins.emplace_back(Value(std::move(so)));
    }
    if (!m.nodes.empty()) {
        for (std::size_t i = 0; i < m.nodes.size(); ++i) {
            const NodeData& nd = m.nodes[i];
            const int skin = nd.skin >= 0 && static_cast<std::size_t>(nd.skin) < skin_out.size() ? skin_out[static_cast<std::size_t>(nd.skin)] : -1;
            nodes.push_back(node_json(nd, nd.mesh >= 0 ? mesh_out[static_cast<std::size_t>(nd.mesh)] : -1, plan.children[i], skin));
        }
        for (const int r : plan.roots) scene_nodes.emplace_back(Value(r));
    } else {
        for (std::size_t i = 0; i < m.meshes.size(); ++i) {
            if (mesh_out[i] < 0) continue;
            NodeData nd;
            nd.name = m.meshes[i].name;
            scene_nodes.emplace_back(Value(static_cast<int>(nodes.size())));
            nodes.push_back(node_json(nd, mesh_out[i], {}));
        }
    }
    Object root;
    Object asset;
    asset.emplace_back("generator", Value(std::string(opt.generator)));
    asset.emplace_back("version", Value("2.0"));
    root.emplace_back("asset", Value(std::move(asset)));
    Array used;
    if (strength_used) used.emplace_back(Value("KHR_materials_emissive_strength"));
    if (unlit_used) used.emplace_back(Value("KHR_materials_unlit"));
    if (tex.transform_used) used.emplace_back(Value("KHR_texture_transform"));
    if (!used.empty()) root.emplace_back("extensionsUsed", Value(std::move(used)));
    Object scene;
    if (!scene_nodes.empty()) scene.emplace_back("nodes", Value(std::move(scene_nodes)));
    Array scenes;
    scenes.emplace_back(Value(std::move(scene)));
    root.emplace_back("scene", Value(0));
    root.emplace_back("scenes", Value(std::move(scenes)));
    if (!nodes.empty()) root.emplace_back("nodes", Value(std::move(nodes)));
    if (!meshes.empty()) root.emplace_back("meshes", Value(std::move(meshes)));
    if (!skins.empty()) root.emplace_back("skins", Value(std::move(skins)));
    if (Array animations = animations_json(m, clips, targets, bin); !animations.empty()) root.emplace_back("animations", Value(std::move(animations)));
    if (!materials.empty()) root.emplace_back("materials", Value(std::move(materials)));
    if (!tex.textures.empty()) root.emplace_back("textures", Value(std::move(tex.textures)));
    if (!tex.images.empty()) root.emplace_back("images", Value(std::move(tex.images)));
    if (!bin.accessors.empty()) root.emplace_back("accessors", Value(std::move(bin.accessors)));
    if (!bin.views.empty()) root.emplace_back("bufferViews", Value(std::move(bin.views)));
    if (!bin.bytes.empty()) {
        Object buffer;
        buffer.emplace_back("byteLength", jsz(bin.bytes.size()));
        Array buffers;
        buffers.emplace_back(Value(std::move(buffer)));
        root.emplace_back("buffers", Value(std::move(buffers)));
    }
    std::string json = core::json::write_line(Value(std::move(root)));
    json.pop_back();
    while (json.size() % 4 != 0) json.push_back(' ');
    const std::size_t total = 12 + 8 + json.size() + (bin.bytes.empty() ? 0 : 8 + bin.bytes.size());
    if (total > 0xFFFFFFFFu) { core::emit(core::Severity::Error, "assets", "glb export: the model does not fit a 4 GiB GLB"); return {}; }
    std::vector<std::uint8_t> out;
    out.reserve(total);
    put32(out, 0x46546C67u);
    put32(out, 2);
    put32(out, static_cast<std::uint32_t>(total));
    put32(out, static_cast<std::uint32_t>(json.size()));
    put32(out, 0x4E4F534Au);
    out.insert(out.end(), json.begin(), json.end());
    if (!bin.bytes.empty()) {
        put32(out, static_cast<std::uint32_t>(bin.bytes.size()));
        put32(out, 0x004E4942u);
        out.insert(out.end(), bin.bytes.begin(), bin.bytes.end());
    }
    return out;
}

}  // namespace jage::assets
