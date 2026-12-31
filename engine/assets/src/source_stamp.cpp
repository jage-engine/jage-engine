// The stamp rule of the asset database and derived textures (manual 10, "Watched folder").
#include "jage/assets/source_stamp.hpp"

#include <mutex>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/platform/process.hpp"

namespace jage::assets {

std::string volume_clock_file(std::string_view directory) {
    return platform::join(directory, "volume-clock." + std::to_string(platform::current_process_id()));
}

bool volume_clock_ns(std::string_view directory, std::int64_t& out) {
    // one probe file per process: every database of the process takes its turn
    static std::mutex probe_mutex;
    const std::lock_guard lock(probe_mutex);
    const std::string file = volume_clock_file(directory);
    if (!platform::is_directory(directory) && !platform::create_directories(directory)) return false;
    if (platform::exists(file) && !platform::remove_file(file)) return false;
    const std::uint8_t one = 1;
    if (!platform::create_exclusive(file, std::span<const std::uint8_t>(&one, 1), nullptr, false)) return false;
    platform::FileInfo fi;
    if (!platform::stat(file, fi) || fi.directory) return false;
    out = fi.modified_ns;
    return true;
}

SourceMatch source_matches(std::string_view file, const AssetRecord& record, bool immutable, std::vector<std::uint8_t>* bytes_out, core::Sha256* hash_out, bool* read_out) {
    if (read_out != nullptr) *read_out = false;
    platform::FileInfo fi;
    if (!platform::stat(file, fi)) return SourceMatch::Missing;
    const StampVerdict v = stamp_verdict(fi, record.size, record.modified_ns, record.stamp_settled, record.changed_ns);
    if (v == StampVerdict::Differs) return SourceMatch::Differs;
    if (v == StampVerdict::Same || immutable) return SourceMatch::Same;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) return SourceMatch::Differs;
    const core::Sha256 hash = core::sha256(bytes);
    if (read_out != nullptr) *read_out = true;
    if (hash_out != nullptr) *hash_out = hash;
    const bool same = hash == record.content_hash;
    if (bytes_out != nullptr) *bytes_out = std::move(bytes);
    return same ? SourceMatch::Same : SourceMatch::Differs;
}

}  // namespace jage::assets
