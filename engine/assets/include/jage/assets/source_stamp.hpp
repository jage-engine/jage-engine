#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {

struct AssetRecord;

// A stamp is trusted without reading once the volume's clock was this far past it when its content was hashed (manual 10, "Watched folder").
inline constexpr std::int64_t kStampSettleNs = 2'000'000'000;

enum class StampVerdict : std::uint8_t { Same, Differs, Unsure };

[[nodiscard]] constexpr bool stamp_settles(std::int64_t modified_ns, std::int64_t clock_ns) noexcept {
    return modified_ns < clock_ns && static_cast<std::uint64_t>(clock_ns) - static_cast<std::uint64_t>(modified_ns) > static_cast<std::uint64_t>(kStampSettleNs);
}

// Size or stamp differ: Differs; equal on a settled record: Same; equal on one that is not, or beside another change time: Unsure, its content decides.
// `changed_ns`: the record's change time, 0 for none.
[[nodiscard]] constexpr StampVerdict stamp_verdict(const platform::FileInfo& now, std::uint64_t size, std::int64_t modified_ns, bool settled, std::int64_t changed_ns) noexcept {
    if (now.size != size || now.modified_ns != modified_ns) return StampVerdict::Differs;
    return settled && (changed_ns == 0 || now.changed_ns == 0 || now.changed_ns == changed_ns) ? StampVerdict::Same : StampVerdict::Unsure;
}

// The volume's clock: the stamp of this process's probe file in `directory`, written anew without flush or rename; false without one.
[[nodiscard]] bool volume_clock_ns(std::string_view directory, std::int64_t& out);
// This process's probe file in `directory`.
[[nodiscard]] std::string volume_clock_file(std::string_view directory);

enum class SourceMatch : std::uint8_t { Same, Differs, Missing };
// Whether `file` still holds the content the record names; reads and hashes it only on an unsure verdict (`immutable`: unsure counts as same).
// The out parameters are filled only when it read, and `read_out` says whether it did.
[[nodiscard]] SourceMatch source_matches(std::string_view file, const AssetRecord& record, bool immutable,
                                         std::vector<std::uint8_t>* bytes_out = nullptr, core::Sha256* hash_out = nullptr,
                                         bool* read_out = nullptr);

}  // namespace jage::assets
