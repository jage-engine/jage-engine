#pragma once
// An import's result as one blob, so a warm cache server serves a fresh checkout.
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::assets {

inline char fold(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

class IntermediateFolders {
public:
    explicit IntermediateFolders(std::string root) : root_(std::move(root)) {}
    void list();
    void check(std::deque<AssetRecord>& records, std::size_t first);
private:
    std::string root_;
    std::map<std::string, std::vector<platform::FileInfo>, std::less<>> parents_;
    const std::vector<platform::FileInfo>& folders(std::string_view parent);
};

class IntermediateFiles {
public:
    [[nodiscard]] bool complete(const AssetRecord& record);
private:
    std::unordered_map<std::string, std::vector<platform::FileInfo>> folders_;
};

// Folded project-relative dependency path to its SHA-256 (nullopt when absent on disk).
using DependencySnapshot = std::map<std::string, std::optional<core::Sha256>>;

enum class VerifyStatus : std::uint8_t { Ok, Retryable, Fatal };

// Packs the files `out` lists and its result; dependencies are recorded with their content hashes.
[[nodiscard]] bool pack_intermediate(const platform::ResolvedRoot& project, const std::string& intermediate_dir, const ImportOutput& out, std::vector<std::uint8_t>& blob);
// Packs `out` using pre-verified dependency hashes (never re-reading dependency files from disk).
[[nodiscard]] bool pack_intermediate_with_hashes(const DependencySnapshot& resolved, const std::string& source_dir, const ImportOutput& out, std::vector<std::uint8_t>& blob);
// Writes the packed files into `intermediate_dir`; false when damaged or a dependency changed.
[[nodiscard]] bool unpack_intermediate(std::span<const std::uint8_t> blob, const platform::ResolvedRoot& project, const std::string& intermediate_dir, ImportOutput& out, DependencySnapshot* resolved_out = nullptr);

// The dependency list stored under an import's base key, and its reader: false for a blob that is not one or names a path outside the assets.
[[nodiscard]] std::vector<std::uint8_t> pack_index(const std::vector<std::string>& deps);
[[nodiscard]] bool unpack_index(std::span<const std::uint8_t> blob, std::vector<std::string>& deps);
// A path a pack or an index may name: it folds and stays below its folder (fold_relative); `folded` is that form.
[[nodiscard]] bool safe_relative(const std::string& name, std::string& folded);
[[nodiscard]] bool safe_relative(const std::string& name);

// Sorted unique folded paths from `deps` (skipping entries that fail safe_relative).
[[nodiscard]] std::vector<std::string> fold_dependencies(std::span<const std::string> deps);
// Reads and hashes each unique valid folded dependency once.
[[nodiscard]] DependencySnapshot snapshot_dependencies(const platform::ResolvedRoot& project, std::span<const std::string> deps);

// The key of an import's pack: the base key plus the content of the other sources it read.
[[nodiscard]] core::Sha256 intermediate_key(const core::Sha256& base, const DependencySnapshot& snapshot);
[[nodiscard]] core::Sha256 intermediate_key(const core::Sha256& base, const platform::ResolvedRoot& project, std::span<const std::string> dependencies);

// Resolves and verifies the dependency hashes of `out` against `pre` and disk observations.
[[nodiscard]] VerifyStatus resolve_output_dependencies(const DependencySnapshot& pre, const platform::ResolvedRoot& project, const ImportOutput& out,
                                                       DependencySnapshot& resolved_out, std::vector<std::string>& folded_deps_out, std::string& reason_out);

// Restores an import from the server into `stage_dir`; sets `actual_key_out` to the verified key of the unpacked dependencies.
[[nodiscard]] bool fetch_intermediate(const DerivationCache& cache, const core::Sha256& base, std::span<const std::string> known_folded,
                                      const DependencySnapshot& pre, const platform::ResolvedRoot& project, const std::string& stage_dir,
                                      ImportOutput& out, core::Sha256& actual_key_out);
// Uploads an already-packed verified blob under the key `resolved` names, and updates the base-key dependency index when needed.
void publish_intermediate_blob(const DerivationCache& cache, const core::Sha256& base, std::span<const std::string> known_folded,
                               const DependencySnapshot& resolved, std::span<const std::uint8_t> blob);

}  // namespace jage::assets
