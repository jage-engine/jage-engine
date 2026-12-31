#include "jage/core/engine_part.hpp"

#include <atomic>

namespace jage::core {
namespace {
std::atomic<bool (*)(std::string_view)> g_lacks{nullptr};
std::atomic<bool (*)(std::string_view, std::string&)> g_fetch{nullptr};
std::atomic<std::string (*)(std::string_view)> g_repair{nullptr};
}  // namespace

void set_engine_part_provider(const EnginePartProvider& provider) noexcept {
    g_lacks.store(provider.lacks);
    g_fetch.store(provider.fetch);
    g_repair.store(provider.repair);
}

bool fetch_engine_part(std::string_view part, std::string& error) {
    error.clear();
    const auto fetch = g_fetch.load();
    return fetch != nullptr && fetch(part, error);
}

bool lacks_engine_part(std::string_view part) {
    const auto lacks = g_lacks.load();
    return lacks != nullptr && lacks(part);
}

std::string engine_part_repair(std::string_view part) {
    const auto repair = g_repair.load();
    return repair != nullptr ? repair(part) : "jage engine part install " + std::string(part);
}

}  // namespace jage::core
