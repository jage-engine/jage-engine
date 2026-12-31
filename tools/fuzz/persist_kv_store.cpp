// The key-value store's files: feeds v1 data.kv, v2 segment table + seg-*.kv segments (including tombstones), and log.kv to verify_store and open.
#include <cstdint>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/persist/kv.hpp"
#include "jage/platform/file.hpp"

namespace {

namespace p = jage::platform;

std::span<const std::uint8_t> take_slice(std::span<const std::uint8_t>& cur) {
    if (cur.size() < 2) {
        const auto s = cur;
        cur = {};
        return s;
    }
    const std::size_t n = static_cast<std::size_t>(cur[0]) | (static_cast<std::size_t>(cur[1]) << 8);
    cur = cur.subspan(2);
    const std::size_t len = n < cur.size() ? n : cur.size();
    const auto s = cur.first(len);
    cur = cur.subspan(len);
    return s;
}

void append_slice(jage::fuzz::Bytes& out, const jage::fuzz::Bytes& part) {
    const std::size_t len = part.size() > 65535 ? 65535 : part.size();
    out.push_back(static_cast<std::uint8_t>(len & 0xffu));
    out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xffu));
    out.insert(out.end(), part.begin(), part.begin() + static_cast<std::ptrdiff_t>(len));
}

int run(std::span<const std::uint8_t> input) {
    if (input.empty()) return 0;
    const std::string dir = p::join(jage::fuzz::scratch_directory("persist_kv_store"), "store");
    (void)p::remove_directory(dir);
    if (!p::create_directories(dir)) return 0;
    std::span<const std::uint8_t> body = input.subspan(1);
    const std::uint8_t mode = input[0] % 5;
    if (mode == 0) {
        if (!p::write_file(p::join(dir, "data.kv"), body)) return 0;
    } else if (mode == 1) {
        if (!p::write_file(p::join(dir, "log.kv"), body)) return 0;
    } else if (mode == 2) {
        const std::size_t half = body.size() / 2;
        if (!p::write_file(p::join(dir, "data.kv"), body.first(half))) return 0;
        if (!p::write_file(p::join(dir, "log.kv"), body.subspan(half))) return 0;
    } else if (mode == 3) {
        const auto table = take_slice(body);
        if (!p::write_file(p::join(dir, "data.kv"), table)) return 0;
        if (!p::write_file(p::join(dir, "seg-0000000001.kv"), body)) return 0;
    } else {
        const auto table = take_slice(body);
        const auto seg1 = take_slice(body);
        const auto seg2 = take_slice(body);
        if (!p::write_file(p::join(dir, "data.kv"), table)) return 0;
        if (!p::write_file(p::join(dir, "seg-0000000001.kv"), seg1)) return 0;
        if (!p::write_file(p::join(dir, "seg-0000000002.kv"), seg2)) return 0;
        if (!body.empty() && !p::write_file(p::join(dir, "log.kv"), body)) return 0;
    }
    jage::persist::KvStats stats;
    std::vector<std::string> findings;
    std::string error;
    (void)jage::persist::verify_store(dir, stats, findings, error);
    jage::persist::KvOptions options;
    options.sync = false;
    options.segmented = mode >= 3;
    jage::persist::KvStore store;
    if (!store.open(dir, error, options)) return 0;
    (void)store.keys();
    (void)store.put("fuzz", "value", error);
    store.close();
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::fuzz::Bytes> out;
    std::string error;
    // v1 seeds: log and monolithic snapshot.
    {
        const std::string dir = p::join(jage::fuzz::scratch_directory("persist_kv_store"), "seed-v1");
        (void)p::remove_directory(dir);
        jage::persist::KvOptions options;
        options.sync = false;
        jage::persist::KvStore store;
        if (p::create_directories(dir) && store.open(dir, error, options)) {
            for (int i = 0; i < 6; ++i) (void)store.put("key" + std::to_string(i), std::string(static_cast<std::size_t>(i) * 7, 'v'), error);
            jage::persist::KvBatch batch;
            batch.put("a", "1");
            batch.erase("key2");
            (void)store.commit(batch, error);
            jage::fuzz::Bytes log, snapshot;
            (void)p::read_file(p::join(dir, "log.kv"), log);
            (void)store.compact(error);
            store.close();
            (void)p::read_file(p::join(dir, "data.kv"), snapshot);
            jage::fuzz::Bytes a = {1}, b = {0};
            a.insert(a.end(), log.begin(), log.end());
            b.insert(b.end(), snapshot.begin(), snapshot.end());
            out.push_back(std::move(a));
            out.push_back(std::move(b));
        }
    }
    // v2 seed: segment table + two segments (cold puts + hot update and tombstone) + trailing log.
    {
        const std::string dir = p::join(jage::fuzz::scratch_directory("persist_kv_store"), "seed-v2");
        (void)p::remove_directory(dir);
        jage::persist::KvOptions options;
        options.sync = false;
        options.segmented = true;
        options.compact_log_bytes = 64;
        options.small_segment_bytes = 0;
        jage::persist::KvStore store;
        if (p::create_directories(dir) && store.open(dir, error, options)) {
            jage::persist::KvBatch b1;
            for (int i = 0; i < 6; ++i) b1.put("cold/" + std::to_string(i), std::string(32, static_cast<char>('a' + i)));
            (void)store.commit(b1, error);
            jage::persist::KvBatch b2;
            b2.put("hot/1", std::string(48, 'x'));
            b2.erase("cold/2");
            (void)store.commit(b2, error);
            (void)store.put("tail", "live", error);
            store.close();
            jage::fuzz::Bytes table, seg1, seg2, log;
            (void)p::read_file(p::join(dir, "data.kv"), table);
            (void)p::read_file(p::join(dir, "seg-0000000001.kv"), seg1);
            (void)p::read_file(p::join(dir, "seg-0000000002.kv"), seg2);
            (void)p::read_file(p::join(dir, "log.kv"), log);
            jage::fuzz::Bytes s = {4};
            append_slice(s, table);
            append_slice(s, seg1);
            append_slice(s, seg2);
            s.insert(s.end(), log.begin(), log.end());
            out.push_back(std::move(s));
        }
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(persist_kv_store, run, seeds);
