#pragma once
#include <cstddef>
#include <cstdint>
#include <source_location>
#include <span>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::test {

// Values compared within stated bounds, and their reference files <name>.f32, .f64, .u32, .u16 and .u8 (manual 15, "Reference images").

struct Tolerance { double absolute = 0; double relative = 0; std::uint32_t ulps = 0; };  // a value passes when any bound holds
struct Mismatch { std::size_t count = 0; std::size_t worst = 0; double worst_error = 0; double actual = 0; double reference = 0; };

// The elements outside every bound; `worst` is the element farthest apart in ulps and `worst_error` that distance.
[[nodiscard]] Mismatch compare_within(std::span<const float> actual, std::span<const float> reference, Tolerance t) noexcept;
[[nodiscard]] Mismatch compare_within(std::span<const double> actual, std::span<const double> reference, Tolerance t) noexcept;

// Two sets of values of one run: a failed check that prints the count, the worst index, both values and the ulps when more than `allowed` miss.
[[nodiscard]] bool check_within(std::string_view what, std::span<const float> actual, std::span<const float> reference, Tolerance t, std::size_t allowed = 0,
                                std::source_location where = std::source_location::current());
[[nodiscard]] bool check_within(std::string_view what, std::span<const double> actual, std::span<const double> reference, Tolerance t, std::size_t allowed = 0,
                                std::source_location where = std::source_location::current());

// The values against their reference file: compared, written under JAGE_WRITE_REFERENCES (never in CI), or a failed check naming the file.
[[nodiscard]] bool check_within_reference(std::string_view file, std::span<const float> actual, Tolerance t, std::size_t allowed = 0,
                                          std::source_location where = std::source_location::current());
[[nodiscard]] bool check_within_reference(std::string_view file, std::span<const double> actual, Tolerance t, std::size_t allowed = 0,
                                          std::source_location where = std::source_location::current());

// Integer values (levels, codes, counts) within `step` of each other; `worst` is the element farthest apart and `worst_error` that distance.
[[nodiscard]] Mismatch compare_within(std::span<const std::uint8_t> actual, std::span<const std::uint8_t> reference, std::uint32_t step) noexcept;
[[nodiscard]] Mismatch compare_within(std::span<const std::uint16_t> actual, std::span<const std::uint16_t> reference, std::uint32_t step) noexcept;
[[nodiscard]] Mismatch compare_within(std::span<const std::uint32_t> actual, std::span<const std::uint32_t> reference, std::uint32_t step) noexcept;
[[nodiscard]] bool check_within(std::string_view what, std::span<const std::uint8_t> actual, std::span<const std::uint8_t> reference, std::uint32_t step,
                                std::size_t allowed = 0, std::source_location where = std::source_location::current());
[[nodiscard]] bool check_within(std::string_view what, std::span<const std::uint16_t> actual, std::span<const std::uint16_t> reference, std::uint32_t step,
                                std::size_t allowed = 0, std::source_location where = std::source_location::current());
[[nodiscard]] bool check_within(std::string_view what, std::span<const std::uint32_t> actual, std::span<const std::uint32_t> reference, std::uint32_t step,
                                std::size_t allowed = 0, std::source_location where = std::source_location::current());
[[nodiscard]] bool check_within_reference(std::string_view file, std::span<const std::uint8_t> actual, std::uint32_t step, std::size_t allowed = 0,
                                          std::source_location where = std::source_location::current());
[[nodiscard]] bool check_within_reference(std::string_view file, std::span<const std::uint16_t> actual, std::uint32_t step, std::size_t allowed = 0,
                                          std::source_location where = std::source_location::current());
[[nodiscard]] bool check_within_reference(std::string_view file, std::span<const std::uint32_t> actual, std::uint32_t step, std::size_t allowed = 0,
                                          std::source_location where = std::source_location::current());

// A reference file a test only reads: true with its values, else a failed check naming it.
[[nodiscard]] bool read_u32_reference(std::string_view file, std::vector<std::uint32_t>& out, std::source_location where = std::source_location::current());
// A reference file whose parts the test compares by its own rule: true with its values; the switch writes `actual` and returns false.
[[nodiscard]] bool read_u32_reference(std::string_view file, std::span<const std::uint32_t> actual, std::vector<std::uint32_t>& out,
                                      std::source_location where = std::source_location::current());
[[nodiscard]] bool read_u16_reference(std::string_view file, std::span<const std::uint16_t> actual, std::vector<std::uint16_t>& out,
                                      std::source_location where = std::source_location::current());
[[nodiscard]] bool read_u8_reference(std::string_view file, std::span<const std::uint8_t> actual, std::vector<std::uint8_t>& out,
                                     std::source_location where = std::source_location::current());
[[nodiscard]] bool read_f32_reference(std::string_view file, std::span<const float> actual, std::vector<float>& out,
                                      std::source_location where = std::source_location::current());

}  // namespace jage::test

JAGE_FP_STRICT_END
