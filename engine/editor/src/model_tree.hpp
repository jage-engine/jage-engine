#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"

namespace jage::editor {

// An imported model from its intermediate, on any thread; false: `error` says what to do about it.
[[nodiscard]] bool read_imported_model(const assets::AssetRecord& record, assets::Model& model, std::string& error);
// The model's nodes as one entity a document takes: the root `ids`[0] without components, node i below it as `ids`[i + 1].
[[nodiscard]] core::json::Value model_tree(const assets::AssetRecord& record, const assets::Model& model, std::span<const std::uint32_t> ids, const std::string& name, std::vector<std::string>& warnings);

}  // namespace jage::editor
