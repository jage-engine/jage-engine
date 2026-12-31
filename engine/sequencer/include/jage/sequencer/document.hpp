#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/types.hpp"

namespace jage::assets { class Database; }

namespace jage::sequencer {

struct SequenceAssetTag { static constexpr std::string_view name = "sequence"; };
using SequenceRef = schema::AssetRef<SequenceAssetTag>;
inline constexpr std::int64_t kDocumentVersion = 1;
inline constexpr std::size_t kMaxDocumentBytes = 16 * 1024 * 1024;
inline constexpr unsigned kMaxSequenceDepth = 8;

struct Document {
    core::json::Value root;
    std::vector<std::size_t> tracks;  // playable indices into root.tracks, including no failed track
    std::vector<std::string> issues;
    [[nodiscard]] std::int64_t duration_ns() const noexcept;
};

// Returns the checked source path for an asset id, empty for an absent asset.
using ResolveAsset = std::function<std::string(std::uint64_t)>;

[[nodiscard]] bool load_document(std::string_view bytes, std::string_view file, Document& out, std::string& error,
                                 const ResolveAsset& resolve = {});
[[nodiscard]] bool load_asset(assets::Database& database, SequenceRef asset, Document& out, std::string& error);
[[nodiscard]] std::string write_document(const Document& document);
[[nodiscard]] bool read_prefab(std::string_view checked_path, std::string& name, std::string& error);
[[nodiscard]] bool read_source(std::string_view path, std::string& bytes, std::string& error);

}  // namespace jage::sequencer
