#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/scene/project.hpp"

// A chunk's far-field proxies as one package (manual 41, "Far ring"): the index.json and c<x>_<z>.jagehlod files `jage hlod bake`
// wrote for it. The files stay opaque here; the renderer's side checks them, as the server profile has no HLOD reader.
namespace jage::platform { class ResolvedRoot; }

namespace jage::streaming {

inline constexpr std::uint32_t kProxyVersion = 1;
inline constexpr std::size_t kProxyHeaderBytes = 64, kProxyEntryBytes = 32;

enum class ProxyFileKind : std::uint32_t { Index = 0, Cell = 1 };
struct ProxyFile {
    ProxyFileKind kind = ProxyFileKind::Index;
    std::int32_t x = 0, z = 0;  // a cell's address
    std::span<const std::uint8_t> bytes;
};
// Views into a decoded package's bytes: the index first, then the cells ordered by x then z.
struct ProxyPackage {
    std::uint16_t x = 0, z = 0;
    core::Sha256 chunk;  // the chunk directory's SHA-256 the proxies were baked from
    std::vector<ProxyFile> files;
    [[nodiscard]] std::uint32_t cells() const noexcept { return files.empty() ? 0u : static_cast<std::uint32_t>(files.size() - 1); }
};

// <world directory>/hlod/<chunk>: where `jage hlod bake <project> <world>` writes a chunk's proxies; the project form checks it below the project now and is empty when it leaves.
[[nodiscard]] std::string proxy_folder(const scene::Project& project, std::string_view world, std::string_view chunk);
[[nodiscard]] std::string proxy_folder(std::string_view world_directory, std::string_view chunk);

// The folder's state against the chunk's directory digest: absent (no bake), stale (baked from other files), or packed into `out`.
enum class ProxyFolderState : std::uint8_t { Absent = 0, Stale = 1, Packed = 2 };
// index.json (its "chunk" digest and "cells" files) and every cell file it names; a missing file, an unnamed cell file or a
// malformed index is refused. The bytes are a pure function of the folder.
[[nodiscard]] bool pack_proxy_package(std::string_view folder, std::uint16_t x, std::uint16_t z, const core::Sha256& chunk_digest, std::vector<std::uint8_t>& out, ProxyFolderState& state, std::string& error, const platform::ResolvedRoot* root = nullptr);
// Header, table bounds and order, kinds and every file inside the bytes; views without a copy.
[[nodiscard]] bool decode_proxy_package(std::span<const std::uint8_t> bytes, ProxyPackage& out, std::string& error);

}  // namespace jage::streaming
