// Pack files (manual 28).
#include "jage/build/pack.hpp"
#include "jage/core/memory.hpp"

#include <sodium.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <set>

#include "jage/assets/image.hpp"

namespace jage::build {
namespace {

constexpr std::uint8_t kMagic[8] = {'J', 'A', 'G', 'E', 'P', 'A', 'K', '1'};
// Other bytes from zlib_deflate for the same input take a new domain: the nonce does not hold them (manual 28, "The pack format").
constexpr std::uint8_t kAadDomainV3[8] = {'J', 'A', 'G', 'E', 'P', 'A', 'K', '3'};
constexpr std::uint32_t kVersion = 4;
constexpr std::uint64_t kBlockReadGap = 256 * 1024;
constexpr std::size_t kAadBytesV3 = 8 + 1 + 8 + 32;
constexpr std::size_t kEntryBytes = 64, kFooterBytes = 64, kChunkHashBytes = 32;
constexpr std::size_t kTagBytes = crypto_aead_xchacha20poly1305_ietf_ABYTES;

void put_u32(std::vector<std::uint8_t>& o, std::uint32_t v) { for (int s = 0; s < 32; s += 8) o.push_back(static_cast<std::uint8_t>(v >> s)); }
void put_u64(std::vector<std::uint8_t>& o, std::uint64_t v) { for (int s = 0; s < 64; s += 8) o.push_back(static_cast<std::uint8_t>(v >> s)); }
std::uint32_t get_u32(const std::uint8_t* p) { std::uint32_t v = 0; for (int i = 3; i >= 0; --i) v = v << 8 | p[i]; return v; }
std::uint64_t get_u64(const std::uint8_t* p) { std::uint64_t v = 0; for (int i = 7; i >= 0; --i) v = v << 8 | p[i]; return v; }

bool hash_less(const core::Sha256& a, const core::Sha256& b) { return a.bytes < b.bytes; }

// Version 3 AEAD context: domain || compression byte || plain size (LE) || plain SHA-256 hash.
std::array<std::uint8_t, kAadBytesV3> aad_v3(const core::Sha256& hash, Compression compression, std::uint64_t plain_size) noexcept {
    std::array<std::uint8_t, kAadBytesV3> a{};
    std::memcpy(a.data(), kAadDomainV3, sizeof(kAadDomainV3));
    a[8] = static_cast<std::uint8_t>(compression);
    for (int i = 0; i < 8; ++i) a[9 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(plain_size >> (i * 8));
    std::memcpy(a.data() + 17, hash.bytes.data(), hash.bytes.size());
    return a;
}

std::array<std::uint8_t, crypto_aead_xchacha20poly1305_ietf_NPUBBYTES> nonce_for(const PackKey& key, std::span<const std::uint8_t> context) {
    const core::Sha256 mac = core::hmac_sha256(std::span<const std::uint8_t>(key), context);
    std::array<std::uint8_t, crypto_aead_xchacha20poly1305_ietf_NPUBBYTES> n{};
    std::memcpy(n.data(), mac.bytes.data(), n.size());
    return n;
}

bool sodium_ready() {
    static const bool ok = sodium_init() >= 0;
    return ok;
}

std::uint64_t chunks_of(std::uint64_t region) noexcept { return region / kVerifyChunk + (region % kVerifyChunk != 0 ? 1 : 0); }

}  // namespace

std::string_view compression_name(Compression c) noexcept { return c == Compression::Deflate ? "deflate" : "none"; }

bool parse_compression(std::string_view text, Compression& out) noexcept {
    if (text == "none") { out = Compression::None; return true; }
    if (text == "deflate") { out = Compression::Deflate; return true; }
    return false;
}

std::uint64_t package_offset(std::uint64_t offset, std::uint64_t size, std::uint64_t chunk, std::uint64_t align_from) noexcept {
    if (chunk == 0) return offset;
    const std::uint64_t into = offset % chunk;
    if (into == 0 || (!package_aligns(size, chunk, align_from) && (align_from != 0 || into + size <= chunk))) return offset;
    return offset + (chunk - into);
}

std::uint64_t pack_table_bytes(std::uint64_t entries, std::uint64_t table_offset) noexcept { return entries * kEntryBytes + chunks_of(table_offset) * kChunkHashBytes; }

std::vector<std::uint8_t> write_pack(std::span<const PackageInput> packages, std::uint64_t chunk, const PackKey* key, std::vector<PackEntry>& entries, std::uint64_t align_from,
                                     std::uint64_t align) {
    const std::uint64_t page = align == 0 ? chunk : align;
    std::vector<std::uint8_t> out;
    entries.clear();
    if (key != nullptr) (void)sodium_ready();
    std::set<std::array<std::uint8_t, 32>> written;
    const auto put = [&](const PackageInput& p) {
        std::vector<std::uint8_t> stored = p.compression != Compression::Deflate ? std::vector<std::uint8_t>(p.plain.begin(), p.plain.end()) : p.deflated != nullptr ? *p.deflated : assets::zlib_deflate(p.plain);
        if (key != nullptr) {
            std::vector<std::uint8_t> sealed(stored.size() + kTagBytes);
            unsigned long long sealed_size = 0;
            const auto aad = aad_v3(p.hash, p.compression, p.plain.size());
            const auto nonce = nonce_for(*key, aad);
            crypto_aead_xchacha20poly1305_ietf_encrypt(sealed.data(), &sealed_size, stored.data(), stored.size(), aad.data(), aad.size(), nullptr, nonce.data(), key->data());
            sealed.resize(static_cast<std::size_t>(sealed_size));
            stored = std::move(sealed);
        }
        const std::uint64_t offset = package_offset(std::max<std::uint64_t>(out.size(), p.minimum_offset), stored.size(), page, align_from);
        out.resize(static_cast<std::size_t>(offset), 0);
        out.insert(out.end(), stored.begin(), stored.end());
        // a package that owns its boundaries also ends on one, so the one behind it starts where it would without this one's last bytes
        if (package_aligns(stored.size(), page, align_from) && out.size() % page != 0) out.resize(out.size() + static_cast<std::size_t>(page - out.size() % page), 0);
        return PackEntry{p.hash, offset, stored.size(), p.plain.size(), p.compression, key != nullptr, p.block};
    };
    std::vector<const PackageInput*> unique;
    std::vector<PackEntry> heads;
    std::vector<const PackageInput*> order;
    for (const auto& p : packages) {
        if (!written.insert(p.hash.bytes).second) continue;
        unique.push_back(&p);
        if (!p.head) continue;
        if (!p.head->block || p.head->block == p.block || p.head->head || p.head->plain.empty()) return {};
        order.push_back(p.head);
    }
    // A set can span several body blocks. Put its heads together, keeping row numbers in body order.
    std::vector<std::size_t> indices;
    for (std::size_t i = 0; i < order.size(); ++i) indices.push_back(i);
    std::stable_sort(indices.begin(), indices.end(), [&](auto a, auto b) { return order[a]->block < order[b]->block; });
    heads.resize(order.size());
    for (const auto index : indices) heads[index] = put(*order[index]);
    std::uint32_t head = 0;
    for (const auto* p : unique) {
        entries.push_back(put(*p));
        if (p->head) entries.back().head_index = ++head;
    }
    // the table starts on a chunk boundary once the packages fill a chunk, so a changed table shares no chunk with them
    const std::uint64_t table = pack_table_offset(out.size(), chunk, page);
    out.resize(static_cast<std::size_t>(table), 0);
    std::sort(entries.begin(), entries.end(), [](const PackEntry& a, const PackEntry& b) { return hash_less(a.hash, b.hash); });
    const auto row = [&](const PackEntry& e) {
        out.insert(out.end(), e.hash.bytes.begin(), e.hash.bytes.end());
        put_u64(out, e.offset);
        put_u64(out, e.stored);
        put_u64(out, e.size);
        out.push_back(static_cast<std::uint8_t>(e.compression));
        out.push_back(e.encrypted ? 1 : 0);
        put_u32(out, e.block);
        out.push_back(e.head_index ? 1 : 0);
        out.push_back(0);
    };
    for (const auto& e : entries) row(e);
    head = 0;
    for (auto& e : entries) if (e.head_index) {
        row(heads[e.head_index - 1]);
        e.head_index = ++head;
    }
    for (std::uint64_t at = 0; at < table; at += kVerifyChunk) {
        const core::Sha256 h = core::sha256(std::span<const std::uint8_t>(out.data() + at, static_cast<std::size_t>(std::min(kVerifyChunk, table - at))));
        out.insert(out.end(), h.bytes.begin(), h.bytes.end());
    }
    const core::Sha256 table_hash = core::sha256(std::span<const std::uint8_t>(out.data() + table, out.size() - static_cast<std::size_t>(table)));
    out.insert(out.end(), std::begin(kMagic), std::end(kMagic));
    put_u32(out, !heads.empty() || std::ranges::any_of(entries, [](const auto& e) { return e.block != 0; }) ? kVersion : 3);
    put_u32(out, static_cast<std::uint32_t>(entries.size()));
    put_u64(out, table);
    put_u64(out, chunk);
    out.insert(out.end(), table_hash.bytes.begin(), table_hash.bytes.end());
    return out;
}

namespace {
std::atomic<std::uint64_t> g_packs_mapped_bytes{0};
}  // namespace

struct Pack::Checked {
    std::vector<PackEntry> parts, heads;
    std::unique_ptr<std::atomic<std::uint64_t>[]> bits, read;  // a bit a chunk, a bit a package
    std::atomic<std::uint64_t> packages{0}, bytes{0}, package_bytes{0};
};

Pack::Pack() = default;
Pack::~Pack() {
    if (mapped_bytes_ != 0) g_packs_mapped_bytes.fetch_sub(mapped_bytes_, std::memory_order_relaxed);
}
Pack::Pack(Pack&& o) noexcept
    : file_(std::move(o.file_)), bytes_(o.bytes_), entries_(std::move(o.entries_)), chunks_(std::move(o.chunks_)), checked_(std::move(o.checked_)),
      chunk_(o.chunk_), table_offset_(o.table_offset_), mapped_bytes_(o.mapped_bytes_), version_(o.version_), table_hash_(o.table_hash_) {
    o.bytes_ = {};
    o.mapped_bytes_ = 0;
}
Pack& Pack::operator=(Pack&& o) noexcept {
    if (this != &o) {
        if (mapped_bytes_ != 0) g_packs_mapped_bytes.fetch_sub(mapped_bytes_, std::memory_order_relaxed);
        file_ = std::move(o.file_);
        bytes_ = o.bytes_;
        entries_ = std::move(o.entries_);
        chunks_ = std::move(o.chunks_);
        checked_ = std::move(o.checked_);
        chunk_ = o.chunk_;
        table_offset_ = o.table_offset_;
        mapped_bytes_ = o.mapped_bytes_;
        version_ = o.version_;
        table_hash_ = o.table_hash_;
        o.bytes_ = {};
        o.mapped_bytes_ = 0;
    }
    return *this;
}

bool Pack::open(std::string_view path, std::string& error) {
    if (mapped_bytes_ != 0) {
        g_packs_mapped_bytes.fetch_sub(mapped_bytes_, std::memory_order_relaxed);
        mapped_bytes_ = 0;
    }
    if (!file_.open(path)) { error = "cannot map " + std::string(path); return false; }
    bytes_ = file_.bytes();
    mapped_bytes_ = static_cast<std::uint64_t>(bytes_.size());
    g_packs_mapped_bytes.fetch_add(mapped_bytes_, std::memory_order_relaxed);
    if (!parse(error)) {
        file_.close();
        bytes_ = {};
        g_packs_mapped_bytes.fetch_sub(mapped_bytes_, std::memory_order_relaxed);
        mapped_bytes_ = 0;
        error = std::string(path) + ": " + error;
        return false;
    }
    return true;
}

bool Pack::open_bytes(std::span<const std::uint8_t> bytes, std::string& error) {
    if (mapped_bytes_ != 0) {
        g_packs_mapped_bytes.fetch_sub(mapped_bytes_, std::memory_order_relaxed);
        mapped_bytes_ = 0;
    }
    file_.close();
    bytes_ = bytes;
    return parse(error);
}

bool Pack::parse(std::string& error) {
    entries_.clear();
    chunks_.clear();
    checked_.reset();
    if (bytes_.size() < kFooterBytes) { error = "too small for a pack"; return false; }
    // the footer and the table are copied before they are checked: what is parsed is what was hashed
    std::uint8_t f[kFooterBytes];
    std::memcpy(f, bytes_.data() + bytes_.size() - kFooterBytes, kFooterBytes);
    if (std::memcmp(f, kMagic, sizeof(kMagic)) != 0) { error = "not a JAGE pack"; return false; }
    version_ = get_u32(f + 8);
    if (version_ < 1 || version_ > kVersion) { error = "pack version " + std::to_string(version_) + " is not readable here"; return false; }
    const std::uint64_t count = get_u32(f + 12);
    table_offset_ = get_u64(f + 16);
    chunk_ = get_u64(f + 24);
    const std::uint64_t room = bytes_.size() - kFooterBytes;
    if (table_offset_ > room) { error = "the table does not fit the file"; return false; }
    const std::uint64_t chunk_count = version_ >= 2 ? chunks_of(table_offset_) : 0;
    const auto expected = count * kEntryBytes + chunk_count * kChunkHashBytes;
    const auto extra = room - table_offset_ - expected;
    if (room - table_offset_ < expected || extra % kEntryBytes || extra / kEntryBytes > count || (version_ < 4 && extra)) { error = "the table does not fit the file"; return false; }
    const std::vector<std::uint8_t> table(bytes_.begin() + static_cast<std::ptrdiff_t>(table_offset_), bytes_.begin() + static_cast<std::ptrdiff_t>(room));
    core::Sha256 stored_hash;
    std::memcpy(stored_hash.bytes.data(), f + 32, 32);
    if (!(core::sha256(table) == stored_hash)) { error = "the table does not match its hash"; return false; }
    table_hash_ = stored_hash;
    entries_.reserve(static_cast<std::size_t>(count));
    checked_ = std::make_unique<Checked>();
    auto& heads = checked_->heads;
    const auto read_row = [&](const std::uint8_t* p, PackEntry& e) {
        std::memcpy(e.hash.bytes.data(), p, 32);
        e.offset = get_u64(p + 32);
        e.stored = get_u64(p + 40);
        e.size = get_u64(p + 48);
        if (p[56] > static_cast<std::uint8_t>(Compression::Deflate) || p[57] > 1) { error = "unknown package storage"; return false; }
        e.compression = static_cast<Compression>(p[56]);
        e.encrypted = p[57] == 1;
        if (version_ >= 4) {
            e.block = get_u32(p + 58);
            if (p[62] > 1 || p[63] != 0) { error = "unknown pack entry flags"; return false; }
        }
        if (e.offset > table_offset_ || e.stored > table_offset_ - e.offset) { error = "a package lies outside the pack"; return false; }
        return true;
    };
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto* p = table.data() + i * kEntryBytes;
        PackEntry e;
        if (!read_row(p, e)) return false;
        if (version_ >= 4 && p[62]) {
            if (heads.size() >= extra / kEntryBytes) { error = "missing pack head"; return false; }
            const auto* h = table.data() + (count + heads.size()) * kEntryBytes;
            auto& part = heads.emplace_back();
            if (!read_row(h, part)) return false;
            if (h[62] || !part.block || part.block == e.block || !part.stored || !part.size || part.encrypted != e.encrypted) {
                error = "invalid pack head";
                return false;
            }
            e.head_index = part.head_index = static_cast<std::uint32_t>(heads.size());
            part.is_head = true;
        }
        if (!entries_.empty() && !hash_less(entries_.back().hash, e.hash)) { error = "the table is not sorted"; return false; }
        entries_.push_back(e);
    }
    if (heads.size() != extra / kEntryBytes) { error = "unclaimed pack head"; return false; }
    chunks_.resize(static_cast<std::size_t>(chunk_count));
    for (std::size_t i = 0; i < chunks_.size(); ++i) std::memcpy(chunks_[i].bytes.data(), table.data() + count * kEntryBytes + extra + i * kChunkHashBytes, kChunkHashBytes);
    auto& parts = checked_->parts;
    parts.insert(parts.end(), heads.begin(), heads.end());
    if (version_ >= 4) parts.insert(parts.end(), entries_.begin(), entries_.end());
    std::ranges::sort(parts, [](const PackEntry& a, const PackEntry& b) {
        return a.offset == b.offset ? a.stored < b.stored : a.offset < b.offset;
    });
    std::set<std::uint32_t> seen_blocks;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (i && part.offset < parts[i - 1].offset + parts[i - 1].stored) { error = "overlapping pack ranges"; return false; }
        if (!part.block) continue;
        if (i && part.block == parts[i - 1].block && part.is_head == parts[i - 1].is_head) continue;
        if (!seen_blocks.insert(part.block).second) { error = "split or mixed pack block"; return false; }
    }
    std::ranges::sort(parts, [](const PackEntry& a, const PackEntry& b) {
        if (a.block != b.block) return a.block < b.block;
        if (a.offset != b.offset) return a.offset < b.offset;
        return a.stored < b.stored;
    });
    for (std::size_t first = 0, i = 1; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (!part.block || part.block != parts[first].block) { first = i; continue; }
        if (part.offset < parts[i - 1].offset + parts[i - 1].stored || part.offset + part.stored - parts[first].offset > 8 * kMiB) {
            error = "overlapping or oversized pack block";
            return false;
        }
    }
    checked_->bits = std::make_unique<std::atomic<std::uint64_t>[]>(chunks_.size() / 64 + 1);
    checked_->read = std::make_unique<std::atomic<std::uint64_t>[]>((entries_.size() + heads.size()) / 64 + 1);
    return true;
}

bool Pack::chunk_verified(std::size_t i) const noexcept {
    return checked_ != nullptr && i < chunks_.size() && (checked_->bits[i / 64].load(std::memory_order_acquire) >> (i % 64) & 1) != 0;
}

bool Pack::chunk_matches(std::size_t i, std::string& error) const {
    const std::uint64_t at = static_cast<std::uint64_t>(i) * kVerifyChunk;
    const std::uint64_t n = std::min(kVerifyChunk, table_offset_ - at);
    if (core::sha256(bytes_.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(n))) == chunks_[i]) return true;
    error = "chunk " + std::to_string(i) + " at byte " + std::to_string(at) + " does not match the pack's table";
    return false;
}

bool Pack::verify_chunk(std::size_t i, std::uint64_t& hashed, std::string& error) const {
    hashed = 0;
    if (i >= chunks_.size()) { error = "no chunk " + std::to_string(i); return false; }
    if (chunk_verified(i)) return true;
    if (!chunk_matches(i, error)) return false;
    const std::uint64_t at = static_cast<std::uint64_t>(i) * kVerifyChunk;
    const std::uint64_t n = std::min(kVerifyChunk, table_offset_ - at);
    const std::uint64_t bit = std::uint64_t{1} << (i % 64);
    if ((checked_->bits[i / 64].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0) hashed = n;
    file_.unload(static_cast<std::size_t>(at), static_cast<std::size_t>(n));  // hashed once: the pages go back to the system
    return true;
}

std::uint64_t Pack::read_packages() const noexcept { return checked_ != nullptr ? checked_->packages.load(std::memory_order_relaxed) : 0; }
std::uint64_t Pack::read_bytes() const noexcept { return checked_ != nullptr ? checked_->bytes.load(std::memory_order_relaxed) : 0; }
std::uint64_t Pack::package_hash_bytes() const noexcept { return checked_ != nullptr ? checked_->package_bytes.load(std::memory_order_relaxed) : 0; }

const PackEntry* Pack::find(const core::Sha256& hash) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = std::lower_bound(entries_.begin(), entries_.end(), hash, [](const PackEntry& e, const core::Sha256& h) { return hash_less(e.hash, h); });
    return it != entries_.end() && it->hash == hash ? &*it : nullptr;
}

std::vector<PackRange> PackBlock::ranges(std::span<const std::uint8_t> wanted) const {
    if (wanted.size() != parts.size()) return {};
    std::vector<PackRange> out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (!wanted[i] || !part.stored) continue;
        if (out.empty() || part.offset - (out.back().offset + out.back().size) > kBlockReadGap)
            out.push_back({part.offset, part.stored});
        else
            out.back().size = part.offset + part.stored - out.back().offset;
    }
    return out;
}

const PackEntry* Pack::head(const PackEntry& body) const noexcept JAGE_LIFETIMEBOUND {
    const auto* own = find(body.hash);
    return own && own->head_index ? &checked_->heads[own->head_index - 1] : nullptr;
}

const PackEntry* Pack::part_entry(const PackEntry& entry) const noexcept JAGE_LIFETIMEBOUND {
    if (!entry.is_head) return find(entry.hash);
    if (!checked_ || !entry.head_index || entry.head_index > checked_->heads.size()) return nullptr;
    const auto& part = checked_->heads[entry.head_index - 1];
    return part.hash == entry.hash ? &part : nullptr;
}

PackBlock Pack::block(const PackEntry& entry) const noexcept JAGE_LIFETIMEBOUND {
    const auto* own = part_entry(entry);
    if (!own) return {};
    if (!own->block) return {own->offset, own->stored, {own, 1}};
    const auto parts = std::ranges::equal_range(checked_->parts, own->block, {}, &PackEntry::block);
    if (parts.empty()) return {};
    const auto& last = parts.back();
    return {parts.front().offset, last.offset + last.stored - parts.front().offset, std::span<const PackEntry>(parts)};
}

void Pack::read_ahead(const PackRange& range) const noexcept { file_.read_ahead(static_cast<std::size_t>(range.offset), static_cast<std::size_t>(range.size)); }

bool Pack::read_range(const PackEntry& entry, const PackKey* key, std::uint64_t offset, std::size_t count,
                      std::vector<std::uint8_t>& out, std::string& error) const {
    out.clear();
    const auto* part = part_entry(entry);
    if (!part || offset > part->size || count > part->size - offset) { error = "range outside package"; return false; }
    if (!count) return true;
    if (!part->encrypted && part->compression == Compression::None && part->stored != part->size) {
        error = "invalid plain package length";
        return false;
    }
    if (chunks_.empty() || part->encrypted || part->compression != Compression::None || count == part->size) {
        std::vector<std::uint8_t> bytes;
        if (!read(*part, key, bytes, error)) return false;
        if (count == bytes.size()) out = std::move(bytes);
        else {
            const auto slice = std::span(bytes).subspan(static_cast<std::size_t>(offset), count);
            out.assign(slice.begin(), slice.end());
        }
        return true;
    }
    const auto first = part->offset + offset, end = first + count;
    std::vector<std::uint8_t> page;
    out.reserve(count);
    for (auto i = first / kVerifyChunk; i <= (end - 1) / kVerifyChunk; ++i) {
        const auto start = i * kVerifyChunk, length = std::min(kVerifyChunk, table_offset_ - start);
        const auto bytes = bytes_.subspan(static_cast<std::size_t>(start), static_cast<std::size_t>(length));
        page.assign(bytes.begin(), bytes.end());
        if (core::sha256(page) != chunks_[static_cast<std::size_t>(i)]) {
            error = "chunk " + std::to_string(i) + " at byte " + std::to_string(start) + " does not match the pack's table";
            out.clear();
            return false;
        }
        const auto from = std::max(first, start), to = std::min(end, start + length);
        const auto slice = std::span(page).subspan(static_cast<std::size_t>(from - start), static_cast<std::size_t>(to - from));
        out.insert(out.end(), slice.begin(), slice.end());
        checked_->bytes.fetch_add(length, std::memory_order_relaxed);
    }
    return true;
}

bool Pack::read(const PackEntry& e, const PackKey* key, std::vector<std::uint8_t>& out, std::string& error) const {
    if (e.offset > table_offset_ || e.stored > table_offset_ - e.offset) { error = "a package lies outside the pack"; return false; }
    if (!read_part(e, stored(e), key, out, error)) {
        // changed bytes and a wrong key fail alike, the chunks tell them apart
        if (!chunks_.empty() && e.stored != 0 && e.offset < table_offset_)
            for (std::uint64_t i = e.offset / kVerifyChunk, last = std::min<std::uint64_t>((e.offset + e.stored - 1) / kVerifyChunk, chunks_.size() - 1); i <= last; ++i)
                if (!chunk_matches(static_cast<std::size_t>(i), error)) break;
        return false;
    }
    file_.unload(static_cast<std::size_t>(e.offset), static_cast<std::size_t>(e.stored));
    return true;
}

bool Pack::read_heads(std::span<const HeadRead> requests, const PackKey* key, std::string& error) const {
    using Targets = std::vector<std::vector<std::uint8_t>*>;
    std::map<std::uint32_t, std::map<std::uint32_t, Targets>> groups;
    for (const auto& request : requests) {
        const auto* part = request.entry ? part_entry(*request.entry) : nullptr;
        if (!part || !part->is_head || !request.out) { error = "invalid head read"; return false; }
        groups[part->block][part->head_index].push_back(request.out);
    }
    for (const auto& pair : groups) {
        const auto& targets = pair.second;
        const auto group = block(checked_->heads[targets.begin()->first - 1]);
        std::vector<std::uint8_t> wanted;
        for (const auto& part : group.parts) wanted.push_back(targets.contains(part.head_index) ? 1 : 0);
        std::size_t next = 0;
        for (const auto range : group.ranges(wanted)) {
            const auto view = bytes_.subspan(static_cast<std::size_t>(range.offset), static_cast<std::size_t>(range.size));
            const std::vector<std::uint8_t> read(view.begin(), view.end());
            while (next < group.parts.size() && group.parts[next].offset < range.offset + range.size) {
                const auto& part = group.parts[next++];
                const auto it = targets.find(part.head_index);
                if (it == targets.end()) continue;
                std::vector<std::uint8_t> plain;
                const auto slice = std::span<const std::uint8_t>(read).subspan(static_cast<std::size_t>(part.offset - range.offset), static_cast<std::size_t>(part.stored));
                if (!read_part(part, slice, key, plain, error)) return false;
                for (auto* out : it->second) if (out != it->second.back()) *out = plain;
                *it->second.back() = std::move(plain);
            }
        }
    }
    return true;
}

bool Pack::read_part(const PackEntry& e, std::span<const std::uint8_t> bytes, const PackKey* key, std::vector<std::uint8_t>& out, std::string& error) const {
    const PackEntry* own = part_entry(e);
    if (!own || bytes.size() != own->stored) { error = "unknown package or incomplete stored range"; return false; }
    if (!take(*own, bytes, key, out, error)) return false;
    const std::size_t n = own->is_head ? entries_.size() + own->head_index - 1 : static_cast<std::size_t>(own - entries_.data());
    const std::uint64_t bit = std::uint64_t{1} << (n % 64);
    if ((checked_->read[n / 64].fetch_or(bit, std::memory_order_relaxed) & bit) != 0) return true;
    checked_->packages.fetch_add(1, std::memory_order_relaxed);
    checked_->bytes.fetch_add(own->stored, std::memory_order_relaxed);
    return true;
}

bool Pack::take(const PackEntry& e, std::span<const std::uint8_t> s, const PackKey* key, std::vector<std::uint8_t>& out, std::string& error) const {
    std::vector<std::uint8_t> buf;
    if (e.encrypted) {
        if (key == nullptr) { error = "the package " + e.hash.hex() + " is encrypted and no key was given"; return false; }
        if (!sodium_ready() || s.size() < kTagBytes) { error = "the package " + e.hash.hex() + " is damaged"; return false; }
        buf.resize(s.size() - kTagBytes);
        unsigned long long n = 0;
        int rc = -1;
        if (version_ >= 3) {
            const auto aad = aad_v3(e.hash, e.compression, e.size);
            const auto nonce = nonce_for(*key, aad);
            rc = crypto_aead_xchacha20poly1305_ietf_decrypt(buf.data(), &n, nullptr, s.data(), s.size(), aad.data(), aad.size(), nonce.data(), key->data());
        } else {
            const auto nonce = nonce_for(*key, std::span<const std::uint8_t>(e.hash.bytes));
            rc = crypto_aead_xchacha20poly1305_ietf_decrypt(buf.data(), &n, nullptr, s.data(), s.size(), e.hash.bytes.data(), e.hash.bytes.size(), nonce.data(), key->data());
        }
        if (rc != 0) {
            error = "the package " + e.hash.hex() + " does not decrypt with this key";
            return false;
        }
        buf.resize(static_cast<std::size_t>(n));
    } else {
        buf.assign(s.begin(), s.end());
    }
    if (e.compression == Compression::Deflate) {
        std::vector<std::uint8_t> plain;
        if (!assets::zlib_decompress(buf, plain, error, static_cast<std::size_t>(e.size))) { error = "the package " + e.hash.hex() + " does not inflate: " + error; return false; }
        buf = std::move(plain);
    }
    if (checked_ != nullptr) checked_->package_bytes.fetch_add(buf.size(), std::memory_order_relaxed);
    if (buf.size() != e.size || !(core::sha256(buf) == e.hash)) { error = "the package " + e.hash.hex() + " does not match its hash"; return false; }
    out = std::move(buf);
    return true;
}

JAGE_MEMORY_POOL("packs-mapped", "build", "memory-mapped game content pack files", core::MemoryKind::Mapped,
                 []() noexcept -> std::uint64_t { return g_packs_mapped_bytes.load(std::memory_order_relaxed); });

}  // namespace jage::build
