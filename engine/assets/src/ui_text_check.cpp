// The import's hook for stylesheets and markup files, which the UI registers (manual 13, "A fault in a sheet").
#include <atomic>

#include "jage/assets/assets.hpp"

namespace jage::assets {
namespace {
constinit std::atomic<UiTextCheck> g_check{nullptr};
constinit std::atomic<std::uint32_t (*)()> g_version{nullptr};

bool ends_with_folded(std::string_view path, std::string_view ending) noexcept {
    if (path.size() < ending.size()) return false;
    path.remove_prefix(path.size() - ending.size());
    for (std::size_t i = 0; i < ending.size(); ++i)
        if ((path[i] >= 'A' && path[i] <= 'Z' ? static_cast<char>(path[i] - 'A' + 'a') : path[i]) != ending[i]) return false;
    return true;
}
}  // namespace

bool is_ui_text_path(std::string_view path) noexcept { return ends_with_folded(path, ".uss") || ends_with_folded(path, ".uxml") || ends_with_folded(path, ".xml"); }

void register_ui_text_check(UiTextCheck check, std::uint32_t (*version)()) noexcept {
    g_check.store(check, std::memory_order_release);
    g_version.store(version, std::memory_order_release);
}

UiTextCheck registered_ui_text_check() noexcept { return g_check.load(std::memory_order_acquire); }

std::uint32_t ui_text_check_version() noexcept {
    const auto version = g_version.load(std::memory_order_acquire);
    return version != nullptr ? version() : 0u;
}
}  // namespace jage::assets
