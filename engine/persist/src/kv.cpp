// The durable key-value store (manual 33): data.kv holds a v1 snapshot or v2 segment table, log.kv the commits after it.
#include "jage/persist/kv.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <set>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/time.hpp"

namespace jage::persist {

struct KvStore::SegmentMeta {
    std::uint64_t id = 0;
    std::uint64_t bytes = 0;
    std::uint64_t total_entries = 0;
    std::uint64_t total_payload_bytes = 0;
    std::uint64_t live_entries = 0;
    std::uint64_t live_bytes = 0;
    std::uint64_t min_seq = 0;
    std::uint64_t max_seq = 0;
    std::array<std::uint8_t, 32> sha256{};
    std::vector<std::string> put_keys;
    std::vector<std::uint32_t> put_payload_bytes;
};

namespace {

constexpr char kSnapshotMagic[8] = {'J', 'A', 'G', 'E', 'K', 'V', '0', '1'};
constexpr char kTableMagic[8] = {'J', 'A', 'G', 'E', 'K', 'V', '0', '2'};
constexpr char kSegmentMagic[8] = {'J', 'A', 'G', 'E', 'S', 'G', '0', '1'};
constexpr char kFrameMagic[4] = {'S', 'K', 'V', 'L'};
constexpr std::size_t kFrameHead = 4 + 4 + 8, kFrameCheck = 8;
constexpr std::uint32_t kMaxFrame = 1u << 30;

void put32(std::string& s, std::uint32_t v) { for (int i = 0; i < 4; ++i) s.push_back(static_cast<char>(v >> (8 * i))); }
void put64(std::string& s, std::uint64_t v) { for (int i = 0; i < 8; ++i) s.push_back(static_cast<char>(v >> (8 * i))); }
std::uint32_t get32(const std::uint8_t* p) { std::uint32_t v = 0; for (int i = 3; i >= 0; --i) v = (v << 8) | p[i]; return v; }
std::uint64_t get64(const std::uint8_t* p) { std::uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }

std::span<const std::uint8_t> bytes_of(std::string_view s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }

std::string segment_filename(std::uint64_t id) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "seg-%010llu.kv", static_cast<unsigned long long>(id));
    return buf;
}

bool parse_segment_filename(std::string_view name, std::uint64_t& id_out) {
    if (name.size() != 17 || !name.starts_with("seg-") || !name.ends_with(".kv")) return false;
    std::uint64_t v = 0;
    for (std::size_t i = 4; i < 14; ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
        v = v * 10 + static_cast<std::uint64_t>(name[i] - '0');
    }
    if (v == 0) return false;
    id_out = v;
    return true;
}

bool is_segment_temp_filename(std::string_view name) {
    if (name.size() <= 22 || !name.starts_with("seg-") || name.substr(14, 8) != ".kv.tmp-") return false;
    for (std::size_t i = 4; i < 14; ++i)
        if (name[i] < '0' || name[i] > '9') return false;
    return true;
}

// Exact unsigned 64x64 -> 128-bit product (hi, lo) for portable dead-ratio sorting without floating point.
std::pair<std::uint64_t, std::uint64_t> mul_u64(std::uint64_t a, std::uint64_t b) noexcept {
    const std::uint64_t a0 = a & 0xffffffffu, a1 = a >> 32;
    const std::uint64_t b0 = b & 0xffffffffu, b1 = b >> 32;
    const std::uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const std::uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffu) + (p10 & 0xffffffffu);
    const std::uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    const std::uint64_t lo = (p00 & 0xffffffffu) | (mid << 32);
    return {hi, lo};
}

bool higher_dead_ratio(std::uint64_t dead_a, std::uint64_t total_a, std::uint64_t dead_b, std::uint64_t total_b) noexcept {
    return mul_u64(dead_a, total_b) > mul_u64(dead_b, total_a);
}

std::uint32_t entry_payload_bytes(std::size_t klen, std::size_t vlen) noexcept {
    const std::uint64_t n = 1 + 4 + static_cast<std::uint64_t>(klen) + 4 + static_cast<std::uint64_t>(vlen);
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(n, std::numeric_limits<std::uint32_t>::max()));
}

bool segment_has_put(const KvStore::SegmentMeta& s, std::string_view key, std::uint32_t* payload_out = nullptr) {
    const auto it = std::lower_bound(s.put_keys.begin(), s.put_keys.end(), key, std::less<>{});
    if (it == s.put_keys.end() || *it != key) return false;
    if (payload_out != nullptr) *payload_out = s.put_payload_bytes[static_cast<std::size_t>(it - s.put_keys.begin())];
    return true;
}

KvStore::SegmentMeta* find_segment(std::vector<KvStore::SegmentMeta>& segs, std::uint64_t id) {
    const auto it = std::lower_bound(segs.begin(), segs.end(), id, [](const KvStore::SegmentMeta& s, std::uint64_t v) { return s.id < v; });
    return it != segs.end() && it->id == id ? &*it : nullptr;
}

std::string check_of(std::uint64_t seq, std::string_view payload) {
    core::Sha256Stream h;
    std::string head;
    put64(head, seq);
    h.update(bytes_of(head));
    h.update(bytes_of(payload));
    const core::Sha256 d = h.finish();
    return std::string(reinterpret_cast<const char*>(d.bytes.data()), kFrameCheck);
}

std::string encode_ops(const KvBatch& b) {
    // a replace is an erase and a put of one key side by side: every reader takes it, and the replay knows it again
    std::string p;
    std::size_t count = b.size();
    for (const KvBatch::Op& op : b.ops()) count += op.put && op.purge ? 1 : 0;
    put32(p, static_cast<std::uint32_t>(count));
    const auto add = [&p](bool put, const std::string& key, std::string_view value) {
        p.push_back(put ? 1 : 2);
        put32(p, static_cast<std::uint32_t>(key.size()));
        p += key;
        put32(p, static_cast<std::uint32_t>(value.size()));
        p += value;
    };
    for (const KvBatch::Op& op : b.ops()) {
        if (op.put && op.purge) add(false, op.key, {});
        add(op.put, op.key, op.value);
    }
    return p;
}

// Applies the ops of one checked payload; false when it does not parse (then nothing was applied).
bool apply_ops(const std::uint8_t* p, std::size_t n, std::map<std::string, std::string, std::less<>>& data, std::set<std::string>* dirty, std::set<std::string>* erased, std::set<std::string>* replaced) {
    if (n < 4) return false;
    const std::uint32_t count = get32(p);
    std::size_t at = 4;
    std::vector<KvBatch::Op> ops;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (at + 5 > n) return false;
        const std::uint8_t kind = p[at];
        const std::uint32_t kl = get32(p + at + 1);
        at += 5;
        if (kind < 1 || kind > 2 || at + kl + 4 > n) return false;
        KvBatch::Op op;
        op.put = kind == 1;
        op.key.assign(reinterpret_cast<const char*>(p + at), kl);
        at += kl;
        const std::uint32_t vl = get32(p + at);
        at += 4;
        if (at + vl > n) return false;
        op.value.assign(reinterpret_cast<const char*>(p + at), vl);
        at += vl;
        ops.push_back(std::move(op));
    }
    if (at != n) return false;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        KvBatch::Op& op = ops[i];
        if (dirty != nullptr) dirty->insert(op.key);
        if (!op.put) {
            const bool replace = i + 1 < ops.size() && ops[i + 1].put && ops[i + 1].key == op.key;
            if (std::set<std::string>* const gone = replace ? replaced : erased; gone != nullptr) gone->insert(op.key);
        }
        if (op.put) data.insert_or_assign(std::move(op.key), std::move(op.value));
        else if (auto it = data.find(op.key); it != data.end()) data.erase(it);
    }
    return true;
}

struct Loaded {
    std::map<std::string, std::string, std::less<>> data;
    std::uint64_t sequence = 0, snapshot_bytes = 0, log_good = 0, log_bytes = 0;
    bool has_data_file = false;
    bool is_v2 = false;
    std::uint64_t next_segment_id = 1;
    std::vector<KvStore::SegmentMeta> segments;
    std::unordered_map<std::string, std::uint64_t> key_owner;
    std::map<std::string, std::set<std::uint64_t>, std::less<>> erased_puts;
    std::map<std::string, std::uint64_t, std::less<>> erased_tombstone_owner;
    std::set<std::string> dirty_keys;
    std::set<std::string> erased_keys, replaced_keys;
};

struct SegmentEntry {
    bool put = true;
    std::string key;
    std::shared_ptr<const std::string> value;
};

// Serializes one immutable JAGESG01 segment and populates its metadata (single SHA-256 over [0 .. end - 32)).
std::string serialize_segment(std::uint64_t id, std::uint64_t min_seq, std::uint64_t max_seq, const std::vector<SegmentEntry>& entries, KvStore::SegmentMeta& meta_out) {
    meta_out = KvStore::SegmentMeta{};
    meta_out.id = id;
    meta_out.min_seq = min_seq;
    meta_out.max_seq = max_seq;
    meta_out.total_entries = entries.size();
    std::size_t reserve = 40 + 32;
    for (const SegmentEntry& e : entries) reserve += 9 + e.key.size() + (e.put && e.value ? e.value->size() : 0);
    std::string s;
    s.reserve(reserve);
    s.append(kSegmentMagic, 8);
    put64(s, id);
    put64(s, min_seq);
    put64(s, max_seq);
    put64(s, entries.size());
    meta_out.put_keys.reserve(entries.size());
    meta_out.put_payload_bytes.reserve(entries.size());
    for (const SegmentEntry& e : entries) {
        const std::size_t vlen = e.put && e.value ? e.value->size() : 0;
        const std::uint32_t payload = entry_payload_bytes(e.key.size(), vlen);
        meta_out.total_payload_bytes += payload;
        s.push_back(e.put ? 1 : 2);
        put32(s, static_cast<std::uint32_t>(e.key.size()));
        s += e.key;
        put32(s, static_cast<std::uint32_t>(vlen));
        if (vlen != 0) s += *e.value;
        if (e.put) {
            meta_out.put_keys.push_back(e.key);
            meta_out.put_payload_bytes.push_back(payload);
        }
    }
    const core::Sha256 sum = core::sha256(bytes_of(s));
    std::memcpy(meta_out.sha256.data(), sum.bytes.data(), 32);
    s.append(reinterpret_cast<const char*>(sum.bytes.data()), 32);
    meta_out.bytes = s.size();
    return s;
}

std::string serialize_v2_table(std::uint64_t sequence, std::uint64_t next_segment_id, const std::vector<KvStore::SegmentMeta>& segments) {
    std::string s;
    s.reserve(28 + segments.size() * 56 + 32);
    s.append(kTableMagic, 8);
    put64(s, sequence);
    put64(s, next_segment_id);
    put32(s, static_cast<std::uint32_t>(segments.size()));
    for (const KvStore::SegmentMeta& seg : segments) {
        put64(s, seg.id);
        put64(s, seg.bytes);
        put64(s, seg.total_entries);
        s.append(reinterpret_cast<const char*>(seg.sha256.data()), 32);
    }
    const core::Sha256 sum = core::sha256(bytes_of(s));
    s.append(reinterpret_cast<const char*>(sum.bytes.data()), 32);
    return s;
}

// Single-pass load and verification of one JAGESG01 segment against its table entry.
bool read_segment(const std::string& path, std::uint64_t expected_id, std::uint64_t expected_bytes, std::uint64_t expected_entries, const std::uint8_t* expected_sha, Loaded& out, std::string& error) {
    std::vector<std::uint8_t> b;
    if (!platform::read_file(path, b)) { error = "cannot read segment " + path; return false; }
    if (b.size() != expected_bytes || b.size() < 40 + 32) { error = path + " is damaged: its size does not match data.kv"; return false; }
    if (std::memcmp(b.data(), kSegmentMagic, 8) != 0) { error = path + " is no key-value segment"; return false; }
    const core::Sha256 sum = core::sha256(std::span<const std::uint8_t>(b.data(), b.size() - 32));
    if (std::memcmp(sum.bytes.data(), b.data() + b.size() - 32, 32) != 0 || std::memcmp(sum.bytes.data(), expected_sha, 32) != 0) {
        error = path + " is damaged: its checksum does not match";
        return false;
    }
    const std::uint64_t id = get64(b.data() + 8);
    const std::uint64_t min_seq = get64(b.data() + 16);
    const std::uint64_t max_seq = get64(b.data() + 24);
    const std::uint64_t count = get64(b.data() + 32);
    if (id != expected_id || count != expected_entries) { error = path + " is damaged: its header does not match data.kv"; return false; }
    KvStore::SegmentMeta meta;
    meta.id = id;
    meta.bytes = b.size();
    meta.total_entries = count;
    meta.min_seq = min_seq;
    meta.max_seq = max_seq;
    std::memcpy(meta.sha256.data(), sum.bytes.data(), 32);
    std::size_t at = 40;
    const std::size_t end = b.size() - 32;
    std::string prev_key;
    bool has_prev = false;
    struct ParsedOp {
        bool put = true;
        std::string key;
        std::string value;
        std::uint32_t payload = 0;
    };
    std::vector<ParsedOp> ops;
    ops.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(count, 1u << 20)));
    for (std::uint64_t i = 0; i < count; ++i) {
        if (at + 5 > end) { error = path + " ends inside an entry"; return false; }
        const std::uint8_t kind = b[at];
        const std::uint32_t kl = get32(b.data() + at + 1);
        at += 5;
        if ((kind != 1 && kind != 2) || at + kl + 4 > end) { error = path + " is damaged inside an entry"; return false; }
        std::string key(reinterpret_cast<const char*>(b.data() + at), kl);
        at += kl;
        const std::uint32_t vl = get32(b.data() + at);
        at += 4;
        if ((kind == 2 && vl != 0) || at + vl > end) { error = path + " is damaged inside an entry value"; return false; }
        if (has_prev && !(prev_key < key)) { error = path + " is damaged: its keys are not strictly sorted"; return false; }
        prev_key = key;
        has_prev = true;
        std::string val;
        if (vl != 0) val.assign(reinterpret_cast<const char*>(b.data() + at), vl);
        at += vl;
        const std::uint32_t payload = entry_payload_bytes(kl, vl);
        meta.total_payload_bytes += payload;
        ops.push_back(ParsedOp{kind == 1, std::move(key), std::move(val), payload});
    }
    if (at != end) { error = path + " has trailing bytes after its entries"; return false; }
    for (ParsedOp& op : ops) {
        if (op.put) {
            meta.put_keys.push_back(op.key);
            meta.put_payload_bytes.push_back(op.payload);
            if (const auto oit = out.key_owner.find(op.key); oit != out.key_owner.end()) {
                if (KvStore::SegmentMeta* old = find_segment(out.segments, oit->second)) {
                    std::uint32_t old_bytes = 0;
                    if (segment_has_put(*old, op.key, &old_bytes)) {
                        --old->live_entries;
                        old->live_bytes -= old_bytes;
                    }
                }
            }
            if (out.erased_puts.contains(op.key)) {
                out.erased_puts.erase(op.key);
                out.erased_tombstone_owner.erase(op.key);
                out.erased_keys.insert(op.key);
            }
            out.key_owner[op.key] = id;
            ++meta.live_entries;
            meta.live_bytes += op.payload;
            out.data.insert_or_assign(std::move(op.key), std::move(op.value));
        } else {
            if (const auto oit = out.key_owner.find(op.key); oit != out.key_owner.end()) {
                if (KvStore::SegmentMeta* old = find_segment(out.segments, oit->second)) {
                    std::uint32_t old_bytes = 0;
                    if (segment_has_put(*old, op.key, &old_bytes)) {
                        --old->live_entries;
                        old->live_bytes -= old_bytes;
                    }
                }
                out.key_owner.erase(oit);
            }
            out.data.erase(op.key);
            std::set<std::uint64_t> put_segs;
            for (const KvStore::SegmentMeta& old : out.segments)
                if (segment_has_put(old, op.key)) put_segs.insert(old.id);
            if (!put_segs.empty()) {
                out.erased_puts[op.key] = std::move(put_segs);
                out.erased_tombstone_owner[op.key] = id;
            } else {
                out.erased_puts.erase(op.key);
                out.erased_tombstone_owner.erase(op.key);
            }
        }
    }
    out.segments.push_back(std::move(meta));
    return true;
}

bool read_snapshot(const std::string& dir, const std::string& path, Loaded& out, std::string& error) {
    if (!platform::exists(path)) return true;
    out.has_data_file = true;
    std::vector<std::uint8_t> b;
    if (!platform::read_file(path, b)) { error = "cannot read " + path; return false; }
    if (b.size() < 8 + 32) { error = path + " is no key-value snapshot"; return false; }
    if (std::memcmp(b.data(), kTableMagic, 8) == 0) {
        if (b.size() < 28 + 32) { error = path + " is damaged: truncated segment table"; return false; }
        const core::Sha256 sum = core::sha256(std::span<const std::uint8_t>(b.data(), b.size() - 32));
        if (std::memcmp(sum.bytes.data(), b.data() + b.size() - 32, 32) != 0) { error = path + " is damaged: its checksum does not match"; return false; }
        out.is_v2 = true;
        out.sequence = get64(b.data() + 8);
        out.next_segment_id = get64(b.data() + 16);
        const std::uint32_t seg_count = get32(b.data() + 24);
        const std::uint64_t expected_size = 28 + static_cast<std::uint64_t>(seg_count) * 56 + 32;
        if (b.size() != expected_size) { error = path + " is damaged: segment count does not match file size"; return false; }
        out.snapshot_bytes = b.size();
        std::uint64_t prev_id = 0;
        for (std::uint32_t i = 0; i < seg_count; ++i) {
            const std::uint8_t* e = b.data() + 28 + static_cast<std::size_t>(i) * 56;
            const std::uint64_t id = get64(e);
            const std::uint64_t bytes = get64(e + 8);
            const std::uint64_t entries = get64(e + 16);
            const std::uint8_t* sha = e + 24;
            if (id == 0 || id <= prev_id || id >= out.next_segment_id) { error = path + " is damaged: segment ids are out of order"; return false; }
            prev_id = id;
            const std::string seg_path = platform::join(dir, segment_filename(id));
            if (!read_segment(seg_path, id, bytes, entries, sha, out, error)) return false;
            out.snapshot_bytes += bytes;
        }
        if (out.next_segment_id == 0) out.next_segment_id = 1;
        return true;
    }
    out.snapshot_bytes = b.size();
    if (b.size() < 8 + 16 + 32 || std::memcmp(b.data(), kSnapshotMagic, 8) != 0) { error = path + " is no key-value snapshot"; return false; }
    const core::Sha256 sum = core::sha256(std::span<const std::uint8_t>(b.data(), b.size() - 32));
    if (std::memcmp(sum.bytes.data(), b.data() + b.size() - 32, 32) != 0) { error = path + " is damaged: its checksum does not match"; return false; }
    out.sequence = get64(b.data() + 8);
    const std::uint64_t count = get64(b.data() + 16);
    std::size_t at = 24;
    const std::size_t end = b.size() - 32;
    for (std::uint64_t i = 0; i < count; ++i) {
        if (at + 4 > end) { error = path + " ends inside an entry"; return false; }
        const std::uint32_t kl = get32(b.data() + at);
        at += 4;
        if (at + kl + 4 > end) { error = path + " ends inside an entry"; return false; }
        std::string key(reinterpret_cast<const char*>(b.data() + at), kl);
        at += kl;
        const std::uint32_t vl = get32(b.data() + at);
        at += 4;
        if (at + vl > end) { error = path + " ends inside an entry"; return false; }
        out.data.insert_or_assign(std::move(key), std::string(reinterpret_cast<const char*>(b.data() + at), vl));
        at += vl;
    }
    return true;
}

// Validates the ops structure of one checked payload without mutating any map.
bool validate_ops(const std::uint8_t* p, std::size_t n) {
    if (n < 4) return false;
    const std::uint32_t count = get32(p);
    std::size_t at = 4;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (at + 5 > n) return false;
        const std::uint8_t kind = p[at];
        const std::uint32_t kl = get32(p + at + 1);
        at += 5;
        if (kind < 1 || kind > 2 || at + kl + 4 > n) return false;
        at += kl;
        const std::uint32_t vl = get32(p + at);
        at += 4;
        if (at + vl > n) return false;
        at += vl;
    }
    return at == n;
}

// Counts verified complete commit frames after `start` with sequence > `after_sequence`.
std::uint64_t count_valid_frames_after(std::span<const std::uint8_t> b, std::size_t start, std::uint64_t after_sequence) {
    std::uint64_t count = 0;
    std::size_t pos = start;
    while (pos + kFrameHead + kFrameCheck <= b.size()) {
        if (std::memcmp(b.data() + pos, kFrameMagic, 4) != 0) { ++pos; continue; }
        const std::uint32_t len = get32(b.data() + pos + 4);
        const std::uint64_t seq = get64(b.data() + pos + 8);
        if (len <= kMaxFrame && pos + kFrameHead + len + kFrameCheck <= b.size() && seq > after_sequence) {
            const std::string_view payload(reinterpret_cast<const char*>(b.data() + pos + kFrameHead), len);
            if (check_of(seq, payload) == std::string_view(reinterpret_cast<const char*>(b.data() + pos + kFrameHead + len), kFrameCheck) &&
                validate_ops(b.data() + pos + kFrameHead, len)) {
                ++count;
                pos += kFrameHead + len + kFrameCheck;
                continue;
            }
        }
        ++pos;
    }
    return count;
}

// Replays the log's whole frames after the snapshot; tail damage is cut, middle damage refuses to open.
bool read_log(const std::string& path, std::string_view label, Loaded& out, std::string& error) {
    std::vector<std::uint8_t> b;
    if (!platform::read_file(path, b)) return true;
    out.log_bytes = b.size();
    std::size_t at = 0;
    std::string_view reason;
    while (at < b.size()) {
        if (at + kFrameHead + kFrameCheck > b.size()) { reason = "truncated frame header"; break; }
        if (std::memcmp(b.data() + at, kFrameMagic, 4) != 0) { reason = "invalid frame magic"; break; }
        const std::uint32_t len = get32(b.data() + at + 4);
        const std::uint64_t seq = get64(b.data() + at + 8);
        if (len > kMaxFrame || at + kFrameHead + len + kFrameCheck > b.size()) { reason = "truncated or oversized frame"; break; }
        const std::string_view payload(reinterpret_cast<const char*>(b.data() + at + kFrameHead), len);
        if (check_of(seq, payload) != std::string_view(reinterpret_cast<const char*>(b.data() + at + kFrameHead + len), kFrameCheck)) { reason = "checksum mismatch"; break; }
        if (seq > out.sequence) {
            if (seq != out.sequence + 1) { reason = "unexpected sequence"; break; }
            if (!apply_ops(b.data() + at + kFrameHead, len, out.data, &out.dirty_keys, &out.erased_keys, &out.replaced_keys)) { reason = "corrupt operations payload"; break; }
            out.sequence = seq;
        }
        at += kFrameHead + len + kFrameCheck;
    }
    if (at < b.size()) {
        const std::uint64_t later = count_valid_frames_after(b, at + 1, out.sequence);
        if (later > 0) {
            error = std::string(label) + " is damaged at byte offset " + std::to_string(at) + " (" + std::string(reason) + ") with " +
                    std::to_string(later) + " valid commit" + (later == 1 ? "" : "s") + " after it; restore from a backup";
            return false;
        }
    }
    out.log_good = at;
    return true;
}

// The snapshot or segment table, then log.prev, then log.kv; dirty and erased keys from both logs are kept for folding.
bool load(const std::string& dir, Loaded& out, std::string& error) {
    if (!read_snapshot(dir, platform::join(dir, "data.kv"), out, error)) return false;
    Loaded prev;
    prev.sequence = out.sequence;
    prev.data = std::move(out.data);
    prev.erased_keys = std::move(out.erased_keys);
    if (!read_log(platform::join(dir, "log.prev"), "log.prev", prev, error)) return false;
    const std::string log_path = platform::join(dir, "log.kv");
    if (prev.log_good < prev.log_bytes) {
        std::vector<std::uint8_t> cur;
        if (platform::read_file(log_path, cur)) {
            const std::uint64_t later = count_valid_frames_after(cur, 0, prev.sequence);
            if (later > 0) {
                error = "log.prev is damaged at byte offset " + std::to_string(prev.log_good) + " with " +
                        std::to_string(later) + " valid commit" + (later == 1 ? "" : "s") + " after it in log.kv; restore from a backup";
                return false;
            }
        }
    }
    out.data = std::move(prev.data);
    out.sequence = prev.sequence;
    out.dirty_keys = std::move(prev.dirty_keys);
    out.erased_keys = std::move(prev.erased_keys);
    out.replaced_keys = std::move(prev.replaced_keys);
    return read_log(log_path, "log.kv", out, error);
}

std::string snapshot_of(const KvStore::Map& data, std::uint64_t sequence) {
    std::string s(kSnapshotMagic, 8);
    put64(s, sequence);
    put64(s, data.size());
    for (const auto& [k, v] : data) {
        put32(s, static_cast<std::uint32_t>(k.size()));
        s += k;
        put32(s, static_cast<std::uint32_t>(v->size()));
        s += *v;
    }
    const core::Sha256 sum = core::sha256(bytes_of(s));
    s.append(reinterpret_cast<const char*>(sum.bytes.data()), 32);
    return s;
}

struct PlannedSegment {
    std::uint64_t id = 0;
    std::uint64_t min_seq = 0;
    std::uint64_t max_seq = 0;
    std::vector<SegmentEntry> entries;
};

void split_into_segments(std::vector<SegmentEntry> entries, std::uint64_t target_bytes, std::uint64_t min_seq, std::uint64_t max_seq, std::uint64_t& next_id, std::vector<PlannedSegment>& out) {
    if (entries.empty()) return;
    const std::uint64_t limit = std::max<std::uint64_t>(target_bytes, 1);
    std::size_t i = 0;
    while (i < entries.size()) {
        PlannedSegment seg;
        seg.id = next_id++;
        seg.min_seq = min_seq;
        seg.max_seq = max_seq;
        std::uint64_t bytes = 0;
        while (i < entries.size()) {
            const std::size_t vlen = entries[i].put && entries[i].value ? entries[i].value->size() : 0;
            const std::uint64_t add = entry_payload_bytes(entries[i].key.size(), vlen);
            if (!seg.entries.empty() && bytes + add > limit) break;
            bytes += add;
            seg.entries.push_back(std::move(entries[i]));
            ++i;
        }
        out.push_back(std::move(seg));
    }
}

std::uint64_t string_heap_bytes(const std::string& s) noexcept {
    return sizeof(std::string) + (s.capacity() > sizeof(std::string) ? s.capacity() + 1 : 0);
}

}  // namespace

struct KvStore::Fold {
    std::string dir;
    bool segmented = false;
    bool downgrade_v1 = false;
    FoldMode mode = FoldMode::Incremental;
    bool remove_log_prev = true;
    Map v1_image;
    std::uint64_t sequence = 0;
    std::uint64_t next_segment_id = 1;
    std::uint64_t rotate_ns = 0;
    std::uint64_t plan_ns = 0;
    std::vector<SegmentMeta> retained_table;  // minimal table entries of retained segments for data.kv serialization
    std::set<std::uint64_t> removed_ids;      // drop_ids U rewrite_ids
    std::vector<std::string> obsolete_files;  // seg-*.kv to unlink after dir sync
    std::vector<PlannedSegment> planned_cold;
    std::vector<PlannedSegment> planned_hot;
    std::set<std::string> dirty_keys;   // restored on failure before table_committed
    std::set<std::string> purged_keys;  // restored on failure when !ok
    std::set<std::string> replaced_keys;
    // Outputs filled by execute() on fold thread, applied under io_mutex_ in finish_fold().
    std::vector<SegmentMeta> written_cold;
    std::vector<SegmentMeta> written_hot;
    std::vector<std::string> written_files;
    std::vector<std::vector<std::string>> hot_tombstones;  // parallel to written_hot
    std::vector<std::string> failed_unlinks;
    std::uint64_t snapshot_bytes = 0;
    std::uint64_t written_bytes = 0;
    std::uint64_t exec_ns = 0;
    bool table_committed = false;
    bool dir_synced = false;
    bool log_prev_removed = false;
    bool ok = false;
    std::string error;
    std::atomic<bool> done{false};
    std::atomic<bool>* finished = nullptr;
    std::function<bool()> before;
    std::function<bool(FoldStep)> after_step;
    std::function<bool(std::string_view)> before_unlink;
    std::function<bool()> before_dir_sync;
    std::function<void()> wake;

    void execute() {
        JAGE_PROFILE_ZONE("persist.kv.fold", "persist");
        const std::int64_t exec_t0 = platform::monotonic_ns();
        struct ExecTimer {
            std::int64_t t0;
            std::uint64_t& out;
            ~ExecTimer() { out = static_cast<std::uint64_t>(std::max<std::int64_t>(0, platform::monotonic_ns() - t0)); }
        } timer{exec_t0, exec_ns};
        if (before && !before()) {
            error = "fold aborted by before_fold";
            return;
        }
        auto step_ok = [&](FoldStep st) {
            if (!after_step) return true;
            if (after_step(st)) return true;
            error = "fold stopped by after_fold_step";
            return false;
        };
        auto sync_dir = [&] { return (!before_dir_sync || before_dir_sync()) && platform::sync_directory(dir); };
        if (!segmented) {
            const std::string s = snapshot_of(v1_image, sequence);
            written_bytes = s.size();
            snapshot_bytes = s.size();
            if (!platform::write_file(platform::join(dir, "data.kv"), bytes_of(s))) {
                error = "cannot write " + platform::join(dir, "data.kv");
                return;
            }
            table_committed = true;
            if (!step_ok(FoldStep::TableWritten)) {
                for (const std::string& f : obsolete_files) failed_unlinks.push_back(f);
                return;
            }
            if (!sync_dir()) {
                error = "cannot sync " + dir;
                for (const std::string& f : obsolete_files) failed_unlinks.push_back(f);
                return;
            }
            dir_synced = true;
            if (!step_ok(FoldStep::TableSynced)) {
                for (const std::string& f : obsolete_files) failed_unlinks.push_back(f);
                return;
            }
            for (const std::string& name : obsolete_files) {
                const std::string p = platform::join(dir, name);
                const bool allow = !before_unlink || before_unlink(name);
                if (!allow || (platform::exists(p) && !platform::remove_file(p))) {
                    failed_unlinks.push_back(name);
                    core::emit(core::Severity::Error, "persist", "the store " + dir + " cannot remove obsolete segment " + name);
                }
            }
            if (!step_ok(FoldStep::OldSegmentsRemoved)) return;
            const std::string prev = platform::join(dir, "log.prev");
            if (remove_log_prev && platform::exists(prev)) {
                if (!platform::remove_file(prev)) { error = "cannot remove " + prev; return; }
            }
            log_prev_removed = true;
            if (!sync_dir()) { error = "cannot sync " + dir; return; }
            ok = failed_unlinks.empty();
            return;
        }
        // Write new immutable segments (cold stream then hot stream), sync directory before updating data.kv.
        std::vector<SegmentMeta> table_entries = retained_table;
        auto write_stream = [&](const std::vector<PlannedSegment>& stream, std::vector<SegmentMeta>& meta_out, std::vector<std::vector<std::string>>* tomb_out) -> bool {
            for (const PlannedSegment& ps : stream) {
                JAGE_PROFILE_ZONE("persist.kv.fold.segment", "persist");
                SegmentMeta meta;
                const std::string bytes = serialize_segment(ps.id, ps.min_seq, ps.max_seq, ps.entries, meta);
                const std::string seg_name = segment_filename(ps.id);
                const std::string seg_path = platform::join(dir, seg_name);
                if (!platform::write_file(seg_path, bytes_of(bytes))) {
                    error = "cannot write " + seg_path;
                    return false;
                }
                written_files.push_back(seg_name);
                written_bytes += bytes.size();
                if (tomb_out != nullptr) {
                    std::vector<std::string> tombs;
                    for (const SegmentEntry& e : ps.entries)
                        if (!e.put) tombs.push_back(e.key);
                    tomb_out->push_back(std::move(tombs));
                }
                table_entries.push_back(meta);
                meta_out.push_back(std::move(meta));
            }
            return true;
        };
        if (!write_stream(planned_cold, written_cold, nullptr)) return;
        if (!write_stream(planned_hot, written_hot, &hot_tombstones)) return;
        if ((!planned_cold.empty() || !planned_hot.empty()) && !sync_dir()) {
            error = "cannot sync " + dir;
            return;
        }
        if (!step_ok(FoldStep::SegmentsWritten)) return;
        std::sort(table_entries.begin(), table_entries.end(), [](const SegmentMeta& a, const SegmentMeta& b) { return a.id < b.id; });
        const std::string table_bytes = serialize_v2_table(sequence, next_segment_id, table_entries);
        written_bytes += table_bytes.size();
        snapshot_bytes = table_bytes.size();
        for (const SegmentMeta& seg : table_entries) snapshot_bytes += seg.bytes;
        if (!platform::write_file(platform::join(dir, "data.kv"), bytes_of(table_bytes))) {
            error = "cannot write " + platform::join(dir, "data.kv");
            return;
        }
        table_committed = true;
        if (!step_ok(FoldStep::TableWritten)) {
            for (const std::string& f : obsolete_files) failed_unlinks.push_back(f);
            return;
        }
        if (!sync_dir()) {
            error = "cannot sync " + dir;
            for (const std::string& f : obsolete_files) failed_unlinks.push_back(f);
            return;
        }
        dir_synced = true;
        if (!step_ok(FoldStep::TableSynced)) {
            for (const std::string& f : obsolete_files) failed_unlinks.push_back(f);
            return;
        }
        for (const std::string& name : obsolete_files) {
            const std::string p = platform::join(dir, name);
            const bool allow = !before_unlink || before_unlink(name);
            if (!allow || (platform::exists(p) && !platform::remove_file(p))) {
                failed_unlinks.push_back(name);
                core::emit(core::Severity::Error, "persist", "the store " + dir + " cannot remove obsolete segment " + name);
            }
        }
        if (!step_ok(FoldStep::OldSegmentsRemoved)) return;
        const std::string prev = platform::join(dir, "log.prev");
        if (remove_log_prev && platform::exists(prev)) {
            if (!platform::remove_file(prev)) { error = "cannot remove " + prev; return; }
        }
        log_prev_removed = true;
        if (!sync_dir()) { error = "cannot sync " + dir; return; }
        ok = (mode == FoldMode::Incremental) ? true : failed_unlinks.empty();
    }

    static void main(void* self) {
        Fold& f = *static_cast<Fold*>(self);
        f.execute();
        f.done.store(true);
        if (f.finished != nullptr) f.finished->store(true);
        if (f.wake) f.wake();
    }
};

// A writer store's queue: frames in submit order, each a keyed batch whose done calls run after its sync; a fold request in its place.
struct KvStore::Writer {
    struct Op {
        bool put = true;
        std::shared_ptr<const std::string> value;
        bool purge = false;  // the frame holds a replace of this key
    };
    static std::uint64_t op_bytes(const std::string& key, const Op& o) noexcept { return (o.put && o.purge ? 2 : 1) * (std::uint64_t{key.size()} + 9) + (o.value ? o.value->size() : 0); }
    struct Item {
        bool fold = false;
        bool taken = false;  // the writer has it: later submits open a new frame
        std::map<std::string, Op, std::less<>> ops;
        std::vector<KvDone> dones;
        KvFoldDone fold_done;
        std::uint64_t bytes = 0, batches = 0, last_submit = 0;
        std::int64_t first_ns = 0;
    };
    static constexpr std::uint64_t kSealBytes = std::uint64_t{1} << 29;
    mutable std::mutex m;
    std::condition_variable wake;
    std::deque<Item> items;
    bool stop = false, nudged = false;
    std::atomic<std::uint64_t> submitter{0};
    std::uint64_t failed_frames = 0, failed_since_line = 0;
    std::atomic<std::uint64_t> write_ns_max{0};
    std::int64_t last_line_ns = 0;
    std::string last_error;
    platform::ThreadHandle thread{};

    static void main(void* self) { static_cast<KvStore*>(self)->writer_main(); }
    // the frame later submits join: the last one while the writer has not taken it and it is below the seal
    Item& open_frame() {
        if (items.empty() || items.back().fold || items.back().taken || items.back().bytes >= kSealBytes) items.emplace_back();
        return items.back();
    }
};

void KvBatch::keep_last() {
    std::map<std::string_view, bool> purged;  // each key: one of its ops is a replace
    std::vector<std::size_t> last;
    for (std::size_t i = ops_.size(); i-- > 0;) {
        const auto [at, first] = purged.try_emplace(ops_[i].key, false);
        if (first) last.push_back(i);
        at->second = at->second || ops_[i].purge;
    }
    for (const std::size_t i : last) ops_[i].purge = ops_[i].put && purged.find(ops_[i].key)->second;
    // moved only now: the map's keys are views of the ops
    std::vector<Op> kept;
    kept.reserve(last.size());
    for (auto i = last.rbegin(); i != last.rend(); ++i) kept.push_back(std::move(ops_[*i]));
    ops_ = std::move(kept);
}

std::uint64_t KvBatch::bytes() const noexcept {
    std::uint64_t n = 0;
    for (const Op& op : ops_) n += op.key.size() + op.value.size() + 9 + (op.put && op.purge ? op.key.size() + 9 : 0);
    return n;
}

KvStore::KvStore() = default;
KvStore::~KvStore() { close(); }

std::uint64_t KvStore::compute_planner_bytes() const noexcept {
    if (!is_segmented_) return 0;
    std::uint64_t bytes = key_owner_.bucket_count() * sizeof(void*) + key_owner_.size() * (sizeof(std::string) + sizeof(std::uint64_t) + 16);
    for (const SegmentMeta& s : segments_) {
        bytes += sizeof(SegmentMeta) + s.put_keys.capacity() * sizeof(std::string) + s.put_payload_bytes.capacity() * sizeof(std::uint32_t);
        for (const std::string& k : s.put_keys) {
            const std::uint64_t heap = string_heap_bytes(k) - sizeof(std::string);
            bytes += heap;
        }
    }
    for (const std::string& k : erased_since_purge_) bytes += string_heap_bytes(k) + 32;
    for (const std::string& k : replaced_since_fold_) bytes += string_heap_bytes(k) + 32;
    return bytes;
}

KvStore::PlannerSnapshot KvStore::planner_snapshot() const {
    std::lock_guard io(io_mutex_);
    PlannerSnapshot out;
    out.segments.reserve(segments_.size());
    for (const SegmentMeta& s : segments_)
        out.segments.push_back(SegmentInfo{s.id, s.bytes, s.total_entries, s.total_payload_bytes, s.live_entries, s.live_bytes});
    for (const auto& [k, v] : key_owner_) out.key_owner.emplace(k, v);
    out.erased_puts = erased_puts_;
    out.erased_tombstone_owner = erased_tombstone_owner_;
    return out;
}

bool KvStore::open(std::string_view directory, std::string& error, KvOptions options) {
    JAGE_PROFILE_ZONE("persist.kv.open", "persist");
    std::lock_guard io(io_mutex_);
    if (open_) { error = "the store is open"; return false; }
    dir_ = platform::normalize(directory);
    options_ = options;
    compact_log_bytes_.store(options.compact_log_bytes);
    if (!platform::create_directories(dir_)) { error = "cannot create " + dir_; return false; }
    if (!lock_.acquire(platform::join(dir_, "lock"))) { error = "the store " + dir_ + " is open in another process"; return false; }
    remove_temp_files();
    Loaded l;
    if (!load(dir_, l, error)) { lock_.release(); return false; }
    const std::string log_path = platform::join(dir_, "log.kv");
    KvStats st;
    st.sequence = l.sequence;
    st.snapshot_bytes = l.snapshot_bytes;
    st.log_bytes = l.log_good;
    st.segments = l.segments.size();
    torn_ = false;
    good_ = l.log_good;
    if (l.log_good < l.log_bytes) {
        st.recovered_tail_bytes = l.log_bytes - l.log_good;
        std::vector<std::uint8_t> b;
        if (!platform::read_file(log_path, b)) { error = "cannot read " + log_path; lock_.release(); return false; }
        b.resize(static_cast<std::size_t>(l.log_good));
        if (!platform::write_file(log_path, b) || !platform::sync_directory(dir_)) { error = "cannot rewrite " + log_path; lock_.release(); return false; }
    }
    Map loaded;
    for (auto& [k, v] : l.data) {
        st.value_bytes += v.size();
        loaded.emplace(k, std::make_shared<const std::string>(std::move(v)));
    }
    st.keys = loaded.size();
    if (!log_.open(log_path)) { error = "cannot open " + log_path; lock_.release(); return false; }
    is_segmented_ = options.segmented || l.is_v2;
    legacy_v1_ = is_segmented_ && !l.is_v2 && l.has_data_file;
    next_segment_id_ = std::max<std::uint64_t>(1, l.next_segment_id);
    segments_ = std::move(l.segments);
    key_owner_ = std::move(l.key_owner);
    erased_puts_ = std::move(l.erased_puts);
    erased_tombstone_owner_ = std::move(l.erased_tombstone_owner);
    if (is_segmented_) {
        dirty_keys_ = std::move(l.dirty_keys);
        erased_since_purge_ = std::move(l.erased_keys);
        replaced_since_fold_ = std::move(l.replaced_keys);
        const auto in_no_segment = [this](const std::string& k) { return !key_has_segment_put(k); };
        std::erase_if(erased_since_purge_, in_no_segment);
        std::erase_if(replaced_since_fold_, in_no_segment);
    } else {
        dirty_keys_.clear();
        erased_since_purge_.clear();
        replaced_since_fold_.clear();
    }
    pending_unlink_.clear();
    remove_orphan_segments();
    st.planner_bytes = compute_planner_bytes();
    {
        std::lock_guard lock(mutex_);
        data_ = std::move(loaded);
        if (options_.writer) durable_ = data_;
        stats_ = st;
        open_ = true;
    }
    // A fold a crash cut short: fold log.prev and any replayed log.kv keys with PurgeErased now.
    if (platform::exists(platform::join(dir_, "log.prev"))) {
        std::string why;
        if (!write_snapshot(why, FoldMode::PurgeErased)) {
            core::emit(core::Severity::Error, "persist", "the store " + dir_ + " did not fold the log a crash left: " + why);
            std::lock_guard lock(mutex_);
            ++stats_.failed_compactions;
        }
        std::string reopened;
        if (!reopen_log(reopened)) { error = reopened; close_locked(); return false; }
    }
    if (options_.writer) {
        writer_ = std::make_unique<Writer>();
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Writer::main, this, writer_->thread)) {
            writer_.reset();
            error = "the store " + dir_ + " cannot start its writer thread";
            close_locked();
            return false;
        }
    }
    return true;
}

void KvStore::close() {
    stop_writer();
    std::lock_guard io(io_mutex_);
    close_locked();
}

// Writes what is queued, one attempt per frame at the close; a frame it cannot write gets done(false). Then the thread ends.
void KvStore::stop_writer() {
    if (!writer_) return;
    {
        std::lock_guard lock(writer_->m);
        writer_->stop = true;
    }
    writer_->wake.notify_all();
    platform::join_thread(writer_->thread);
    std::lock_guard io(io_mutex_);
    finish_fold();
    {
        // what the writer could not write leaves the view: a close's snapshot holds the disk's state only
        std::lock_guard lock(mutex_);
        data_ = std::move(durable_);
        durable_.clear();
    }
    writer_.reset();
}

void KvStore::writer_main() {
    Writer& w = *writer_;
    for (;;) {
        Writer::Item* taken = nullptr;
        bool fold = false, stopping = false;
        {
            std::unique_lock lock(w.m);
            w.wake.wait(lock, [&] { return w.stop || !w.items.empty() || w.nudged || fold_finished_.load(); });
            w.nudged = false;
            stopping = w.stop;
            if (w.items.empty()) {
                lock.unlock();
                std::lock_guard io(io_mutex_);
                poll_fold_locked();
                if (stopping) return;
                continue;
            }
            taken = &w.items.front();
            taken->taken = true;
            fold = taken->fold;
        }
        if (fold) {
            KvFoldDone done;
            {
                std::lock_guard lock(w.m);
                done = std::move(taken->fold_done);
                w.items.pop_front();
            }
            std::string error;
            FoldState state;
            {
                std::lock_guard io(io_mutex_);
                state = fold_now_locked(error);
            }
            if (done) done(state, error);
            continue;
        }
        // the front frame is taken: submits go to a new one, so its operations are read without the queue's lock
        Writer::Item& front = *taken;
        KvBatch batch;
        for (const auto& [k, op] : front.ops) {
            if (!op.put) batch.erase(k);
            else if (op.purge) batch.replace(k, *op.value);
            else batch.put(k, *op.value);
        }
        std::string error;
        bool ok = true;
        if (!batch.empty()) {
            JAGE_PROFILE_ZONE("persist.kv.write", "persist");
            const std::int64_t t0 = platform::monotonic_ns();
            std::lock_guard io(io_mutex_);
            ok = write_locked(batch, error);
            const std::uint64_t took = static_cast<std::uint64_t>(platform::monotonic_ns() - t0);
            for (std::uint64_t seen = w.write_ns_max.load(); took > seen && !w.write_ns_max.compare_exchange_weak(seen, took);) {}
            if (ok) poll_fold_locked();
        } else if (fold_finished_.load() || fold_queued_.load()) {
            std::lock_guard io(io_mutex_);
            poll_fold_locked();
        }
        if (ok) {
            std::vector<KvDone> dones;
            {
                std::lock_guard lock(w.m);
                dones = std::move(front.dones);
                const std::uint64_t last = front.last_submit;
                w.items.pop_front();
                std::lock_guard stats(mutex_);
                stats_.durable = std::max(stats_.durable, last);
            }
            for (KvDone& d : dones) if (d) d(true, {});
            continue;
        }
        const std::int64_t now = platform::monotonic_ns();
        std::vector<KvDone> unwritten;
        {
            std::lock_guard lock(w.m);
            ++w.failed_frames;
            ++w.failed_since_line;
            w.last_error = error;
            if (stopping) {
                unwritten = std::move(taken->dones);
                w.items.pop_front();
            }
        }
        if (now - w.last_line_ns >= 10'000'000'000) {
            core::emit(core::Severity::Error, "persist", "the store " + dir_ + " could not write " + std::to_string(w.failed_since_line) + " frame attempts: " + error);
            w.last_line_ns = now;
            w.failed_since_line = 0;
        }
        for (KvDone& d : unwritten) if (d) d(false, "the store " + dir_ + " closed before it could write: " + error);
        if (stopping) continue;
        // the frame stays in front: tried again at once if nudged during the attempt, else at the next nudge or after a second
        std::unique_lock lock(w.m);
        w.wake.wait_for(lock, std::chrono::seconds(1), [&] { return w.stop || w.nudged; });
        w.nudged = false;
    }
}

std::uint64_t KvStore::submit(const KvBatch& batch, KvDone done) {
    JAGE_PROFILE_ZONE("persist.kv.submit", "persist");
    if (!writer_) {
        std::string error;
        const bool ok = commit(batch, error);
        if (done) done(ok, error);
        std::lock_guard lock(mutex_);
        return stats_.sequence;
    }
    Writer& w = *writer_;
    std::vector<std::pair<std::string, Writer::Op>> ops;
    ops.reserve(batch.size());
    for (const KvBatch::Op& op : batch.ops()) ops.emplace_back(op.key, Writer::Op{op.put, op.put ? std::make_shared<const std::string>(op.value) : nullptr, op.purge});
    std::uint64_t n = 0;
    {
        // queue lock, then map lock
        std::lock_guard lock(w.m);
        {
            std::lock_guard view(mutex_);
            for (const auto& [key, o] : ops) {
                if (auto it = data_.find(key); it != data_.end()) { stats_.value_bytes -= it->second->size(); if (!o.put) data_.erase(it); }
                if (o.put) { data_.insert_or_assign(key, o.value); stats_.value_bytes += o.value->size(); }
            }
            stats_.keys = data_.size();
            n = ++stats_.submitted;
        }
        Writer::Item& f = w.open_frame();
        for (auto& [k, o] : ops) {
            const auto it = f.ops.find(k);
            if (it != f.ops.end()) {
                f.bytes -= std::min<std::uint64_t>(f.bytes, Writer::op_bytes(k, it->second));
                o.purge = o.purge || it->second.purge;
            }
            f.bytes += Writer::op_bytes(k, o);
            if (it != f.ops.end()) it->second = std::move(o);
            else f.ops.emplace(std::move(k), std::move(o));
        }
        if (f.first_ns == 0) f.first_ns = platform::monotonic_ns();
        ++f.batches;
        f.last_submit = n;
        f.dones.push_back(std::move(done));
        w.nudged = true;
    }
    w.wake.notify_one();
    return n;
}

void KvStore::barrier(KvDone done) {
    if (!writer_) {
        if (done) done(true, {});
        return;
    }
    Writer& w = *writer_;
    {
        std::lock_guard lock(w.m);
        // the last frame, taken or open, is written after everything before it
        if (w.items.empty() || w.items.back().fold) w.items.emplace_back();
        Writer::Item& f = w.items.back();
        if (f.first_ns == 0) f.first_ns = platform::monotonic_ns();
        f.dones.push_back(std::move(done));
        w.nudged = true;
    }
    w.wake.notify_one();
}

void KvStore::submit_fold(KvFoldDone done) {
    if (!writer_) {
        std::string error;
        const FoldState s = fold_now(error);
        if (done) done(s, error);
        return;
    }
    Writer& w = *writer_;
    {
        std::lock_guard lock(w.m);
        Writer::Item& f = w.items.emplace_back();
        f.fold = true;
        f.fold_done = std::move(done);
        w.nudged = true;
    }
    w.wake.notify_one();
}

void KvStore::bind_submitter() noexcept {
    if (writer_) writer_->submitter.store(platform::current_thread_id());
}

bool KvStore::flush(std::string& error) {
    if (!writer_) return true;
    struct Wait {
        std::mutex m;
        std::condition_variable cv;
        bool done = false, ok = false;
        std::string error;
    };
    auto wait = std::make_shared<Wait>();
    const std::uint64_t failed_before = queue().failed_frames;
    barrier([wait](bool ok, const std::string& e) {
        std::lock_guard lock(wait->m);
        wait->done = true;
        wait->ok = ok;
        wait->error = e;
        wait->cv.notify_all();
    });
    std::unique_lock lock(wait->m);
    while (!wait->done) {
        wait->cv.wait_for(lock, std::chrono::milliseconds(50));
        if (wait->done) break;
        const KvQueue q = queue();
        if (q.failed_frames != failed_before) {
            error = "the store " + dir_ + " could not write a frame: " + q.last_error;
            return false;
        }
    }
    if (!wait->ok) error = wait->error;
    return wait->ok;
}

KvQueue KvStore::queue() const {
    KvQueue q;
    if (!writer_) return q;
    std::lock_guard lock(writer_->m);
    for (const Writer::Item& i : writer_->items) {
        if (i.fold) continue;
        q.bytes += i.bytes;
        q.batches += i.batches;
        if (i.batches != 0) ++q.frames;
        if (i.first_ns != 0 && (q.oldest_ns == 0 || i.first_ns < q.oldest_ns)) q.oldest_ns = i.first_ns;
    }
    q.failed_frames = writer_->failed_frames;
    q.last_error = writer_->last_error;
    q.write_ns_max = writer_->write_ns_max.load();
    return q;
}

std::uint64_t KvStore::take_write_max() noexcept { return writer_ ? writer_->write_ns_max.exchange(0) : 0; }

// Under the folder's lock: remove leftover temp files; never a folder, never through a link.
void KvStore::remove_temp_files() {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir_, entries)) return;
    for (const platform::FileInfo& f : entries) {
        if (f.directory) continue;
        const bool match = f.name.starts_with("data.kv.tmp-") || f.name.starts_with("log.kv.tmp-") || is_segment_temp_filename(f.name);
        if (!match) continue;
        const std::string path = platform::join(dir_, f.name);
        if (platform::is_link(path)) continue;
        if (!platform::remove_file(path)) core::emit(core::Severity::Error, "persist", "the store " + dir_ + " cannot remove the leftover " + f.name);
    }
}

// Under the folder's lock after load(): remove regular seg-<10 digits>.kv files not listed in the loaded segment table.
void KvStore::remove_orphan_segments() {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir_, entries)) return;
    std::set<std::uint64_t> active;
    for (const SegmentMeta& s : segments_) active.insert(s.id);
    for (const platform::FileInfo& f : entries) {
        std::uint64_t id = 0;
        if (f.directory || !parse_segment_filename(f.name, id) || active.contains(id)) continue;
        const std::string path = platform::join(dir_, f.name);
        if (platform::is_link(path)) continue;
        if (!platform::remove_file(path)) core::emit(core::Severity::Error, "persist", "the store " + dir_ + " cannot remove orphan segment " + f.name);
    }
}

void KvStore::retry_pending_unlinks() {
    if (pending_unlink_.empty()) return;
    if ((options_.before_dir_sync && !options_.before_dir_sync()) || !platform::sync_directory(dir_)) return;
    for (auto it = pending_unlink_.begin(); it != pending_unlink_.end();) {
        const std::string path = platform::join(dir_, *it);
        if (!platform::exists(path) || platform::remove_file(path)) it = pending_unlink_.erase(it);
        else ++it;
    }
}

void KvStore::cleanup_uncommitted_segments(const Fold& f) {
    if (f.table_committed || f.written_files.empty()) return;
    for (const std::string& name : f.written_files) {
        const std::string path = platform::join(dir_, name);
        if (platform::exists(path) && !platform::remove_file(path))
            core::emit(core::Severity::Error, "persist", "the store " + dir_ + " cannot remove uncommitted segment " + name);
    }
}

bool KvStore::key_has_segment_put(const std::string& key) const {
    return legacy_v1_ || key_owner_.contains(key) || erased_puts_.contains(key) || (fold_ != nullptr && fold_->dirty_keys.contains(key));
}

void KvStore::close_locked() {
    if (!open_) return;
    finish_fold();
    std::string error;
    if (torn_ && !cut_failed_frame(error)) core::emit(core::Severity::Error, "persist", error);
    // A queued fold is always an erase fold and runs PurgeErased at close.
    if (fold_queued_.exchange(false) && !write_snapshot(error, FoldMode::PurgeErased))
        core::emit(core::Severity::Error, "persist", "the store " + dir_ + " did not write its queued fold at the close: " + error);
    retry_pending_unlinks();
    log_.close();
    {
        std::lock_guard lock(mutex_);
        data_.clear();
        open_ = false;
    }
    segments_.clear();
    key_owner_.clear();
    erased_puts_.clear();
    erased_tombstone_owner_.clear();
    dirty_keys_.clear();
    erased_since_purge_.clear();
    replaced_since_fold_.clear();
    pending_unlink_.clear();
    lock_.release();
}

bool KvStore::is_open() const {
    std::lock_guard lock(mutex_);
    return open_;
}

bool KvStore::get(std::string_view key, std::string& out) const {
    std::lock_guard lock(mutex_);
    const auto it = data_.find(key);
    if (it == data_.end()) return false;
    out = *it->second;
    return true;
}

bool KvStore::contains(std::string_view key) const {
    std::lock_guard lock(mutex_);
    return data_.find(key) != data_.end();
}

bool KvStore::matches(std::string_view key, const std::function<bool(std::string_view)>& same) const {
    std::lock_guard lock(mutex_);
    const auto it = data_.find(key);
    return it != data_.end() && same(*it->second);
}

bool KvStore::append_frame(const KvBatch& batch, std::uint64_t& written, std::string& error) {
    const std::string payload = encode_ops(batch);
    const std::uint64_t seq = stats_.sequence + 1;
    std::string frame(kFrameMagic, 4);
    put32(frame, static_cast<std::uint32_t>(payload.size()));
    put64(frame, seq);
    frame += payload;
    frame += check_of(seq, payload);
    if (options_.before_write) options_.before_write();
    if (!log_.write(frame) || (options_.after_write && !options_.after_write()) || (options_.sync && !log_.sync())) {
        // the failed frame leaves the log at once; when that fails too, before the next commit or the close
        log_.close();
        torn_ = true;
        std::string why;
        if (!cut_failed_frame(why)) core::emit(core::Severity::Error, "persist", why);
        error = "cannot write the log of " + dir_;
        return false;
    }
    written = frame.size();
    return true;
}

// Under the log's lock: the log cut back to its last good frame.
bool KvStore::cut_failed_frame(std::string& error) {
    const std::string log_path = platform::join(dir_, "log.kv");
    std::vector<std::uint8_t> b;
    if (!platform::read_file(log_path, b)) { error = "cannot read " + log_path; return false; }
    if (b.size() > good_) {
        b.resize(static_cast<std::size_t>(good_));
        if (!platform::write_file(log_path, b) || !platform::sync_directory(dir_)) { error = "cannot cut the failed frame from " + log_path; return false; }
    }
    torn_ = false;
    return true;
}

bool KvStore::commit(const KvBatch& batch, std::string& error) {
    JAGE_PROFILE_ZONE("persist.kv.commit", "persist");
    if (batch.empty()) return true;
    if (writer_) {
        if (writer_->submitter.load() == platform::current_thread_id()) {
            error = "a commit on the thread that submits to " + dir_ + " would block it: use submit";
            return false;
        }
        struct Wait {
            std::mutex m;
            std::condition_variable cv;
            bool done = false, ok = false;
            std::string error;
        };
        auto wait = std::make_shared<Wait>();
        (void)submit(batch, [wait](bool ok, const std::string& e) {
            std::lock_guard lock(wait->m);
            wait->done = true;
            wait->ok = ok;
            wait->error = e;
            wait->cv.notify_all();
        });
        std::unique_lock lock(wait->m);
        wait->cv.wait(lock, [&] { return wait->done; });
        if (!wait->ok) error = wait->error;
        return wait->ok;
    }
    // the log's lock covers write, sync and compaction; the map's lock only the apply, so reads wait for no disk
    std::lock_guard io(io_mutex_);
    return write_locked(batch, error);
}

// Under the log's lock: one frame written and synced, applied to the image (a writer store's view took it at the submit), the fold when due.
bool KvStore::write_locked(const KvBatch& batch, std::string& error) {
    if (!open_) { error = "the store is not open"; return false; }
    if (batch.bytes() > kMaxFrame) { error = "a commit is limited to 1 GiB"; return false; }
    std::uint64_t written = 0;
    if (!reopen_log(error) || !append_frame(batch, written, error)) return false;
    good_ += written;
    if (is_segmented_) {
        for (const KvBatch::Op& op : batch.ops()) {
            dirty_keys_.insert(op.key);
            if ((!op.put || op.purge) && key_has_segment_put(op.key)) (op.put ? replaced_since_fold_ : erased_since_purge_).insert(op.key);
        }
    }
    if (writer_) {
        // the image shares a value with the view while the view still holds it
        std::lock_guard lock(mutex_);
        for (const KvBatch::Op& op : batch.ops()) {
            if (!op.put) { durable_.erase(op.key); continue; }
            const auto it = data_.find(op.key);
            durable_.insert_or_assign(op.key, it != data_.end() && *it->second == op.value ? it->second : std::make_shared<const std::string>(op.value));
        }
        stats_.log_bytes = good_;
        ++stats_.sequence;
        ++stats_.commits;
    } else {
        std::lock_guard lock(mutex_);
        stats_.log_bytes = good_;
        ++stats_.sequence;
        for (const KvBatch::Op& op : batch.ops()) {
            if (auto it = data_.find(op.key); it != data_.end()) { stats_.value_bytes -= it->second->size(); if (!op.put) data_.erase(it); }
            if (op.put) { data_.insert_or_assign(op.key, std::make_shared<const std::string>(op.value)); stats_.value_bytes += op.value.size(); }
        }
        stats_.keys = data_.size();
        ++stats_.commits;
    }
    if (good_ <= compact_log_bytes_.load()) return true;
    // the commit is durable: a compaction that fails leaves an append handle and is tried again at the next commit
    std::string why;
    bool folded = true;
    if (!options_.background_compaction) folded = write_snapshot(why, FoldMode::Incremental);
    else {
        if (fold_ && fold_->done.load()) finish_fold();
        folded = fold_ != nullptr || start_fold(why, true, FoldMode::Incremental);
    }
    if (!folded) {
        {
            std::lock_guard lock(mutex_);
            ++stats_.failed_compactions;
        }
        core::emit(core::Severity::Error, "persist", "the store " + dir_ + " did not compact its log after a durable commit: " + why);
        std::string reopened;
        if (!reopen_log(reopened)) core::emit(core::Severity::Error, "persist", reopened);
    }
    return true;
}

bool KvStore::reopen_log(std::string& error) {
    if (log_.is_open()) return true;
    const std::string log_path = platform::join(dir_, "log.kv"), prev = platform::join(dir_, "log.prev");
    if (!platform::exists(log_path) && platform::exists(prev)) {
        if (!platform::rename(prev, log_path)) { error = "cannot move " + prev + " back"; return false; }
        platform::FileInfo info;
        if (!platform::stat(log_path, info)) { error = "cannot read " + log_path; return false; }
        good_ = info.size;
    }
    if (torn_ && !cut_failed_frame(error)) return false;
    const bool created = !platform::exists(log_path);
    if (!log_.open(log_path)) { error = "cannot open " + log_path; return false; }
    if (created) good_ = 0;
    if (!platform::sync_directory(dir_)) { log_.close(); error = "cannot open " + log_path; return false; }
    std::lock_guard lock(mutex_);
    stats_.log_bytes = good_;
    return true;
}

// Under io_mutex_: builds a deterministic two-stream (cold survivors + hot delta/tombstones) fold plan.
std::unique_ptr<KvStore::Fold> KvStore::build_segmented_fold_plan(FoldMode mode, std::uint64_t sequence, std::set<std::string> dirty, std::set<std::string> purged, std::set<std::string> replaced) {
    auto f = std::make_unique<Fold>();
    f->dir = dir_;
    f->segmented = true;
    f->mode = mode;
    f->sequence = sequence;
    f->dirty_keys = std::move(dirty);
    f->purged_keys = std::move(purged);
    f->replaced_keys = std::move(replaced);
    const Map& img = image();
    const FoldMode effective = legacy_v1_ ? FoldMode::Full : mode;

    std::set<std::uint64_t> drop_ids, rewrite_ids;
    std::vector<SegmentEntry> cold_entries, hot_entries;

    if (effective == FoldMode::Full) {
        for (const SegmentMeta& s : segments_) rewrite_ids.insert(s.id);
        cold_entries.reserve(img.size());
        for (const auto& [k, v] : img) cold_entries.push_back(SegmentEntry{true, k, v});
    } else {
        // Project dead entries from dirty keys onto existing segments so 100%-dead hot segments drop immediately.
        std::vector<std::uint64_t> proj_live_entries(segments_.size(), 0);
        std::vector<std::uint64_t> proj_live_bytes(segments_.size(), 0);
        for (std::size_t i = 0; i < segments_.size(); ++i) {
            proj_live_entries[i] = segments_[i].live_entries;
            proj_live_bytes[i] = segments_[i].live_bytes;
        }
        for (const std::string& k : f->dirty_keys) {
            const auto oit = key_owner_.find(k);
            if (oit == key_owner_.end()) continue;
            const auto sit = std::lower_bound(segments_.begin(), segments_.end(), oit->second,
                                              [](const SegmentMeta& s, std::uint64_t id) { return s.id < id; });
            if (sit == segments_.end() || sit->id != oit->second) continue;
            std::uint32_t pb = 0;
            if (segment_has_put(*sit, k, &pb)) {
                const std::size_t idx = static_cast<std::size_t>(sit - segments_.begin());
                if (proj_live_entries[idx] > 0) --proj_live_entries[idx];
                proj_live_bytes[idx] -= std::min<std::uint64_t>(proj_live_bytes[idx], pb);
            }
        }

        // Step A: drop every segment projected to have zero live entries (needed tombstones are carried forward below).
        for (std::size_t i = 0; i < segments_.size(); ++i)
            if (proj_live_entries[i] == 0) drop_ids.insert(segments_[i].id);

        const auto rewrite_holders = [&](const std::string& k) {
            for (const SegmentMeta& s : segments_)
                if (!drop_ids.contains(s.id) && !rewrite_ids.contains(s.id) && segment_has_put(s, k)) rewrite_ids.insert(s.id);
        };
        // Step B (replaced keys, every mode): a segment keeps no mark of a replace as a tombstone is one, so the fold that takes its log purges.
        for (const std::string& k : f->replaced_keys) rewrite_holders(k);

        // Step B (PurgeErased): unconditionally rewrite every retained segment holding any key in erased_puts_ U erased_since_purge_.
        if (effective == FoldMode::PurgeErased) {
            for (const auto& [k, seg_ids] : erased_puts_)
                for (const std::uint64_t id : seg_ids)
                    if (!drop_ids.contains(id)) rewrite_ids.insert(id);
            for (const std::string& k : f->purged_keys) rewrite_holders(k);
            for (const std::string& k : f->dirty_keys)
                if (img.find(k) == img.end()) rewrite_holders(k);
        }

        // Step B (bounded GC + small-segment coalescing + hard segment count cap).
        std::uint64_t total_live_bytes = 0;
        for (const std::uint64_t b : proj_live_bytes) total_live_bytes += b;
        const std::uint64_t target_seg = std::max<std::uint64_t>(options_.target_segment_bytes, 1);
        const std::uint64_t effective_max_segs = std::max<std::uint64_t>(options_.max_segments, total_live_bytes / target_seg + 32);

        struct Cand {
            std::size_t idx = 0;
            std::uint64_t id = 0;
            std::uint64_t dead_bytes = 0;
            std::uint64_t total_bytes = 0;
            std::uint64_t live_bytes = 0;
        };
        std::vector<Cand> dead_cands, small_cands, cap_cands;
        for (std::size_t i = 0; i < segments_.size(); ++i) {
            const SegmentMeta& s = segments_[i];
            if (drop_ids.contains(s.id) || rewrite_ids.contains(s.id)) continue;
            const std::uint64_t dead = s.total_payload_bytes > proj_live_bytes[i] ? s.total_payload_bytes - proj_live_bytes[i] : 0;
            const bool dead_eligible = s.total_payload_bytes > 0 &&
                                       mul_u64(dead, 100) >= mul_u64(s.total_payload_bytes, options_.gc_dead_percent);
            if (dead_eligible) dead_cands.push_back(Cand{i, s.id, dead, s.total_payload_bytes, proj_live_bytes[i]});
            else if (s.bytes < options_.small_segment_bytes) small_cands.push_back(Cand{i, s.id, dead, s.total_payload_bytes, proj_live_bytes[i]});
            else cap_cands.push_back(Cand{i, s.id, dead, s.total_payload_bytes, proj_live_bytes[i]});
        }
        std::sort(dead_cands.begin(), dead_cands.end(), [](const Cand& a, const Cand& b) {
            if (higher_dead_ratio(a.dead_bytes, a.total_bytes, b.dead_bytes, b.total_bytes)) return true;
            if (higher_dead_ratio(b.dead_bytes, b.total_bytes, a.dead_bytes, a.total_bytes)) return false;
            return a.id < b.id;
        });

        std::uint64_t gc_live_bytes = 0;
        std::size_t gc_picked = 0;
        const std::uint64_t budget = options_.fold_rewrite_budget_bytes;
        auto try_pick = [&](const Cand& c) {
            if (gc_picked == 0 && c.live_bytes > budget) {
                rewrite_ids.insert(c.id);
                gc_live_bytes += c.live_bytes;
                ++gc_picked;
                return true;
            }
            if (gc_live_bytes + c.live_bytes <= budget) {
                rewrite_ids.insert(c.id);
                gc_live_bytes += c.live_bytes;
                ++gc_picked;
                return true;
            }
            return false;
        };
        for (const Cand& c : dead_cands) (void)try_pick(c);
        if (small_cands.size() > options_.max_small_segments) {
            const std::size_t excess = small_cands.size() - options_.max_small_segments;
            for (std::size_t i = 0; i < excess; ++i) (void)try_pick(small_cands[i]);
        }
        const std::size_t remaining_segs = segments_.size() - drop_ids.size() - rewrite_ids.size() + (f->dirty_keys.empty() ? 0 : 1);
        if (remaining_segs > effective_max_segs) {
            std::vector<Cand> extra;
            for (const Cand& c : small_cands) if (!rewrite_ids.contains(c.id)) extra.push_back(c);
            for (const Cand& c : cap_cands) if (!rewrite_ids.contains(c.id)) extra.push_back(c);
            std::sort(extra.begin(), extra.end(), [](const Cand& a, const Cand& b) {
                return a.live_bytes != b.live_bytes ? a.live_bytes < b.live_bytes : a.id < b.id;
            });
            std::size_t over = remaining_segs - static_cast<std::size_t>(effective_max_segs);
            for (const Cand& c : extra) {
                if (over == 0) break;
                if (try_pick(c)) --over;
            }
        }

        // Step C (cold stream): unchanged live entries rescued from rewritten segments (walks sorted put_keys, never iterates key_owner_).
        std::size_t cold_reserve = 0;
        for (const SegmentMeta& s : segments_)
            if (rewrite_ids.contains(s.id)) cold_reserve += s.live_entries;
        cold_entries.reserve(cold_reserve);
        for (const SegmentMeta& s : segments_) {
            if (!rewrite_ids.contains(s.id)) continue;
            for (const std::string& k : s.put_keys) {
                if (f->dirty_keys.contains(k)) continue;
                const auto oit = key_owner_.find(k);
                if (oit == key_owner_.end() || oit->second != s.id) continue;
                const auto vit = img.find(k);
                if (vit == img.end()) continue;
                cold_entries.push_back(SegmentEntry{true, k, vit->second});
            }
        }
        if (rewrite_ids.size() > 1) {
            std::sort(cold_entries.begin(), cold_entries.end(), [](const SegmentEntry& a, const SegmentEntry& b) { return a.key < b.key; });
        }

        // Step C (hot stream): dirty live keys + every needed tombstone (never drops a needed tombstone).
        std::map<std::string, SegmentEntry, std::less<>> hot_map;
        for (const std::string& k : f->dirty_keys) {
            const auto vit = img.find(k);
            if (vit != img.end()) {
                hot_map.emplace(k, SegmentEntry{true, k, vit->second});
                continue;
            }
            if (effective == FoldMode::PurgeErased) continue;
            bool in_retained = false;
            for (const SegmentMeta& s : segments_) {
                if (drop_ids.contains(s.id) || rewrite_ids.contains(s.id)) continue;
                if (segment_has_put(s, k)) { in_retained = true; break; }
            }
            if (in_retained) hot_map.emplace(k, SegmentEntry{false, k, nullptr});
        }
        if (effective != FoldMode::PurgeErased) {
            for (const auto& [k, put_segs] : erased_puts_) {
                if (hot_map.contains(k) || img.find(k) != img.end()) continue;
                std::uint64_t max_retained_put = 0;
                for (const std::uint64_t pid : put_segs)
                    if (!drop_ids.contains(pid) && !rewrite_ids.contains(pid)) max_retained_put = std::max(max_retained_put, pid);
                if (max_retained_put == 0) continue;
                const auto tit = erased_tombstone_owner_.find(k);
                const std::uint64_t t_owner = tit != erased_tombstone_owner_.end() ? tit->second : 0;
                const bool need_carry = t_owner == 0 || drop_ids.contains(t_owner) || rewrite_ids.contains(t_owner) || t_owner < max_retained_put;
                if (need_carry) hot_map.emplace(k, SegmentEntry{false, k, nullptr});
            }
        }
        hot_entries.reserve(hot_map.size());
        for (auto& [k, e] : hot_map) hot_entries.push_back(std::move(e));
    }

    for (const SegmentMeta& s : segments_) {
        if (drop_ids.contains(s.id) || rewrite_ids.contains(s.id)) {
            f->removed_ids.insert(s.id);
            f->obsolete_files.push_back(segment_filename(s.id));
        } else {
            SegmentMeta slim;
            slim.id = s.id;
            slim.bytes = s.bytes;
            slim.total_entries = s.total_entries;
            slim.sha256 = s.sha256;
            f->retained_table.push_back(slim);
        }
    }
    std::uint64_t next_id = next_segment_id_;
    const std::uint64_t target = std::max<std::uint64_t>(options_.target_segment_bytes, 1);
    split_into_segments(std::move(cold_entries), target, 0, sequence, next_id, f->planned_cold);
    split_into_segments(std::move(hot_entries), target, sequence, sequence, next_id, f->planned_hot);
    f->next_segment_id = next_id;
    return f;
}

// Under io_mutex_: updates in-memory segment table in O(changed + rewritten) once data.kv has been atomically replaced.
void KvStore::apply_committed_fold(Fold& f) {
    if (f.downgrade_v1) {
        is_segmented_ = false;
        legacy_v1_ = false;
        next_segment_id_ = 1;
        segments_.clear();
        key_owner_.clear();
        erased_puts_.clear();
        erased_tombstone_owner_.clear();
        dirty_keys_.clear();
        erased_since_purge_.clear();
        replaced_since_fold_.clear();
        for (const std::string& name : f.failed_unlinks) pending_unlink_.insert(name);
        return;
    }
    if (!f.segmented) return;
    // Step 1: drop removed segments and clear key_owner_ entries pointing to them.
    for (const SegmentMeta& s : segments_) {
        if (!f.removed_ids.contains(s.id)) continue;
        for (const std::string& k : s.put_keys) {
            if (auto it = key_owner_.find(k); it != key_owner_.end() && it->second == s.id) key_owner_.erase(it);
        }
    }
    std::erase_if(segments_, [&](const SegmentMeta& s) { return f.removed_ids.contains(s.id); });
    for (auto it = erased_puts_.begin(); it != erased_puts_.end();) {
        for (const std::uint64_t rid : f.removed_ids) it->second.erase(rid);
        if (it->second.empty()) {
            erased_tombstone_owner_.erase(it->first);
            it = erased_puts_.erase(it);
        } else {
            if (auto tit = erased_tombstone_owner_.find(it->first); tit != erased_tombstone_owner_.end() && f.removed_ids.contains(tit->second)) tit->second = 0;
            ++it;
        }
    }
    // Step 2: append new cold segments (live keys rescued from rewritten segments).
    for (SegmentMeta& cseg : f.written_cold) {
        for (std::size_t i = 0; i < cseg.put_keys.size(); ++i) {
            key_owner_[cseg.put_keys[i]] = cseg.id;
            ++cseg.live_entries;
            cseg.live_bytes += cseg.put_payload_bytes[i];
        }
        segments_.push_back(std::move(cseg));
    }
    // Step 3: append new hot segments (puts and tombstones).
    for (std::size_t h = 0; h < f.written_hot.size(); ++h) {
        SegmentMeta& hseg = f.written_hot[h];
        for (std::size_t i = 0; i < hseg.put_keys.size(); ++i) {
            const std::string& k = hseg.put_keys[i];
            if (const auto oit = key_owner_.find(k); oit != key_owner_.end()) {
                if (SegmentMeta* old = find_segment(segments_, oit->second)) {
                    std::uint32_t pb = 0;
                    if (segment_has_put(*old, k, &pb)) {
                        --old->live_entries;
                        old->live_bytes -= pb;
                    }
                }
            }
            if (erased_puts_.contains(k)) {
                erased_puts_.erase(k);
                erased_tombstone_owner_.erase(k);
            }
            key_owner_[k] = hseg.id;
            ++hseg.live_entries;
            hseg.live_bytes += hseg.put_payload_bytes[i];
        }
        const std::vector<std::string>& tombs = h < f.hot_tombstones.size() ? f.hot_tombstones[h] : std::vector<std::string>{};
        for (const std::string& k : tombs) {
            if (const auto oit = key_owner_.find(k); oit != key_owner_.end()) {
                if (SegmentMeta* old = find_segment(segments_, oit->second)) {
                    std::uint32_t pb = 0;
                    if (segment_has_put(*old, k, &pb)) {
                        --old->live_entries;
                        old->live_bytes -= pb;
                    }
                }
                key_owner_.erase(oit);
            }
            std::set<std::uint64_t> put_segs;
            for (const SegmentMeta& old : segments_)
                if (segment_has_put(old, k)) put_segs.insert(old.id);
            if (!put_segs.empty()) {
                erased_puts_[k] = std::move(put_segs);
                erased_tombstone_owner_[k] = hseg.id;
            }
        }
        segments_.push_back(std::move(hseg));
    }
    legacy_v1_ = false;
    next_segment_id_ = f.next_segment_id;
    for (const std::string& name : f.failed_unlinks) pending_unlink_.insert(name);
    if (!f.ok && !f.purged_keys.empty()) erased_since_purge_.insert(f.purged_keys.begin(), f.purged_keys.end());
    for (auto it = erased_since_purge_.begin(); it != erased_since_purge_.end();) {
        if (key_owner_.contains(*it) || erased_puts_.contains(*it)) ++it;
        else it = erased_since_purge_.erase(it);
    }
}

// Under io_mutex_: rotates log.kv -> log.prev, plans the fold in O(changed + rewritten), and runs it on the fold thread.
bool KvStore::start_fold(std::string& error, bool inline_without_thread, FoldMode mode) {
    const auto fold_now = [this] { return options_.fold_clock_ns ? options_.fold_clock_ns() : platform::monotonic_ns(); };
    const std::string log_path = platform::join(dir_, "log.kv"), prev = platform::join(dir_, "log.prev");
    if (platform::exists(prev)) return write_snapshot(error, FoldMode::PurgeErased);
    const std::int64_t rotate_t0 = fold_now();
    {
        JAGE_PROFILE_ZONE("persist.kv.fold.rotate", "persist");
        retry_pending_unlinks();
        log_.close();
        if (!platform::rename(log_path, prev)) { error = "cannot rotate " + log_path; return false; }
        if (options_.after_fold_step && !options_.after_fold_step(FoldStep::Rotated)) { error = "fold stopped after rotation"; return false; }
        if (!log_.open(log_path)) { error = "cannot rotate " + log_path; return false; }
        good_ = 0;
        torn_ = false;
        if ((options_.before_dir_sync && !options_.before_dir_sync()) || !platform::sync_directory(dir_)) {
            log_.close();
            error = "cannot rotate " + log_path;
            return false;
        }
        if (options_.after_fold_step && !options_.after_fold_step(FoldStep::RotatedEmpty)) { error = "fold stopped after empty log"; return false; }
    }
    const std::uint64_t rotate_ns = static_cast<std::uint64_t>(std::max<std::int64_t>(0, fold_now() - rotate_t0));
    JAGE_PROFILE_ZONE("persist.kv.fold.plan", "persist");
    const std::int64_t plan_t0 = fold_now();
    std::uint64_t seq = 0;
    {
        std::lock_guard lock(mutex_);
        seq = stats_.sequence;
        stats_.log_bytes = 0;
    }
    if (is_segmented_) {
        std::set<std::string> plan_dirty = std::move(dirty_keys_);
        dirty_keys_.clear();
        std::set<std::string> plan_purged;
        if (mode != FoldMode::Incremental) {
            plan_purged = std::move(erased_since_purge_);
            erased_since_purge_.clear();
        }
        fold_ = build_segmented_fold_plan(mode, seq, std::move(plan_dirty), std::move(plan_purged), std::exchange(replaced_since_fold_, {}));
    } else {
        fold_ = std::make_unique<Fold>();
        fold_->dir = dir_;
        fold_->segmented = false;
        fold_->mode = mode;
        fold_->sequence = seq;
        if (writer_) fold_->v1_image = durable_;
        else {
            std::lock_guard lock(mutex_);
            fold_->v1_image = data_;
        }
    }
    fold_->rotate_ns = rotate_ns;
    fold_->plan_ns = static_cast<std::uint64_t>(std::max<std::int64_t>(0, fold_now() - plan_t0));
    fold_->finished = &fold_finished_;
    fold_->before = options_.before_fold;
    fold_->after_step = options_.after_fold_step;
    fold_->before_unlink = options_.before_unlink;
    fold_->before_dir_sync = options_.before_dir_sync;
    if (writer_) fold_->wake = [w = writer_.get()] {
        {
            std::lock_guard lock(w->m);
            w->nudged = true;
        }
        w->wake.notify_one();
    };
    fold_running_.store(true);
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Fold::main, fold_.get(), fold_thread_)) {
        if (inline_without_thread) Fold::main(fold_.get());
        else {
            if (is_segmented_) {
                dirty_keys_.insert(fold_->dirty_keys.begin(), fold_->dirty_keys.end());
                erased_since_purge_.insert(fold_->purged_keys.begin(), fold_->purged_keys.end());
                replaced_since_fold_.insert(fold_->replaced_keys.begin(), fold_->replaced_keys.end());
            }
            fold_.reset();
            fold_running_.store(false);
            error = "the fold thread did not start: log.prev is folded when the store opens again";
            return false;
        }
    }
    return true;
}

// Under io_mutex_: joins fold thread and commits segment-table state whenever data.kv was atomically replaced.
void KvStore::finish_fold() {
    if (!fold_) return;
    platform::join_thread(fold_thread_);
    if (fold_->table_committed) {
        apply_committed_fold(*fold_);
    } else {
        cleanup_uncommitted_segments(*fold_);
        if (is_segmented_) {
            dirty_keys_.insert(fold_->dirty_keys.begin(), fold_->dirty_keys.end());
            erased_since_purge_.insert(fold_->purged_keys.begin(), fold_->purged_keys.end());
            replaced_since_fold_.insert(fold_->replaced_keys.begin(), fold_->replaced_keys.end());
        }
    }
    const std::uint64_t pbytes = compute_planner_bytes();
    if (fold_->ok) {
        std::lock_guard lock(mutex_);
        stats_.snapshot_bytes = fold_->snapshot_bytes;
        stats_.segments = segments_.size();
        stats_.last_fold_written_bytes = fold_->written_bytes;
        stats_.last_fold_rotate_ns = fold_->rotate_ns;
        stats_.last_fold_plan_ns = fold_->plan_ns;
        stats_.last_fold_ns = fold_->exec_ns;
        stats_.planner_bytes = pbytes;
        ++stats_.compactions;
    } else {
        core::emit(core::Severity::Error, "persist", "the store " + dir_ + " did not fold its log" + (fold_->error.empty() ? std::string() : ": " + fold_->error));
        std::lock_guard lock(mutex_);
        if (fold_->table_committed) {
            stats_.snapshot_bytes = fold_->snapshot_bytes;
            stats_.segments = segments_.size();
            stats_.planner_bytes = pbytes;
        }
        ++stats_.failed_compactions;
    }
    fold_.reset();
    fold_finished_.store(false);
    fold_running_.store(false);
}

bool KvStore::put(std::string_view key, std::string_view value, std::string& error) {
    KvBatch b;
    b.put(key, value);
    return commit(b, error);
}

bool KvStore::erase(std::string_view key, std::string& error) {
    KvBatch b;
    b.erase(key);
    return commit(b, error);
}

std::vector<std::string> KvStore::keys(std::string_view prefix) const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> out;
    for (auto it = data_.lower_bound(prefix); it != data_.end() && std::string_view(it->first).starts_with(prefix); ++it) out.push_back(it->first);
    return out;
}

bool KvStore::page(std::string_view prefix, std::string_view after, std::size_t limit, std::vector<std::pair<std::string, std::string>>& out) const {
    std::lock_guard lock(mutex_);
    out.clear();
    auto it = after.empty() || after < prefix ? data_.lower_bound(prefix) : data_.upper_bound(after);
    for (; it != data_.end() && std::string_view(it->first).starts_with(prefix); ++it) {
        if (out.size() == limit) return true;
        out.emplace_back(it->first, *it->second);
    }
    return false;
}

void KvStore::scan(std::string_view prefix, const std::function<void(const std::string&, const std::string&)>& fn) const {
    std::lock_guard lock(mutex_);
    for (auto it = data_.lower_bound(prefix); it != data_.end() && std::string_view(it->first).starts_with(prefix); ++it) fn(it->first, *it->second);
}

// Synchronous fold under io_mutex_: writes snapshot or segments + data.kv, removes log.prev, and restarts log.kv empty.
bool KvStore::write_snapshot(std::string& error, FoldMode mode, int force_format) {
    JAGE_PROFILE_ZONE("persist.kv.compact", "persist");
    finish_fold();
    retry_pending_unlinks();
    const std::int64_t plan_t0 = platform::monotonic_ns();
    std::uint64_t sequence = 0;
    {
        std::lock_guard lock(mutex_);
        sequence = stats_.sequence;
    }
    const bool use_v2 = force_format == 2 || (force_format == 0 && is_segmented_);
    std::unique_ptr<Fold> f;
    if (use_v2) {
        if (!is_segmented_) {
            is_segmented_ = true;
            legacy_v1_ = true;
        }
        std::set<std::string> plan_dirty = std::move(dirty_keys_);
        dirty_keys_.clear();
        std::set<std::string> plan_purged;
        if (mode != FoldMode::Incremental) {
            plan_purged = std::move(erased_since_purge_);
            erased_since_purge_.clear();
        }
        const FoldMode effective = force_format == 2 ? FoldMode::Full : mode;
        f = build_segmented_fold_plan(effective, sequence, std::move(plan_dirty), std::move(plan_purged), std::exchange(replaced_since_fold_, {}));
    } else {
        f = std::make_unique<Fold>();
        f->dir = dir_;
        f->segmented = false;
        f->downgrade_v1 = (force_format == 1 && is_segmented_);
        f->mode = FoldMode::Full;
        f->sequence = sequence;
        f->v1_image = image();
        if (f->downgrade_v1) {
            for (const SegmentMeta& s : segments_) f->obsolete_files.push_back(segment_filename(s.id));
        }
    }
    f->plan_ns = static_cast<std::uint64_t>(platform::monotonic_ns() - plan_t0);
    f->after_step = options_.after_fold_step;
    f->before_unlink = options_.before_unlink;
    f->before_dir_sync = options_.before_dir_sync;
    f->execute();
    if (f->table_committed) {
        apply_committed_fold(*f);
    } else {
        cleanup_uncommitted_segments(*f);
        if (use_v2) {
            dirty_keys_.insert(f->dirty_keys.begin(), f->dirty_keys.end());
            erased_since_purge_.insert(f->purged_keys.begin(), f->purged_keys.end());
            replaced_since_fold_.insert(f->replaced_keys.begin(), f->replaced_keys.end());
        }
    }
    if (!f->ok) {
        error = f->error.empty() ? ("cannot compact " + dir_) : f->error;
        if (f->table_committed) {
            std::lock_guard lock(mutex_);
            stats_.snapshot_bytes = f->snapshot_bytes;
            stats_.segments = segments_.size();
            stats_.planner_bytes = compute_planner_bytes();
        }
        return false;
    }
    const std::string log_path = platform::join(dir_, "log.kv");
    log_.close();
    if (!platform::write_file(log_path, {})) { error = "cannot restart " + log_path; return false; }
    good_ = 0;
    torn_ = false;
    const std::uint64_t pbytes = compute_planner_bytes();
    {
        std::lock_guard lock(mutex_);
        stats_.snapshot_bytes = f->snapshot_bytes;
        stats_.segments = segments_.size();
        stats_.last_fold_written_bytes = f->written_bytes;
        stats_.last_fold_rotate_ns = 0;
        stats_.last_fold_plan_ns = f->plan_ns;
        stats_.last_fold_ns = f->exec_ns;
        stats_.planner_bytes = pbytes;
        stats_.log_bytes = 0;
        ++stats_.compactions;
    }
    if (!platform::sync_directory(dir_) || !log_.open(log_path)) { error = "cannot restart " + log_path; return false; }
    return true;
}

bool KvStore::compact(std::string& error) { return compact_format(0, error); }

bool KvStore::compact_format(int format, std::string& error) {
    if (format < 0 || format > 2) { error = "compact format must be 1 or 2"; return false; }
    std::lock_guard io(io_mutex_);
    if (!open_) { error = "the store is not open"; return false; }
    if (write_snapshot(error, FoldMode::Full, format)) return true;
    std::string reopened;
    if (!reopen_log(reopened)) error += "; " + reopened;
    return false;
}

std::string_view fold_state_name(FoldState s) noexcept {
    switch (s) {
        case FoldState::None: return "none";
        case FoldState::Started: return "started";
        case FoldState::Queued: return "queued";
        case FoldState::Blocked: return "blocked";
        case FoldState::Failed: return "failed";
        case FoldState::Asked: return "asked";
    }
    return "none";
}

FoldState KvStore::fold_now(std::string& error) {
    if (writer_) { error = "the store " + dir_ + " has a writer: use submit_fold"; return FoldState::Failed; }
    std::lock_guard io(io_mutex_);
    return fold_now_locked(error);
}

FoldState KvStore::fold_now_locked(std::string& error) {
    if (!open_) { error = "the store is not open"; return FoldState::Failed; }
    if (fold_ && fold_->done.load()) finish_fold();
    if (fold_) {
        fold_queued_.store(true);
        return FoldState::Queued;
    }
    if (platform::exists(platform::join(dir_, "log.prev"))) { error = "the log.prev of a failed fold stays until the store opens again"; return FoldState::Blocked; }
    return start_fold(error, false, FoldMode::PurgeErased) ? FoldState::Started : FoldState::Failed;
}

void KvStore::poll_fold() {
    if (writer_ || (!fold_finished_.load() && !fold_queued_.load())) return;
    std::unique_lock io(io_mutex_, std::try_to_lock);
    if (!io.owns_lock()) return;
    poll_fold_locked();
}

void KvStore::poll_fold_locked() {
    if ((!fold_finished_.load() && !fold_queued_.load()) || !open_) return;
    if (fold_ && fold_->done.load()) finish_fold();
    if (fold_ || !fold_queued_.exchange(false)) return;
    std::string why;
    if (platform::exists(platform::join(dir_, "log.prev"))) why = "the log.prev of a failed fold stays until the store opens again";
    else if (start_fold(why, false, FoldMode::PurgeErased)) return;
    core::emit(core::Severity::Error, "persist", "the store " + dir_ + " did not start its queued fold: " + why);
    std::lock_guard lock(mutex_);
    ++stats_.failed_compactions;
}

KvStats KvStore::stats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

bool verify_store(std::string_view directory, KvStats& stats, std::vector<std::string>& findings, std::string& error) {
    const std::string dir = platform::normalize(directory);
    if (!platform::is_directory(dir)) { error = dir + " is no store"; return false; }
    Loaded l;
    if (!load(dir, l, error)) {
        findings.push_back(error);
        return false;
    }
    stats = KvStats{};
    stats.sequence = l.sequence;
    stats.keys = l.data.size();
    stats.snapshot_bytes = l.snapshot_bytes;
    stats.log_bytes = l.log_good;
    stats.segments = l.segments.size();
    for (const auto& [k, v] : l.data) stats.value_bytes += v.size();
    if (l.log_good < l.log_bytes) {
        stats.recovered_tail_bytes = l.log_bytes - l.log_good;
        findings.push_back("log.kv ends with " + std::to_string(stats.recovered_tail_bytes) + " bytes of a torn commit at byte offset " + std::to_string(l.log_good) + "; opening the store drops them");
    }
    std::set<std::uint64_t> active;
    for (const KvStore::SegmentMeta& s : l.segments) active.insert(s.id);
    std::vector<platform::FileInfo> files;
    if (platform::list_directory(dir, files)) {
        for (const platform::FileInfo& f : files) {
            std::uint64_t id = 0;
            if (!f.directory && parse_segment_filename(f.name, id) && !active.contains(id))
                findings.push_back(f.name + " is unlisted in data.kv (a fold in flight or a crash left it)");
        }
    }
    return true;
}

bool read_store(std::string_view directory, std::string_view prefix, std::vector<std::pair<std::string, std::string>>& out, std::uint64_t& sequence, std::string& error) {
    const std::string dir = platform::normalize(directory);
    if (!platform::is_directory(dir)) { error = dir + " is no store"; return false; }
    Loaded l;
    if (!load(dir, l, error)) return false;
    sequence = l.sequence;
    out.clear();
    for (auto it = l.data.lower_bound(prefix); it != l.data.end() && std::string_view(it->first).starts_with(prefix); ++it) out.emplace_back(it->first, it->second);
    return true;
}

}  // namespace jage::persist
