#pragma once
// Compiled shaders several machines share (manual 07, "The shared cache").
#include <atomic>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"

namespace jage::shaders {

// Where the shared entries live: the program installs one for the machine, and compiles call it from any thread. Both calls end soon after
// `stop` turns true (null: nothing stops them), and in a few seconds whatever the store does.
class SharedStore {
public:
    virtual ~SharedStore() = default;
    [[nodiscard]] virtual bool answers() = 0;  // false while it is left alone after a failure
    [[nodiscard]] virtual bool fetch(const core::Sha256& key, const std::atomic<bool>* stop, std::vector<std::uint8_t>& out) = 0;
    [[nodiscard]] virtual bool store(const core::Sha256& key, const std::atomic<bool>* stop, std::span<const std::uint8_t> bytes) = 0;
};
// The store outlives every compile; null: none, the state a program starts in.
void set_shared_store(SharedStore* store) noexcept;

// What the shared store did for this process: entries used, asked for and absent, damaged ones refused, own compiles it took.
struct SharedStats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t refused = 0;
    std::uint64_t stored = 0;
};
[[nodiscard]] SharedStats shared_stats() noexcept;

// What every key names of the pipeline: the compilers' versions, and name and SHA-256 of its sources and of the target table, a line each.
[[nodiscard]] std::string_view pipeline_inputs() noexcept;

// An entry as the store holds it: the key it answers and the SHA-256 of the cache entry's bytes before those bytes.
[[nodiscard]] std::vector<std::uint8_t> shared_entry(const core::Sha256& key, std::span<const std::uint8_t> entry);
// The cache entry's bytes; false for another key, a cut entry or a changed byte.
[[nodiscard]] bool read_shared_entry(const core::Sha256& key, std::span<const std::uint8_t> bytes, std::vector<std::uint8_t>& entry);

}  // namespace jage::shaders
