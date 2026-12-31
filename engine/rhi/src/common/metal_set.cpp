// The engine's own Metal libraries (manual 28, "Metal libraries").
#include "jage/rhi/metal_set.hpp"

#include <atomic>
#include <memory>
#include <utility>

#if defined(__APPLE__)
#include <AvailabilityMacros.h>
#include <TargetConditionals.h>
#endif

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/json_members.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::rhi {
namespace {


struct Folder {
    std::mutex mutex;
    std::string named;
};
Folder& folder() {
    static Folder* const f = new Folder;
    return *f;
}

}  // namespace

std::string metal_library_key(std::string_view identity, std::span<const std::string> arguments, std::span<const std::uint8_t> text) {
    std::string head(identity);
    head += '\n';
    for (const std::string& a : arguments) head += a + "\n";
    core::Sha256Stream h;
    h.update(head);
    h.update(text);
    return h.finish().hex();
}

std::string metal_minimum_system() {
#if defined(__APPLE__) && TARGET_OS_OSX
    constexpr int kLeast = MAC_OS_X_VERSION_MIN_REQUIRED;
    return std::to_string(kLeast / 10000) + "." + std::to_string(kLeast / 100 % 100);
#else
    return {};
#endif
}

std::string metal_set_folder() {
    Folder& f = folder();
    const std::lock_guard lock(f.mutex);
    if (!f.named.empty()) return f.named;
    return platform::normalize(platform::join(platform::executable_directory(), "../share/jage/metal"));
}
void set_metal_set_folder(std::string_view named) {
    Folder& f = folder();
    const std::lock_guard lock(f.mutex);
    f.named = std::string(named);
}

namespace {

bool hash_of(std::string_view hex, core::Sha256& out) noexcept {
    if (hex.size() != 64) return false;
    for (std::size_t i = 0; i < 64; ++i) {
        const char c = hex[i];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return false;
        out.bytes[i / 2] = static_cast<std::uint8_t>(i % 2 == 0 ? v << 4 : out.bytes[i / 2] | v);
    }
    return true;
}

}  // namespace

std::string metal_set_text(const MetalSet& set) {
    using core::json::Value;
    core::json::Array libraries;
    for (const auto& [key, library] : set.libraries) {
        core::json::Array chunks;
        std::uint64_t bytes = 0;
        for (const core::ChunkRange& r : library.chunks) {
            chunks.emplace_back(r.offset);
            chunks.emplace_back(r.size);
            bytes += r.size;
        }
        libraries.emplace_back(core::json::Object{{"key", Value(key)}, {"sha256", Value(library.hash.hex())}, {"bytes", Value(bytes)}, {"chunks", Value(std::move(chunks))}});
    }
    const Value doc(core::json::Object{{"format", Value(kMetalSetFormat)}, {"version", Value(kMetalSetVersion)}, {"compiler", Value(set.identity)},
                                       {"store", Value(core::json::Object{{"file", Value(kMetalSetStore)}, {"bytes", Value(set.store_bytes)}, {"sha256", Value(set.store_hash.hex())}})},
                                       {"libraries", Value(std::move(libraries))}});
    return core::json::write_line(doc);
}

namespace {

// every error is what follows the file's name in a sentence
bool parse_set(std::string_view text, MetalSet& out, std::string& error) {
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr) || v.type() != core::json::Type::Object) { error = "is no JSON object"; return false; }
    if (core::json::string_or_empty(v, "format") != kMetalSetFormat) { error = "is not of the format " + std::string(kMetalSetFormat); return false; }
    std::int64_t version = 0;
    if (!core::json::int_member(v, "version", "", version, error)) return false;
    if (version != kMetalSetVersion) {
        error = "is version " + std::to_string(version) + " of the engine's Metal libraries, and this engine reads version " + std::to_string(kMetalSetVersion);
        return false;
    }
    constexpr std::string_view kStoreIs = "names a store that";
    const core::json::Value* store = v.find("store");
    const core::json::Value* libraries = nullptr;
    std::string file, hash;
    if (!core::json::string_member(v, "compiler", "", out.identity, error)) return false;
    if (out.identity.empty()) { error = "names no compiler"; return false; }
    if (store == nullptr || !core::json::object_at(*store, kStoreIs, error) || !core::json::string_member(*store, "file", kStoreIs, file, error) || !core::json::size_member(*store, "bytes", kStoreIs, out.store_bytes, error) ||
        !core::json::string_member(*store, "sha256", kStoreIs, hash, error) || !core::json::array_member(v, "libraries", "", libraries, error)) {
        if (error.empty()) error = "has no store";
        return false;
    }
    if (file != kMetalSetStore || !hash_of(hash, out.store_hash)) { error = "names a store that is not " + std::string(kMetalSetStore) + " with a SHA-256 of 64 hex digits"; return false; }
    for (const core::json::Value& entry : libraries->as_array()) {
        const std::string where = "holds library " + std::to_string(out.libraries.size()) + ", which";
        std::string key;
        std::uint64_t bytes = 0, named = 0;
        const core::json::Value* chunks = nullptr;
        MetalSetLibrary library;
        core::Sha256 key_bytes;
        if (!core::json::object_at(entry, where, error) || !core::json::string_member(entry, "key", where, key, error) || !core::json::string_member(entry, "sha256", where, hash, error) ||
            !core::json::size_member(entry, "bytes", where, bytes, error) || !core::json::array_member(entry, "chunks", where, chunks, error))
            return false;
        if (!hash_of(key, key_bytes) || !hash_of(hash, library.hash)) { error = where + " has a key or a SHA-256 that is not 64 hex digits"; return false; }
        const core::json::Array& list = chunks->as_array();
        if (list.size() % 2 != 0) { error = where + " has half a chunk range"; return false; }
        for (std::size_t i = 0; i < list.size(); i += 2) {
            if (list[i].type() != core::json::Type::Int || list[i + 1].type() != core::json::Type::Int || list[i].as_int() < 0 || list[i + 1].as_int() <= 0) { error = where + " has a chunk range that is no offset and length"; return false; }
            const core::ChunkRange r{list[i].as_uint(), list[i + 1].as_uint()};
            if (r.offset > out.store_bytes || r.size > out.store_bytes - r.offset) { error = where + " has a chunk range outside the store's " + std::to_string(out.store_bytes) + " bytes"; return false; }
            if (r.size > core::kChunkRestoreMost - named) { error = where + " names more than " + std::to_string(core::kChunkRestoreMost) + " bytes"; return false; }
            named += r.size;
            library.chunks.push_back(r);
        }
        if (named != bytes) { error = where + " names " + std::to_string(named) + " bytes in its chunks and " + std::to_string(bytes) + " as its length"; return false; }
        if (!out.libraries.emplace(std::move(key), std::move(library)).second) { error = where + " has the key of a library before it"; return false; }
    }
    return true;
}

}  // namespace

bool parse_metal_set(std::string_view text, MetalSet& out, std::string& error) {
    out = MetalSet{};
    if (parse_set(text, out, error)) return true;
    out = MetalSet{};
    if (error.starts_with(' ')) error.erase(0, 1);
    return false;
}

bool read_metal_set(std::string_view folder, MetalSet& out, std::string* why) {
    out = MetalSet{};
    const std::string file = platform::join(folder, kMetalSetFile);
    std::string text, error;
    if (!platform::read_text(file, text)) return false;
    if (!parse_metal_set(text, out, error)) {
        out = MetalSet{};
        if (why != nullptr) *why = file + " " + error;
        return false;
    }
    out.folder = std::string(folder);
    return true;
}

bool read_metal_set_store(const MetalSet& set, std::vector<std::uint8_t>& store, std::string& error) {
    const std::string file = platform::join(set.folder, kMetalSetStore);
    const std::string advice = ": jage engine verify names the way back";
    if (!platform::read_file(file, store)) { error = "cannot read " + file + ", which holds the Metal libraries the engine brings" + advice; return false; }
    if (store.size() != set.store_bytes) { error = file + " has " + std::to_string(store.size()) + " bytes and " + std::string(kMetalSetFile) + " names " + std::to_string(set.store_bytes) + advice; store.clear(); return false; }
    if (core::sha256(store) != set.store_hash) { error = file + " is damaged: its SHA-256 is not the one " + std::string(kMetalSetFile) + " names" + advice; store.clear(); return false; }
    return true;
}

bool restore_metal_library(const MetalSet& set, std::span<const std::uint8_t> store, std::string_view key, std::vector<std::uint8_t>& out, std::string& error) {
    const auto held = set.libraries.find(key);
    const std::string file = platform::join(set.folder, kMetalSetFile);
    if (held == set.libraries.end()) { error = file + " holds no library " + std::string(key); return false; }
    std::string why;
    if (!core::restore_chunks(store, held->second.chunks, held->second.hash, out, why) || !is_metal_library(out)) {
        error = "the Metal library " + std::string(key) + " of " + file + " does not come back whole (" + (why.empty() ? std::string("it is no Metal library") : why) + "): jage engine verify names the way back";
        out.clear();
        return false;
    }
    return true;
}

void MetalSetLibraries::open() {
    std::string why;
    MetalSet set;
    if (!read_metal_set(metal_set_folder(), set, &why)) {
        if (!why.empty()) core::emit(core::Severity::Warning, "rhi", "the Metal libraries the engine brings are not used: " + why);
        return;
    }
    const std::string file = platform::join(set.folder, kMetalSetStore);
    if (!store_.open(file) || store_.bytes().size() != set.store_bytes) {
        core::emit(core::Severity::Warning, "rhi", "the Metal libraries the engine brings are not used: " + file + " has not the bytes " + std::string(kMetalSetFile) + " names: jage engine verify names the way back");
        store_.close();
        return;
    }
    arguments_ = metal_compile_arguments(metal_minimum_system());
    set_ = std::move(set);
}

bool MetalSetLibraries::find(std::span<const std::uint8_t> text, std::vector<std::uint8_t>& library) {
    std::call_once(opened_, [this] { open(); });
    if (set_.libraries.empty()) return false;
    const std::string key = metal_library_key(set_.identity, arguments_, text);
    if (!set_.libraries.contains(key)) return false;
    std::string error;
    if (restore_metal_library(set_, store_.bytes(), key, library, error)) return true;
    std::call_once(damaged_, [&] { core::emit(core::Severity::Warning, "rhi", error + "; the system compiles the text instead"); });
    return false;
}

}  // namespace jage::rhi
