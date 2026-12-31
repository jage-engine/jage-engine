#pragma once
// jage build's Metal libraries: the Metal shaders of a macOS client compiled by Apple's toolchain at build time (manual 28, "Metal libraries").
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/exporter.hpp"
#include "jage/rhi/metal_set.hpp"

namespace jage::build {

using rhi::kMetalSetFile;
using rhi::kMetalSetStore;
using rhi::kMetalSetVersion;
using rhi::metal_set_folder;
using rhi::metal_set_text;
using rhi::MetalSet;
using rhi::MetalSetLibrary;
using rhi::parse_metal_set;
using rhi::read_metal_set;
using rhi::read_metal_set_store;
using rhi::restore_metal_library;

struct MetalToolchain {
    std::string metal;           // the compiler, as `xcrun -f metal` found it; empty with `missing`: only `shipped` answers
    std::string identity;        // the first line of `metal --version`: part of each library's key
    std::string minimum_system;  // the player's LSMinimumSystemVersion
    std::string install;         // what a person does about a missing one: Xcode itself, or its component alone
    std::string target;          // the target flag in place of -mmacosx-version-min (an iOS client's -mios-version-min=18.0); empty: macOS
    std::string missing;         // why this machine has no compiler
    bool keep_source = false;    // a development build without one: a shader no library answers stays source, which the system compiles at the first start
    MetalSet shipped;
};

// Libraries a step shipped, those the engine brought, those it compiled rather than took from the cache, the cache files it used,
// and the names of the shaders `keep_source` left as source.
struct MetalCount {
    std::size_t libraries = 0, shipped = 0, compiled = 0;
    std::vector<std::string> sources;
    std::vector<std::string> files;
};

// Builds whose libraries the cache keeps: an entry no build of the last four used is removed by `sweep_metal_cache`.
inline constexpr std::size_t kMetalCacheBuilds = 4;

// The developer folder this Mac's tools come from (`xcode-select -p`): an Xcode's or the Command Line Tools'; false where there is none.
bool developer_folder(std::string& folder);
// Whether that folder holds this tool; asked before Apple's git and xcrun, which open a window that offers the tools on a Mac without them.
[[nodiscard]] bool has_developer_tool(std::string_view tool);
// "2 shaders of this game are not among those the engine brings compiled (<names>)", the first three by name.
[[nodiscard]] std::string uncompiled_shaders(const std::vector<std::string>& names);
// The toolchain `xcrun` finds; false with an error naming `xcodebuild -downloadComponent MetalToolchain` where the component is missing.
bool find_metal_toolchain(std::string_view xcrun, std::string_view minimum_system, MetalToolchain& out, std::string& error);
// Writes `made`, each library by its key (rhi::metal_library_key), as one store and set.json into `out`; sorted by key, so two runs write the same bytes.
bool write_metal_libraries(const std::map<std::string, std::vector<std::uint8_t>, std::less<>>& made, std::string_view identity, std::string_view out, std::string& error);
// Whether `folder` holds a set of `identity` with the libraries of `keys` and no others, and a store whose bytes are the ones set.json names.
bool is_whole_metal_set(std::string_view folder, std::string_view identity, std::span<const std::string> keys);
// The same for the libraries each `<cache>/metal`'s last build used; `out` is a new or empty folder, or one that holds a set of the same compiler, whose libraries stay in it.
bool write_metal_set(std::span<const std::string> caches, std::string_view identity, std::string_view out, std::size_t& libraries, std::string& error);
// The library of each source, in order: from the engine's set, else from `cache` under the hash of the toolchain, the arguments and the text (a damaged entry is compiled
// again), else compiled into it on `threads` threads (0: the machine's). The first failure stops the compiles; `names` name the sources in it.
bool metal_libraries(const MetalToolchain& toolchain, std::span<const std::span<const std::uint8_t>> sources, std::span<const std::string> names, std::string_view cache, unsigned threads,
                     std::vector<std::vector<std::uint8_t>>& libraries, MetalCount& count, std::string& error);
// The census entries' step of a Metal client: each source compiled into its library through `cache`/metal (one already a library stays), counted into `count`.
[[nodiscard]] StageLibraries metal_stage_libraries(const MetalToolchain& toolchain, MetalCount& count);
// Records the files this build used in `cache`'s list of builds and removes every library no build of the last kMetalCacheBuilds used.
bool sweep_metal_cache(std::string_view cache, const std::vector<std::string>& used, std::string& error);

}  // namespace jage::build
