#pragma once
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/platform/file.hpp"

// Shared helpers of the text tests: gzip fixtures, splitting and trimming.
namespace jage::text_tests {

// gzip: 10-byte header, optional fields by FLG, raw deflate, crc32 and size
inline bool read_gzip(const std::string& file, std::string& out) {
    std::vector<std::uint8_t> bytes;
    if (!jage::platform::read_file(file, bytes) || bytes.size() < 18 || bytes[0] != 0x1F || bytes[1] != 0x8B) return false;
    const std::uint8_t flags = bytes[3];
    std::size_t pos = 10;
    if (flags & 4) { const std::size_t xlen = bytes[pos] | static_cast<std::size_t>(bytes[pos + 1]) << 8; pos += 2 + xlen; }
    if (flags & 8) { while (pos < bytes.size() && bytes[pos] != 0) ++pos; ++pos; }
    if (flags & 16) { while (pos < bytes.size() && bytes[pos] != 0) ++pos; ++pos; }
    if (flags & 2) pos += 2;
    std::vector<std::uint8_t> raw;
    std::string error;
    if (!jage::assets::inflate(std::span<const std::uint8_t>(bytes).subspan(pos), raw, error)) { std::printf("    inflate: %s\n", error.c_str()); return false; }
    out.assign(raw.begin(), raw.end());
    return true;
}
inline std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) { const std::size_t i = s.find(sep, start); if (i == std::string_view::npos) { out.push_back(s.substr(start)); return out; } out.push_back(s.substr(start, i - start)); start = i + 1; }
}
inline std::string_view trim(std::string_view s) { while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1); while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1); return s; }
inline std::string fixture(const char* name) { return std::string(JAGE_TEXT_FIXTURES) + "/" + name; }

}  // namespace jage::text_tests

using jage::text_tests::fixture;
using jage::text_tests::read_gzip;
using jage::text_tests::split;
using jage::text_tests::trim;
