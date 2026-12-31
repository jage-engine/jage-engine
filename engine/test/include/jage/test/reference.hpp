#pragma once
#include <cstdint>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jage::test {

// The one rule of every test that compares frames with a reference file (manual 15, "Reference images").

struct ReferencePolicy {
    bool write_switch = false;  // JAGE_WRITE_REFERENCES is set
    bool ci = false;            // CI is set
    bool exact = false;         // JAGE_EXACT_REFERENCES is set: a loaded reference must hold the frames byte for byte
    std::string external_dir;   // JAGE_EXTERNAL_REFERENCE_DIR: port reference root mirroring engine/<subsystem>/tests/ref/
    [[nodiscard]] bool writes() const noexcept { return write_switch && !ci; }
};

// From the environment: JAGE_WRITE_REFERENCES, CI, JAGE_EXACT_REFERENCES and JAGE_EXTERNAL_REFERENCE_DIR.
[[nodiscard]] ReferencePolicy reference_policy();
// Maps an engine reference path into `external_root` (preserving any `engine/...` tail, else the file name).
[[nodiscard]] std::string external_reference_path(std::string_view file, std::string_view external_root);

enum class ReferenceOutcome : std::uint8_t {
    Loaded,   // `reference` holds the file: compare
    Written,  // the switch wrote the file: nothing to compare, no failure
    Missing,  // no file: the frames are beside the build, `note` names the file
    Skipped   // no GL file (`<name>.gles<ext>`): the stem is `no_gles`, nothing to compare, no failure
};

// The line of a GL reference that does not exist: tools.references holds every GL stem to its file, so the stem runs on the heap class only.
inline constexpr std::string_view kNoGlesReason = "no_gles: the suite runs on the heap class only; renderer.floor covers the GL forms";

// True for `<name>.gles<ext>`, the OpenGL ES device's file (rhi::reference_suffix).
[[nodiscard]] bool gles_reference(std::string_view file);

struct ReferenceFetch {
    ReferenceOutcome outcome = ReferenceOutcome::Missing;
    std::string note;  // one line for the log, naming the file
};

// `<actual_dir>/<name>.actual<ext>` for the reference `<dir>/<name><ext>`: "x.d3d12.rgba" gives "x.d3d12.actual.rgba".
[[nodiscard]] std::string reference_actual_path(std::string_view file, std::string_view actual_dir);

// Safe flat file name inside JAGE_REFERENCE_DUMP: replaces '/', '\', ':' and Windows-illegal characters with '_'.
[[nodiscard]] std::string reference_dump_name(std::string_view file);
// Writes `rendered` into `dump_dir` under `reference_dump_name(file)` (suffixing .1, .2 when taken); emits one Warning naming the file on failure.
bool dump_reference(std::string_view dump_dir, std::string_view file, std::span<const std::uint8_t> rendered);

// The rule without a check, so a test can pin it; `writable` is false for a file another backend owns, which the switch leaves alone.
[[nodiscard]] ReferenceFetch fetch_reference(const ReferencePolicy& policy, std::string_view file, std::string_view actual_dir, std::span<const std::uint8_t> rendered,
                                             std::vector<std::uint8_t>& reference, bool writable);

// True in `if (load_reference(...))` and `if (read_reference(...))` when `reference` holds the file; the others leave nothing to compare.
struct ReferenceLoad {
    ReferenceOutcome outcome = ReferenceOutcome::Missing;
    explicit operator bool() const noexcept { return outcome == ReferenceOutcome::Loaded; }
};

// The reference of a test that renders the frames: loads it, writes it under the switch, or fails a check that names the file; under
// JAGE_EXACT_REFERENCES a loaded file that differs from `rendered` in any byte fails a check too.
[[nodiscard]] ReferenceLoad load_reference(std::string_view file, std::span<const std::uint8_t> rendered, std::vector<std::uint8_t>& reference, bool writable,
                                           std::source_location where = std::source_location::current());

// A reference the test only reads as the input of its own check: the file, a missing GL file skipped with its line, or a failed check that names it.
[[nodiscard]] ReferenceLoad read_reference(std::string_view file, std::vector<std::uint8_t>& reference, std::source_location where = std::source_location::current());

// What a run rendered when it is off its reference, kept beside the build and never in the source tree.
void keep_actual(std::string_view reference_file, std::span<const std::uint8_t> rendered);

// Who drew the frames a reference is compared with: the class that wrote the files, or a hardware Direct3D 12 adapter beside WARP's files.
enum class ReferenceAdapter : std::uint8_t { Writer, Hardware };

// The hardware rule: a pixel may be 8 levels off, 0.01 percent of the pixels may be farther, none beyond 32 levels.
inline constexpr int kHardwareLevels = 8, kHardwareLimit = 32;
inline constexpr std::size_t kHardwarePixelsPerMillion = 100;

struct ReferenceDifference {
    std::size_t bytes = 0;    // bytes beyond the test's levels (the larger size when the sizes differ)
    std::size_t pixels = 0;   // RGBA8 pixels with a byte beyond kHardwareLevels
    std::size_t beyond = 0;   // of those, pixels with a byte beyond kHardwareLimit
    std::size_t allowed = 0;  // the pixels the hardware rule lets be beyond kHardwareLevels in frames of this size
    bool holds = false;       // Writer: no byte beyond the levels; Hardware: pixels within allowed and none beyond
};

// RGBA8 frames against their reference by the adapter's rule (manual 15, "Reference images").
[[nodiscard]] ReferenceDifference compare_with_reference(std::span<const std::uint8_t> rendered, std::span<const std::uint8_t> reference, int levels, ReferenceAdapter adapter) noexcept;

}  // namespace jage::test
