#include <algorithm>
#include <cmath>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/geo/geo.hpp"
#include "jage/platform/file.hpp"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::geo {
namespace g = core::geo;

namespace {
constexpr double kMetresPerDegree = 111319.49;  // a pi / 180 on WGS84, to express angle errors as lengths

double endpoint_error(double lat, double lon, double ref_lat, double ref_lon) noexcept {
    double s = 0, c = 0;
    g::sincosd(ref_lat, s, c);
    const double dlat = (lat - ref_lat) * kMetresPerDegree;
    const double dlon = g::normalize_angle(lon - ref_lon) * kMetresPerDegree * c;
    return std::sqrt(dlat * dlat + dlon * dlon);
}
}  // namespace

double TestSetResult::worst() const noexcept { return std::max({inverse_distance, inverse_azimuth, direct, direct_back}); }

TestSetResult run_test_set(std::string_view text) {
    TestSetResult r;
    double worst = -1;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        if (line.empty()) continue;
        ++r.lines;
        // JSON number reader; the test set writes fractions as ".257", which JSON spells "0.257"
        std::string json = "[";
        bool gap = true;
        for (const char ch : line) {
            if (ch == ' ' || ch == '\t') { gap = true; continue; }
            if (gap) {
                if (json.size() > 1) json += ',';
                if (ch == '.') json += '0';
            } else if (ch == '.' && json.back() == '-') {
                json += '0';
            }
            gap = false;
            json += ch;
        }
        json += ']';
        core::json::Value v;
        core::json::ParseError pe;
        if (!core::json::parse(json, v, pe) || v.type() != core::json::Type::Array || v.as_array().size() < 7) {
            r.error = "line " + std::to_string(r.lines) + ": expected lat1 lon1 azi1 lat2 lon2 azi2 s12 ...";
            return r;
        }
        double n[7];
        for (std::size_t i = 0; i < 7; ++i) {
            if (!v.as_array()[i].is_number()) { r.error = "line " + std::to_string(r.lines) + ": not a number"; return r; }
            n[i] = v.as_array()[i].as_double();
        }
        const double lat1 = n[0], lon1 = n[1], azi1 = n[2], lat2 = n[3], lon2 = n[4], azi2 = n[5], s12 = n[6];
        const g::GeodesicInverse inv = g::geodesic_inverse(lat1, lon1, lat2, lon2);
        const double e_s = std::fabs(inv.s12 - s12);
        const g::GeodesicDirect from_azi = g::geodesic_direct(lat1, lon1, inv.azi1, s12);
        const double e_a = endpoint_error(from_azi.lat2, from_azi.lon2, lat2, lon2);
        const g::GeodesicDirect dir = g::geodesic_direct(lat1, lon1, azi1, s12);
        const double e_d = endpoint_error(dir.lat2, dir.lon2, lat2, lon2);
        const g::GeodesicDirect back = g::geodesic_direct(lat2, lon2, azi2, -s12);
        const double e_b = endpoint_error(back.lat2, back.lon2, lat1, lon1);
        r.inverse_distance = std::max(r.inverse_distance, e_s);
        r.inverse_azimuth = std::max(r.inverse_azimuth, e_a);
        r.direct = std::max(r.direct, e_d);
        r.direct_back = std::max(r.direct_back, e_b);
        const double here = std::max({e_s, e_a, e_d, e_b});
        if (here > worst) { worst = here; r.worst_line = r.lines; }
    }
    return r;
}

bool read_test_set(std::string_view path, std::string& text, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    if (bytes.size() >= 2 && bytes[0] == 0x1F && bytes[1] == 0x8B) {
        // gzip (RFC 1952): a 10-byte header, the optional fields FLG names, raw deflate, crc32 and size (every read bounded)
        if (bytes.size() < 18) { error = "truncated gzip file " + std::string(path); return false; }
        const std::uint8_t flags = bytes[3];
        std::size_t pos = 10;
        if (flags & 4) {
            if (pos + 2 > bytes.size()) { error = "truncated gzip header in " + std::string(path); return false; }
            pos += 2 + (bytes[pos] | static_cast<std::size_t>(bytes[pos + 1]) << 8);
        }
        if (flags & 8) { while (pos < bytes.size() && bytes[pos] != 0) ++pos; ++pos; }
        if (flags & 16) { while (pos < bytes.size() && bytes[pos] != 0) ++pos; ++pos; }
        if (flags & 2) pos += 2;
        if (pos >= bytes.size() || bytes.size() - pos < 8) { error = "truncated gzip header in " + std::string(path); return false; }
        // the trailer states the crc32 and the size of the inflated data; the stream may not inflate past it
        auto le32 = [&](std::size_t at) { return static_cast<std::uint32_t>(bytes[at]) | static_cast<std::uint32_t>(bytes[at + 1]) << 8 | static_cast<std::uint32_t>(bytes[at + 2]) << 16 | static_cast<std::uint32_t>(bytes[at + 3]) << 24; };
        const std::uint32_t crc = le32(bytes.size() - 8), size = le32(bytes.size() - 4);
        std::vector<std::uint8_t> raw;
        if (!assets::inflate(std::span<const std::uint8_t>(bytes).subspan(pos, bytes.size() - 8 - pos), raw, error, size)) { error = std::string(path) + ": " + error; return false; }
        if (raw.size() != size) { error = std::string(path) + ": inflates to " + std::to_string(raw.size()) + " bytes, the gzip trailer says " + std::to_string(size); return false; }
        if (assets::crc32(raw) != crc) { error = std::string(path) + ": gzip checksum mismatch"; return false; }
        text.assign(raw.begin(), raw.end());
        return true;
    }
    text.assign(bytes.begin(), bytes.end());
    return true;
}

}  // namespace jage::geo
