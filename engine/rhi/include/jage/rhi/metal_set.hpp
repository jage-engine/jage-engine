#pragma once
// The Metal libraries an engine brings for its own shaders, read by the device and by jage build (manual 28, "Metal libraries").
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/chunk_store.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

namespace jage::rhi {

// One library of the set: its hash and where its bytes stand in the set's store.
struct MetalSetLibrary {
    core::Sha256 hash;
    std::vector<core::ChunkRange> chunks;
};
// One chunk store and set.json, which names each library by its key, with its SHA-256 and its ranges of the store.
inline constexpr int kMetalSetVersion = 2;
inline constexpr std::string_view kMetalSetStore = "libraries.store", kMetalSetFile = "set.json", kMetalSetFormat = "jage-metal-libraries";
struct MetalSet {
    std::string folder;    // empty: the engine carries none
    std::string identity;  // the compiler that made them
    std::uint64_t store_bytes = 0;
    core::Sha256 store_hash;
    std::map<std::string, MetalSetLibrary, std::less<>> libraries;  // by key, 64 hex digits
};

// The key of a text's library, 64 hex digits: the SHA-256 of the compiler's identity, its arguments and the text. The set, jage build's cache and the device name it alike.
[[nodiscard]] std::string metal_library_key(std::string_view identity, std::span<const std::string> arguments, std::span<const std::uint8_t> text);
// The oldest macOS this program runs on ("15.0"), part of the arguments; empty on other systems.
[[nodiscard]] std::string metal_minimum_system();

// The engine's own set: share/jage/metal beside the shader library, or the folder a program names.
[[nodiscard]] std::string metal_set_folder();
void set_metal_set_folder(std::string_view folder);  // empty: the engine's own again; a device reads the folder at its first shader
// The folder's set.json read and every member checked; false where it holds none, and with `why` naming the file where it holds one of another version or one that does not read.
bool read_metal_set(std::string_view folder, MetalSet& out, std::string* why = nullptr);
// The set's store, whole: false with an error naming the file where its length or its hash is not the one set.json names.
bool read_metal_set_store(const MetalSet& set, std::vector<std::uint8_t>& store, std::string& error);
// One library of the set out of its store: false with an error naming the set where its ranges or its hash do not hold.
bool restore_metal_library(const MetalSet& set, std::span<const std::uint8_t> store, std::string_view key, std::vector<std::uint8_t>& out, std::string& error);
// set.json's text for a set, and its reading from text; the reader refuses every member that is not of its form or range.
[[nodiscard]] std::string metal_set_text(const MetalSet& set);
bool parse_metal_set(std::string_view text, MetalSet& out, std::string& error);

// A device's view of the engine's set, asked from any thread: read once, its store mapped, each library checked as it is taken.
class MetalSetLibraries {
public:
    // The library of `text`; false where the set holds none. One that does not come back whole is named once and counts as none.
    bool find(std::span<const std::uint8_t> text, std::vector<std::uint8_t>& library);

private:
    void open();
    std::once_flag opened_, damaged_;
    MetalSet set_;
    std::vector<std::string> arguments_;
    platform::MappedFile store_;
};

}  // namespace jage::rhi
