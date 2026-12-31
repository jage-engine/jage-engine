// The document importer's hook for material files, which the renderer registers (manual 15, "Names a shader does not know").
#include <atomic>

#include "jage/assets/assets.hpp"

namespace jage::assets {
namespace {
constinit std::atomic<MaterialFileCheck> g_check{nullptr};
constinit std::atomic<std::uint32_t (*)()> g_version{nullptr};
}  // namespace

bool is_material_path(std::string_view path) noexcept { return path.ends_with(".material.json") || path.ends_with(".skybox.json"); }

void register_material_file_check(MaterialFileCheck check, std::uint32_t (*version)()) noexcept {
    g_check.store(check, std::memory_order_release);
    g_version.store(version, std::memory_order_release);
}

MaterialFileCheck registered_material_file_check() noexcept { return g_check.load(std::memory_order_acquire); }

std::uint32_t material_file_check_version() noexcept {
    const auto version = g_version.load(std::memory_order_acquire);
    return version != nullptr ? version() : 0u;
}
}  // namespace jage::assets
