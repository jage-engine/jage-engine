// IES photometric files, own code from the public description of IESNA LM-63 (manual 15, "IES profiles").
#include "jage/assets/light_profile.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>

#include "jage/assets/assets.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {
namespace {

constexpr double kPi = 3.14159265358979323846;

// A decimal number of digits, sign, point and exponent only, so every platform accepts the same tokens.
bool parse_number(std::string_view tok, double& d) {
    if (tok.empty() || tok.size() >= 64 || !std::all_of(tok.begin(), tok.end(), [](char c) { return (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E'; })) return false;
    if (tok.front() == '+') tok.remove_prefix(1);
    if (tok.empty()) return false;
#if defined(__APPLE__)
    char buf[64];  // the C locale strtod: Apple's libc++ has no floating-point from_chars at the deployment target
    std::memcpy(buf, tok.data(), tok.size());
    buf[tok.size()] = 0;
    char* end = nullptr;
    d = strtod_l(buf, &end, nullptr);
    return end == buf + tok.size();
#else
    const auto r = std::from_chars(tok.data(), tok.data() + tok.size(), d);
    if (r.ec == std::errc::result_out_of_range && r.ptr == tok.data() + tok.size()) {
        const std::size_t e = tok.find_first_of("eE");
        d = e != std::string_view::npos && e + 1 < tok.size() && tok[e + 1] == '-' ? 0.0 : std::numeric_limits<double>::infinity();
        return true;
    }
    return r.ec == std::errc() && r.ptr == tok.data() + tok.size();
#endif
}

// The file's text as lines and, behind the TILT line, as numbers separated by blanks, commas and line ends.
struct Reader {
    std::string_view text, file;
    std::size_t at = 0;
    std::uint32_t line = 1;
    std::string* error = nullptr;

    bool fail(std::uint32_t where, const std::string& why) const {
        *error = std::string(file) + ":" + std::to_string(where) + ": " + why;
        return false;
    }
    bool next_line(std::string_view& out) {
        if (at >= text.size()) return false;
        const std::size_t end = text.find('\n', at);
        out = text.substr(at, (end == std::string_view::npos ? text.size() : end) - at);
        at = end == std::string_view::npos ? text.size() : end + 1;
        ++line;
        while (!out.empty() && (out.back() == '\r' || out.back() == ' ' || out.back() == '\t')) out.remove_suffix(1);
        while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) out.remove_prefix(1);
        return true;
    }
    static bool separator(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ','; }
    bool number(double& out, std::string_view what) {
        while (at < text.size() && separator(text[at])) { if (text[at] == '\n') ++line; ++at; }
        if (at >= text.size()) return fail(line, "the file ends where " + std::string(what) + " is expected");
        const std::size_t start = at;
        while (at < text.size() && !separator(text[at])) ++at;
        const std::string_view tok = text.substr(start, at - start);
        if (!parse_number(tok, out)) {
            std::string shown(tok.substr(0, 24));
            for (char& c : shown) if (c < 0x20 || c > 0x7e) c = '?';
            return fail(line, std::string(what) + " is no number: \"" + shown + "\"");
        }
        if (!std::isfinite(out)) return fail(line, std::string(what) + " is not a finite number");
        return true;
    }
    bool count(std::uint32_t& out, std::string_view what, double least, double most) {
        double v = 0;
        if (!number(v, what)) return false;
        if (v != std::floor(v) || v < least || v > most) {
            char range[96];
            std::snprintf(range, sizeof range, " must be a whole number from %.0f to %.0f", least, most);
            return fail(line, std::string(what) + range);
        }
        out = static_cast<std::uint32_t>(v);
        return true;
    }
};

// The candela at a vertical angle of one horizontal set, linear between the file's angles, 0 outside them.
double along_vertical(const std::vector<double>& angles, const double* set, double degrees) {
    if (degrees < angles.front() || degrees > angles.back()) return 0.0;
    const std::size_t hi = static_cast<std::size_t>(std::lower_bound(angles.begin(), angles.end(), degrees) - angles.begin());
    if (hi == 0) return set[0];
    const double a = angles[hi - 1], b = angles[hi];
    const double t = (degrees - a) / (b - a);
    return set[hi - 1] + (set[hi] - set[hi - 1]) * t;
}

// A horizontal angle of the full circle folded into the range the file states (its planes of symmetry).
double fold_horizontal(double degrees, double first, double last) {
    if (first == 0.0 && last == 90.0) {
        const double half = degrees >= 180.0 ? degrees - 180.0 : degrees;
        return half > 90.0 ? 180.0 - half : half;
    }
    if (first == 0.0 && last == 180.0) return degrees > 180.0 ? 360.0 - degrees : degrees;
    if (first == 90.0 && last == 270.0) return degrees < 90.0 ? 180.0 - degrees : degrees > 270.0 ? 540.0 - degrees : degrees;
    return degrees;
}

void import_light_profile(const ImportInput& in, ImportOutput& out) {
    out.kind = Kind::Other;
    LightProfile profile;
    std::string error;
    if (!parse_light_profile(std::string_view(reinterpret_cast<const char*>(in.bytes.data()), in.bytes.size()), in.relative, profile, error)) { out.error = error; return; }
    core::json::Object meta;
    meta.emplace_back("type", core::json::Value(std::string("light_profile")));
    meta.emplace_back("peak_candela", core::json::Value(profile.peak_candela));
    meta.emplace_back("lumens", core::json::Value(profile.lumens));
    meta.emplace_back("vertical_angles", core::json::Value(static_cast<std::int64_t>(profile.vertical_angles)));
    meta.emplace_back("horizontal_angles", core::json::Value(static_cast<std::int64_t>(profile.horizontal_angles)));
    out.metadata = core::json::Value(std::move(meta));
}

}  // namespace

bool parse_light_profile(std::string_view text, std::string_view file, LightProfile& out, std::string& error) {
    out = LightProfile{};
    Reader r{text, file, 0, 1, &error};
    if (text.size() > kLightProfileMaxBytes) return r.fail(1, "the file is larger than 16 MiB");
    if (text.find('\0') != std::string_view::npos) return r.fail(1, "the file holds a zero byte: an IES file is text");
    // the label lines up to TILT=; the 1986 form has no first line that names the standard
    std::string_view tilt;
    for (;;) {
        std::string_view l;
        const std::uint32_t where = r.line;
        if (!r.next_line(l)) return r.fail(where, "the file ends before its TILT= line");
        if (where > 4096) return r.fail(where, "no TILT= line within the first 4096 lines");
        if (l.size() >= 5 && l.substr(0, 5) == "TILT=") { tilt = l.substr(5); break; }
    }
    while (!tilt.empty() && tilt.front() == ' ') tilt.remove_prefix(1);
    if (tilt == "INCLUDE") {
        std::uint32_t geometry = 0, pairs = 0;
        if (!r.count(geometry, "the lamp to luminaire geometry", 1, 3) || !r.count(pairs, "the number of tilt angles", 1, kLightProfileMaxAngles)) return false;
        double skipped = 0;
        for (std::uint32_t i = 0; i < 2 * pairs; ++i) if (!r.number(skipped, i < pairs ? "a tilt angle" : "a tilt factor")) return false;
    } else if (tilt != "NONE") {
        std::string shown(tilt.substr(0, 48));
        for (char& c : shown) if (c < 0x20 || c > 0x7e) c = '?';
        return r.fail(r.line - 1, "TILT= names \"" + shown + "\": NONE and INCLUDE are read, a tilt file is not");
    }
    std::uint32_t lamps = 0, vertical_count = 0, horizontal_count = 0, type = 0, units = 0;
    double lumens_per_lamp = 0, multiplier = 0, size[3] = {}, ballast = 0, future = 0, watts = 0;
    if (!r.count(lamps, "the number of lamps", 1, 1e6) || !r.number(lumens_per_lamp, "the lumens per lamp") || !r.number(multiplier, "the candela multiplier")) return false;
    if (!(multiplier > 0.0) || multiplier > kLightProfileMaxCandela) return r.fail(r.line, "the candela multiplier must be above 0 and at most 1e12");
    if (!r.count(vertical_count, "the number of vertical angles", 1, kLightProfileMaxAngles) || !r.count(horizontal_count, "the number of horizontal angles", 1, kLightProfileMaxAngles)) return false;
    if (!r.count(type, "the photometric type", 1, 3)) return false;
    if (type != 1) return r.fail(r.line, std::string("the photometric type is ") + (type == 2 ? "B" : "A") + ": type C (1) is read");
    if (!r.count(units, "the units type", 1, 2)) return false;
    for (double& s : size) if (!r.number(s, "a luminous dimension")) return false;
    if (!r.number(ballast, "the ballast factor") || !r.number(future, "the ballast lamp factor") || !r.number(watts, "the input watts")) return false;
    if (!(ballast > 0.0) || ballast > 1e3 || !(future > 0.0) || future > 1e3) return r.fail(r.line, "the ballast factors must be above 0 and at most 1000");
    const double scale = multiplier * ballast * future;
    std::vector<double> vertical(vertical_count), horizontal(horizontal_count);
    for (std::uint32_t i = 0; i < vertical_count; ++i) {
        if (!r.number(vertical[i], "a vertical angle")) return false;
        if (vertical[i] < 0.0 || vertical[i] > 180.0) return r.fail(r.line, "a vertical angle is outside 0 to 180 degrees");
        if (i > 0 && !(vertical[i] > vertical[i - 1])) return r.fail(r.line, "the vertical angles do not rise");
    }
    if (vertical_count < 2) return r.fail(r.line, "a distribution needs two vertical angles or more");
    if ((vertical.front() != 0.0 && vertical.front() != 90.0) || (vertical.back() != 90.0 && vertical.back() != 180.0)) return r.fail(r.line, "the vertical angles must start at 0 or 90 and end at 90 or 180 degrees");
    for (std::uint32_t i = 0; i < horizontal_count; ++i) {
        if (!r.number(horizontal[i], "a horizontal angle")) return false;
        if (horizontal[i] < 0.0 || horizontal[i] > 360.0) return r.fail(r.line, "a horizontal angle is outside 0 to 360 degrees");
        if (i > 0 && !(horizontal[i] > horizontal[i - 1])) return r.fail(r.line, "the horizontal angles do not rise");
    }
    const double first = horizontal.front(), last = horizontal.back();
    const bool around = horizontal_count > 1;
    if (!around && first != 0.0) return r.fail(r.line, "a single horizontal angle must be 0");
    if (around && !((first == 0.0 && (last == 90.0 || last == 180.0 || last == 360.0)) || (first == 90.0 && last == 270.0)))
        return r.fail(r.line, "the horizontal angles must span 0 to 90, 0 to 180, 0 to 360 or 90 to 270 degrees");
    std::vector<double> candela(static_cast<std::size_t>(vertical_count) * horizontal_count);
    double peak = 0;
    for (double& c : candela) {
        if (!r.number(c, "a candela value")) return false;
        if (c < 0.0) return r.fail(r.line, "a candela value is negative");
        c *= scale;
        if (c > kLightProfileMaxCandela) return r.fail(r.line, "a candela value is above 1e12 with the file's multipliers");
        peak = std::max(peak, c);
    }
    if (!(peak > 0.0)) return r.fail(r.line, "every candela value is 0");
    out.vertical_angles = vertical_count;
    out.horizontal_angles = horizontal_count;
    out.peak_candela = peak;
    out.columns = around ? kLightProfileColumns : 1u;
    out.rows = kLightProfileRows;
    out.shape.assign(static_cast<std::size_t>(out.columns) * out.rows, 0.0f);
    const double row_step = 180.0 / static_cast<double>(out.rows - 1), column_step = around ? 360.0 / static_cast<double>(out.columns - 1) : 360.0;
    double integral = 0;
    for (std::uint32_t row = 0; row < out.rows; ++row) {
        const double degrees = static_cast<double>(row) * row_step;
        // the band of the sphere the row stands for, between the middles to its neighbours
        const double low = std::max(degrees - 0.5 * row_step, 0.0) * (kPi / 180.0), high = std::min(degrees + 0.5 * row_step, 180.0) * (kPi / 180.0);
        const double band = core::detmath::cos(low) - core::detmath::cos(high);
        double around_sum = 0;
        for (std::uint32_t column = 0; column < out.columns; ++column) {
            double value = 0;
            if (!around) value = along_vertical(vertical, candela.data(), degrees);
            else {
                const double h = fold_horizontal(column + 1 == out.columns ? 0.0 : static_cast<double>(column) * column_step, first, last);
                const std::size_t hi = std::min<std::size_t>(static_cast<std::size_t>(std::lower_bound(horizontal.begin(), horizontal.end(), h) - horizontal.begin()), horizontal_count - 1);
                const std::size_t lo = hi == 0 ? 0 : hi - 1;
                const double b = along_vertical(vertical, candela.data() + hi * vertical_count, degrees);
                if (hi == lo || horizontal[hi] <= h) value = b;
                else {
                    const double a = along_vertical(vertical, candela.data() + lo * vertical_count, degrees);
                    value = a + (b - a) * ((h - horizontal[lo]) / (horizontal[hi] - horizontal[lo]));
                }
            }
            const double share = std::min(value / peak, 1.0);
            out.shape[static_cast<std::size_t>(row) * out.columns + column] = static_cast<float>(share);
            if (column + 1 < out.columns || !around) around_sum += share;
        }
        integral += band * (around ? around_sum * (2.0 * kPi / static_cast<double>(out.columns - 1)) : around_sum * 2.0 * kPi);
    }
    out.integral = integral;
    out.lumens = peak * integral;
    return true;
}

double light_profile_at(const LightProfile& profile, double vertical_degrees, double horizontal_degrees) noexcept {
    if (profile.shape.empty() || profile.rows < 2) return 1.0;
    const double v = std::clamp(vertical_degrees, 0.0, 180.0) / 180.0 * static_cast<double>(profile.rows - 1);
    const std::uint32_t r0 = std::min(static_cast<std::uint32_t>(v), profile.rows - 2);
    const double tv = v - static_cast<double>(r0);
    double h = profile.columns > 1 ? horizontal_degrees - 360.0 * std::floor(horizontal_degrees / 360.0) : 0.0;
    h = profile.columns > 1 ? h / 360.0 * static_cast<double>(profile.columns - 1) : 0.0;
    const std::uint32_t c0 = profile.columns > 1 ? std::min(static_cast<std::uint32_t>(h), profile.columns - 2) : 0u, c1 = profile.columns > 1 ? c0 + 1 : 0u;
    const double th = h - static_cast<double>(c0);
    const auto at = [&](std::uint32_t row, std::uint32_t column) { return static_cast<double>(profile.shape[static_cast<std::size_t>(row) * profile.columns + column]); };
    const double top = at(r0, c0) + (at(r0, c1) - at(r0, c0)) * th, bottom = at(r0 + 1, c0) + (at(r0 + 1, c1) - at(r0 + 1, c0)) * th;
    return top + (bottom - top) * tv;
}

std::string light_profile_text(const std::vector<double>& vertical, const std::vector<double>& horizontal, const std::vector<double>& candela) {
    std::string text = "IESNA:LM-63-2002\n[TEST] generated\n[MANUFAC] none\nTILT=NONE\n";
    char buf[96];
    std::snprintf(buf, sizeof buf, "1 -1 1 %zu %zu 1 2 0 0 0\n1 1 0\n", vertical.size(), horizontal.size());
    text += buf;
    const auto row = [&](const double* values, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            std::snprintf(buf, sizeof buf, "%.6f%c", values[i], i + 1 == count ? '\n' : ' ');
            text += buf;
        }
    };
    row(vertical.data(), vertical.size());
    row(horizontal.data(), horizontal.size());
    for (std::size_t h = 0; h < horizontal.size() && (h + 1) * vertical.size() <= candela.size(); ++h) row(candela.data() + h * vertical.size(), vertical.size());
    return text;
}

void register_light_profile_importer() {
    static std::once_flag once;
    std::call_once(once, [] { register_importer(Importer{"light_profile", {".ies"}, 1, Kind::Other, &import_light_profile}); });
}

}  // namespace jage::assets

JAGE_FP_STRICT_END
