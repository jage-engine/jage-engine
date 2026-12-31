#include "jage/assets/impulse_response.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>
#include <utility>

#include "jage/core/file_format.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/rng.hpp"

namespace jage::assets {
namespace {
namespace dm = core::detmath;
using core::json::Type;
using core::json::Value;

constexpr double kPi = 3.14159265358979311600e+00;
constexpr double kSqrt2 = 1.41421356237309514547e+00;
constexpr double kSpeedOfSound = 343.0;
constexpr double kLongestResponse = 60;  // seconds, as impulse_response_settings allows
constexpr double kMostImages = 8e6;      // per ear and band, seconds of work
constexpr double kEarly = 0.08;           // image sources up to 80 ms
constexpr double kMinus80Db = 1e-4;
constexpr double kMinus5Db = 0.31622776601683794;
constexpr double kMinus15Db = 0.031622776601683794;
constexpr double kMinus25Db = 0.0031622776601683794;
constexpr std::uint32_t kFadeFrames = 2400;  // 50 ms at 48 kHz
constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'I', 'R', '0', '1'};

// The power series of the modified Bessel function I0 with a fixed count of terms.
double bessel_i0(double x) {
    double sum = 1, term = 1;
    const double half = x / 2;
    for (int k = 1; k <= 50; ++k) {
        term *= (half / k) * (half / k);
        sum += term;
    }
    return sum;
}

double sinc(double x) {
    if (x == 0) return 1;
    const double px = kPi * x;
    return dm::sin(px) / px;
}

struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    double run(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

enum class Shape : std::uint8_t { Lowpass, Bandpass, Highpass };

Biquad design(Shape shape, double hz, double q, double rate) {
    const double w = 2 * kPi * hz / rate;
    const double cw = dm::cos(w), alpha = dm::sin(w) / (2 * q);
    const double a0 = 1 + alpha;
    Biquad f;
    switch (shape) {
        case Shape::Lowpass: f.b0 = (1 - cw) / 2; f.b1 = 1 - cw; f.b2 = (1 - cw) / 2; break;
        case Shape::Highpass: f.b0 = (1 + cw) / 2; f.b1 = -(1 + cw); f.b2 = (1 + cw) / 2; break;
        case Shape::Bandpass: f.b0 = alpha; f.b1 = 0; f.b2 = -alpha; break;
    }
    f.b0 /= a0;
    f.b1 /= a0;
    f.b2 /= a0;
    f.a1 = -2 * cw / a0;
    f.a2 = (1 - alpha) / a0;
    return f;
}

// An octave band as two cascaded sections: the analysis takes band-passes throughout, the generator a low-pass and a high-pass at the
// two ends so the bands cover the whole spectrum.
std::array<Biquad, 2> band_filter(std::size_t band, double rate, bool generator) {
    const double centre = static_cast<double>(kOctaveBandsHz[band]);
    Biquad f = design(Shape::Bandpass, centre, kSqrt2, rate);
    if (generator && band == 0) f = design(Shape::Lowpass, centre * kSqrt2, 1 / kSqrt2, rate);
    if (generator && band == kOctaveBandsHz.size() - 1) f = design(Shape::Highpass, centre / kSqrt2, 1 / kSqrt2, rate);
    return {f, f};
}

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_f32(std::vector<std::uint8_t>& out, float v) { put_u32(out, std::bit_cast<std::uint32_t>(v)); }
std::uint32_t get_u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 |
           static_cast<std::uint32_t>(p[3]) << 24;
}
float get_f32(const std::uint8_t* p) { return std::bit_cast<float>(get_u32(p)); }

std::uint32_t whole_frames(double seconds, double rate) { return static_cast<std::uint32_t>(seconds * rate + 0.5); }

bool numbers(const Value* v, std::size_t count, double* out) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != count) return false;
    for (std::size_t i = 0; i < count; ++i) {
        const Value& e = v->as_array()[i];
        if (!e.is_number()) return false;
        out[i] = e.as_double();
        if (!(out[i] == out[i]) || out[i] > 1e300 || out[i] < -1e300) return false;
    }
    return true;
}

double face_area(const RoomDescription& r, std::size_t face) {
    const double x = r.size[0], y = r.size[1], z = r.size[2];
    switch (face) {
        case RoomDescription::kFloor:
        case RoomDescription::kCeiling: return x * z;
        case RoomDescription::kLeft:
        case RoomDescription::kRight: return y * z;
        default: return x * y;
    }
}

// The Eyring absorption area -S ln(1 - mean alpha) per band.
std::array<double, 8> absorption_area(const RoomDescription& r) {
    std::array<double, 8> out{};
    double s = 0;
    for (std::size_t f = 0; f < RoomDescription::kFaces; ++f) s += face_area(r, f);
    for (std::size_t b = 0; b < 8; ++b) {
        double weighted = 0;
        for (std::size_t f = 0; f < RoomDescription::kFaces; ++f) weighted += face_area(r, f) * r.faces[f][b];
        out[b] = -s * dm::log(1 - weighted / s);
    }
    return out;
}

double ipow(double base, std::int64_t n) {
    double r = 1;
    for (std::int64_t i = 0; i < n; ++i) r *= base;
    return r;
}

double smoothstep(double edge0, double edge1, double x) {
    if (x <= edge0) return 0;
    if (x >= edge1) return 1;
    const double t = (x - edge0) / (edge1 - edge0);
    return t * t * (3 - 2 * t);
}
}  // namespace

bool resample_bandlimited(std::span<const float> in, std::uint32_t channels, std::uint32_t from_rate, std::uint32_t to_rate,
                          std::vector<float>& out) {
    out.clear();
    if (channels == 0 || from_rate == 0 || to_rate == 0 || in.size() % channels != 0) return false;
    const std::uint32_t g = std::gcd(from_rate, to_rate);
    const std::uint64_t up = to_rate / g, down = from_rate / g;
    if (up == down) {
        out.assign(in.begin(), in.end());
        return true;
    }
    const std::int64_t frames = static_cast<std::int64_t>(in.size() / channels);
    const double lower = static_cast<double>(std::min(from_rate, to_rate));
    const double fast = static_cast<double>(up) * static_cast<double>(from_rate);
    // pass band to 0.45 of the lower rate, stop band from its Nyquist frequency at -100 dB (Kaiser beta 10.06)
    const double cutoff = 0.475 * lower / fast, width = 0.05 * lower / fast;
    const double beta = 0.1102 * (100.0 - 8.7);
    std::uint64_t taps = static_cast<std::uint64_t>((100.0 - 8.0) / (2.285 * 2 * kPi * width)) + 1;
    taps = (taps / up + 1) * up + 1;  // a whole count per branch plus the centre: odd, symmetric
    if (taps > (std::uint64_t{1} << 23)) return false;
    const std::int64_t centre = static_cast<std::int64_t>(taps / 2);
    std::vector<double> h(static_cast<std::size_t>(taps));
    const double norm = bessel_i0(beta);
    for (std::size_t k = 0; k < h.size(); ++k) {
        const double r = (static_cast<double>(k) - static_cast<double>(centre)) / static_cast<double>(centre);
        const double window = bessel_i0(beta * std::sqrt(std::max(0.0, 1 - r * r))) / norm;
        h[k] = 2 * cutoff * sinc(2 * cutoff * (static_cast<double>(k) - static_cast<double>(centre))) * window * static_cast<double>(up);
    }
    const std::int64_t out_frames = static_cast<std::int64_t>((static_cast<std::uint64_t>(frames) * up + down - 1) / down);
    out.assign(static_cast<std::size_t>(out_frames) * channels, 0.0f);
    const std::int64_t L = static_cast<std::int64_t>(up), M = static_cast<std::int64_t>(down);
    for (std::int64_t n = 0; n < out_frames; ++n) {
        const std::int64_t p = n * M;
        // input frames i with 0 <= centre + p - i L < taps
        const std::int64_t lo_num = p - centre;
        std::int64_t first = lo_num >= 0 ? (lo_num + L - 1) / L : -((-lo_num) / L);
        std::int64_t last = (p + centre) / L;
        first = std::max<std::int64_t>(first, 0);
        last = std::min<std::int64_t>(last, frames - 1);
        for (std::uint32_t c = 0; c < channels; ++c) {
            double acc = 0;
            for (std::int64_t i = first; i <= last; ++i)
                acc += static_cast<double>(in[static_cast<std::size_t>(i) * channels + c]) * h[static_cast<std::size_t>(centre + p - i * L)];
            out[static_cast<std::size_t>(n) * channels + c] = static_cast<float>(acc);
        }
    }
    return true;
}

void measure_band_decays(std::span<const float> samples, std::uint32_t channels, std::uint32_t rate, std::array<float, 8>& rt60) {
    rt60.fill(0);
    if (channels == 0 || rate == 0 || samples.size() < channels) return;
    const std::size_t frames = samples.size() / channels;
    std::vector<double> energy(frames);
    for (std::size_t b = 0; b < 8; ++b) {
        std::fill(energy.begin(), energy.end(), 0.0);
        for (std::uint32_t c = 0; c < channels; ++c) {
            std::array<Biquad, 2> f = band_filter(b, rate, false);
            for (std::size_t i = 0; i < frames; ++i) {
                const double y = f[1].run(f[0].run(static_cast<double>(samples[i * channels + c])));
                energy[i] += y * y;
            }
        }
        for (std::size_t i = frames - 1; i > 0; --i) energy[i - 1] += energy[i];
        const double total = energy[0];
        if (!(total > 0)) continue;
        std::size_t i5 = frames, i15 = frames, i25 = frames;
        for (std::size_t i = 0; i < frames; ++i) {
            if (i5 == frames && energy[i] <= total * kMinus5Db) i5 = i;
            if (i15 == frames && energy[i] <= total * kMinus15Db) i15 = i;
            if (i25 == frames && energy[i] <= total * kMinus25Db) {
                i25 = i;
                break;
            }
        }
        if (i25 < frames && i25 > i5) {
            rt60[b] = static_cast<float>(3.0 * static_cast<double>(i25 - i5) / rate);
        } else if (i15 < frames && i15 > i5) {
            rt60[b] = static_cast<float>(6.0 * static_cast<double>(i15 - i5) / rate);
        }
    }
}

bool derive_impulse_response(std::span<const float> samples, std::uint32_t channels, std::uint32_t rate, const ImpulseResponseSettings& settings,
                             std::vector<std::uint8_t>& blob, ImpulseResponseInfo& info, std::string& error) {
    if (channels != 1 && channels != 2 && channels != 4) {
        error = "an impulse response has 1, 2 or 4 channels (4: true stereo in the order LL, LR, RL, RR); this source has " + std::to_string(channels);
        return false;
    }
    if (rate == 0 || samples.empty() || samples.size() % channels != 0) {
        error = "the impulse response has no frames or no rate";
        return false;
    }
    for (float v : samples)
        if (!(v == v) || v > 3.4e38f || v < -3.4e38f) {
            error = "the impulse response holds a sample that is not a finite number";
            return false;
        }
    std::vector<float> s;
    if (rate == kImpulseResponseRate) {
        s.assign(samples.begin(), samples.end());
    } else if (!resample_bandlimited(samples, channels, rate, kImpulseResponseRate, s)) {
        error = "the impulse response cannot be resampled from " + std::to_string(rate) + " Hz to 48000 Hz";
        return false;
    }
    std::size_t frames = s.size() / channels;
    double peak = 0;
    for (float v : s) peak = std::max(peak, static_cast<double>(v < 0 ? -v : v));
    if (!(peak > 0)) {
        error = "the impulse response is silent";
        return false;
    }
    const double quiet = peak * kMinus80Db;
    std::size_t first = 0;
    for (; first < frames; ++first) {
        bool above = false;
        for (std::uint32_t c = 0; c < channels; ++c) {
            const float v = s[first * channels + c];
            above = above || static_cast<double>(v < 0 ? -v : v) > quiet;
        }
        if (above) break;
    }
    std::uint32_t lead = static_cast<std::uint32_t>(first);
    if (settings.trim && first > 0) {
        s.erase(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(first * channels));
        frames -= first;
        lead = 0;
    }
    {
        const double seconds = settings.length_seconds > 0 ? std::min(static_cast<double>(settings.length_seconds), kLongestResponse) : kLongestResponse;
        const std::uint32_t keep = std::max<std::uint32_t>(1, whole_frames(seconds, kImpulseResponseRate));
        if (keep < frames) {
            const std::uint32_t fade = std::min(kFadeFrames, keep);
            for (std::uint32_t i = 0; i < fade; ++i) {
                const double g = 0.5 * (1 + dm::cos(kPi * static_cast<double>(i + 1) / static_cast<double>(fade)));
                for (std::uint32_t c = 0; c < channels; ++c) {
                    float& v = s[(static_cast<std::size_t>(keep - fade) + i) * channels + c];
                    v = static_cast<float>(static_cast<double>(v) * g);
                }
            }
            s.resize(static_cast<std::size_t>(keep) * channels);
            frames = keep;
            lead = std::min<std::uint32_t>(lead, keep - 1);
        }
    }
    double gain = 1;
    if (settings.normalize) {
        double energy = 0;
        for (float v : s) energy += static_cast<double>(v) * static_cast<double>(v);
        const double outputs = channels == 4 ? 2.0 : static_cast<double>(channels);
        if (energy > 0) gain = 1 / std::sqrt(energy / outputs);
        for (float& v : s) v = static_cast<float>(static_cast<double>(v) * gain);
    }
    info = ImpulseResponseInfo{};
    info.rate = kImpulseResponseRate;
    info.channels = channels;
    info.frames = static_cast<std::uint32_t>(frames);
    info.lead_frames = lead;
    info.gain = static_cast<float>(gain);
    measure_band_decays(s, channels, kImpulseResponseRate, info.band_decay);
    const double mid = 0.5 * (static_cast<double>(info.band_decay[3]) + static_cast<double>(info.band_decay[4]));
    if (mid > 0) {
        info.fallback_decay = static_cast<float>(mid);
        if (info.band_decay[6] > 0) info.fallback_damping = static_cast<float>(std::clamp(1 - static_cast<double>(info.band_decay[6]) / mid, 0.0, 1.0));
    }
    info.fallback_pre_delay = static_cast<float>(std::min(0.2, static_cast<double>(lead) / kImpulseResponseRate));
    blob.clear();
    blob.reserve(kImpulseResponseHeaderBytes + s.size() * 4);
    blob.insert(blob.end(), kMagic, kMagic + 8);
    put_u32(blob, kImpulseResponseVersion);
    put_u32(blob, info.rate);
    put_u32(blob, info.channels);
    put_u32(blob, info.frames);
    put_u32(blob, info.lead_frames);
    put_f32(blob, info.gain);
    for (float v : {info.fallback_decay, info.fallback_damping, info.fallback_pre_delay, info.fallback_size, info.fallback_wet}) put_f32(blob, v);
    for (float v : info.band_decay) put_f32(blob, v);
    for (float v : s) put_f32(blob, v);
    return true;
}

bool read_impulse_response(std::span<const std::uint8_t> blob, ImpulseResponseInfo& info, std::vector<float>& samples, std::string& error) {
    if (blob.size() < kImpulseResponseHeaderBytes || std::memcmp(blob.data(), kMagic, 8) != 0) {
        error = "not an impulse response blob (JAGEIR01)";
        return false;
    }
    const std::uint8_t* p = blob.data() + 8;
    if (get_u32(p) != kImpulseResponseVersion) {
        error = "impulse response blob version " + std::to_string(get_u32(p)) + ", this engine reads version 1";
        return false;
    }
    ImpulseResponseInfo i;
    i.rate = get_u32(p + 4);
    i.channels = get_u32(p + 8);
    i.frames = get_u32(p + 12);
    i.lead_frames = get_u32(p + 16);
    i.gain = get_f32(p + 20);
    i.fallback_decay = get_f32(p + 24);
    i.fallback_damping = get_f32(p + 28);
    i.fallback_pre_delay = get_f32(p + 32);
    i.fallback_size = get_f32(p + 36);
    i.fallback_wet = get_f32(p + 40);
    for (std::size_t b = 0; b < 8; ++b) i.band_decay[b] = get_f32(p + 44 + 4 * b);
    if ((i.channels != 1 && i.channels != 2 && i.channels != 4) || i.rate == 0 || i.frames == 0) {
        error = "the impulse response blob names " + std::to_string(i.channels) + " channels, " + std::to_string(i.frames) + " frames at " +
                std::to_string(i.rate) + " Hz";
        return false;
    }
    const std::uint64_t count = static_cast<std::uint64_t>(i.frames) * i.channels;
    if (blob.size() != kImpulseResponseHeaderBytes + count * 4) {
        error = "the impulse response blob's size does not match its frames";
        return false;
    }
    samples.resize(static_cast<std::size_t>(count));
    for (std::size_t k = 0; k < samples.size(); ++k) samples[k] = get_f32(blob.data() + kImpulseResponseHeaderBytes + 4 * k);
    info = i;
    return true;
}

bool room_description_from_json(const Value& doc, RoomDescription& out, std::string& error) {
    if (doc.type() != Type::Object) {
        error = "a room description is a JSON object";
        return false;
    }
    if (core::newer_format(doc, "jage-room-description", error)) return false;
    static constexpr std::string_view kMembers[] = {"format", "version", "name", "description", "size", "faces", "source", "receiver", "receiver_spacing",
                                                    "seed", "length_seconds", "rate", "materials_source"};
    for (const auto& [key, value] : doc.as_object())
        if (std::find(std::begin(kMembers), std::end(kMembers), key) == std::end(kMembers)) {
            error = "a room description has no member " + key;
            return false;
        }
    const Value* format = doc.find("format");
    const Value* version = doc.find("version");
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-room-description" || version == nullptr ||
        version->type() != Type::Int || version->as_int() != 1) {
        error = "not a jage-room-description of version 1";
        return false;
    }
    RoomDescription r;
    const Value* name = doc.find("name");
    const Value* source = doc.find("materials_source");
    if (name == nullptr || name->type() != Type::String || name->as_string().empty()) {
        error = "a room description names itself (name)";
        return false;
    }
    if (source == nullptr || source->type() != Type::String || source->as_string().empty()) {
        error = "a room description names the published table of its absorption coefficients (materials_source)";
        return false;
    }
    r.name = name->as_string();
    if (const Value* d = doc.find("description"); d != nullptr) {
        if (d->type() != Type::String) {
            error = "description is a text";
            return false;
        }
        r.description = d->as_string();
    }
    r.materials_source = source->as_string();
    if (!numbers(doc.find("size"), 3, r.size.data()) || r.size[0] <= 0 || r.size[1] <= 0 || r.size[2] <= 0 || r.size[0] > 1000 ||
        r.size[1] > 1000 || r.size[2] > 1000) {
        error = "size is three lengths in metres, each above 0 and at most 1000";
        return false;
    }
    auto inside = [&r](const std::array<double, 3>& p) {
        for (std::size_t a = 0; a < 3; ++a)
            if (!(p[a] > 0 && p[a] < r.size[a])) return false;
        return true;
    };
    if (!numbers(doc.find("source"), 3, r.source.data()) || !inside(r.source)) {
        error = "source is a point [x, y, z] inside the room";
        return false;
    }
    if (!numbers(doc.find("receiver"), 3, r.receiver.data()) || !inside(r.receiver)) {
        error = "receiver is a point [x, y, z] inside the room";
        return false;
    }
    const Value* faces = doc.find("faces");
    if (faces == nullptr || faces->type() != Type::Object) {
        error = "faces holds the six faces' absorption coefficients";
        return false;
    }
    static constexpr std::string_view kFaceNames[] = {"floor", "ceiling", "left", "right", "front", "back"};
    for (const auto& [key, value] : faces->as_object())
        if (std::find(std::begin(kFaceNames), std::end(kFaceNames), key) == std::end(kFaceNames)) {
            error = "faces has no member " + key;
            return false;
        }
    for (std::size_t f = 0; f < RoomDescription::kFaces; ++f) {
        if (!numbers(faces->find(kFaceNames[f]), 8, r.faces[f].data())) {
            error = "faces." + std::string(kFaceNames[f]) + " is eight absorption coefficients, 63 Hz to 8 kHz";
            return false;
        }
        for (double a : r.faces[f])
            if (!(a >= 0 && a < 1)) {
                error = "faces." + std::string(kFaceNames[f]) + " holds a coefficient outside [0, 1)";
                return false;
            }
    }
    if (const Value* v = doc.find("receiver_spacing"); v != nullptr) {
        if (!v->is_number() || !(v->as_double() >= 0 && v->as_double() <= 2)) {
            error = "receiver_spacing is 0 to 2 metres";
            return false;
        }
        r.receiver_spacing = v->as_double();
    }
    if (const Value* v = doc.find("seed"); v != nullptr) {
        if (v->type() != Type::Int || v->as_int() < 0) {
            error = "seed is a whole number of at least 0";
            return false;
        }
        r.seed = v->as_uint();
    }
    if (const Value* v = doc.find("length_seconds"); v != nullptr) {
        if (!v->is_number() || !(v->as_double() > 0 && v->as_double() <= 30)) {
            error = "length_seconds is above 0 and at most 30";
            return false;
        }
        r.length_seconds = v->as_double();
    }
    if (const Value* v = doc.find("rate"); v != nullptr) {
        if (v->type() != Type::Int || v->as_int() < 8000 || v->as_int() > 192000) {
            error = "rate is 8000 to 192000";
            return false;
        }
        r.rate = static_cast<std::uint32_t>(v->as_int());
    }
    for (std::size_t a = 0; a < 3; ++a) {
        const double ear = r.receiver[a] + (a == 0 ? 1.0 : 0.0) * r.receiver_spacing / 2;
        const double other = r.receiver[a] - (a == 0 ? 1.0 : 0.0) * r.receiver_spacing / 2;
        if (!(ear < r.size[a] && other > 0)) {
            error = "the two receivers, receiver_spacing apart along x, lie inside the room";
            return false;
        }
    }
    out = std::move(r);
    return true;
}

std::array<double, 8> room_eyring_seconds(const RoomDescription& room) {
    const std::array<double, 8> area = absorption_area(room);
    const double volume = room.size[0] * room.size[1] * room.size[2];
    std::array<double, 8> out{};
    for (std::size_t b = 0; b < 8; ++b) out[b] = area[b] > 0 ? 0.161 * volume / area[b] : 0;
    return out;
}

bool make_room_ir(const RoomDescription& room, std::vector<float>& stereo, std::string& error) {
    const double rate = room.rate;
    const std::size_t frames = whole_frames(room.length_seconds, rate);
    if (frames < 16 || room.size[0] <= 0 || room.size[1] <= 0 || room.size[2] <= 0) {
        error = "the room has no size or no length";
        return false;
    }
    const std::array<double, 8> eyring = room_eyring_seconds(room);
    const std::array<double, 8> area = absorption_area(room);
    std::array<std::array<double, 8>, RoomDescription::kFaces> reflect{};
    for (std::size_t f = 0; f < RoomDescription::kFaces; ++f)
        for (std::size_t b = 0; b < 8; ++b) reflect[f][b] = std::sqrt(1 - room.faces[f][b]);
    const std::array<double, 3>& src = room.source;
    auto distance = [](const std::array<double, 3>& a, const std::array<double, 3>& b) {
        const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    const double direct = distance(src, room.receiver) / kSpeedOfSound;
    const double early = std::max(kEarly, direct + 0.03);
    const double reach = early * kSpeedOfSound + room.receiver_spacing;
    std::array<std::int64_t, 3> span{};
    double images = 8;
    for (std::size_t a = 0; a < 3; ++a) images *= 2 * (reach / (2 * room.size[a]) + 2) + 1;
    if (!(images <= kMostImages)) {
        error = "the room is so small that its early reflections need more than 8 million image sources; make its sides longer";
        return false;
    }
    for (std::size_t a = 0; a < 3; ++a) span[a] = static_cast<std::int64_t>(reach / (2 * room.size[a])) + 2;
    stereo.assign(frames * 2, 0.0f);
    std::vector<double> band(frames), mix(frames);
    for (std::uint32_t ear = 0; ear < 2; ++ear) {
        std::array<double, 3> at = room.receiver;
        at[0] += (ear == 0 ? -0.5 : 0.5) * room.receiver_spacing;
        std::fill(mix.begin(), mix.end(), 0.0);
        for (std::size_t b = 0; b < 8; ++b) {
            std::fill(band.begin(), band.end(), 0.0);
            // early reflections: Allen and Berkley's images, a face's reflection sqrt(1 - alpha) per band, 1/r, a linear fractional delay
            for (std::int64_t nx = -span[0]; nx <= span[0]; ++nx)
                for (std::int64_t ny = -span[1]; ny <= span[1]; ++ny)
                    for (std::int64_t nz = -span[2]; nz <= span[2]; ++nz)
                        for (int parity = 0; parity < 8; ++parity) {
                            const std::int64_t u = parity & 1, v = (parity >> 1) & 1, w = (parity >> 2) & 1;
                            const std::array<double, 3> image{(1 - 2 * static_cast<double>(u)) * src[0] + 2 * static_cast<double>(nx) * room.size[0],
                                                              (1 - 2 * static_cast<double>(v)) * src[1] + 2 * static_cast<double>(ny) * room.size[1],
                                                              (1 - 2 * static_cast<double>(w)) * src[2] + 2 * static_cast<double>(nz) * room.size[2]};
                            const double r = std::max(distance(image, at), 0.1);
                            const double t = r / kSpeedOfSound;
                            if (t > early) continue;
                            double g = 1 / r;
                            g *= ipow(reflect[RoomDescription::kLeft][b], nx - u < 0 ? u - nx : nx - u) * ipow(reflect[RoomDescription::kRight][b], nx < 0 ? -nx : nx);
                            g *= ipow(reflect[RoomDescription::kFloor][b], ny - v < 0 ? v - ny : ny - v) * ipow(reflect[RoomDescription::kCeiling][b], ny < 0 ? -ny : ny);
                            g *= ipow(reflect[RoomDescription::kFront][b], nz - w < 0 ? w - nz : nz - w) * ipow(reflect[RoomDescription::kBack][b], nz < 0 ? -nz : nz);
                            g *= 1 - smoothstep(early - 0.02, early, t);
                            const double d = t * rate;
                            const std::size_t i = static_cast<std::size_t>(d);
                            const double frac = d - static_cast<double>(i);
                            if (i + 1 < frames) {
                                band[i] += g * (1 - frac);
                                band[i + 1] += g * frac;
                            }
                        }
            // late tail: noise decaying at the band's Eyring time, its energy that of the diffuse field for this source, faded in
            // over the last 20 ms of the early part
            const double t60 = eyring[b];
            if (t60 > 0 && area[b] > 0) {
                const double level = std::sqrt(16 * kPi * 13.815510557964274 / (area[b] * t60) / rate);
                const double fall = dm::exp(-6.907755278982137 / (t60 * rate));
                core::Rng noise = core::Rng::stream(room.seed, "audio.room_ir", ear, b);
                const std::size_t start = static_cast<std::size_t>(direct * rate);
                double envelope = level;
                for (std::size_t i = start; i < frames; ++i) {
                    const double t = static_cast<double>(i) / rate;
                    band[i] += noise.normal() * envelope * smoothstep(early - 0.02, early, t);
                    envelope *= fall;
                }
            }
            std::array<Biquad, 2> f = band_filter(b, rate, true);
            for (std::size_t i = 0; i < frames; ++i) mix[i] += f[1].run(f[0].run(band[i]));
        }
        for (std::size_t i = 0; i < frames; ++i) stereo[i * 2 + ear] = static_cast<float>(mix[i]);
    }
    double peak = 0;
    for (float v : stereo) peak = std::max(peak, static_cast<double>(v < 0 ? -v : v));
    if (!(peak > 0)) {
        error = "the room renders silence";
        return false;
    }
    const double scale = 0.5 / peak;
    for (float& v : stereo) v = static_cast<float>(static_cast<double>(v) * scale);
    return true;
}

}  // namespace jage::assets
