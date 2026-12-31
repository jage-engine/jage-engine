// The model importer's rig-check hook, apart from the importer, so the server profile registers it without importing (manual 10).
#include <atomic>

#include "jage/assets/model.hpp"

namespace jage::assets {
namespace {
std::atomic<ModelRigCheck> g_check{nullptr};
std::atomic<std::uint32_t> g_version{0};
}  // namespace

void register_model_rig_check(ModelRigCheck check, std::uint32_t version) noexcept {
    g_check.store(check, std::memory_order_release);
    g_version.store(version, std::memory_order_release);
}

ModelRigCheck registered_model_rig_check(std::uint32_t* version) noexcept {
    if (version != nullptr) *version = g_version.load(std::memory_order_acquire);
    return g_check.load(std::memory_order_acquire);
}
}  // namespace jage::assets
