#pragma once
// While one lives, everything that loads is told that `bytes` are free, whatever the machine has.
#include <cstdint>
#include <memory>
#include <optional>

#include "jage/renderer/load_room.hpp"

namespace jage::test {
struct FreeMemory {
    explicit FreeMemory(std::uint64_t bytes) { renderer::LoadRoom::set_free_for_test(bytes); }
    ~FreeMemory() { renderer::LoadRoom::set_free_for_test({}); }
    FreeMemory(const FreeMemory&) = delete;
    FreeMemory& operator=(const FreeMemory&) = delete;
};
inline std::shared_ptr<renderer::LoadRoom> room_of(std::uint64_t bytes) {
    return std::make_shared<renderer::LoadRoom>([bytes] { return std::optional<std::uint64_t>(bytes); });
}
}  // namespace jage::test
