#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace jage::assets::meshopt {

enum class Mode : std::uint8_t { Attributes, Triangles, Indices };
enum class Filter : std::uint8_t { None, Octahedral, Quaternion, Exponential };

// Decodes one EXT_meshopt_compression stream into `count` elements of `stride` bytes; false with `error` for a malformed stream or an invalid mode, filter or stride.
[[nodiscard]] bool decode(std::span<const std::uint8_t> stream, Mode mode, Filter filter, std::size_t count, std::size_t stride, std::vector<std::uint8_t>& out, std::string& error);

}  // namespace jage::assets::meshopt
