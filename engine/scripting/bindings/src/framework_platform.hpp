#pragma once
#include "jage/framework/storage.hpp"
#include "jage/scripting/abi.h"

JAGE_FP_STRICT_BEGIN
namespace jage::framework {
struct PlatformRuntime {
    PlatformServices services;
    Storage storage;
    KeyValueStore keys{storage};
    JagePlatformFn gateway = nullptr;
    std::deque<std::pair<std::int64_t, StorageCommit>> commits;
    double elapsed = 0;
    void deliver_commits();
    void drain();
    void tick(float dt);
    void detach();
    PlatformResult call(const jage::core::json::Value& input, std::span<const std::uint8_t> bytes, JagePlatformFn provider, Bytes& output);
    void select(StorageKind kind, bool background = false);
};
}  // namespace jage::framework
JAGE_FP_STRICT_END
