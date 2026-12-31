#include "jage/assets/font_subset.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/assets/font.hpp"

namespace jage::assets {
namespace {

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v >> 16));
    out.push_back(static_cast<std::uint8_t>(v >> 24));
}

std::vector<std::uint32_t> canonical_glyphs(std::span<const std::uint32_t> glyphs) {
    std::vector<std::uint32_t> sorted(glyphs.begin(), glyphs.end());
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    return sorted;
}

}  // namespace

core::Sha256 font_subset_key(const core::Sha256& font_hash, std::span<const std::uint32_t> glyphs) {
    const std::vector<std::uint32_t> sorted = canonical_glyphs(glyphs);
    core::Sha256Stream s;
    s.update(std::string_view("jage-font-subset"));
    std::vector<std::uint8_t> header;
    put32(header, kFontSubsetFormat);
    const std::string_view version = font_subsetter_version();
    put32(header, static_cast<std::uint32_t>(version.size()));
    s.update(header);
    s.update(version);
    s.update(std::span<const std::uint8_t>(font_hash.bytes.data(), font_hash.bytes.size()));
    std::vector<std::uint8_t> body;
    body.reserve(4 + sorted.size() * 4);
    put32(body, static_cast<std::uint32_t>(sorted.size()));
    for (const std::uint32_t cp : sorted) put32(body, cp);
    s.update(body);
    return s.finish();
}

bool derive_font_subset(DerivationCache& cache, std::span<const std::uint8_t> bytes, const core::Sha256& font_hash,
                        std::span<const std::uint32_t> glyphs, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    const std::vector<std::uint32_t> sorted = canonical_glyphs(glyphs);
    const core::Sha256 key = font_subset_key(font_hash, sorted);
    std::vector<std::uint8_t> cached;
    if (cache.read(key, cached)) {
        Font check;
        std::string ignored;
        if (check.load(cached, ignored)) {
            out = std::move(cached);
            return true;
        }
    }
    if (!subset_font(bytes, sorted, out, error)) return false;
    (void)cache.write(key, out);
    return true;
}

}  // namespace jage::assets
