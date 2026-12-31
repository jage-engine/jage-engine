#pragma once
#include <functional>
#include <memory>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/water/dry.hpp"

namespace jage::water::detail {

// Binds from the assets below `root`; `database` keeps them open for the next call and is made again for an asset it lacks.
void bind_dry_from(const std::shared_ptr<const platform::ResolvedRoot>& root, std::span<const DryAsset> wanted, std::shared_ptr<void>& database);

// Only a request still current when the worker finishes may replace the field.
std::function<void(std::shared_ptr<const DryField>)> expect_field(DryAsset asset);

// A picture's red as bytes, 255 for 1 and above.
[[nodiscard]] std::vector<std::uint8_t> red_channel(const assets::Image& image);

}  // namespace jage::water::detail
