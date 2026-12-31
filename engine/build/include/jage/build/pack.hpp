#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

// Pack files (manual 28): hash-addressed packages on the patcher's chunks, one table at the end, a map plus a lookup.
namespace jage::build {

inline constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
inline constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;
// A version 2 or newer pack hashes its package region in chunks of this size; the hashes follow the entries in its table.
inline constexpr std::uint64_t kVerifyChunk = std::uint64_t{64} << 10;
using PackKey = std::array<std::uint8_t, 32>;

enum class Compression : std::uint8_t { None = 0, Deflate = 1 };
[[nodiscard]] std::string_view compression_name(Compression c) noexcept;
[[nodiscard]] bool parse_compression(std::string_view text, Compression& out) noexcept;

// One package of a pack: a shipped file's bytes, addressed by the SHA-256 of its plain form.
struct PackEntry {
    core::Sha256 hash;
    std::uint64_t offset = 0;  // the stored bytes in the pack
    std::uint64_t stored = 0;
    std::uint64_t size = 0;    // the plain bytes
    Compression compression = Compression::None;
    bool encrypted = false;
    std::uint32_t block = 0;
    std::uint32_t head_index = 0;  // one-based in the table of heads
    bool is_head = false;
};

struct PackRange {
    std::uint64_t offset, size;
};

struct PackBlock {
    std::uint64_t offset = 0, size = 0;
    std::span<const PackEntry> parts;  // pack offsets in read order, owned by the pack
    // One byte per part, nonzero for a part still missing.
    [[nodiscard]] std::vector<PackRange> ranges(std::span<const std::uint8_t> wanted) const;
};

struct PackageInput {
    core::Sha256 hash;  // of `plain`
    std::span<const std::uint8_t> plain;
    Compression compression = Compression::None;
    const std::vector<std::uint8_t>* deflated = nullptr;  // the deflated bytes when the caller has them already
    std::uint32_t block = 0;
    std::uint64_t minimum_offset = 0;
    const PackageInput* head = nullptr;
};

// Whether a package of `size` stored bytes owns its chunks: it has `align_from` bytes or more (0: one chunk or more).
[[nodiscard]] constexpr bool package_aligns(std::uint64_t size, std::uint64_t chunk, std::uint64_t align_from) noexcept { return chunk != 0 && size >= (align_from == 0 ? chunk : align_from); }

// A package's start after `offset`: the next chunk boundary when it owns its chunks or (align_from 0) would straddle one; any other follows the one before.
[[nodiscard]] std::uint64_t package_offset(std::uint64_t offset, std::uint64_t size, std::uint64_t chunk, std::uint64_t align_from = 0) noexcept;

// The bytes of a version 2 or newer table: the entries and one chunk hash per kVerifyChunk of the region before it.
[[nodiscard]] std::uint64_t pack_table_bytes(std::uint64_t entries, std::uint64_t table_offset) noexcept;

// The table's start after the packages: the next chunk boundary, or the next `align` boundary while the packages fill no chunk.
[[nodiscard]] constexpr std::uint64_t pack_table_offset(std::uint64_t end, std::uint64_t chunk, std::uint64_t align = 0) noexcept {
    const std::uint64_t to = align == 0 || align >= chunk || end >= chunk ? chunk : align;
    return to == 0 || end % to == 0 ? end : end + (to - end % to);
}

// The packages in order by `package_offset` on `align` boundaries (0: the chunk's), the table at `pack_table_offset`; `key` seals each with XChaCha20-Poly1305.
[[nodiscard]] std::vector<std::uint8_t> write_pack(std::span<const PackageInput> packages, std::uint64_t chunk, const PackKey* key, std::vector<PackEntry>& entries, std::uint64_t align_from = 0,
                                                   std::uint64_t align = 0);

// A pack on disk, mapped, its table checked; v2 adds chunk hashes, v3 authenticates the stored form, v4 adds blocks and heads.
class Pack {
public:
    Pack();
    ~Pack();
    Pack(Pack&&) noexcept;
    Pack& operator=(Pack&&) noexcept;
    [[nodiscard]] bool open(std::string_view path, std::string& error);
    [[nodiscard]] bool open_bytes(std::span<const std::uint8_t> bytes, std::string& error);  // a pack in memory, which must outlive this
    [[nodiscard]] const PackEntry* find(const core::Sha256& hash) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::span<const PackEntry> entries() const noexcept JAGE_LIFETIMEBOUND { return entries_; }
    [[nodiscard]] std::span<const std::uint8_t> stored(const PackEntry& e) const noexcept { return bytes_.subspan(static_cast<std::size_t>(e.offset), static_cast<std::size_t>(e.stored)); }
    // The plain bytes, decrypted with `key`, inflated and checked against the package's hash at every read. The chunks stay the background
    // check's; a read that fails hashes those under the package, so the error names the one that differs and its offset.
    [[nodiscard]] bool read_range(const PackEntry& entry, const PackKey* key, std::uint64_t offset, std::size_t count,
                                  std::vector<std::uint8_t>& out, std::string& error) const;
    [[nodiscard]] bool read(const PackEntry& e, const PackKey* key, std::vector<std::uint8_t>& out, std::string& error) const;
    [[nodiscard]] const PackEntry* head(const PackEntry& body) const noexcept JAGE_LIFETIMEBOUND;
    struct HeadRead { const PackEntry* entry; std::vector<std::uint8_t>* out; };
    [[nodiscard]] bool read_heads(std::span<const HeadRead> requests, const PackKey* key, std::string& error) const;
    [[nodiscard]] PackBlock block(const PackEntry& entry) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool read_part(const PackEntry& entry, std::span<const std::uint8_t> stored_part, const PackKey* key, std::vector<std::uint8_t>& out, std::string& error) const;
    void read_ahead(const PackRange& range) const noexcept;  // the system reads it into its file cache; nothing waits
    [[nodiscard]] std::uint64_t chunk() const noexcept { return chunk_; }
    [[nodiscard]] std::uint64_t table_offset() const noexcept { return table_offset_; }
    [[nodiscard]] std::uint64_t size() const noexcept { return bytes_.size(); }
    [[nodiscard]] const core::Sha256& table_hash() const noexcept JAGE_LIFETIMEBOUND { return table_hash_; }
    [[nodiscard]] std::uint32_t version() const noexcept { return version_; }
    [[nodiscard]] std::uint64_t table_bytes() const noexcept { return bytes_.size() - table_offset_; }  // the table and the footer, hashed at open
    // Chunk hashes of a version 2 or newer pack; chunk i covers [i * kVerifyChunk, min((i + 1) * kVerifyChunk, table_offset)).
    [[nodiscard]] std::size_t chunk_count() const noexcept { return chunks_.size(); }
    [[nodiscard]] bool chunk_verified(std::size_t i) const noexcept;
    // One chunk: `hashed` is its size when this call checked it, 0 when one before had.
    [[nodiscard]] bool verify_chunk(std::size_t i, std::uint64_t& hashed, std::string& error) const;
    [[nodiscard]] std::uint64_t read_packages() const noexcept;       // packages the reads handed over, each once
    [[nodiscard]] std::uint64_t read_bytes() const noexcept;          // their stored bytes
    [[nodiscard]] std::uint64_t package_hash_bytes() const noexcept;  // plain bytes the reads hashed, every read

private:
    struct Checked;
    const PackEntry* part_entry(const PackEntry& entry) const noexcept JAGE_LIFETIMEBOUND;
    bool parse(std::string& error);
    [[nodiscard]] bool chunk_matches(std::size_t i, std::string& error) const;
    bool take(const PackEntry& e, std::span<const std::uint8_t> bytes, const PackKey* key, std::vector<std::uint8_t>& out, std::string& error) const;
    platform::MappedFile file_;
    std::span<const std::uint8_t> bytes_;
    std::vector<PackEntry> entries_;  // sorted by hash
    std::vector<core::Sha256> chunks_;
    std::unique_ptr<Checked> checked_;
    std::uint64_t chunk_ = 0, table_offset_ = 0;
    std::uint64_t mapped_bytes_ = 0;
    std::uint32_t version_ = 0;
    core::Sha256 table_hash_;
};

// Ed25519 over the manifest bytes (libsodium); keys and signatures as lowercase hex.
struct SigningKey {
    std::array<std::uint8_t, 32> seed{};
    [[nodiscard]] std::string public_hex() const;
    [[nodiscard]] std::string sign_hex(std::span<const std::uint8_t> message) const;
    [[nodiscard]] static SigningKey development();  // a published key: catches damage and partial patches, not tampering
    [[nodiscard]] static bool from_hex(std::string_view hex, SigningKey& out);
};
[[nodiscard]] bool verify_signature(std::string_view public_hex, std::span<const std::uint8_t> message, std::string_view signature_hex);
[[nodiscard]] bool parse_key(std::string_view hex, PackKey& out);

}  // namespace jage::build
