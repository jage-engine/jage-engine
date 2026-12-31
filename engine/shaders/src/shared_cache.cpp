#include "jage/shaders/shared_cache.hpp"

#include <algorithm>
#include <cstring>

namespace jage::shaders {
namespace {
constexpr std::uint8_t kMagic[8] = {'J', 'A', 'G', 'E', 'S', 'H', 'D', '1'};
constexpr std::size_t kHead = sizeof(kMagic) + sizeof(core::Sha256::bytes) * 2;
}  // namespace

std::vector<std::uint8_t> shared_entry(const core::Sha256& key, std::span<const std::uint8_t> entry) {
    const core::Sha256 content = core::sha256(entry);
    std::vector<std::uint8_t> out;
    out.reserve(kHead + entry.size());
    out.insert(out.end(), std::begin(kMagic), std::end(kMagic));
    out.insert(out.end(), key.bytes.begin(), key.bytes.end());
    out.insert(out.end(), content.bytes.begin(), content.bytes.end());
    out.insert(out.end(), entry.begin(), entry.end());
    return out;
}

bool read_shared_entry(const core::Sha256& key, std::span<const std::uint8_t> bytes, std::vector<std::uint8_t>& entry) {
    if (bytes.size() <= kHead || std::memcmp(bytes.data(), kMagic, sizeof kMagic) != 0) return false;
    const auto named = bytes.subspan(sizeof kMagic, key.bytes.size());
    const auto content = bytes.subspan(sizeof kMagic + key.bytes.size(), key.bytes.size());
    const auto body = bytes.subspan(kHead);
    if (!std::equal(named.begin(), named.end(), key.bytes.begin())) return false;
    const core::Sha256 found = core::sha256(body);
    if (!std::equal(content.begin(), content.end(), found.bytes.begin())) return false;
    entry.assign(body.begin(), body.end());
    return true;
}

}  // namespace jage::shaders
