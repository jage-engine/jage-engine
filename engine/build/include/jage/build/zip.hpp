#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/file.hpp"

// The deterministic zip of an APK and of an export package, and its reader over untrusted bytes (manual 28, "Android", "Export packages").
namespace jage::build {

// A stored or deflated zip entry, written in the order given, with the DOS date 1981-01-01 00:00 and no extra field.
struct ZipEntry {
    std::string name;
    std::vector<std::uint8_t> data;
    bool deflate = false;
    bool executable = false;  // written as a Unix file of mode 0755, which unzip restores; every other entry has no host attributes
};
[[nodiscard]] bool write_zip(std::span<const ZipEntry> entries, std::vector<std::uint8_t>& out, std::string& error);

// An entry deflated once for every archive that holds it: write_zip over the same entries packed gives the same bytes.
struct PackedZipEntry {
    std::string name;
    std::vector<std::uint8_t> body;  // deflated, or the bytes themselves
    std::uint64_t size = 0;
    std::uint32_t crc = 0;
    bool deflated = false, executable = false;
};
// Appends the entries packed on every worker to `out`; their bytes are released on the way.
void pack_zip_entries(std::vector<ZipEntry>&& entries, std::vector<PackedZipEntry>& out);
[[nodiscard]] bool write_zip(std::span<const PackedZipEntry* const> entries, std::vector<std::uint8_t>& out, std::string& error);

// A zip's entries below a prefix ("lib/arm64-v8a/", "assets/") as a read-only tree over the mapped file:
// a stored entry is mapped in place, a deflated one inflated at its read. Read as untrusted bytes, every count and size bounded.
class ZipTree final : public platform::MountedTree, public std::enable_shared_from_this<ZipTree> {
public:
    static constexpr std::size_t kMaxEntries = 1u << 20;
    static constexpr std::size_t kMaxName = 1024;
    [[nodiscard]] bool open(std::string_view package, std::string_view prefix, std::string& error);
    // over bytes the caller keeps alive for the tree's life
    [[nodiscard]] bool open_bytes(std::span<const std::uint8_t> package, std::string_view prefix, std::string& error);
    // over bytes the tree keeps: what was checked is what is read, whatever happens to the file they came from
    [[nodiscard]] bool open_owned(std::vector<std::uint8_t> package, std::string_view prefix, std::string& error);
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override;
    bool stat(std::string_view relative, platform::FileInfo& out) const override;
    bool list(std::string_view relative, std::vector<platform::FileInfo>& out) const override;
    bool map(std::string_view relative, std::span<const std::uint8_t>& bytes, std::shared_ptr<const void>& keep) const override;
    void unload(std::span<const std::uint8_t> bytes) const noexcept override;  // the mapped package's pages; nothing over bytes
    void read_ahead(std::span<const std::uint8_t> bytes) const noexcept override;  // the same pages, asked for ahead of their read
    // where a stored entry's bytes start in the package; false for a deflated or missing one
    [[nodiscard]] bool offset_of(std::string_view relative, std::uint64_t& offset) const;
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    // every entry's path below the prefix, sorted
    [[nodiscard]] std::vector<std::string> names() const;

private:
    struct Entry {
        std::string name;  // below the prefix
        std::uint64_t offset = 0, stored = 0, size = 0;
        bool deflated = false;
    };
    [[nodiscard]] const Entry* find(std::string_view relative) const;
    platform::MappedFile file_;
    std::vector<std::uint8_t> owned_;
    std::span<const std::uint8_t> bytes_;
    std::vector<Entry> entries_;  // sorted by name
    std::vector<std::string> directories_;  // sorted, every parent of an entry
};

}  // namespace jage::build
