// The SPIRV-Cross boundary: compiled with exceptions because SPIRV-Cross reports every error by throwing.
#include <cstdint>
#include <cstring>
#include <exception>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <spirv_msl.hpp>

#include "jage/core/exceptions.hpp"
#include "jage/shaders/compiler.hpp"

#if !JAGE_HAS_EXCEPTIONS
#error "spirv_msl.cpp is the SPIRV-Cross exception boundary and compiles with exceptions (jage_exception_boundary)"
#endif

namespace jage::shaders {
namespace {
// Metal takes a table without a size, as the engine's handle tables, in device memory alone
void unsized_tables_in_device_memory(spirv_cross::CompilerMSL& cross) {
    const spirv_cross::ShaderResources all = cross.get_shader_resources();
    for (const auto* list : {&all.separate_images, &all.separate_samplers, &all.sampled_images, &all.storage_images, &all.storage_buffers, &all.uniform_buffers, &all.acceleration_structures})
        for (const spirv_cross::Resource& r : *list) {
            const spirv_cross::SPIRType& type = cross.get_type(r.type_id);
            const bool unsized = !type.array.empty() && type.array_size_literal.back() && type.array.back() == 0;
            if (unsized) cross.set_argument_buffer_device_address_space(cross.get_decoration(r.id, spv::DecorationDescriptorSet), true);
        }
}
}  // namespace

bool spirv_to_metal(std::span<const std::uint8_t> spirv, std::string& msl, std::string& diagnostics) {
    if (spirv.size() % 4 != 0 || spirv.empty()) { diagnostics = "SPIR-V size is not a multiple of four"; return false; }
    try {
        std::vector<std::uint32_t> words(spirv.size() / 4);
        std::memcpy(words.data(), spirv.data(), spirv.size());
        spirv_cross::CompilerMSL cross(std::move(words));
        spirv_cross::CompilerMSL::Options opts;
        opts.set_msl_version(3, 0);
        opts.argument_buffers = true;
        opts.argument_buffers_tier = spirv_cross::CompilerMSL::Options::ArgumentBuffersTier::Tier2;
        cross.set_msl_options(opts);
        unsized_tables_in_device_memory(cross);
        msl = cross.compile();
        return true;
    } catch (const spirv_cross::CompilerError& e) {
        diagnostics = std::string("SPIRV-Cross: ") + e.what();
        return false;
    } catch (const std::exception& e) {
        diagnostics = std::string("SPIRV-Cross: ") + e.what();
        return false;
    } catch (...) {
        diagnostics = "SPIRV-Cross: an exception of an unknown type";
        return false;
    }
}

}  // namespace jage::shaders
