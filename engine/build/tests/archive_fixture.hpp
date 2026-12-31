#pragma once
// Zip and tar.gz archives written in memory for the tests of unpacking and of the platform modules' tool home.
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"

namespace archive_fixture {

inline std::vector<std::uint8_t> bytes_of(std::string_view text) { return std::vector<std::uint8_t>(text.begin(), text.end()); }

inline void put16(std::vector<std::uint8_t>& o, std::uint32_t v) { o.push_back(static_cast<std::uint8_t>(v)); o.push_back(static_cast<std::uint8_t>(v >> 8)); }
inline void put32(std::vector<std::uint8_t>& o, std::uint32_t v) { put16(o, v & 0xFFFFu); put16(o, v >> 16); }
inline void put64(std::vector<std::uint8_t>& o, std::uint64_t v) { put32(o, static_cast<std::uint32_t>(v)); put32(o, static_cast<std::uint32_t>(v >> 32)); }

inline std::vector<std::uint8_t> raw_deflate(std::span<const std::uint8_t> data) {
    const std::vector<std::uint8_t> z = jage::assets::zlib_deflate(data);
    return std::vector<std::uint8_t>(z.begin() + 2, z.end() - 4);
}

struct ZipItem {
    ZipItem(std::string n, std::vector<std::uint8_t> d, std::uint32_t m = 0100644, std::uint64_t claimed = UINT64_MAX) : name(std::move(n)), data(std::move(d)), mode(m), declared(claimed) {}
    std::string name;
    std::vector<std::uint8_t> data;
    std::uint32_t mode = 0100644;
    std::uint64_t declared = UINT64_MAX;  // the size the headers claim; the data's own size when left
};

// A zip as an archiver writes it; `zip64` puts every size and offset into zip64 fields and records.
inline std::vector<std::uint8_t> zip_of(const std::vector<ZipItem>& items, bool zip64 = false) {
    std::vector<std::uint8_t> out, central;
    for (const ZipItem& e : items) {
        const std::vector<std::uint8_t> packed = raw_deflate(e.data);
        const std::uint64_t size = e.declared != UINT64_MAX ? e.declared : e.data.size(), offset = out.size();
        const std::uint32_t crc = jage::assets::crc32(e.data);
        std::vector<std::uint8_t> extra;
        if (zip64) { put16(extra, 1); put16(extra, 24); put64(extra, size); put64(extra, packed.size()); put64(extra, offset); }
        put32(out, 0x04034b50u); put16(out, 45); put16(out, 0); put16(out, 8); put16(out, 0); put16(out, 0x21); put32(out, crc);
        put32(out, zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(packed.size())); put32(out, zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(size));
        put16(out, static_cast<std::uint32_t>(e.name.size())); put16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), packed.begin(), packed.end());
        put32(central, 0x02014b50u); put16(central, 3u << 8 | 45); put16(central, 45); put16(central, 0); put16(central, 8); put16(central, 0); put16(central, 0x21);
        put32(central, crc); put32(central, zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(packed.size())); put32(central, zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(size));
        put16(central, static_cast<std::uint32_t>(e.name.size())); put16(central, static_cast<std::uint32_t>(extra.size())); put16(central, 0); put16(central, 0); put16(central, 0);
        put32(central, e.mode << 16); put32(central, zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(offset));
        central.insert(central.end(), e.name.begin(), e.name.end());
        central.insert(central.end(), extra.begin(), extra.end());
    }
    const std::uint64_t cd_offset = out.size();
    out.insert(out.end(), central.begin(), central.end());
    if (zip64) {
        const std::uint64_t record = out.size();
        put32(out, 0x06064b50u); put64(out, 44); put16(out, 45); put16(out, 45); put32(out, 0); put32(out, 0);
        put64(out, items.size()); put64(out, items.size()); put64(out, central.size()); put64(out, cd_offset);
        put32(out, 0x07064b50u); put32(out, 0); put64(out, record); put32(out, 1);
    }
    put32(out, 0x06054b50u); put16(out, 0); put16(out, 0);
    put16(out, zip64 ? 0xFFFFu : static_cast<std::uint32_t>(items.size())); put16(out, zip64 ? 0xFFFFu : static_cast<std::uint32_t>(items.size()));
    put32(out, zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(central.size())); put32(out, zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(cd_offset)); put16(out, 0);
    return out;
}

struct TarItem {
    TarItem(std::string n, char t, std::vector<std::uint8_t> d, std::string l) : name(std::move(n)), type(t), data(std::move(d)), link(std::move(l)) {}
    std::string name;
    char type = '0';
    std::vector<std::uint8_t> data;
    std::string link;
};

// A ustar stream with its end blocks, gzipped.
inline std::vector<std::uint8_t> tar_gz_of(const std::vector<TarItem>& items) {
    std::vector<std::uint8_t> tar;
    for (const TarItem& e : items) {
        std::uint8_t h[512] = {};
        const auto text = [&](std::size_t at, const std::string& s) { for (std::size_t i = 0; i < s.size(); ++i) h[at + i] = static_cast<std::uint8_t>(s[i]); };
        char num[16];
        text(0, e.name);
        text(100, "0000644");
        text(108, "0000000");
        text(116, "0000000");
        std::snprintf(num, sizeof num, "%011llo", static_cast<unsigned long long>(e.data.size()));
        text(124, num);
        text(136, "00000000000");
        text(148, "        ");
        h[156] = static_cast<std::uint8_t>(e.type);
        text(157, e.link);
        text(257, "ustar");
        text(263, "00");
        unsigned sum = 0;
        for (const std::uint8_t c : h) sum += c;
        std::snprintf(num, sizeof num, "%06o", sum);
        text(148, num);
        tar.insert(tar.end(), h, h + 512);
        tar.insert(tar.end(), e.data.begin(), e.data.end());
        tar.resize((tar.size() + 511) / 512 * 512, 0);
    }
    tar.resize(tar.size() + 1024, 0);
    std::vector<std::uint8_t> gz = {0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
    const std::vector<std::uint8_t> packed = raw_deflate(tar);
    gz.insert(gz.end(), packed.begin(), packed.end());
    put32(gz, jage::assets::crc32(tar));
    put32(gz, static_cast<std::uint32_t>(tar.size()));
    return gz;
}

}  // namespace archive_fixture
