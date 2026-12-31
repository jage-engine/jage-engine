#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace jage::rhi::detail {

[[nodiscard]] std::string read_pipeline_list_file(const std::string& file, std::vector<std::uint8_t>& out);

}  // namespace jage::rhi::detail
