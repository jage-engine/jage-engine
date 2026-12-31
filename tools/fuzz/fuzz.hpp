#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Fuzz harnesses of the engine's parsers of untrusted bytes (manual 01, "Fuzz tests"): one file per entry point, bytes in,
// an error or a result out. With JAGE_FUZZ_LIBFUZZER a file is the LLVMFuzzerTestOneInput of its own libFuzzer executable;
// otherwise every file registers with jage_fuzz_replay, which replays its seeds as a ctest entry in every preset.
namespace jage::fuzz {

using Bytes = std::vector<std::uint8_t>;
using Run = int (*)(std::span<const std::uint8_t> input);
using Seeds = std::vector<Bytes> (*)();

struct Harness {
    const char* name = nullptr;
    Run run = nullptr;
    Seeds seeds = nullptr;  // inputs built with the engine's own writers, beside the fixture files; may be null
};

bool add(const char* name, Run run, Seeds seeds) noexcept;
[[nodiscard]] const std::vector<Harness>& harnesses() noexcept;

[[nodiscard]] Bytes bytes_of(std::string_view text);
[[nodiscard]] std::string_view text_of(std::span<const std::uint8_t> bytes) noexcept;

// A reader that returns success must return an object its callers can use: a harness states what they rely on, and a violation aborts
// the run like a sanitizer finding (a harness that asserts nothing finds only crashes).
[[noreturn]] void invariant_violated(const char* what, const char* file, int line) noexcept;

// An empty folder of this process, the same one for every input; harnesses whose reader takes a path write there. On Linux it is below /dev/shm (writes there are not synced to a disk), else below the temporary directory.
[[nodiscard]] const std::string& scratch_directory(std::string_view harness);

}  // namespace jage::fuzz

#define JAGE_FUZZ_REQUIRE(condition) \
    do { if (!(condition)) ::jage::fuzz::invariant_violated(#condition, __FILE__, __LINE__); } while (false)

#if defined(JAGE_FUZZ_LIBFUZZER)
#define JAGE_FUZZ_HARNESS(name, run_function, seeds_function)                                                       \
    extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);                              \
    extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {                             \
        return run_function(std::span<const std::uint8_t>(data, size));                                              \
    }                                                                                                                \
    [[maybe_unused]] static const ::jage::fuzz::Seeds jage_fuzz_seeds_of_##name = seeds_function
#else
#define JAGE_FUZZ_HARNESS(name, run_function, seeds_function) \
    [[maybe_unused]] static const bool jage_fuzz_registered_##name = ::jage::fuzz::add(#name, run_function, seeds_function)
#endif
