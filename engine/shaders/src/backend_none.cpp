// No compiler behind a cache miss: a built game's player and a cache-only engine build serve the precompiled entries and the cache only (manual 07).
#include "backend.hpp"

namespace jage::shaders {

namespace backend {
bool present() noexcept { return false; }
void withhold(bool) noexcept {}
void release() noexcept {}
void enter_batch() noexcept {}
void leave_batch() noexcept {}
void release_thread() noexcept {}
void compile(const Miss&, CompileResult& r) { r.diagnostics = "this program carries no shader compiler"; }
bool check(const Miss&, CompileResult& r) { r.diagnostics = "this program carries no shader compiler"; return false; }
std::shared_ptr<slang_boundary::Sessions> open_sessions() { return {}; }
}  // namespace backend

std::vector<NonUniformAccess> find_non_uniform_resource_indexing(std::span<const std::uint32_t>, bool& ok) {
    ok = false;  // the pass reads SPIR-V with the headers of the Slang build
    return {};
}

bool spirv_to_metal(std::span<const std::uint8_t>, std::string& msl, std::string& diagnostics) {
    msl.clear();
    diagnostics = "SPIRV-Cross is not part of a program without the shader compiler";
    return false;
}

bool validate_spirv(std::span<const std::uint8_t>, std::string& diagnostics) {
    diagnostics = "the SPIR-V validator is not part of a program without the shader compiler";
    return false;
}

}  // namespace jage::shaders
