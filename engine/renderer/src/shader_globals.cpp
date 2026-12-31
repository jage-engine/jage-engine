// source: own, manual 21 "Global properties and keywords"

// The project's shader global values: the file shader-globals.json, its checks and its way into a renderer.
#include "jage/renderer/shader_globals.hpp"

#include <cmath>
#include <cstdlib>

#include "jage/assets/assets.hpp"
#include "jage/core/file_format.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"

static_assert(jage::core::format_version("jage-shader-globals") == jage::renderer::kShaderGlobalsVersion, "core/file_format.hpp names the version this file reads and writes");

namespace jage::renderer {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

bool number(const Value& v, std::vector<float>& out) {
    if (!v.is_number()) return false;
    const auto f = static_cast<float>(v.as_double());
    if (!std::isfinite(f)) return false;
    out.push_back(f);
    return true;
}
bool numbers(const Value& v, std::size_t count, std::vector<float>& out) {
    if (v.type() != Type::Array || v.as_array().size() != count) return false;
    for (const Value& n : v.as_array()) if (!number(n, out)) return false;
    return true;
}
// the number as a person writes it: 0.3, not the double next to the float
Value plain(float f) { return Value(std::strtod(core::json::shortest_number(f).c_str(), nullptr)); }
Value row(const float* from, std::size_t count) {
    Array a;
    for (std::size_t i = 0; i < count; ++i) a.push_back(plain(from[i]));
    return Value(std::move(a));
}
}  // namespace

const char* name_of(ShaderGlobalKind kind) noexcept {
    switch (kind) {
        case ShaderGlobalKind::Float: return "float";
        case ShaderGlobalKind::Vector: return "vector";
        case ShaderGlobalKind::Vectors: return "vectors";
        case ShaderGlobalKind::Matrix: return "matrix";
        case ShaderGlobalKind::Texture: return "texture";
    }
    return "float";
}

bool parse_shader_global(const Value& value, ShaderGlobal& out, std::string& error) {
    constexpr const char* kForm = "a value is one of {\"float\": n}, {\"vector\": [x, y, z, w]}, {\"vectors\": [[x, y, z, w], ...]}, {\"matrix\": [16 numbers by rows]}, {\"texture\": \"asset id\"}";
    out = {};
    if (value.type() != Type::Object || value.as_object().size() != 1) { error = kForm; return false; }
    const auto& [kind, v] = value.as_object().front();
    if (kind == "float") {
        if (number(v, out.values)) return true;
        error = "float is a finite number";
    } else if (kind == "vector") {
        out.kind = ShaderGlobalKind::Vector;
        if (numbers(v, 4, out.values)) return true;
        error = "vector is 4 finite numbers";
    } else if (kind == "vectors") {
        out.kind = ShaderGlobalKind::Vectors;
        bool ok = v.type() == Type::Array && !v.as_array().empty() && v.as_array().size() <= kMaxGlobalVectors;
        if (ok) for (const Value& e : v.as_array()) if (!numbers(e, 4, out.values)) { ok = false; break; }
        if (ok) return true;
        error = "vectors is 1 to 1024 arrays of 4 finite numbers";
    } else if (kind == "matrix") {
        out.kind = ShaderGlobalKind::Matrix;
        if (numbers(v, 16, out.values)) return true;
        error = "matrix is 16 finite numbers by rows";
    } else if (kind == "texture") {
        out.kind = ShaderGlobalKind::Texture;
        const assets::AssetId id = v.type() == Type::String ? assets::AssetId::parse(v.as_string()) : assets::AssetId{};
        if (id.valid()) { out.texture = id.value; return true; }
        error = "texture is a texture asset's id of 16 hex digits";
    } else error = kForm;
    return false;
}

Value shader_global_json(const ShaderGlobal& g) {
    Value v;
    switch (g.kind) {
        case ShaderGlobalKind::Float: v = plain(g.values.empty() ? 0.0f : g.values[0]); break;
        case ShaderGlobalKind::Vector: case ShaderGlobalKind::Matrix: v = row(g.values.data(), g.values.size()); break;
        case ShaderGlobalKind::Vectors: {
            Array a;
            for (std::size_t i = 0; i + 3 < g.values.size(); i += 4) a.push_back(row(g.values.data() + i, 4));
            v = Value(std::move(a));
            break;
        }
        case ShaderGlobalKind::Texture: v = Value(assets::AssetId{g.texture}.str()); break;
    }
    Object o;
    o.emplace_back(name_of(g.kind), std::move(v));
    return Value(std::move(o));
}

bool parse_shader_globals(std::string_view text, ShaderGlobals& out, std::vector<std::string>& issues) {
    out.clear();
    Value doc;
    core::json::ParseError pe;
    const std::string file = kShaderGlobalsFile;
    if (!core::json::parse(text, doc, pe)) { issues.push_back(file + ": line " + std::to_string(pe.line) + ": " + pe.message); return false; }
    const Value* format = doc.type() == Type::Object ? doc.find("format") : nullptr;
    const Value* version = format != nullptr ? doc.find("version") : nullptr;
    const Value* globals = format != nullptr ? doc.find("globals") : nullptr;
    if (std::string newer; format != nullptr && format->type() == Type::String && format->as_string() == kShaderGlobalsFormat && core::newer_format(doc, kShaderGlobalsFormat, newer)) {
        issues.push_back(file + ": " + newer);
        return false;
    }
    if (format == nullptr || format->type() != Type::String || format->as_string() != kShaderGlobalsFormat || version == nullptr || !version->is_number() ||
        version->as_double() != kShaderGlobalsVersion || globals == nullptr || globals->type() != Type::Object) {
        issues.push_back(file + ": it is no " + kShaderGlobalsFormat + " document of version 1 with an object \"globals\"");
        return false;
    }
    for (const auto& [name, value] : globals->as_object()) {
        ShaderGlobal g;
        std::string error;
        if (name.empty()) issues.push_back(file + ": a global needs a name");
        else if (!parse_shader_global(value, g, error)) issues.push_back(file + ": " + name + ": " + error);
        else out.insert_or_assign(name, std::move(g));
    }
    return true;
}

std::string shader_globals_text(const ShaderGlobals& globals) {
    Object values, doc;
    for (const auto& [name, g] : globals) values.emplace_back(name, shader_global_json(g));
    doc.emplace_back("format", Value(std::string(kShaderGlobalsFormat)));
    doc.emplace_back("version", Value(static_cast<std::int64_t>(kShaderGlobalsVersion)));
    doc.emplace_back("globals", Value(std::move(values)));
    return core::json::write(Value(std::move(doc))) + "\n";
}

ShaderGlobals read_shader_globals(std::string_view project_folder, std::vector<std::string>& issues) {
    ShaderGlobals out;
    const std::string path = platform::join(project_folder, kShaderGlobalsFile);
    if (!platform::exists(path)) return out;
    std::string text;
    if (!platform::read_text(path, text)) { issues.push_back("cannot read " + path); return out; }
    (void)parse_shader_globals(text, out, issues);
    return out;
}

bool apply_shader_global(Renderer& r, std::string_view name, const ShaderGlobal& g, const BindGlobalTexture& bind_texture) {
    switch (g.kind) {
        case ShaderGlobalKind::Float: r.set_global_float(name, g.values[0]); return true;
        case ShaderGlobalKind::Vector: r.set_global_vector(name, g.values.data()); return true;
        case ShaderGlobalKind::Vectors: case ShaderGlobalKind::Matrix: r.set_global_vectors(name, g.values); return true;
        case ShaderGlobalKind::Texture: return bind_texture(r, name, g.texture);
    }
    return false;
}

}  // namespace jage::renderer
