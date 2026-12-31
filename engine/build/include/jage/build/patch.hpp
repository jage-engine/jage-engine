#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"

// The chunk-delta patch estimator with the patch budgets as a gate (manual 28).
namespace jage::build {

// One file of a build as the patcher sees it: its size and the hashes of its chunks.
struct ChunkedFile {
    std::string path;
    std::string cls;  // runtime, code, content, meta (from the manifest; "" outside one)
    std::uint64_t size = 0;
    core::Sha256 hash;
    std::vector<core::Sha256> chunks;
    std::vector<std::uint64_t> weak;  // per chunk its rolling sum, by which the chunk is found at another offset; empty: not known
};
// A content file of the build's manifest: which package holds it, in which pack file.
struct ContentRef {
    std::string path, hash, pack;
    std::uint64_t size = 0;
    std::uint64_t offset = 0;  // of its package in the pack
    std::uint64_t stored = 0;
    std::uint32_t block = 0;
};
// One derived content blob of a build: which deriver and version made it, from which source inputs.
struct DerivationRef {
    std::string path;
    std::string deriver;
    std::uint32_t version = 0;
    std::vector<std::string> inputs;  // sorted canonical source paths
    std::string hash;
    std::uint64_t size = 0;
};
struct ChunkIndex {
    std::uint64_t chunk = 0;
    std::string platform, build_id;
    std::vector<ChunkedFile> files;       // sorted by path
    std::vector<ContentRef> content;      // sorted by path
    std::vector<DerivationRef> derivations;  // sorted by path
    bool derivations_listed = false;         // false: of an engine that recorded none, so an empty list says nothing
};

// A build folder, or a chunk index written by `jage patch index` (a few KB instead of the build).
[[nodiscard]] bool index_build(std::string_view path, std::uint64_t chunk, ChunkIndex& out, std::string& error);
// Both builds of an estimate; two build folders read only the files their manifests list with different hashes (jage build --base).
[[nodiscard]] bool index_builds(std::string_view base, std::string_view next, ChunkIndex& base_index, ChunkIndex& next_index, std::string& error);
[[nodiscard]] core::json::Value index_json(const ChunkIndex& index);
[[nodiscard]] bool index_from_json(const core::json::Value& v, ChunkIndex& out, std::string& error);

struct FileDelta {
    std::string path, cls;
    std::uint64_t download = 0;  // new chunks, rounded as the patcher fetches them
    std::uint64_t rewrite = 0;   // what the client writes to disk: the whole file when anything in it changed
    std::uint64_t chunks = 0, changed_chunks = 0;
    bool added = false, removed = false;
};
// A package whose bytes stayed the same but moved inside its pack, so chunks of it are new to the patcher.
struct PackageShift { std::string pack, path; std::uint64_t download = 0; };
struct PackDelta { std::string name, file; std::uint64_t download = 0, changed_packages = 0, shifted_packages = 0; };
// One derived content blob whose output changed between builds or is predicted to change under a deriver bump.
struct DerivationDelta {
    std::string deriver;
    std::uint32_t before_version = 0;
    std::uint32_t after_version = 0;
    std::string before_path;
    std::string after_path;
    std::string before_hash;
    std::string after_hash;
    std::uint64_t bytes = 0;
    std::vector<std::string> inputs;  // sorted canonical source paths affected
};

// A store's patch rules: Steam's budgets per class of change, or a platform's one limit on any patch (its port names it).
struct Store {
    std::uint64_t patch_limit = std::uint64_t{1} << 30;  // any patch
    bool steam_rules = true;
    bool any_offset = false;  // the patcher keeps a base chunk it finds at any byte offset of the new file, as SteamPipe does
    [[nodiscard]] static Store steam() noexcept { return Store{std::uint64_t{1} << 30, true, true}; }
    [[nodiscard]] static Store limited(std::uint64_t limit) noexcept { return Store{limit, false}; }
};
struct Budget {
    std::string name;   // code-only, content, runtime, any
    std::uint64_t limit = 0;
    std::uint64_t measured = 0;
    bool applies = false;
};

// Estimator inputs captured alongside the report so every patch measurement records what was compared.
struct PatchInput {
    std::string base_build_id, next_build_id;
    std::string platform;
    std::uint64_t chunk = 0;
    std::uint64_t base_files = 0, next_files = 0;
    std::uint64_t patch_limit = 0;
    bool steam_rules = true;
    bool any_offset = false;
    bool next_from_folder = false;
};

struct PatchReport {
    static constexpr std::uint64_t kCodeModulePatchBudget = 20 * 1000 * 1000;  // 20 MB decimal on Steam
    PatchInput input;
    std::uint64_t chunk = 0;
    std::uint64_t download = 0, rewrite = 0;
    std::uint64_t runtime = 0, code = 0, content = 0, meta = 0;  // download by class
    std::uint64_t changed_content = 0;  // plain bytes of the packages whose hash changed
    std::vector<FileDelta> files;       // every file with a delta, largest first
    std::vector<PackDelta> packs;
    std::vector<PackageShift> shifted;
    std::vector<std::string> changed_packages;  // content paths whose package hash changed
    std::vector<DerivationDelta> changed_derivations;
    std::vector<std::string> affected_inputs;   // sorted unique source inputs of changed derivations
    std::vector<Budget> budgets;
    std::vector<std::string> notes;     // why a file was counted on the fixed grid although the store keeps chunks at any offset
    bool within_budget = true;
    [[nodiscard]] bool code_only_ok(std::uint64_t max_bytes = kCodeModulePatchBudget, std::string* reason = nullptr) const;
    static constexpr std::uint64_t kEngineOnlyPatchBudget = 50ull * 1000 * 1000;  // decimal, the runtime and the manifest
    [[nodiscard]] bool engine_only_ok() const noexcept;
    [[nodiscard]] core::json::Value json() const;
    [[nodiscard]] std::string text() const;  // the build log's form
};

// Estimates the patch from `base` to `next`; `next_build` is the folder whose packs give the per-package view (empty: none).
[[nodiscard]] bool estimate_patch(const ChunkIndex& base, const ChunkIndex& next, std::string_view next_build, Store store, PatchReport& out, std::string& error);
// Predicts the content delta and affected inputs of an engine update declaring changed derivers against a saved release index;
// an error for a base without the list and for a name neither this engine's derivers() nor the base has.
[[nodiscard]] bool predict_derivation_delta(const ChunkIndex& base, std::span<const std::string> changed_derivers, Store store, PatchReport& out, std::string& error);
[[nodiscard]] bool parse_store(std::string_view text, Store& out) noexcept;  // "steam", a limit in bytes, or a port's store from its platform data

}  // namespace jage::build
