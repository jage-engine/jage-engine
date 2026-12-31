#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"

namespace jage::renderer {

class Renderer;

// The project's shader global values (manual 21, "Global values from the project"): what a global reads until a system sets it.
inline constexpr const char* kShaderGlobalsFile = "shader-globals.json";
inline constexpr const char* kShaderGlobalsFormat = "jage-shader-globals";
inline constexpr std::uint32_t kShaderGlobalsVersion = 1;
inline constexpr std::size_t kMaxGlobalVectors = 1024;

enum class ShaderGlobalKind : std::uint8_t { Float, Vector, Vectors, Matrix, Texture };
struct ShaderGlobal {
    ShaderGlobalKind kind = ShaderGlobalKind::Float;
    std::vector<float> values;   // 1, 4, 4 a vector, or 16 by rows
    std::uint64_t texture = 0;
    [[nodiscard]] bool operator==(const ShaderGlobal&) const = default;
};
using ShaderGlobals = std::map<std::string, ShaderGlobal, std::less<>>;

[[nodiscard]] const char* name_of(ShaderGlobalKind kind) noexcept;
// One value as the file writes it, {"vector": [..]}; `error` names what is wrong with it.
[[nodiscard]] bool parse_shader_global(const core::json::Value& value, ShaderGlobal& out, std::string& error);
[[nodiscard]] core::json::Value shader_global_json(const ShaderGlobal& value);
// The file's text: false when it is no such document; a wrong entry is an issue and the others stand.
[[nodiscard]] bool parse_shader_globals(std::string_view text, ShaderGlobals& out, std::vector<std::string>& issues);
[[nodiscard]] std::string shader_globals_text(const ShaderGlobals& globals);
// The project folder's file; no file is no value and no issue.
[[nodiscard]] ShaderGlobals read_shader_globals(std::string_view project_folder, std::vector<std::string>& issues);
// Sets one value; a texture goes through `bind_texture`, which answers false when it cannot.
using BindGlobalTexture = std::function<bool(Renderer&, std::string_view name, std::uint64_t texture)>;
bool apply_shader_global(Renderer& renderer, std::string_view name, const ShaderGlobal& value, const BindGlobalTexture& bind_texture);

}  // namespace jage::renderer
