// glTF 2.0 loader, own code: .gltf (external and data-URI buffers), GLB, sparse accessors, skins and animations, the extensions in kSupportedExtensions.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <utility>

#include "meshopt.hpp"
#include "shape_names.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using core::json::Value;

// Extensions the loader implements; a file that lists any other one in extensionsRequired is refused by name.
constexpr std::string_view kSupportedExtensions[] = {"KHR_materials_emissive_strength", "KHR_materials_unlit", "KHR_mesh_quantization", "KHR_texture_transform", "EXT_meshopt_compression"};

// A joint index from an accessor's float: a value outside 0 to 65535 or NaN (a signed or float JOINTS accessor) selects joint 0.
std::uint16_t joint_index(float v) { return v >= 0.0f && v <= 65535.0f ? static_cast<std::uint16_t>(v) : std::uint16_t{0}; }

// A relative URI as a file path: %XX decoded (RFC 3986), a malformed escape kept as written.
std::string decode_uri(std::string_view uri) {
    const auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    std::string out;
    for (std::size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size() && hex(uri[i + 1]) >= 0 && hex(uri[i + 2]) >= 0) { out += static_cast<char>(hex(uri[i + 1]) * 16 + hex(uri[i + 2])); i += 2; continue; }
        out += uri[i];
    }
    return out;
}

bool base64_decode(std::string_view in, std::vector<std::uint8_t>& out) {
    auto val = [](char c) -> int { if (c >= 'A' && c <= 'Z') return c - 'A'; if (c >= 'a' && c <= 'z') return c - 'a' + 26; if (c >= '0' && c <= '9') return c - '0' + 52; if (c == '+') return 62; if (c == '/') return 63; return -1; };
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : in) {
        if (c == '=') break;
        const int v = val(c);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xFF)); }
    }
    return true;
}

// a buffer uri stays inside the model's folder: relative, no drive or scheme, no ".." above its start
// a buffer file below the model's folder as fold_relative folds it; `\\` and `:` are name bytes on POSIX
bool stays_inside(std::string_view path, std::string& folded) {
    std::string error;
    return platform::fold_relative(path, folded, error);
}

// a view-less accessor is zeros plus its sparse values, so the file does not pay for its count; the loader does
constexpr std::size_t kMaxElementsWithoutView = std::size_t{1} << 24;

struct Accessor {
    const std::uint8_t* data = nullptr;
    int index = -1;
    std::size_t count = 0, stride = 0;
    int component_type = 0, components = 1;
    bool normalized = false;
    // sparse override: (element, position in sparse_values), sorted by element, the last of equal elements wins
    std::vector<std::pair<std::uint32_t, std::uint32_t>> sparse;
    std::vector<std::uint8_t> sparse_values;
    std::size_t sparse_stride = 0;
};

struct Loader {
    Value doc;
    std::vector<std::vector<std::uint8_t>> buffers;
    std::map<int, std::vector<std::uint8_t>> decoded;  // bufferViews with EXT_meshopt_compression, decoded on first use
    std::string base_dir;
    std::string error;
    std::vector<std::string> external_files;  // buffers read from beside the .gltf
    std::vector<Model::ExternalFileHash> external_file_hashes;
    std::size_t max_elements = kMaxGltfElements, elements_left = kMaxGltfElements;

    const Value* arr(const Value& v, const char* key) { const Value* a = v.find(key); return a != nullptr && !a->is_null() ? a : nullptr; }
    // an integer outside int is -1, which no index or enum of glTF takes
    static int ival(const Value* v, int def = 0) { if (v == nullptr) return def; const std::int64_t i = v->as_int(); return i >= INT32_MIN && i <= INT32_MAX ? static_cast<int>(i) : -1; }
    bool charge(std::size_t count) {
        if (count > elements_left) { error = "gltf: more than " + std::to_string(max_elements) + " accessor elements in one file"; return false; }
        elements_left -= count;
        return true;
    }
    std::vector<std::string> issues;  // what the loader repaired or left out, in file order
    std::vector<int> nonfinite_accessors;
    void issue(const std::string& what) { issues.push_back(what); core::emit(core::Severity::Warning, "assets", "gltf: " + what); }
    // `n` numbers of the array `v`; a value no finite float holds is an issue naming `what`, and the caller keeps its default.
    bool floats(const Value* v, std::size_t n, float* out, const std::string& what) {
        if (v == nullptr || v->as_array().size() != n) return false;
        for (std::size_t i = 0; i < n; ++i) {
            const Value& e = v->as_array()[i];
            if (!e.is_number() || !(std::fabs(e.as_double()) <= static_cast<double>(std::numeric_limits<float>::max()))) { issue(what + " holds a value that is no finite float; the default stays"); return false; }
            out[i] = static_cast<float>(e.as_double());
        }
        return true;
    }
    float fval(const Value* v, float def, const std::string& what) {
        if (v == nullptr) return def;
        if (!v->is_number() || !(std::fabs(v->as_double()) <= static_cast<double>(std::numeric_limits<float>::max()))) { issue(what + " is no finite float; the default stays"); return def; }
        return static_cast<float>(v->as_double());
    }
    Vec2 vec2_of(const Value* v, Vec2 def, const std::string& what) { float f[2]; return floats(v, 2, f, what) ? Vec2{f[0], f[1]} : def; }
    // a non-negative integer member: absent gives `def`, a negative or non-numeric value fails
    static bool size_member(const Value& obj, const char* key, std::size_t& out, std::size_t def = 0) {
        const Value* v = obj.find(key);
        if (v == nullptr) { out = def; return true; }
        if (!v->is_number() || v->as_int() < 0) return false;
        out = static_cast<std::size_t>(v->as_int());
        return true;
    }
    bool lists(const char* key, std::string_view name) {
        const Value* l = arr(doc, key);
        if (l != nullptr) for (const Value& e : l->as_array()) if (e.as_string() == name) return true;
        return false;
    }

    // every name in extensionsRequired the loader does not implement, in one error
    bool check_required() {
        std::vector<std::string> missing;
        if (const Value* req = arr(doc, "extensionsRequired")) {
            for (const Value& e : req->as_array()) {
                const std::string& name = e.as_string();
                if (std::find(std::begin(kSupportedExtensions), std::end(kSupportedExtensions), std::string_view(name)) != std::end(kSupportedExtensions)) continue;
                if (std::find(missing.begin(), missing.end(), name) == missing.end()) missing.push_back(name);
            }
        }
        if (missing.empty()) return true;
        error = "gltf: required extensions not supported: ";
        for (std::size_t i = 0; i < missing.size(); ++i) error += (i == 0 ? "" : ", ") + missing[i];
        return false;
    }

    enum class BufferFrom { Nothing, Glb, Data, File, Error };
    // where buffer `i` is read from; `file` beside the .gltf for File
    BufferFrom buffer_from(const Value& b, std::size_t i, bool has_glb_bin, bool meshopt_used, std::string& file) {
        const Value* uri = b.find("uri");
        const bool glb_buffer = uri == nullptr && i == 0 && has_glb_bin;
        const Value* ext = b.find("extensions");
        const Value* mo = ext != nullptr ? ext->find("EXT_meshopt_compression") : nullptr;
        const Value* fallback = mo != nullptr ? mo->find("fallback") : nullptr;
        // a fallback buffer holds the uncompressed twin of the compressed views, which this loader never reads
        if (!glb_buffer && ((fallback != nullptr && fallback->as_bool()) || (uri == nullptr && meshopt_used))) return BufferFrom::Nothing;
        if (uri == nullptr) { if (glb_buffer) return BufferFrom::Glb; error = "gltf: buffer without uri outside a GLB"; return BufferFrom::Error; }
        if (uri->as_string().compare(0, 5, "data:") == 0) return BufferFrom::Data;
        if (!stays_inside(decode_uri(uri->as_string()), file)) { error = "gltf: buffer uri leaves the model's folder: " + uri->as_string(); return BufferFrom::Error; }
        return BufferFrom::File;
    }
    bool meshopt_used() { return lists("extensionsUsed", "EXT_meshopt_compression") || lists("extensionsRequired", "EXT_meshopt_compression"); }

    bool load_buffers(std::span<const std::uint8_t> glb_bin) {
        const Value* bs = arr(doc, "buffers");
        if (bs == nullptr) return true;
        const bool meshopt = meshopt_used();
        const platform::ResolvedRoot folder(base_dir);
        for (std::size_t i = 0; i < bs->as_array().size(); ++i) {
            const Value& b = bs->as_array()[i];
            std::vector<std::uint8_t> bytes;
            std::string file;
            switch (buffer_from(b, i, !glb_bin.empty(), meshopt, file)) {
                case BufferFrom::Error: return false;
                case BufferFrom::Nothing: break;
                case BufferFrom::Glb: bytes.assign(glb_bin.begin(), glb_bin.end()); break;
                case BufferFrom::Data: {
                    const std::string& uri = b.find("uri")->as_string();
                    const std::size_t comma = uri.find(',');
                    if (comma == std::string::npos || !base64_decode(std::string_view(uri).substr(comma + 1), bytes)) { error = "gltf: bad data uri"; return false; }
                    break;
                }
                case BufferFrom::File: {
                    std::string full = file, why;
                    if (!base_dir.empty() && !folder.inside(file, full, why)) { error = "gltf: buffer " + why; return false; }
                    if (!platform::read_file(full, bytes)) { error = "gltf: cannot read buffer " + file; return false; }
                    external_files.push_back(file);
                    external_file_hashes.push_back(Model::ExternalFileHash{file, true, core::sha256(bytes)});
                    break;
                }
            }
            buffers.push_back(std::move(bytes));
        }
        return true;
    }
    // the files load_buffers reads, without reading them
    bool buffer_files(bool has_glb_bin, std::vector<std::string>& files) {
        const Value* bs = arr(doc, "buffers");
        if (bs == nullptr) return true;
        const bool meshopt = meshopt_used();
        for (std::size_t i = 0; i < bs->as_array().size(); ++i) {
            std::string file;
            const BufferFrom from = buffer_from(bs->as_array()[i], i, has_glb_bin, meshopt, file);
            if (from == BufferFrom::Error) return false;
            if (from == BufferFrom::File) files.push_back(std::move(file));
        }
        return true;
    }

    static int component_size(int ct) { switch (ct) { case 5120: case 5121: return 1; case 5122: case 5123: return 2; case 5125: case 5126: return 4; } return 0; }
    static int type_components(const std::string& t) { if (t == "SCALAR") return 1; if (t == "VEC2") return 2; if (t == "VEC3") return 3; if (t == "VEC4") return 4; if (t == "MAT2") return 4; if (t == "MAT3") return 9; if (t == "MAT4") return 16; return 0; }

    // the decoded bytes of an EXT_meshopt_compression bufferView replace the view's own data
    bool meshopt_view(int index, const Value& ext, const std::uint8_t*& data, std::size_t& length, std::size_t parent_stride) {
        auto it = decoded.find(index);
        if (it == decoded.end()) {
            const std::string where = "gltf: bufferView " + std::to_string(index) + ": ";
            for (const char* key : {"buffer", "byteLength", "byteStride", "count", "mode"}) if (ext.find(key) == nullptr) { error = where + "EXT_meshopt_compression without " + key; return false; }
            std::size_t buffer, off, len, stride, count;
            if (!size_member(ext, "buffer", buffer) || !size_member(ext, "byteOffset", off) || !size_member(ext, "byteLength", len) || !size_member(ext, "byteStride", stride) || !size_member(ext, "count", count)) { error = where + "EXT_meshopt_compression with a negative or non-numeric size"; return false; }
            if (buffer >= buffers.size()) { error = where + "EXT_meshopt_compression names a missing buffer"; return false; }
            const std::vector<std::uint8_t>& src = buffers[buffer];
            if (off > src.size() || len > src.size() - off) { error = where + "EXT_meshopt_compression stream out of range"; return false; }
            if (parent_stride != 0 && parent_stride != stride) { error = where + "byteStride differs from its EXT_meshopt_compression byteStride"; return false; }
            const std::string& mode_name = ext.find("mode")->as_string();
            meshopt::Mode mode = meshopt::Mode::Attributes;
            if (mode_name == "TRIANGLES") mode = meshopt::Mode::Triangles;
            else if (mode_name == "INDICES") mode = meshopt::Mode::Indices;
            else if (mode_name != "ATTRIBUTES") { error = where + "EXT_meshopt_compression mode '" + mode_name + "' is not ATTRIBUTES, TRIANGLES or INDICES"; return false; }
            const Value* fv = ext.find("filter");
            const std::string filter_name = fv != nullptr ? fv->as_string() : "NONE";
            meshopt::Filter filter = meshopt::Filter::None;
            if (filter_name == "OCTAHEDRAL") filter = meshopt::Filter::Octahedral;
            else if (filter_name == "QUATERNION") filter = meshopt::Filter::Quaternion;
            else if (filter_name == "EXPONENTIAL") filter = meshopt::Filter::Exponential;
            else if (filter_name != "NONE") { error = where + "EXT_meshopt_compression filter '" + filter_name + "' is not NONE, OCTAHEDRAL, QUATERNION or EXPONENTIAL"; return false; }
            std::vector<std::uint8_t> out;
            std::string why;
            if (!meshopt::decode(std::span<const std::uint8_t>(src.data() + off, len), mode, filter, count, stride, out, why)) { error = where + why; return false; }
            it = decoded.emplace(index, std::move(out)).first;
        }
        data = it->second.data();
        length = it->second.size();
        return true;
    }

    bool view(int index, const std::uint8_t*& data, std::size_t& length, std::size_t& stride) {
        const Value* vs = arr(doc, "bufferViews");
        if (vs == nullptr || index < 0 || static_cast<std::size_t>(index) >= vs->as_array().size()) { error = "gltf: bad bufferView"; return false; }
        const Value& v = vs->as_array()[static_cast<std::size_t>(index)];
        std::size_t off, len;
        if (!size_member(v, "byteOffset", off) || !size_member(v, "byteLength", len) || !size_member(v, "byteStride", stride)) { error = "gltf: bufferView with a negative or non-numeric size"; return false; }
        if (const Value* ext = v.find("extensions")) if (const Value* mo = ext->find("EXT_meshopt_compression")) return meshopt_view(index, *mo, data, length, stride);
        const int bi = ival(v.find("buffer"), -1);
        if (bi < 0 || static_cast<std::size_t>(bi) >= buffers.size()) { error = "gltf: bufferView names a missing buffer"; return false; }
        const std::vector<std::uint8_t>& buf = buffers[static_cast<std::size_t>(bi)];
        if (off > buf.size() || len > buf.size() - off) { error = "gltf: bufferView out of range"; return false; }
        length = len;
        data = buf.data() + off;
        return true;
    }

    bool accessor(int index, Accessor& a) {
        const Value* as = arr(doc, "accessors");
        if (as == nullptr || index < 0 || static_cast<std::size_t>(index) >= as->as_array().size()) { error = "gltf: bad accessor"; return false; }
        const Value& v = as->as_array()[static_cast<std::size_t>(index)];
        a = Accessor{};
        a.index = index;
        std::size_t offset;
        if (!size_member(v, "count", a.count) || !size_member(v, "byteOffset", offset)) { error = "gltf: accessor with a negative or non-numeric size"; return false; }
        a.component_type = ival(v.find("componentType"));
        a.components = type_components(v.find("type") != nullptr ? v.find("type")->as_string() : "");
        a.normalized = v.find("normalized") != nullptr && v.find("normalized")->as_bool();
        const int cs = component_size(a.component_type);
        if (cs == 0 || a.components == 0) { error = "gltf: bad accessor type"; return false; }
        const std::size_t element = static_cast<std::size_t>(cs * a.components);
        if (const Value* bv = v.find("bufferView")) {
            std::size_t len, stride;
            if (!view(ival(bv), a.data, len, stride)) return false;
            a.stride = stride == 0 ? element : stride;
            if (offset > len || (a.count > 0 && (len - offset < element || a.count - 1 > (len - offset - element) / a.stride))) { error = "gltf: accessor out of range"; return false; }
            a.data += offset;
        } else {
            if (a.count > kMaxElementsWithoutView) { error = "gltf: accessor out of range: " + std::to_string(a.count) + " elements without a bufferView (at most " + std::to_string(kMaxElementsWithoutView) + ")"; return false; }
            a.data = nullptr;  // zeros plus sparse
            a.stride = element;
        }
        if (const Value* sp = v.find("sparse")) {
            std::size_t n;
            const Value* idx = sp->find("indices");
            const Value* vals = sp->find("values");
            if (idx == nullptr || vals == nullptr || !size_member(*sp, "count", n)) { error = "gltf: bad sparse accessor"; return false; }
            const std::uint8_t* id; std::size_t ilen, istride, ioff;
            if (!view(ival(idx->find("bufferView")), id, ilen, istride)) return false;
            const int ict = ival(idx->find("componentType"));
            const std::size_t isize = ict == 5121 ? 1 : ict == 5123 ? 2 : ict == 5125 ? 4 : 0;
            if (isize == 0 || !size_member(*idx, "byteOffset", ioff) || ioff > ilen || n > (ilen - ioff) / isize || n > a.count) { error = "gltf: sparse indices out of range"; return false; }
            id += ioff;
            a.sparse.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                std::uint32_t k = 0;
                if (ict == 5121) k = id[i]; else if (ict == 5123) { std::uint16_t s; std::memcpy(&s, id + i * 2, 2); k = s; } else { std::memcpy(&k, id + i * 4, 4); }
                if (k >= a.count) { error = "gltf: sparse index " + std::to_string(k) + " out of range of " + std::to_string(a.count) + " elements"; return false; }
                a.sparse.emplace_back(k, static_cast<std::uint32_t>(i));
            }
            std::stable_sort(a.sparse.begin(), a.sparse.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
            const std::uint8_t* vd; std::size_t vlen, vstride, voff;
            if (!view(ival(vals->find("bufferView")), vd, vlen, vstride)) return false;
            if (!size_member(*vals, "byteOffset", voff) || voff > vlen || n > (vlen - voff) / element) { error = "gltf: sparse values out of range"; return false; }
            vd += voff;
            a.sparse_values.assign(vd, vd + n * element);
            a.sparse_stride = element;
        }
        return true;
    }

    // reads element i of the accessor as floats (normalised when flagged), up to 16 components
    void read(const Accessor& a, std::size_t i, float* out) {
        const std::uint8_t* p = a.data != nullptr ? a.data + i * a.stride : nullptr;
        std::size_t lo = 0, hi = a.sparse.size();  // the entries at or before element i, by bisection
        while (lo < hi) { const std::size_t mid = lo + (hi - lo) / 2; if (a.sparse[mid].first <= i) lo = mid + 1; else hi = mid; }
        if (lo > 0 && a.sparse[lo - 1].first == i) p = a.sparse_values.data() + a.sparse[lo - 1].second * a.sparse_stride;
        for (int c = 0; c < a.components; ++c) {
            if (p == nullptr) { out[c] = 0; continue; }
            const std::uint8_t* q = p + static_cast<std::size_t>(c * component_size(a.component_type));
            switch (a.component_type) {
                case 5120: { const auto v = static_cast<std::int8_t>(q[0]); out[c] = a.normalized ? std::max(static_cast<float>(v) / 127.0f, -1.0f) : static_cast<float>(v); break; }
                case 5121: out[c] = a.normalized ? static_cast<float>(q[0]) / 255.0f : static_cast<float>(q[0]); break;
                case 5122: { std::int16_t v; std::memcpy(&v, q, 2); out[c] = a.normalized ? std::max(static_cast<float>(v) / 32767.0f, -1.0f) : static_cast<float>(v); break; }
                case 5123: { std::uint16_t v; std::memcpy(&v, q, 2); out[c] = a.normalized ? static_cast<float>(v) / 65535.0f : static_cast<float>(v); break; }
                case 5125: { std::uint32_t v; std::memcpy(&v, q, 4); out[c] = static_cast<float>(v); break; }
                case 5126: { float v; std::memcpy(&v, q, 4); out[c] = std::isfinite(v) ? v : 0.0f; if (!std::isfinite(v)) nonfinite(a.index); break; }
                default: out[c] = 0; break;
            }
        }
    }
    void nonfinite(int index) {
        if (std::find(nonfinite_accessors.begin(), nonfinite_accessors.end(), index) != nonfinite_accessors.end()) return;
        nonfinite_accessors.push_back(index);
        issue("accessor " + std::to_string(index) + " holds a value that is no finite float; it reads as 0");
    }
    std::uint32_t read_index(const Accessor& a, std::size_t i) {
        const std::uint8_t* p = a.data + i * a.stride;
        switch (a.component_type) { case 5121: return p[0]; case 5123: { std::uint16_t v; std::memcpy(&v, p, 2); return v; } default: { std::uint32_t v; std::memcpy(&v, p, 4); return v; } }
    }

    static std::size_t channel_end(const std::vector<ShapeFrame>& frames, std::size_t first) {
        std::size_t end = first + 1;
        while (end < frames.size() && frames[end].name == frames[first].name) ++end;
        return end;
    }

    // The threshold-weighted sum recovers a channel value and, by linearity, both cubic slopes.
    float channel_value(const std::vector<ShapeFrame>& frames, std::size_t first, std::size_t end, const float* weights) {
        if (end == first + 1 && frames[first].threshold == 1) return weights[first];
        double sum = 0;
        for (std::size_t i = first; i < end; ++i) sum += static_cast<double>(weights[i]) * static_cast<double>(frames[i].threshold);
        if (std::abs(sum) <= static_cast<double>(std::numeric_limits<float>::max())) return static_cast<float>(sum);
        issue("shape " + frames[first].name + ": weight out of range, using 0");
        return 0;
    }

    void channel_defaults(const std::vector<ShapeFrame>& frames, std::vector<float>& weights) {
        for (std::size_t first = 0; first < frames.size();) {
            const auto end = channel_end(frames, first);
            const float value = channel_value(frames, first, end, weights.data());
            for (std::size_t i = first; i < end; ++i) weights[i] = value;
            first = end;
        }
    }

    bool group_frames(MeshData& md, const Value& layout) {
        if (md.primitives.empty() || layout.type() != core::json::Type::Array || layout.as_array().size() != md.primitives.front().shapes.size()) return false;
        std::map<std::string, float> seen;
        std::vector<std::pair<std::string, float>> frames;
        for (const auto& entry : layout.as_array()) {
            const auto* name = entry.find("channel");
            const auto* t = entry.find("threshold");
            if (!name || name->as_string().empty() || !t || !t->is_number() || !(t->as_double() > 0 && t->as_double() <= static_cast<double>(std::numeric_limits<float>::max()))) return false;
            const auto threshold = static_cast<float>(t->as_double());
            const auto& channel = name->as_string();
            auto [it, fresh] = seen.try_emplace(channel, 0.0f);
            if ((!fresh && frames.back().first != channel) || threshold <= it->second) return false;
            it->second = threshold;
            frames.emplace_back(channel, threshold);
        }
        for (auto& prim : md.primitives) {
            std::vector<float> weights;
            for (std::size_t i = 0; i < frames.size(); ++i) {
                prim.shapes[i].name = frames[i].first;
                prim.shapes[i].threshold = frames[i].second;
                weights.push_back(prim.shapes[i].initial);
            }
            channel_defaults(prim.shapes, weights);
            for (std::size_t i = 0; i < frames.size(); ++i) prim.shapes[i].initial = weights[i];
        }
        return true;
    }

    bool load_meshes(Model& m) {
        const Value* ms = arr(doc, "meshes");
        if (ms == nullptr) return true;
        for (const Value& mesh : ms->as_array()) {
            MeshData md;
            md.name = mesh.find("name") != nullptr ? mesh.find("name")->as_string() : "mesh" + std::to_string(m.meshes.size());
            const Value* prims = arr(mesh, "primitives");
            if (prims == nullptr) { m.meshes.push_back(md); continue; }
            for (const Value& prim : prims->as_array()) {
                MeshPrimitive p;
                p.name = md.name + (prims->as_array().size() > 1 ? "." + std::to_string(md.primitives.size()) : "");
                p.material = ival(prim.find("material"), -1);
                const int mode = ival(prim.find("mode"), 4);
                if (mode != 4 && mode != 5 && mode != 6) { error = "gltf: only triangle primitives are imported (points and lines are not meshes)"; return false; }
                const Value* attrs = prim.find("attributes");
                if (attrs == nullptr) { error = "gltf: primitive without attributes"; return false; }
                Accessor a;
                float f[16];
                auto load_vec = [&](const char* name, int comps, auto&& push) -> bool {
                    const Value* ai = attrs->find(name);
                    if (ai == nullptr) return true;
                    if (!accessor(ival(ai), a)) return false;
                    if (a.components < comps) { error = std::string("gltf: attribute ") + name + " has too few components"; return false; }
                    if (!p.positions.empty() && a.count != p.positions.size()) { error = std::string("gltf: attribute ") + name + " has " + std::to_string(a.count) + " values for " + std::to_string(p.positions.size()) + " positions"; return false; }
                    if (!charge(a.count)) return false;
                    for (std::size_t i = 0; i < a.count; ++i) { read(a, i, f); push(f); }
                    return true;
                };
                if (!load_vec("POSITION", 3, [&](const float* v) { p.positions.push_back(Vec3{v[0], v[1], v[2]}); })) return false;
                if (!load_vec("NORMAL", 3, [&](const float* v) { p.normals.push_back(Vec3{v[0], v[1], v[2]}); })) return false;
                if (!load_vec("TANGENT", 4, [&](const float* v) { p.tangents.push_back(Vec4{v[0], v[1], v[2], v[3]}); })) return false;
                if (!load_vec("TEXCOORD_0", 2, [&](const float* v) { p.uv0.push_back(Vec2{v[0], v[1]}); })) return false;
                if (!load_vec("TEXCOORD_1", 2, [&](const float* v) { p.uv1.push_back(Vec2{v[0], v[1]}); })) return false;
                if (!load_vec("TEXCOORD_2", 2, [&](const float* v) { p.uv2.push_back(Vec2{v[0], v[1]}); })) return false;
                if (!load_vec("TEXCOORD_3", 2, [&](const float* v) { p.uv3.push_back(Vec2{v[0], v[1]}); })) return false;
                if (!load_vec("COLOR_0", 3, [&](const float* v) { p.colors.push_back(Vec4{v[0], v[1], v[2], a.components == 4 ? v[3] : 1.0f}); })) return false;
                if (!load_vec("JOINTS_0", 4, [&](const float* v) { for (int k = 0; k < 4; ++k) p.joints.push_back(joint_index(v[k])); })) return false;
                if (!load_vec("WEIGHTS_0", 4, [&](const float* v) { for (int k = 0; k < 4; ++k) p.weights.push_back(v[k]); })) return false;
                if (!load_vec("JOINTS_1", 4, [&](const float* v) { for (int k = 0; k < 4; ++k) p.joints1.push_back(joint_index(v[k])); })) return false;
                if (!load_vec("WEIGHTS_1", 4, [&](const float* v) { for (int k = 0; k < 4; ++k) p.weights1.push_back(v[k]); })) return false;
                if (p.joints1.size() != p.weights1.size() || (!p.joints1.empty() && p.joints1.size() != p.joints.size())) { p.joints1.clear(); p.weights1.clear(); }
                if (p.positions.empty()) { error = "gltf: primitive without positions"; return false; }
                if (const Value* targets = arr(prim, "targets")) {
                    const Value* defaults = arr(mesh, "weights");
                    const Value* extra = mesh.find("extras");
                    const Value* names = extra ? arr(*extra, "targetNames") : nullptr;
                    if (defaults && defaults->as_array().size() != targets->as_array().size()) {
                        if (md.primitives.empty()) issue("mesh " + md.name + ": the default weights do not fit its targets, left out");
                        defaults = nullptr;
                    }
                    ShapeNames channels;
                    for (const auto& target : targets->as_array()) {
                        const std::size_t channel = p.shapes.size();
                        ShapeFrame shape;
                        if (md.primitives.empty()) {
                            const auto name = names && channel < names->as_array().size() ? names->as_array()[channel].as_string() : std::string{};
                            shape.name = channels.add(name);
                        } else {
                            if (channel >= md.primitives.front().shapes.size()) { error = "gltf: inconsistent morph target count"; return false; }
                            shape.name = md.primitives.front().shapes[channel].name;
                        }
                        if (defaults) shape.initial = fval(&defaults->as_array()[channel], 0, "target weight");
                        attrs = &target;
                        std::vector<ShapeDelta> deltas(p.positions.size());
                        auto stream = [&](const char* key, Vec3 ShapeDelta::*field) {
                            std::size_t index = 0;
                            return load_vec(key, 3, [&](const float* v) { deltas[index++].*field = {v[0], v[1], v[2]}; });
                        };
                        if (!stream("POSITION", &ShapeDelta::position) || !stream("NORMAL", &ShapeDelta::normal) || !stream("TANGENT", &ShapeDelta::tangent)) return false;
                        auto changed = [](Vec3 v) { return v.x != 0 || v.y != 0 || v.z != 0; };
                        for (std::size_t j = 0; j < deltas.size(); ++j) {
                            auto& d = deltas[j];
                            if (!changed(d.position) && !changed(d.normal) && !changed(d.tangent)) continue;
                            d.vertex = static_cast<std::uint32_t>(j);
                            shape.deltas.push_back(d);
                        }
                        p.shapes.push_back(std::move(shape));
                    }
                    if (md.primitives.empty()) warn_unlit_shapes(md.name, p.shapes);
                }
                if (!md.primitives.empty() && p.shapes.size() != md.primitives.front().shapes.size()) { error = "gltf: inconsistent morph target count"; return false; }
                const std::uint32_t n = static_cast<std::uint32_t>(p.positions.size());
                std::vector<std::uint32_t> raw;
                if (const Value* ii = prim.find("indices")) {
                    Accessor ia;
                    if (!accessor(ival(ii), ia)) return false;
                    if ((ia.component_type != 5121 && ia.component_type != 5123 && ia.component_type != 5125) || (ia.data == nullptr && ia.count > 0)) { error = "gltf: indices must be an unsigned byte, short or int accessor with a bufferView"; return false; }
                    if (!charge(ia.count)) return false;
                    for (std::size_t i = 0; i < ia.count; ++i) { const std::uint32_t k = read_index(ia, i); if (k >= n) { error = "gltf: index out of range"; return false; } raw.push_back(k); }
                } else { for (std::uint32_t i = 0; i < n; ++i) raw.push_back(i); }
                if (mode == 4 && raw.size() % 3 != 0) { error = "gltf: a triangle list holds " + std::to_string(raw.size()) + " indices, no multiple of 3"; return false; }
                if (mode == 4) p.indices = std::move(raw);
                else if (mode == 5) { for (std::size_t i = 2; i < raw.size(); ++i) { if (i % 2 == 0) { p.indices.push_back(raw[i - 2]); p.indices.push_back(raw[i - 1]); } else { p.indices.push_back(raw[i - 1]); p.indices.push_back(raw[i - 2]); } p.indices.push_back(raw[i]); } }
                else { for (std::size_t i = 2; i < raw.size(); ++i) { p.indices.push_back(raw[0]); p.indices.push_back(raw[i - 1]); p.indices.push_back(raw[i]); } }
                p.bounds_min = p.bounds_max = p.positions[0];
                for (const Vec3& v : p.positions) { p.bounds_min.x = std::min(p.bounds_min.x, v.x); p.bounds_min.y = std::min(p.bounds_min.y, v.y); p.bounds_min.z = std::min(p.bounds_min.z, v.z); p.bounds_max.x = std::max(p.bounds_max.x, v.x); p.bounds_max.y = std::max(p.bounds_max.y, v.y); p.bounds_max.z = std::max(p.bounds_max.z, v.z); }
                if (p.normals.size() != p.positions.size()) {  // flat normals from the triangles
                    p.normals.assign(p.positions.size(), Vec3{});
                    for (std::size_t i = 0; i + 2 < p.indices.size(); i += 3) {
                        const Vec3 &a0 = p.positions[p.indices[i]], &b0 = p.positions[p.indices[i + 1]], &c0 = p.positions[p.indices[i + 2]];
                        const Vec3 e1{b0.x - a0.x, b0.y - a0.y, b0.z - a0.z}, e2{c0.x - a0.x, c0.y - a0.y, c0.z - a0.z};
                        const Vec3 nrm{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                        for (int k = 0; k < 3; ++k) { Vec3& d = p.normals[p.indices[i + static_cast<std::size_t>(k)]]; d.x += nrm.x; d.y += nrm.y; d.z += nrm.z; }
                    }
                    for (Vec3& v : p.normals) { const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); if (l > 1e-8f) { v.x /= l; v.y /= l; v.z /= l; } else v = Vec3{0, 0, 1}; }
                }
                if (p.tangents.size() != p.positions.size()) generate_tangents(p);
                md.primitives.push_back(std::move(p));
            }
            const Value* extra = mesh.find("extras");
            if (const Value* layout = extra ? extra->find("jageShapeFrames") : nullptr; layout && !group_frames(md, *layout))
                issue("mesh " + md.name + ": invalid jageShapeFrames, keeping independent targets");
            m.meshes.push_back(std::move(md));
        }
        return true;
    }

    std::string image_name(int texture_index, Model& m) {
        const Value* ts = arr(doc, "textures");
        const Value* is = arr(doc, "images");
        if (ts == nullptr || is == nullptr || texture_index < 0 || static_cast<std::size_t>(texture_index) >= ts->as_array().size()) return {};
        const int src = ival(ts->as_array()[static_cast<std::size_t>(texture_index)].find("source"), -1);
        if (src < 0 || static_cast<std::size_t>(src) >= is->as_array().size()) return {};
        const Value& img = is->as_array()[static_cast<std::size_t>(src)];
        std::string name;
        if (const Value* uri = img.find("uri")) {
            if (uri->as_string().compare(0, 5, "data:") == 0) { name = "embedded:" + std::to_string(src); std::vector<std::uint8_t> bytes; const std::size_t comma = uri->as_string().find(','); if (comma != std::string::npos) base64_decode(std::string_view(uri->as_string()).substr(comma + 1), bytes); if (std::find(m.images.begin(), m.images.end(), name) == m.images.end()) m.embedded_images.push_back(std::move(bytes)); }
            else name = decode_uri(uri->as_string());
        } else if (const Value* bv = img.find("bufferView")) {
            name = "embedded:" + std::to_string(src);
            const std::uint8_t* d; std::size_t len, stride;
            if (view(ival(bv), d, len, stride) && std::find(m.images.begin(), m.images.end(), name) == m.images.end()) m.embedded_images.emplace_back(d, d + len);
        }
        if (!name.empty() && std::find(m.images.begin(), m.images.end(), name) == m.images.end()) m.images.push_back(name);
        return name;
    }

    bool load_materials(Model& m) {
        const Value* ms = arr(doc, "materials");
        if (ms == nullptr) return true;
        for (const Value& mat : ms->as_array()) {
            MaterialData md;
            md.name = mat.find("name") != nullptr ? mat.find("name")->as_string() : "material" + std::to_string(m.materials.size());
            const std::string where = "material " + md.name + ": ";
            auto tex = [&](const Value* t, TextureRef& ref) {
                if (t == nullptr) return;
                ref.image = image_name(ival(t->find("index"), -1), m);
                ref.texcoord = ival(t->find("texCoord"));
                const Value* ext = t->find("extensions");
                const Value* tt = ext != nullptr ? ext->find("KHR_texture_transform") : nullptr;
                if (tt == nullptr) return;
                ref.uv_offset = vec2_of(tt->find("offset"), Vec2{0, 0}, where + "KHR_texture_transform offset");
                ref.uv_rotation = fval(tt->find("rotation"), 0, where + "KHR_texture_transform rotation");
                ref.uv_scale = vec2_of(tt->find("scale"), Vec2{1, 1}, where + "KHR_texture_transform scale");
                if (tt->find("texCoord") != nullptr) ref.texcoord = ival(tt->find("texCoord"));
            };
            if (const Value* pbr = mat.find("pbrMetallicRoughness")) {
                if (float f[4]; floats(pbr->find("baseColorFactor"), 4, f, where + "baseColorFactor")) md.base_color = Vec4{f[0], f[1], f[2], f[3]};
                md.metallic = fval(pbr->find("metallicFactor"), 1, where + "metallicFactor");
                md.roughness = fval(pbr->find("roughnessFactor"), 1, where + "roughnessFactor");
                tex(pbr->find("baseColorTexture"), md.base_color_texture);
                tex(pbr->find("metallicRoughnessTexture"), md.metallic_roughness_texture);
            }
            if (const Value* n = mat.find("normalTexture")) { tex(n, md.normal_texture); md.normal_scale = fval(n->find("scale"), 1, where + "normalTexture scale"); }
            if (const Value* o = mat.find("occlusionTexture")) { tex(o, md.occlusion_texture); md.occlusion_strength = fval(o->find("strength"), 1, where + "occlusionTexture strength"); }
            tex(mat.find("emissiveTexture"), md.emissive_texture);
            if (float f[3]; floats(mat.find("emissiveFactor"), 3, f, where + "emissiveFactor")) md.emissive = Vec3{f[0], f[1], f[2]};
            if (const Value* mext = mat.find("extensions")) {
                if (const Value* es = mext->find("KHR_materials_emissive_strength")) {
                    const float k = fval(es->find("emissiveStrength"), 1.0f, where + "emissiveStrength");
                    const Vec3 e{md.emissive.x * k, md.emissive.y * k, md.emissive.z * k};
                    if (std::isfinite(e.x) && std::isfinite(e.y) && std::isfinite(e.z)) md.emissive = e;
                    else issue(where + "emissiveFactor times emissiveStrength is no finite float; the strength is left out");
                }
                md.unlit = mext->find("KHR_materials_unlit") != nullptr;
            }
            if (const Value* am = mat.find("alphaMode")) { const std::string& s = am->as_string(); md.alpha = s == "MASK" ? MaterialData::Alpha::Mask : s == "BLEND" ? MaterialData::Alpha::Blend : MaterialData::Alpha::Opaque; }
            md.alpha_cutoff = fval(mat.find("alphaCutoff"), 0.5f, where + "alphaCutoff");
            md.double_sided = mat.find("doubleSided") != nullptr && mat.find("doubleSided")->as_bool();
            m.materials.push_back(std::move(md));
        }
        return true;
    }

    bool load_nodes(Model& m) {
        const Value* ns = arr(doc, "nodes");
        const std::size_t mesh_count = m.meshes.size();
        if (ns == nullptr) return true;
        for (const Value& node : ns->as_array()) {
            NodeData nd;
            nd.name = node.find("name") != nullptr ? node.find("name")->as_string() : "node" + std::to_string(m.nodes.size());
            nd.mesh = ival(node.find("mesh"), -1);
            if (nd.mesh >= 0 && static_cast<std::size_t>(nd.mesh) >= mesh_count) { error = "gltf: node names a missing mesh"; return false; }
            if (const Value* weights = arr(node, "weights"); weights && nd.mesh >= 0) {
                const auto& base = m.meshes[static_cast<std::size_t>(nd.mesh)];
                std::vector<float> own;
                for (const Value& w : weights->as_array()) own.push_back(fval(&w, 0, "node weight"));
                if (!base.primitives.empty() && own.size() == base.primitives.front().shapes.size()) channel_defaults(base.primitives.front().shapes, own);
                bool fits = true, differs = false;
                std::size_t copied = 0;
                for (const auto& prim : base.primitives) {
                    fits &= own.size() == prim.shapes.size();
                    copied += prim.positions.size();
                    for (std::size_t j = 0; j < std::min(own.size(), prim.shapes.size()); ++j) {
                        differs |= prim.shapes[j].initial != own[j];
                        copied += prim.shapes[j].deltas.size();
                    }
                }
                if (!fits) issue("node " + nd.name + ": its weights do not fit the mesh's targets, left out");
                if (fits && differs) {
                    if (!charge(copied)) return false;
                    MeshData copy = base;
                    copy.name += ".node" + std::to_string(m.nodes.size());
                    for (auto& prim : copy.primitives) {
                        prim.name += ".node" + std::to_string(m.nodes.size());
                        for (std::size_t j = 0; j < prim.shapes.size(); ++j) prim.shapes[j].initial = own[j];
                    }
                    nd.mesh = static_cast<int>(m.meshes.size());
                    m.meshes.push_back(std::move(copy));
                }
            }
            nd.skin = ival(node.find("skin"), -1);
            const std::string where = "node " + nd.name + ": ";
            if (float f[3]; floats(node.find("translation"), 3, f, where + "translation")) nd.translation = Vec3{f[0], f[1], f[2]};
            if (float f[4]; floats(node.find("rotation"), 4, f, where + "rotation")) nd.rotation = Vec4{f[0], f[1], f[2], f[3]};
            if (float f[3]; floats(node.find("scale"), 3, f, where + "scale")) nd.scale = Vec3{f[0], f[1], f[2]};
            if (float v[16]; floats(node.find("matrix"), 16, v, where + "matrix")) {
                // decompose translation and scale, rotation from the normalised upper 3x3
                const float sx = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), sy = std::sqrt(v[4] * v[4] + v[5] * v[5] + v[6] * v[6]), sz = std::sqrt(v[8] * v[8] + v[9] * v[9] + v[10] * v[10]);
                if (!std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(sz)) {
                    issue(where + "the matrix scales beyond the float range; the matrix is left out");
                } else if ((sx == 0) + (sy == 0) + (sz == 0) >= 2) {
                    nd.translation = Vec3{v[12], v[13], v[14]};
                    nd.scale = Vec3{sx, sy, sz};
                    nd.rotation = Vec4{0, 0, 0, 1};
                    issue(where + "the matrix scales two axes to zero; the rotation is the identity");
                } else {
                    nd.translation = Vec3{v[12], v[13], v[14]};
                    nd.scale = Vec3{sx, sy, sz};
                    float ux = sx, uy = sy, uz = sz;  // a flattened axis takes the cross product of the other two
                    const auto complete = [&](int a, int b, int c, float& len) {
                        const float x = v[b + 1] * v[c + 2] - v[b + 2] * v[c + 1], y = v[b + 2] * v[c] - v[b] * v[c + 2], z = v[b] * v[c + 1] - v[b + 1] * v[c];
                        len = std::sqrt(x * x + y * y + z * z);
                        v[a] = x; v[a + 1] = y; v[a + 2] = z;
                    };
                    if (sx == 0) complete(0, 4, 8, ux);
                    else if (sy == 0) complete(4, 8, 0, uy);
                    else if (sz == 0) complete(8, 0, 4, uz);
                    if (sx == 0 || sy == 0 || sz == 0) issue(where + "the matrix scales an axis to zero; the rotation comes from the other two");
                    const float r00 = v[0] / ux, r01 = v[4] / uy, r02 = v[8] / uz, r10 = v[1] / ux, r11 = v[5] / uy, r12 = v[9] / uz, r20 = v[2] / ux, r21 = v[6] / uy, r22 = v[10] / uz;
                    const float tr = r00 + r11 + r22;
                    float qw, qx, qy, qz;
                    if (tr > 0) { const float s = std::sqrt(tr + 1.0f) * 2; qw = 0.25f * s; qx = (r21 - r12) / s; qy = (r02 - r20) / s; qz = (r10 - r01) / s; }
                    else if (r00 > r11 && r00 > r22) { const float s = std::sqrt(1.0f + r00 - r11 - r22) * 2; qw = (r21 - r12) / s; qx = 0.25f * s; qy = (r01 + r10) / s; qz = (r02 + r20) / s; }
                    else if (r11 > r22) { const float s = std::sqrt(1.0f + r11 - r00 - r22) * 2; qw = (r02 - r20) / s; qx = (r01 + r10) / s; qy = 0.25f * s; qz = (r12 + r21) / s; }
                    else { const float s = std::sqrt(1.0f + r22 - r00 - r11) * 2; qw = (r10 - r01) / s; qx = (r02 + r20) / s; qy = (r12 + r21) / s; qz = 0.25f * s; }
                    if (std::isfinite(qx) && std::isfinite(qy) && std::isfinite(qz) && std::isfinite(qw)) nd.rotation = Vec4{qx, qy, qz, qw};
                    else { nd.rotation = Vec4{0, 0, 0, 1}; issue(where + "the matrix has no rotation; the rotation is the identity"); }
                }
            }
            if (const Value* ch = node.find("children")) for (const Value& c : ch->as_array()) nd.children.push_back(ival(&c, -1));
            m.nodes.push_back(std::move(nd));
        }
        // the nodes form disjoint trees (glTF 2.0 3.5.3): every child exists and has one parent, and no node is its own ancestor
        for (std::size_t i = 0; i < m.nodes.size(); ++i) {
            for (const int c : m.nodes[i].children) {
                if (c < 0 || static_cast<std::size_t>(c) >= m.nodes.size()) { error = "gltf: node " + std::to_string(i) + " lists a missing child"; return false; }
                if (m.nodes[static_cast<std::size_t>(c)].parent >= 0) { error = "gltf: node " + std::to_string(c) + " is the child of two nodes"; return false; }
                m.nodes[static_cast<std::size_t>(c)].parent = static_cast<int>(i);
            }
        }
        std::vector<std::size_t> walk_of(m.nodes.size(), 0);
        for (std::size_t i = 0; i < m.nodes.size(); ++i) {
            for (int p = static_cast<int>(i); p >= 0; p = m.nodes[static_cast<std::size_t>(p)].parent) {
                std::size_t& w = walk_of[static_cast<std::size_t>(p)];
                if (w == i + 1) { error = "gltf: node " + std::to_string(i) + " is its own ancestor"; return false; }
                if (w != 0) break;
                w = i + 1;
            }
        }
        for (std::size_t i = 0; i < m.nodes.size(); ++i) if (m.nodes[i].parent < 0) m.roots.push_back(static_cast<int>(i));
        return true;
    }

    // every index the intermediate carries names an element of its list, or is -1 where the list allows none
    bool check_references(const Model& m) {
        auto bad = [](int i, std::size_t n, bool none_allowed) { return none_allowed && i == -1 ? false : i < 0 || static_cast<std::size_t>(i) >= n; };
        for (std::size_t i = 0; i < m.nodes.size(); ++i) {
            if (bad(m.nodes[i].mesh, m.meshes.size(), true)) { error = "gltf: node " + std::to_string(i) + " names a missing mesh"; return false; }
            if (bad(m.nodes[i].skin, m.skins.size(), true)) { error = "gltf: node " + std::to_string(i) + " names a missing skin"; return false; }
        }
        for (const MeshData& md : m.meshes) for (const MeshPrimitive& p : md.primitives) if (bad(p.material, m.materials.size(), true)) { error = "gltf: primitive " + p.name + " names a missing material"; return false; }
        for (const SkinData& sd : m.skins) {
            for (const int j : sd.joints) if (bad(j, m.nodes.size(), false)) { error = "gltf: skin " + sd.name + " names a missing joint"; return false; }
            if (bad(sd.skeleton_root, m.nodes.size(), true)) { error = "gltf: skin " + sd.name + " names a missing skeleton root"; return false; }
        }
        for (const ClipData& cd : m.clips) for (const AnimationChannel& c : cd.channels) if (bad(c.node, m.nodes.size(), true)) { error = "gltf: animation " + cd.name + " targets a missing node"; return false; }
        return true;
    }

    bool load_skins(Model& m) {
        const Value* ss = arr(doc, "skins");
        if (ss == nullptr) return true;
        for (const Value& skin : ss->as_array()) {
            SkinData sd;
            sd.name = skin.find("name") != nullptr ? skin.find("name")->as_string() : "skin" + std::to_string(m.skins.size());
            if (const Value* js = skin.find("joints")) for (const Value& j : js->as_array()) sd.joints.push_back(ival(&j, -1));
            sd.skeleton_root = ival(skin.find("skeleton"), -1);
            if (const Value* ibm = skin.find("inverseBindMatrices")) {
                Accessor a;
                if (!accessor(ival(ibm), a) || !charge(a.count)) return false;
                for (std::size_t i = 0; i < a.count; ++i) { Mat4 mm; read(a, i, mm.m); sd.inverse_bind.push_back(mm); }
            }
            if (sd.inverse_bind.size() != sd.joints.size()) sd.inverse_bind.assign(sd.joints.size(), Mat4{});
            m.skins.push_back(std::move(sd));
        }
        return true;
    }

    bool load_animations(Model& m) {
        const Value* as = arr(doc, "animations");
        if (as == nullptr) return true;
        for (const Value& anim : as->as_array()) {
            ClipData cd;
            cd.name = anim.find("name") != nullptr ? anim.find("name")->as_string() : "clip" + std::to_string(m.clips.size());
            const Value* samplers = arr(anim, "samplers");
            const Value* channels = arr(anim, "channels");
            if (samplers == nullptr || channels == nullptr) continue;
            for (const Value& ch : channels->as_array()) {
                AnimationChannel c;
                const Value* target = ch.find("target");
                if (target == nullptr) continue;
                c.node = ival(target->find("node"), -1);
                const std::string path = target->find("path") != nullptr ? target->find("path")->as_string() : "";
                c.path = path == "rotation" ? AnimationChannel::Path::Rotation : path == "scale" ? AnimationChannel::Path::Scale : path == "weights" ? AnimationChannel::Path::Weights : AnimationChannel::Path::Translation;
                const int si = ival(ch.find("sampler"), -1);
                if (si < 0 || static_cast<std::size_t>(si) >= samplers->as_array().size()) continue;
                const Value& s = samplers->as_array()[static_cast<std::size_t>(si)];
                const std::string interp = s.find("interpolation") != nullptr ? s.find("interpolation")->as_string() : "LINEAR";
                c.interpolation = interp == "STEP" ? AnimationChannel::Interpolation::Step : interp == "CUBICSPLINE" ? AnimationChannel::Interpolation::CubicSpline : AnimationChannel::Interpolation::Linear;
                Accessor in, out;
                if (!accessor(ival(s.find("input"), -1), in) || !accessor(ival(s.find("output"), -1), out) || !charge(in.count) || !charge(out.count)) return false;
                float f[16];
                for (std::size_t i = 0; i < in.count; ++i) { read(in, i, f); c.times.push_back(f[0]); cd.duration = std::max(cd.duration, f[0]); }
                for (std::size_t i = 0; i < out.count; ++i) { read(out, i, f); for (int k = 0; k < out.components; ++k) c.values.push_back(f[k]); }
                if (c.path == AnimationChannel::Path::Weights) {
                    const int mesh = c.node >= 0 && static_cast<std::size_t>(c.node) < m.nodes.size() ? m.nodes[static_cast<std::size_t>(c.node)].mesh : -1;
                    if (mesh < 0 || m.meshes[static_cast<std::size_t>(mesh)].primitives.empty()) { issue("clip " + cd.name + ": a weights channel of a node without a mesh, left out"); continue; }
                    const auto& shapes = m.meshes[static_cast<std::size_t>(mesh)].primitives.front().shapes;
                    const std::size_t rows = in.count * (c.interpolation == AnimationChannel::Interpolation::CubicSpline ? 3u : 1u);
                    if (out.components != 1 || shapes.empty() || rows * shapes.size() != out.count) { issue("clip " + cd.name + ": a weights channel whose values do not fit its keys and targets, left out"); continue; }
                    for (std::size_t j = 0; j < shapes.size();) {
                        const auto end = channel_end(shapes, j);
                        AnimationChannel weight;
                        weight.node = c.node;
                        weight.shape = shapes[j].name;
                        weight.times = c.times;
                        weight.interpolation = c.interpolation;
                        weight.path = c.path;
                        for (std::size_t row = 0; row < rows; ++row) weight.values.push_back(channel_value(shapes, j, end, c.values.data() + row * shapes.size()));
                        j = end;
                        cd.channels.push_back(std::move(weight));
                    }
                    continue;
                }
                cd.channels.push_back(std::move(c));
            }
            m.clips.push_back(std::move(cd));
        }
        return true;
    }
};

}  // namespace

namespace {
// The JSON and the binary chunk of a GLB, or the whole text of a .gltf.
bool split_gltf(std::span<const std::uint8_t> bytes, std::string_view& json, std::span<const std::uint8_t>& bin, std::string& error) {
    if (bytes.size() >= 12 && std::memcmp(bytes.data(), "glTF", 4) == 0) {
        std::uint32_t version, length;
        std::memcpy(&version, bytes.data() + 4, 4);
        std::memcpy(&length, bytes.data() + 8, 4);
        if (version != 2 || length > bytes.size()) { error = "glb: unsupported version or truncated"; return false; }
        std::size_t p = 12;
        while (p + 8 <= length) {
            std::uint32_t clen, ctype;
            std::memcpy(&clen, bytes.data() + p, 4);
            std::memcpy(&ctype, bytes.data() + p + 4, 4);
            if (p + 8 + clen > length) { error = "glb: truncated chunk"; return false; }
            if (ctype == 0x4E4F534Au) json = std::string_view(reinterpret_cast<const char*>(bytes.data() + p + 8), clen);
            else if (ctype == 0x004E4942u) bin = bytes.subspan(p + 8, clen);
            p += 8 + clen;
        }
        if (json.empty()) { error = "glb: no JSON chunk"; return false; }
    } else {
        json = std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    return true;
}
}  // namespace

bool load_gltf(std::span<const std::uint8_t> bytes, std::string_view base_dir, Model& out, std::string& error, std::size_t max_elements) {
    out = Model{};  // node, mesh and material indices count from the file's own lists
    Loader l;
    l.max_elements = l.elements_left = max_elements;
    l.base_dir = std::string(base_dir);
    std::string_view json;
    std::span<const std::uint8_t> bin;
    if (!split_gltf(bytes, json, bin, error)) return false;
    core::json::ParseError perr;
    if (!core::json::parse(json, l.doc, perr)) { error = "gltf: malformed JSON: " + perr.message; return false; }
    const Value* asset = l.doc.find("asset");
    if (asset == nullptr || asset->find("version") == nullptr || asset->find("version")->as_string().compare(0, 2, "2.") != 0) { error = "gltf: not a glTF 2.0 asset"; return false; }
    if (!l.check_required()) { error = l.error; return false; }
    if (!l.load_buffers(bin) || !l.load_meshes(out) || !l.load_materials(out) || !l.load_nodes(out) || !l.load_skins(out) || !l.load_animations(out) || !l.check_references(out)) { error = l.error; return false; }
    out.external_files = std::move(l.external_files);
    out.external_file_hashes = std::move(l.external_file_hashes);
    out.issues = std::move(l.issues);
    return true;
}

bool gltf_json(std::span<const std::uint8_t> bytes, std::string_view& json, std::string& error) {
    std::span<const std::uint8_t> bin;
    return split_gltf(bytes, json, bin, error);
}

bool gltf_buffer_files(std::span<const std::uint8_t> bytes, std::vector<std::string>& files, std::string& error) {
    files.clear();
    Loader l;
    std::string_view json;
    std::span<const std::uint8_t> bin;
    if (!split_gltf(bytes, json, bin, error)) return false;
    core::json::ParseError perr;
    if (!core::json::parse(json, l.doc, perr)) { error = "gltf: malformed JSON: " + perr.message; return false; }
    if (!l.buffer_files(!bin.empty(), files)) { error = l.error; return false; }
    return true;
}

void generate_tangents(MeshPrimitive& p) {
    const std::size_t n = p.positions.size();
    p.tangents.assign(n, Vec4{0, 0, 0, 1});
    if (p.uv0.size() != n || p.normals.size() != n) { for (std::size_t i = 0; i < n; ++i) { const Vec3& nr = p.normals.size() == n ? p.normals[i] : Vec3{0, 0, 1}; const Vec3 t = std::fabs(nr.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 1, 0}; p.tangents[i] = Vec4{t.x, t.y, t.z, 1}; } return; }
    std::vector<Vec3> tangent(n), bit(n);
    for (std::size_t i = 0; i + 2 < p.indices.size(); i += 3) {
        const std::uint32_t i0 = p.indices[i], i1 = p.indices[i + 1], i2 = p.indices[i + 2];
        const Vec3 &v0 = p.positions[i0], &v1 = p.positions[i1], &v2 = p.positions[i2];
        const Vec2 &w0 = p.uv0[i0], &w1 = p.uv0[i1], &w2 = p.uv0[i2];
        const float x1 = v1.x - v0.x, x2 = v2.x - v0.x, y1 = v1.y - v0.y, y2 = v2.y - v0.y, z1 = v1.z - v0.z, z2 = v2.z - v0.z;
        const float s1 = w1.x - w0.x, s2 = w2.x - w0.x, t1 = w1.y - w0.y, t2 = w2.y - w0.y;
        const float det = s1 * t2 - s2 * t1;
        const float r = std::fabs(det) < 1e-12f ? 0.0f : 1.0f / det;
        const Vec3 sdir{(t2 * x1 - t1 * x2) * r, (t2 * y1 - t1 * y2) * r, (t2 * z1 - t1 * z2) * r};
        const Vec3 tdir{(s1 * x2 - s2 * x1) * r, (s1 * y2 - s2 * y1) * r, (s1 * z2 - s2 * z1) * r};
        for (const std::uint32_t k : {i0, i1, i2}) { tangent[k].x += sdir.x; tangent[k].y += sdir.y; tangent[k].z += sdir.z; bit[k].x += tdir.x; bit[k].y += tdir.y; bit[k].z += tdir.z; }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3& nr = p.normals[i];
        const Vec3& t = tangent[i];
        const float d = nr.x * t.x + nr.y * t.y + nr.z * t.z;
        Vec3 o{t.x - nr.x * d, t.y - nr.y * d, t.z - nr.z * d};
        const float len = std::sqrt(o.x * o.x + o.y * o.y + o.z * o.z);
        if (len < 1e-8f) { o = std::fabs(nr.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 1, 0}; const float d2 = nr.x * o.x + nr.y * o.y + nr.z * o.z; o = Vec3{o.x - nr.x * d2, o.y - nr.y * d2, o.z - nr.z * d2}; const float l2 = std::sqrt(o.x * o.x + o.y * o.y + o.z * o.z); o = Vec3{o.x / l2, o.y / l2, o.z / l2}; }
        else o = Vec3{o.x / len, o.y / len, o.z / len};
        // the bitangent cross(n, t) * w points up the image (towards v = 0): a normal map's green is "up" in glTF
        const Vec3 c{nr.y * o.z - nr.z * o.y, nr.z * o.x - nr.x * o.z, nr.x * o.y - nr.y * o.x};
        const float w = (c.x * bit[i].x + c.y * bit[i].y + c.z * bit[i].z) < 0 ? 1.0f : -1.0f;
        p.tangents[i] = Vec4{o.x, o.y, o.z, w};
    }
}

}  // namespace jage::assets
