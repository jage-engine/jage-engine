// What a removed device's records say, as plain data: the markers around the operation a list stopped at and how the card ended (manual 08, "Device loss").
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace jage::rhi {

inline constexpr std::uint32_t kMarkerOpens = 1, kMarkerCloses = 2;  // D3D12_AUTO_BREADCRUMB_OP's numbers; every other operation is work

struct RecordedList {
    std::span<const std::uint32_t> operations;                      // the kept ones, operation n at n % size: a list longer than that lost its first ones
    std::uint32_t recorded = 0;                                     // every operation of the list
    std::span<const std::pair<std::uint32_t, std::string>> names;  // each marker's name by the operation that opened it, ascending; may be empty
};

struct StoppedIn {
    std::string at;                  // the innermost open marker with those around it, empty with none
    std::vector<std::string> after;  // the markers that open later, in order
};

// The names around operation `stopped` of a list and of at most `most` markers after it.
[[nodiscard]] StoppedIn open_markers(const RecordedList& list, std::uint32_t stopped, std::size_t most);

enum class CardEnd : std::uint8_t { Untold, Hung, Fault, PageFault };

// How the card ended and where, one line each: `address` is the page fault's, 0 where the driver gave none.
[[nodiscard]] std::vector<std::string> card_end_lines(CardEnd end, std::uint64_t address);

}  // namespace jage::rhi
