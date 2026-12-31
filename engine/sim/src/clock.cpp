// The clock arithmetic, UTC text and the time state encoding.
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <numeric>
#include <charconv>

#include "jage/sim/sim.hpp"

namespace jage::sim {
namespace {

constexpr std::uint64_t kNs = static_cast<std::uint64_t>(kNanosecondsPerSecond);

// ceil(r * hz / 10^9) for r < 10^9 and hz <= kMaxBaseHz: the product stays below 10^15
std::uint64_t ceil_part(std::uint64_t r, std::uint64_t hz) noexcept { return (r * hz + kNs - 1) / kNs; }

// Proleptic Gregorian days since 1970-01-01 (H. Hinnant, "chrono-Compatible Low-Level Date Algorithms").
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned mp = m > 2 ? m - 3 : m + 9;
    const unsigned doy = (153 * mp + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}
void civil_from_days(std::int64_t z, std::int64_t& y, unsigned& m, unsigned& d) noexcept {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<std::int64_t>(yoe) + era * 400 + (m <= 2 ? 1 : 0);
}
bool leap_year(std::int64_t y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
unsigned days_in_month(std::int64_t y, unsigned m) noexcept {
    constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && leap_year(y) ? 29u : kDays[m - 1];
}
std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept { return a / b - ((a % b != 0) && ((a < 0) != (b < 0)) ? 1 : 0); }

bool digits(std::string_view s, std::size_t at, std::size_t count, unsigned& out) noexcept {
    if (at + count > s.size()) return false;
    unsigned v = 0;
    for (std::size_t i = at; i < at + count; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + static_cast<unsigned>(s[i] - '0');
    }
    out = v;
    return true;
}

void put_u32(std::uint8_t* p, std::uint32_t v) noexcept { for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i)); }
void put_u64(std::uint8_t* p, std::uint64_t v) noexcept { for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i)); }
std::uint32_t get_u32(const std::uint8_t* p) noexcept { std::uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8 * i); return v; }
std::uint64_t get_u64(const std::uint8_t* p) noexcept { std::uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i); return v; }

constexpr std::array<std::uint8_t, 4> kMagic{'S', 'F', 'T', 'S'};
constexpr std::uint32_t kFormatVersion = 1;

}  // namespace

std::int64_t Clock::elapsed_ns(std::uint64_t k) const noexcept {
    const std::uint64_t hz = base_hz;
    return static_cast<std::int64_t>((k / hz) * kNs + ((k % hz) * kNs) / hz);
}

std::uint64_t Clock::step_at_or_after(std::int64_t utc) const noexcept {
    if (utc <= epoch_ns) return 0;
    const auto d = static_cast<std::uint64_t>(utc - epoch_ns);
    return (d / kNs) * base_hz + ceil_part(d % kNs, base_hz);
}

std::uint64_t Clock::steps_within(std::int64_t elapsed) const noexcept { return sim::steps_within(elapsed, base_hz); }

std::string format_utc(std::int64_t utc_ns) {
    // floor division without forming seconds * 10^9, which overflows at the bottom of the range
    std::int64_t seconds = utc_ns / kNanosecondsPerSecond;
    std::int64_t nanos = utc_ns % kNanosecondsPerSecond;
    if (nanos < 0) {
        nanos += kNanosecondsPerSecond;
        --seconds;
    }
    const std::int64_t days = floor_div(seconds, 86400);
    const std::int64_t sod = seconds - days * 86400;
    std::int64_t y = 0;
    unsigned m = 0, d = 0;
    civil_from_days(days, y, m, d);
    char buf[48];
    const int n = std::snprintf(buf, sizeof buf, "%04lld-%02u-%02uT%02lld:%02lld:%02lld", static_cast<long long>(y), m, d,
                                static_cast<long long>(sod / 3600), static_cast<long long>(sod / 60 % 60), static_cast<long long>(sod % 60));
    std::string out(buf, static_cast<std::size_t>(n));
    if (nanos != 0) {
        std::snprintf(buf, sizeof buf, ".%09lld", static_cast<long long>(nanos));
        out += buf;
    }
    out += 'Z';
    return out;
}

bool parse_utc(std::string_view s, std::int64_t& utc_ns) {
    unsigned year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (s.size() < 20 || !digits(s, 0, 4, year) || s[4] != '-' || !digits(s, 5, 2, month) || s[7] != '-' || !digits(s, 8, 2, day) ||
        (s[10] != 'T' && s[10] != ' ') || !digits(s, 11, 2, hour) || s[13] != ':' || !digits(s, 14, 2, minute) || s[16] != ':' ||
        !digits(s, 17, 2, second))
        return false;
    std::size_t at = 19;
    std::int64_t nanos = 0;
    if (at < s.size() && s[at] == '.') {
        ++at;
        std::size_t count = 0;
        while (at < s.size() && s[at] >= '0' && s[at] <= '9') {
            if (++count > 9) return false;
            nanos = nanos * 10 + (s[at] - '0');
            ++at;
        }
        if (count == 0) return false;
        for (std::size_t i = count; i < 9; ++i) nanos *= 10;
    }
    if (at + 1 != s.size() || s[at] != 'Z') return false;
    // second 60 is a leap second: POSIX time has no instant for it (manual chapter 17 "Leap seconds")
    if (month < 1 || month > 12 || day < 1 || day > days_in_month(year, month) || hour > 23 || minute > 59 || second > 59) return false;
    const std::int64_t seconds = days_from_civil(year, month, day) * 86400 + static_cast<std::int64_t>(hour * 3600 + minute * 60 + second);
    constexpr std::int64_t kMax = 9'223'372'036;  // INT64_MAX / 10^9
    if (seconds > kMax || seconds < -kMax - 1) return false;
    if (seconds >= 0) {
        const std::int64_t base = seconds * kNanosecondsPerSecond;
        if (nanos > std::numeric_limits<std::int64_t>::max() - base) return false;
        utc_ns = base + nanos;
        return true;
    }
    // negative: (seconds + 1) * 10^9 cannot overflow, the nanoseconds then step back by up to one second
    const std::int64_t base = (seconds + 1) * kNanosecondsPerSecond;
    const std::int64_t back = nanos - kNanosecondsPerSecond;
    if (back < std::numeric_limits<std::int64_t>::min() - base) return false;
    utc_ns = base + back;
    return true;
}

bool parse_scale(std::string_view s, std::uint32_t& num, std::uint32_t& den) {
    const auto whole_number = [](std::string_view t, std::uint64_t& v) {
        const auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
        return !t.empty() && ec == std::errc() && p == t.data() + t.size();
    };
    std::uint64_t n = 0, d = 1;
    if (const std::size_t slash = s.find('/'); slash != std::string_view::npos) {
        if (!whole_number(s.substr(0, slash), n) || !whole_number(s.substr(slash + 1), d)) return false;
    } else if (const std::size_t dot = s.find('.'); dot != std::string_view::npos) {
        const std::string_view frac = s.substr(dot + 1);
        std::uint64_t whole = 0, f = 0;
        if (frac.empty() || frac.size() > 6 || (dot != 0 && !whole_number(s.substr(0, dot), whole)) || !whole_number(frac, f)) return false;
        if (whole > kMaxScale) return false;
        for (std::size_t i = 0; i < frac.size(); ++i) d *= 10;
        n = whole * d + f;
    } else if (!whole_number(s, n)) {
        return false;
    }
    if (n == 0 || d == 0 || n > 1'000'000'000'000ULL || d > 1'000'000'000'000ULL) return false;
    const std::uint64_t g = std::gcd(n, d);
    n /= g;
    d /= g;
    if (n > kMaxScale || d > kMaxScale) return false;
    num = static_cast<std::uint32_t>(n);
    den = static_cast<std::uint32_t>(d);
    return true;
}

std::string_view pace_name(Pace p) noexcept { return p == Pace::Unbounded ? "unbounded" : "realtime"; }
std::string_view group_name(Group g) noexcept { return schema::system_group_name(g); }

std::vector<std::uint8_t> encode_time_state(const TimeState& s) {
    std::vector<std::uint8_t> out(kTimeStateBytes, 0);
    std::uint8_t* p = out.data();
    std::memcpy(p, kMagic.data(), 4);
    put_u32(p + 4, kFormatVersion);
    put_u32(p + 8, s.base_hz);
    put_u32(p + 12, s.scale_num);
    put_u32(p + 16, s.scale_den);
    p[20] = static_cast<std::uint8_t>(s.pace);
    p[21] = s.paused ? 1 : 0;
    put_u64(p + 24, static_cast<std::uint64_t>(s.epoch_ns));
    put_u64(p + 32, s.step);
    put_u64(p + 40, s.stop_at);
    return out;
}

bool decode_time_state(std::span<const std::uint8_t> bytes, TimeState& out, std::string& error) {
    if (bytes.size() != kTimeStateBytes) { error = "time state: " + std::to_string(bytes.size()) + " bytes, expected 48"; return false; }
    const std::uint8_t* p = bytes.data();
    if (std::memcmp(p, kMagic.data(), 4) != 0) { error = "time state: not a JAGE time state (magic)"; return false; }
    if (get_u32(p + 4) != kFormatVersion) { error = "time state: format version " + std::to_string(get_u32(p + 4)) + ", this engine reads 1"; return false; }
    TimeState s;
    s.base_hz = get_u32(p + 8);
    s.scale_num = get_u32(p + 12);
    s.scale_den = get_u32(p + 16);
    if (p[20] > 1 || p[21] > 1 || p[22] != 0 || p[23] != 0) { error = "time state: invalid pace or pause byte"; return false; }
    s.pace = static_cast<Pace>(p[20]);
    s.paused = p[21] != 0;
    s.epoch_ns = static_cast<std::int64_t>(get_u64(p + 24));
    s.step = get_u64(p + 32);
    s.stop_at = get_u64(p + 40);
    if (s.base_hz == 0 || s.base_hz > kMaxBaseHz) { error = "time state: base rate " + std::to_string(s.base_hz) + " Hz out of range"; return false; }
    if (s.scale_num == 0 || s.scale_den == 0 || s.scale_num > kMaxScale || s.scale_den > kMaxScale) { error = "time state: scale out of range"; return false; }
    out = s;
    return true;
}

}  // namespace jage::sim

// Schema types of the time domain.
using SimClock = jage::sim::Clock;
using SimTick = jage::sim::Tick;
using SimulationLod = jage::sim::SimulationLod;
using SimTimeState = jage::sim::TimeState;
using SimPace = jage::sim::Pace;
JAGE_ENUM(SimPace, {"RealTime", 0}, {"Unbounded", 1});
JAGE_STRUCT_IMPL(SimClock, 1) {
    JAGE_FIELD(base_hz).doc("base steps per second");
    JAGE_FIELD(epoch_ns).doc("simulated UTC at step 0, POSIX nanoseconds");
    JAGE_FIELD(step).doc("completed base steps");
}
JAGE_STRUCT_IMPL(SimulationLod, 1) {
    JAGE_FIELD(period).doc("Base steps per update for this archetype. Zero sleeps until the rate changes.");
    JAGE_FIELD(phase).doc("Offset from the first step, less than the period. Zero while asleep.");
}
JAGE_STRUCT_IMPL(SimTick, 1) {
    JAGE_FIELD(step).doc("the base step running (1-based); in Presentation the last completed step");
    JAGE_FIELD(cycle).doc("this system's run index, a pure function of the step");
    JAGE_FIELD(period).doc("base steps per run (0 in Presentation)");
    JAGE_FIELD(dt).doc("seconds per run: period / base rate; Presentation: the frame's real seconds");
    JAGE_FIELD(dt_ns).doc("the run's interval in nanoseconds");
    JAGE_FIELD(utc_ns).doc("simulated UTC at the start of the step, POSIX nanoseconds");
    JAGE_FIELD(alpha).doc("Presentation: interpolation between the last step and the next, 0 to 1");
}
JAGE_STRUCT_IMPL(SimTimeState, 1) {
    JAGE_FIELD(base_hz).doc("base steps per second");
    JAGE_FIELD(epoch_ns).doc("simulated UTC at step 0, POSIX nanoseconds");
    JAGE_FIELD(step).doc("completed base steps");
    JAGE_FIELD(pace).doc("real time or unbounded");
    JAGE_FIELD(paused).doc("frames do not step");
    JAGE_FIELD(scale_num).doc("real-time scale numerator");
    JAGE_FIELD(scale_den).doc("real-time scale denominator");
    JAGE_FIELD(stop_at).doc("the step every driver stops and pauses at, 0 for none");
}
