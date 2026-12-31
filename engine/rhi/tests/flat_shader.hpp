#pragma once
// rhi/flat.slang's entries as the shader cache holds them, made on a device under their derivation keys.
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::rhi::testing {

// `entry` of rhi/flat.slang (or of `source`, which imports from rhi/) compiled for `target` and made on `dev`; `code` takes the compiled code when given.
inline std::unique_ptr<ShaderObject> flat_shader(Device& dev, shaders::Target target, const char* entry, ShaderStage stage, std::vector<ShaderBinding>& bindings,
                                                 std::vector<std::uint8_t>* code = nullptr, const std::string& source = {}) {
    const std::string lib = platform::join(shaders::engine_library_path(), "rhi");
    shaders::CompileRequest req;
    req.source_path = source.empty() ? platform::join(lib, "flat.slang") : source;
    req.search_paths.push_back(lib);
    const std::string normal = platform::normalize(source);
    if (!source.empty()) req.search_paths.emplace_back(platform::parent_path(normal));
    req.entry = entry;
    req.stage = stage == ShaderStage::Vertex ? shaders::Stage::Vertex : shaders::Stage::Fragment;
    req.target = target;
    const shaders::CompileResult res = shaders::compile(req);
    if (!res.ok) {
        const std::string_view file = platform::file_name(req.source_path), name = shaders::target_name(target);
        std::printf("    %.*s %s does not compile for %.*s: %s\n", static_cast<int>(file.size()), file.data(), entry, static_cast<int>(name.size()), name.data(), res.diagnostics.c_str());
        return nullptr;
    }
    // a binding's name is a view: the names outlive the compile result here
    static std::deque<std::string> names;
    const auto kind = [](shaders::BindingKind k) {
        switch (k) {
            case shaders::BindingKind::ConstantBuffer: return BindingKind::ConstantBuffer;
            case shaders::BindingKind::Texture: return BindingKind::Texture;
            case shaders::BindingKind::Sampler: return BindingKind::Sampler;
            case shaders::BindingKind::StorageTexture: return BindingKind::StorageTexture;
            case shaders::BindingKind::PushConstant: return BindingKind::PushConstants;
            default: return BindingKind::StorageBuffer;
        }
    };
    for (const shaders::Binding& b : res.bindings) bindings.push_back(ShaderBinding{names.emplace_back(b.name), kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    if (code != nullptr) *code = res.code;
    ShaderDesc sd;
    sd.stage = stage;
    sd.code = res.code;
    sd.entry = entry;
    sd.bindings = bindings;
    sd.code_hash = res.key;
    sd.name = "flat.slang";
    return dev.create_shader(sd);
}

}  // namespace jage::rhi::testing
