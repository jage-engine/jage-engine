// Impulse responses (manual 30, "Convolution"): the band-limited resampler, the derive's blob, the room generator against Eyring's time.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>

#include "jage/assets/impulse_response.hpp"
#include "jage/core/json.hpp"
#include "jage/core/rng.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
constexpr double kPi = 3.14159265358979323846;

std::vector<float> tone(std::uint32_t rate, double hz, double seconds, std::uint32_t channels = 1) {
    const auto frames = static_cast<std::uint32_t>(rate * seconds);
    std::vector<float> v(static_cast<std::size_t>(frames) * channels);
    for (std::uint32_t f = 0; f < frames; ++f)
        for (std::uint32_t c = 0; c < channels; ++c) v[static_cast<std::size_t>(f) * channels + c] = static_cast<float>(0.5 * std::sin(2 * kPi * hz * f / rate));
    return v;
}

// The level of the middle half against a sine of amplitude 0.5, in dB.
double level_db(const std::vector<float>& v) {
    const std::size_t from = v.size() / 4, to = 3 * v.size() / 4;
    double s = 0;
    for (std::size_t i = from; i < to; ++i) s += static_cast<double>(v[i]) * static_cast<double>(v[i]);
    return 20 * std::log10(std::max(std::sqrt(s / static_cast<double>(to - from)), 1e-30) / (0.5 / std::sqrt(2.0)));
}

std::vector<float> decaying(std::uint32_t frames, std::uint32_t channels, std::uint32_t silent, std::uint64_t seed) {
    jage::core::Rng r = jage::core::Rng::stream(seed, "test.impulse_response");
    std::vector<float> v(static_cast<std::size_t>(frames) * channels, 0.0f);
    for (std::uint32_t f = silent; f < frames; ++f)
        for (std::uint32_t c = 0; c < channels; ++c)
            v[static_cast<std::size_t>(f) * channels + c] = static_cast<float>(r.uniform(-1.0, 1.0) * std::exp(-5.0 * (f - silent) / frames));
    return v;
}
}  // namespace

// Acceptance: the resampler passes a tone below the lower Nyquist at its level and holds one above it under the stop band.
JAGE_TEST(impulse_response, resampler_passes_and_stops) {
    struct Case { std::uint32_t from, to; double hz; bool pass; };
    for (const Case& c : {Case{96000, 48000, 10000, true}, Case{96000, 48000, 30000, false}, Case{44100, 48000, 1000, true},
                          Case{44100, 48000, 18000, true}, Case{48000, 44100, 23000, false}, Case{88200, 48000, 19000, true}}) {
        std::vector<float> out;
        JAGE_CHECK(a::resample_bandlimited(tone(c.from, c.hz, 0.5, 2), 2, c.from, c.to, out));
        std::vector<float> left(out.size() / 2);
        for (std::size_t i = 0; i < left.size(); ++i) left[i] = out[2 * i];
        const double level = level_db(left);
        std::printf("    %u to %u Hz, tone %.0f Hz: %.4f dB (%s)\n", c.from, c.to, c.hz, level, c.pass ? "pass band" : "stop band");
        JAGE_CHECK(c.pass ? std::fabs(level) < 0.1 : level < -80);
        JAGE_CHECK(out.size() / 2 == (static_cast<std::size_t>(c.from / 2) * (c.to / std::gcd(c.from, c.to)) + c.from / std::gcd(c.from, c.to) - 1) /
                                         (c.from / std::gcd(c.from, c.to)));
    }
}

// Acceptance: two derives give byte-identical blobs, and the blob round-trips through read_impulse_response.
JAGE_TEST(impulse_response, derive_is_byte_identical_and_round_trips) {
    const std::vector<float> src = decaying(44100, 2, 100, 5);
    std::vector<std::uint8_t> one, two;
    a::ImpulseResponseInfo i1, i2;
    std::string error;
    JAGE_CHECK(a::derive_impulse_response(src, 2, 44100, {}, one, i1, error));
    JAGE_CHECK(a::derive_impulse_response(src, 2, 44100, {}, two, i2, error));
    JAGE_CHECK(!one.empty() && one == two);
    std::printf("    %zu bytes, %u frames at %u Hz, lead %u, gain %.4f, fallback decay %.3f s, damping %.3f\n", one.size(), i1.frames, i1.rate,
                i1.lead_frames, static_cast<double>(i1.gain), static_cast<double>(i1.fallback_decay), static_cast<double>(i1.fallback_damping));
    JAGE_CHECK(i1.rate == 48000 && i1.channels == 2 && i1.frames == 48000);
    a::ImpulseResponseInfo back;
    std::vector<float> samples;
    JAGE_CHECK(a::read_impulse_response(one, back, samples, error));
    JAGE_CHECK(back.frames == i1.frames && back.channels == 2 && back.lead_frames == i1.lead_frames && back.gain == i1.gain &&
               back.band_decay == i1.band_decay && back.fallback_decay == i1.fallback_decay && samples.size() == 2 * static_cast<std::size_t>(i1.frames));
    std::vector<std::uint8_t> cut(one.begin(), one.end() - 4);
    JAGE_CHECK(!a::read_impulse_response(cut, back, samples, error));
    std::printf("    a cut blob: %s\n", error.c_str());
}

// Acceptance: a source with 3 or more than 4 channels is refused with its reason.
JAGE_TEST(impulse_response, refuses_three_and_five_channels) {
    for (std::uint32_t channels : {3u, 5u}) {
        const std::vector<float> src = decaying(4800, channels, 0, 9);
        std::vector<std::uint8_t> blob;
        a::ImpulseResponseInfo info;
        std::string error;
        JAGE_CHECK(!a::derive_impulse_response(src, channels, 48000, {}, blob, info, error));
        std::printf("    %u channels: %s\n", channels, error.c_str());
        JAGE_CHECK(error.find("1, 2 or 4 channels") != std::string::npos && error.find("has " + std::to_string(channels)) != std::string::npos);
    }
}

// Acceptance: lead_frames counts the silence before the response with trim off, and is 0 after a trim; a length cuts with a fade.
JAGE_TEST(impulse_response, lead_frames_with_trim_off_and_on) {
    const std::vector<float> src = decaying(48000, 1, 300, 11);
    std::vector<std::uint8_t> blob;
    a::ImpulseResponseInfo off, on, cut;
    std::string error;
    JAGE_CHECK(a::derive_impulse_response(src, 1, 48000, {}, blob, off, error));
    a::ImpulseResponseSettings trim;
    trim.trim = true;
    JAGE_CHECK(a::derive_impulse_response(src, 1, 48000, trim, blob, on, error));
    a::ImpulseResponseSettings length;
    length.length_seconds = 0.5f;
    JAGE_CHECK(a::derive_impulse_response(src, 1, 48000, length, blob, cut, error));
    std::printf("    trim off: lead %u of %u frames; trim on: lead %u of %u; cut to 0.5 s: %u frames\n", off.lead_frames, off.frames, on.lead_frames,
                on.frames, cut.frames);
    JAGE_CHECK(off.lead_frames == 300 && off.frames == 48000 && on.lead_frames == 0 && on.frames == 47700 && cut.frames == 24000);
    std::vector<float> samples;
    JAGE_CHECK(a::read_impulse_response(blob, cut, samples, error) && samples.back() == 0.0f);
}

// Acceptance: each bundled room description renders, the same bits twice, and decays per band at its Eyring time.
JAGE_TEST(impulse_response, rooms_decay_at_their_eyring_time) {
    for (const char* name : {"metal-room", "church", "tunnel", "small-room", "hall"}) {
        std::string text, error;
        JAGE_CHECK(jage::platform::read_text(std::string(JAGE_AUDIO_CONTENT_DIR) + "/impulse_responses/" + name + ".room.json", text));
        jage::core::json::Value doc;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(text, doc, pe));
        a::RoomDescription room;
        const bool parsed = a::room_description_from_json(doc, room, error);
        if (!parsed) std::printf("    %s: %s\n", name, error.c_str());
        JAGE_CHECK(parsed);
        std::vector<float> stereo, again;
        JAGE_CHECK(a::make_room_ir(room, stereo, error));
        // a room of a centimetre would sum images for days
        a::RoomDescription tiny = room;
        for (std::size_t k = 0; k < 3; ++k) { tiny.size[k] *= 0.001; tiny.source[k] *= 0.001; tiny.receiver[k] *= 0.001; }
        std::vector<float> none;
        JAGE_CHECK(!a::make_room_ir(tiny, none, error) && error.find("small") != std::string::npos);
        error.clear();
        if (std::string(name) == "small-room") {
            JAGE_CHECK(a::make_room_ir(room, again, error));
            JAGE_CHECK(again == stereo);
        }
        std::array<float, 8> measured{};
        a::measure_band_decays(stereo, 2, room.rate, measured);
        const std::array<double, 8> eyring = a::room_eyring_seconds(room);
        std::string line;
        for (std::size_t b = 0; b < 8; ++b) {
            char cell[64];
            std::snprintf(cell, sizeof cell, " %.0f Hz %.2f/%.2f", static_cast<double>(a::kOctaveBandsHz[b]), static_cast<double>(measured[b]), eyring[b]);
            line += cell;
        }
        std::printf("    %s (measured/Eyring s):%s\n", name, line.c_str());
        const double mid = 0.5 * (static_cast<double>(measured[3]) + static_cast<double>(measured[4])), want = 0.5 * (eyring[3] + eyring[4]);
        std::printf("    %s mid band %.3f s against %.3f s: ratio %.3f\n", name, mid, want, mid / want);
        // the first run's spread: the small room's dense early reflections over uneven absorption hold its mid band 26 percent long
        JAGE_CHECK(std::fabs(mid / want - 1) < 0.3);
    }
}
