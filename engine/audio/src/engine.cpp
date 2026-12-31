// The director: buses, ducking, snapshots, sound groups, the voice pool, spatialisation, occlusion, probing and the mixer's feeding.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <set>
#include <string>

#include "director.hpp"
#include "jage/core/apple_system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {

SurfaceMix mix_surface(std::span<const SurfaceLayer> layers, float moisture) noexcept {
    JAGE_PROFILE_ZONE("audio.surface_mix", "audio");
    if (layers.empty() || layers.size() > 4 || !std::isfinite(moisture)) return {};
    const float t = std::clamp(moisture, 0.0f, 1.0f);
    SurfaceMix out;
    std::array<double, 8> power{};
    double total = 0;
    for (const auto& layer : layers) {
        if (!std::isfinite(layer.weight) || layer.weight <= 0) continue;
        const SurfaceCue dry = layer.dry, wet = layer.wet.id ? layer.wet : layer.damp;
        if (!dry.id && !wet.id) continue;
        const double weight = static_cast<double>(layer.weight);
        total += weight;
        const auto add = [&](SurfaceCue cue, float share) {
            if (share <= 0 || !std::isfinite(cue.gain) || cue.gain <= 0) return;
            std::uint32_t i = 0;
            while (i < out.count && out.voices[i].id != cue.id) ++i;
            if (i == out.count) out.voices[out.count++].id = cue.id;
            const double gain = static_cast<double>(cue.gain);
            power[i] += weight * static_cast<double>(share) * gain * gain;
        };
        if (layer.damp.id) {
            add(dry.id ? dry : layer.damp, 1 - 2 * t);
            add(layer.damp, 1 - std::abs(2 * t - 1));
            add(wet, 2 * t - 1);
        } else {
            add(dry.id ? dry : wet, 1 - t);
            add(wet.id ? wet : dry, t);
        }
    }
    for (std::uint32_t i = 0; i < out.count; ++i)
        out.voices[i].gain = static_cast<float>(std::sqrt(power[i] / total));
    return out;
}

#if defined(__ANDROID__)
void link_aaudio() noexcept;
void link_opensles() noexcept;
#elif JAGE_OS_MACOS
void link_coreaudio() noexcept;
void link_apple_objects() noexcept;
#elif defined(_WIN32)
void link_wasapi() noexcept;
#elif defined(__linux__)
void link_linux_devices() noexcept;
#elif defined(__EMSCRIPTEN__)
void link_webaudio() noexcept;
#endif

namespace {
constexpr float kVirtualizeMargin = 1.15f;  // loops park beyond max distance times this
constexpr double kSnapshotRampSeconds = 0.05;  // a snapshot-driven bus change spans its frame up to this long (a hitch's long frame)
constexpr float kSilentDb = -80.0f;           // a snapshot level at or below it is silence, in the mixer too
constexpr double kSilentHold = 0.1;           // seconds a real voice stays at gain 0 before it gives up its mixer voice
constexpr int kStreamResumesPerFrame = 4;     // streamed voices the frame starts again at most
constexpr double kReopenSeconds = 2;          // between two tries at an endpoint that changed or that the null device stands in for
constexpr std::int64_t kQuietStepNs = 250'000'000;  // the most a frame counts of an output's quiet: a stalled game or a machine that slept has not lost it
constexpr double kObjectRelease = 0.1;        // seconds after which a left object's fade is out of the mixer
constexpr std::uint32_t kFoldFrames = 4096;   // the longest callback a fold renders in one piece
constexpr float kHeadLevel = 0.70710678f;     // a bed's speaker at both ears of the head model: the centre as loud as in the stereo fold

Vec3 sub(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float distance(Vec3 a, Vec3 b) noexcept { const Vec3 d = sub(a, b); return std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z); }
float move_towards(float v, float target, float delta) noexcept { return std::fabs(target - v) <= delta ? target : v + (target > v ? delta : -delta); }
float lerp(float a, float b, float t) noexcept { return a + (b - a) * t; }
float db_to_gain(float db) noexcept { return db <= kSilentDb ? 0.0f : std::pow(10.0f, db / 20.0f); }

// Tells the director that a callback is at work.
struct Inside {
    explicit Inside(CallbackTarget& target) noexcept : t(target) { t.inside.store(true, std::memory_order_seq_cst); }
    ~Inside() { t.inside.store(false, std::memory_order_seq_cst); }
    Inside(const Inside&) = delete;
    Inside& operator=(const Inside&) = delete;
    CallbackTarget& t;
};

// Takes the mixer from a device that may call back at any time; false, the mixer left to it, while a callback stays at work.
bool leave_callback(CallbackTarget& t) noexcept {
    Mixer* const mixer = t.mixer.exchange(nullptr, std::memory_order_seq_cst);
    const std::int64_t until = platform::monotonic_ns() + 20'000'000;
    while (t.inside.load(std::memory_order_seq_cst) && platform::monotonic_ns() < until) platform::sleep_ns(100'000);
    if (!t.inside.load(std::memory_order_seq_cst)) return true;
    t.mixer.store(mixer, std::memory_order_seq_cst);
    return false;
}

// The mixer is made after the device reports its format, so the callback reaches it through this indirection; the device's channels may be
// others than the mixer's, and others than it reported.
void device_callback(void* user, float* out, std::uint32_t frames, std::uint32_t channels, std::int64_t output_ns) {
    auto& t = *static_cast<CallbackTarget*>(user);
    const Inside inside(t);
    Mixer* const m = t.mixer.load(std::memory_order_seq_cst);
    if (m == nullptr || channels == 0) { std::memset(out, 0, static_cast<std::size_t>(frames) * channels * sizeof(float)); return; }
    if (t.folded_for != channels) {
        t.layout = fold(layout_mask(m->channels), device_mask(t.speakers, channels));
        t.folded_for = channels;
    }
    if (t.layout.straight && m->channels == channels) { m->render(out, frames, output_ns); return; }
    const auto most = static_cast<std::uint32_t>(t.block.size() / m->channels);
    for (std::uint32_t done = 0; done < frames;) {
        const std::uint32_t n = std::min(frames - done, most);
        m->render(t.block.data(), n, output_ns == 0 ? 0 : output_ns + static_cast<std::int64_t>(static_cast<double>(done) * 1e9 / m->rate));
        float* const to = out + static_cast<std::size_t>(done) * channels;
        fold_frames(t.layout, t.block.data(), to, n, channels);
        if (t.layout.to < t.layout.from) t.limiter.process(to, n, channels);
        done += n;
    }
}

bool ray_box(const OccluderBox& b, Vec3 o, Vec3 d, float max_distance, float& t_hit) noexcept {
    // the ray in the box's frame: the inverse of the affine world matrix, parameter t unchanged
    const float* m = b.world;
    const float a00 = m[0], a01 = m[4], a02 = m[8], a10 = m[1], a11 = m[5], a12 = m[9], a20 = m[2], a21 = m[6], a22 = m[10];
    const float det = a00 * (a11 * a22 - a12 * a21) - a01 * (a10 * a22 - a12 * a20) + a02 * (a10 * a21 - a11 * a20);
    if (std::fabs(det) < 1e-12f) return false;
    const float id = 1.0f / det;
    const float inv[9] = {(a11 * a22 - a12 * a21) * id, (a02 * a21 - a01 * a22) * id, (a01 * a12 - a02 * a11) * id,
                          (a12 * a20 - a10 * a22) * id, (a00 * a22 - a02 * a20) * id, (a02 * a10 - a00 * a12) * id,
                          (a10 * a21 - a11 * a20) * id, (a01 * a20 - a00 * a21) * id, (a00 * a11 - a01 * a10) * id};
    const Vec3 p{o.x - m[12], o.y - m[13], o.z - m[14]};
    const float lo[3] = {inv[0] * p.x + inv[1] * p.y + inv[2] * p.z, inv[3] * p.x + inv[4] * p.y + inv[5] * p.z, inv[6] * p.x + inv[7] * p.y + inv[8] * p.z};
    const float ld[3] = {inv[0] * d.x + inv[1] * d.y + inv[2] * d.z, inv[3] * d.x + inv[4] * d.y + inv[5] * d.z, inv[6] * d.x + inv[7] * d.y + inv[8] * d.z};
    const float c[3] = {b.center.x, b.center.y, b.center.z}, h[3] = {b.size.x * 0.5f, b.size.y * 0.5f, b.size.z * 0.5f};
    float t0 = 0, t1 = max_distance;
    for (int i = 0; i < 3; ++i) {
        const float mn = c[i] - h[i] - lo[i], mx = c[i] + h[i] - lo[i];
        if (std::fabs(ld[i]) < 1e-12f) {
            if (mn > 0 || mx < 0) return false;
            continue;
        }
        float ta = mn / ld[i], tb = mx / ld[i];
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
        if (t0 > t1) return false;
    }
    t_hit = t0;
    return true;
}

Engine* g_engine = nullptr;

// registered at the first start, after this file's statics: the device's threads stop before anything static is destroyed
void stop_at_exit() noexcept {
    if (g_engine != nullptr) g_engine->stop();
}
}  // namespace

std::recursive_mutex& director_mutex() {
    static auto* m = new std::recursive_mutex();
    return *m;
}

const Variation* SoundGroupDesc::pick(float roll) const noexcept JAGE_LIFETIMEBOUND {
    float total = 0;
    for (const Variation& v : variations) if (v.clip != nullptr) total += std::max(0.0f, v.weight);
    if (total <= 0) return nullptr;
    const float target = std::clamp(roll, 0.0f, 1.0f) * total;
    float acc = 0;
    const Variation* last = nullptr;
    for (const Variation& v : variations) {
        if (v.clip == nullptr || v.weight <= 0) continue;
        last = &v;
        acc += v.weight;
        if (target < acc) return &v;
    }
    return last;
}

EnvironmentEstimate EnvironmentEstimate::from_rays(std::span<const ProbeRay> rays, float max_distance) noexcept {
    EnvironmentEstimate e;
    if (rays.empty()) { e.mean_free_path = max_distance; return e; }
    int hits = 0;
    float path = 0;
    Vec3 open{};
    for (const ProbeRay& r : rays) {
        if (r.hit) { ++hits; path += std::clamp(r.distance, 0.0f, max_distance); }
        else { path += max_distance; open.x += r.direction.x; open.y += r.direction.y; open.z += r.direction.z; }
    }
    e.enclosure = static_cast<float>(hits) / static_cast<float>(rays.size());
    e.mean_free_path = path / static_cast<float>(rays.size());
    const float len = std::sqrt(open.x * open.x + open.y * open.y + open.z * open.z);
    if (e.enclosure > 0 && e.enclosure < 1 && len > 1e-6f) e.opening = {open.x / len, open.y / len, open.z / len};
    return e;
}

float EnvironmentEstimate::decay_seconds(float max_distance) const noexcept {
    const float size = std::clamp(mean_free_path / std::max(0.01f, max_distance), 0.0f, 1.0f);
    return lerp(0.2f, 4.0f, enclosure * enclosure * (0.35f + 0.65f * size));
}

float EnvironmentEstimate::level_mb() const noexcept {
    const float wet = std::clamp((enclosure - 0.35f) / (0.95f - 0.35f), 0.0f, 1.0f);
    return lerp(-10000.0f, 0.0f, wet);
}

std::vector<Vec3> direction_fan(int count) {
    std::vector<Vec3> out(static_cast<std::size_t>(std::max(1, count)));
    const float golden = 3.14159265358979f * (3 - std::sqrt(5.0f));
    for (std::size_t i = 0; i < out.size(); ++i) {
        const float y = 1 - (static_cast<float>(i) + 0.5f) * 2 / static_cast<float>(out.size());
        const float r = std::sqrt(std::max(0.0f, 1 - y * y));
        const float a = golden * static_cast<float>(i);
        out[i] = {std::cos(a) * r, y, std::sin(a) * r};
    }
    return out;
}

dsp::ReverbParams reverb_preset(ReverbPreset p) noexcept {
    // decay, wet, damping, pre-delay, size: decay and pre-delay are those of the I3DL2 environments (OpenAL's efx-presets.h), rounded; the rest is
    // set for this network
    switch (p) {
        case ReverbPreset::Off: return {0.1f, 0, 0.5f, 0.0f, 1};
        case ReverbPreset::Generic: return {1.5f, 0.35f, 0.5f, 0.007f, 1};
        case ReverbPreset::Room: return {0.4f, 0.3f, 0.6f, 0.002f, 0.5f};
        case ReverbPreset::Bathroom: return {1.5f, 0.45f, 0.3f, 0.007f, 0.4f};
        case ReverbPreset::Hallway: return {1.5f, 0.35f, 0.5f, 0.007f, 0.8f};
        case ReverbPreset::Cave: return {2.9f, 0.5f, 0.4f, 0.015f, 1.5f};
        case ReverbPreset::Arena: return {7.2f, 0.4f, 0.6f, 0.02f, 2};
        case ReverbPreset::Hangar: return {10.0f, 0.4f, 0.6f, 0.02f, 2};
        case ReverbPreset::Forest: return {1.5f, 0.15f, 0.8f, 0.162f, 1.2f};
        case ReverbPreset::City: return {1.5f, 0.15f, 0.7f, 0.007f, 1.5f};
        case ReverbPreset::Mountains: return {1.5f, 0.1f, 0.8f, 0.3f, 2};
        case ReverbPreset::Underwater: return {1.5f, 0.6f, 0.95f, 0.007f, 1};
        case ReverbPreset::User: default: return {};
    }
}

// ---------- Impl ----------

Engine::Impl::Impl() {
    buses.resize(1);
    buses[0].desc.id = "master";
    define_weather_parameters();
}
Engine::Impl::~Impl() = default;

bool Engine::Impl::push(const Command& c) {
    if (mixer == nullptr) return false;
    if (mixer->commands.push(c)) return true;
    ++dropped_commands;
    return false;
}

bool Engine::Impl::push_all(const Command* c, std::uint32_t n) {
    if (mixer == nullptr) return false;
    if (gathered != nullptr) { gathered->insert(gathered->end(), c, c + n); return true; }
    if (mixer->commands.push_all(c, n)) return true;
    ++dropped_commands;
    return false;
}

std::uint64_t Engine::Impl::clock() const noexcept { return mixer != nullptr ? mixer->clock.load(std::memory_order_acquire) : 0; }
std::uint64_t Engine::Impl::ran() const noexcept { return mixer != nullptr ? mixer->ran.load(std::memory_order_acquire) : 0; }

std::uint64_t Engine::Impl::frame_at(double delay) const noexcept {
    const std::uint64_t ahead = static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round(std::max(0.0, delay) * rate)));
    if (mixer == nullptr || device == nullptr || device->pulled()) return clock() + ahead;
    // a real-time device: the last callback's first frame plus the time since it began, so the start does not jitter by a period
    for (int attempt = 0; attempt < 4; ++attempt) {
        const std::uint32_t s1 = mixer->block_seq.load(std::memory_order_acquire);
        const std::uint64_t f = mixer->block_frame.load(std::memory_order_relaxed);
        const std::int64_t t = mixer->block_ns.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if ((s1 & 1u) != 0 || mixer->block_seq.load(std::memory_order_relaxed) != s1) continue;
        const std::int64_t elapsed = now_ns() - t;
        if (t == 0 || elapsed < 0 || elapsed > 250'000'000) break;  // no callback yet, or the device stalls: the rendered clock
        return f + static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round(static_cast<double>(elapsed) * 1e-9 * rate))) + ahead;
    }
    return clock() + ahead;
}

int Engine::Impl::give_back(int slot, std::uint32_t parts) {
    for (std::uint32_t k = 0; k < parts; ++k) {
        SlotRec& s = slots[static_cast<std::size_t>(slot) + k];
        if (s.stream != nullptr) streamer->close(s.stream);
        s = SlotRec{};
    }
    return -1;
}

int Engine::Impl::start_slot(const ClipRef& clip, BusId bus, bool loop, bool pausable, std::uint64_t start_frame, std::uint64_t at, const VoiceParams& params, std::int64_t issued_ns,
                             const VoiceCurve& volume, const VoiceCurve& pitch, bool fade_in, bool is_music, const std::vector<EffectDesc>* effects) {
    if (mixer == nullptr || clip == nullptr || clip->pending != nullptr) return -1;
    // a bus defined this frame reaches the mixer before a voice that plays on it, which the mixer would put on the master
    if (topology_dirty) push_buses();
    const std::uint32_t parts = clip->parts.empty() ? 1 : static_cast<std::uint32_t>(clip->parts.size());
    // the first free slot, for a bed the first run of as many
    int slot = -1;
    for (std::uint32_t i = 0, run = 0; i < kMaxSlots && slot < 0; ++i) {
        run = slots[i].used ? 0 : run + 1;
        if (run == parts) slot = static_cast<int>(i + 1 - parts);
    }
    if (slot < 0) return -1;
    if (++slot_generation == 0) ++slot_generation;
    SlotRec* const recs = &slots[static_cast<std::size_t>(slot)];
    std::array<std::unique_ptr<EffectChain>, kMaxBedParts> chains;
    std::array<Command, std::size_t{3} * kMaxBedParts> batch;
    std::uint32_t count = 0;
    const auto add = [&](CommandType type, std::uint32_t part) -> Command& {
        Command& c = batch[count++];
        c.type = type;
        c.slot = static_cast<std::uint16_t>(static_cast<std::uint32_t>(slot) + part);
        c.generation = slot_generation;
        return c;
    };
    for (std::uint32_t k = 0; k < parts; ++k) {
        SlotRec& s = recs[k];
        s = SlotRec{};
        s.used = true;
        s.music = is_music;
        s.bus = bus < buses.size() ? bus : kMasterBus;
        s.generation = slot_generation;
        s.clip = parts == 1 ? clip : clip->parts[k];
        s.issued_ns = issued_ns;
        s.part = static_cast<std::uint8_t>(k);
        s.parts = static_cast<std::uint8_t>(parts);
        s.at = at;
        s.quiet = quiet;
        s.start = clip->info.rate == 0 ? 0.0 : static_cast<double>(start_frame) / clip->info.rate;
        if (s.clip->info.streamed()) {
            s.stream = streamer->open(s.clip, start_frame, loop);
            if (s.stream == nullptr) return give_back(slot, parts);  // the voice starts on a later frame, as with a full ring
        }
        if (effects != nullptr && !effects->empty()) {
            if (k == 0 || chains[0] != nullptr) chains[k] = make_voice_chain(*effects, s.clip->info.channels);
            add(CommandType::Chain, k).chain = ChainCommand{2, 0, chains[k].get(), -1};
        }
        StartCommand& start = add(CommandType::Start, k).start;
        start = StartCommand{};
        start.clip = s.clip.get();
        start.stream = s.clip->live ? s.clip->live.get() : s.stream;
        start.start_frame = start_frame;
        start.bus = static_cast<std::uint8_t>(bus < buses.size() ? bus : 0);
        start.loop = loop;
        start.pausable = pausable;
        start.fade_in = fade_in;
        start.music = is_music;
        start.part = s.part;
        start.parts = s.parts;
        start.issued_ns = issued_ns;
        start.volume = volume;
        start.pitch = pitch;
        batch[count - 1].at = at;
        add(CommandType::Params, k).params = part_params(params, parts, k);
    }
    if (clip->live != nullptr) streamer->generate(clip->live, rate);
    if (!push_all(batch.data(), count)) return give_back(slot, parts);
    for (std::unique_ptr<EffectChain>& c : chains) (void)c.release();
    return slot;
}

bool Engine::Impl::push_stop(int slot) {
    const SlotRec& s = slots[static_cast<std::size_t>(slot)];
    std::array<Command, kMaxBedParts> c;
    for (std::uint32_t k = 0; k < s.parts; ++k) {
        c[k].type = s.window_stop ? CommandType::WindowStop : CommandType::Stop;
        c[k].slot = static_cast<std::uint16_t>(static_cast<std::uint32_t>(slot) + k);
        c[k].generation = s.generation;
    }
    return push_all(c.data(), s.parts);
}

void Engine::Impl::stop_slot(int slot, bool window_stop) {
    if (slot < 0) return;
    SlotRec& s = slots[static_cast<std::size_t>(slot)];
    if (!s.used || s.stopping) return;
    s.stopping = true;
    s.window_stop = window_stop;
    s.stop_pending = !push_stop(slot);
}

void Engine::Impl::slot_params(int slot, const VoiceParams& params) {
    if (slot < 0) return;
    const SlotRec& s = slots[static_cast<std::size_t>(slot)];
    Command c;
    c.type = CommandType::Params;
    c.slot = static_cast<std::uint16_t>(slot);
    c.generation = s.generation;
    if (s.parts <= 1) {
        c.params = params;
        push(c);
        return;
    }
    std::array<Command, kMaxBedParts> parts;
    for (std::uint32_t k = 0; k < s.parts; ++k) {
        parts[k] = c;
        parts[k].slot = static_cast<std::uint16_t>(static_cast<std::uint32_t>(slot) + k);
        parts[k].params = part_params(params, s.parts, k);
    }
    push_all(parts.data(), s.parts);
}

VoiceParams Engine::Impl::part_params(const VoiceParams& p, std::uint32_t parts, std::uint32_t part) const {
    if (parts <= 1) return p;
    VoiceParams out = p;
    const assets::StereoShare share = assets::stereo_share(parts, part);
    const float mono = 0.5f * (share.left + share.right), blend = p.gains[0][3];
    for (auto& row : out.gains) for (float& g : row) g = 0;
    // heard from one place, its reverbs get the same downmix; around the listener each speaker at its own level
    for (float& send : out.send) send *= 1 - blend + blend * assets::stereo_share(parts, 0).left;
    if (p.binaural) {
        out.gains[0][0] = p.gains[0][0] * mono;
        out.gains[0][1] = p.gains[0][1] * mono;
        return out;
    }
    const float level = share.left > share.right ? p.gains[0][0] : share.right > share.left ? p.gains[0][1] : p.gains[0][2];
    const Quat* const turned = head_tracked ? &head.rotation : nullptr;
    if (blend == 0 && head_model() && channels == 2) {
        Vec3 at{};  // the LFE's: at both ears alike
        if (speaker_direction(parts, part, at) && turned != nullptr) at = inverse_rotate(*turned, at);
        const Binaural ears = audio::binaural(at);
        out.binaural = true;
        out.gains[0][0] = level * kHeadLevel * ears.gain_left;
        out.gains[0][1] = level * kHeadLevel * ears.gain_right;
        out.delay[0] = ears.delay_left;
        out.delay[1] = ears.delay_right;
        out.shadow_hz[0] = ears.shadow_left_hz;
        out.shadow_hz[1] = ears.shadow_right_hz;
        return out;
    }
    const PanGains around = bed_gains(parts, part, channels, turned);
    for (std::uint32_t o = 0; o < channels; ++o) out.gains[0][o] = level * around.g[o] + p.gains[1][o] * mono;
    return out;
}

bool Engine::Impl::slot_playing(int slot) const noexcept {
    if (slot < 0 || mixer == nullptr) return false;
    const auto i = static_cast<std::size_t>(slot);
    const SlotRec& s = slots[i];
    if (!s.used || s.stopping || mixer->fb[i].started.load(std::memory_order_acquire) != s.generation) return false;
    bool sounds = false;
    for (std::size_t k = 0; k < s.parts; ++k) sounds = sounds || mixer->fb[i + k].ended.load(std::memory_order_acquire) != s.generation;
    return sounds;
}

void Engine::Impl::slot_fade(int slot, std::uint64_t at, float from, float to, std::uint32_t frames, bool drop) {
    if (slot < 0) return;
    SlotRec& s = slots[static_cast<std::size_t>(slot)];
    s.fade = FadeCommand{from, to, frames, drop};
    s.fade_at = at;
    s.fade_pending = !push_fade(slot);
}
bool Engine::Impl::push_fade(int slot) {
    const SlotRec& s = slots[static_cast<std::size_t>(slot)];
    std::array<Command, kMaxBedParts> c;
    for (std::uint32_t k = 0; k < s.parts; ++k) {
        c[k].type = CommandType::Fade;
        c[k].slot = static_cast<std::uint16_t>(static_cast<std::uint32_t>(slot) + k);
        c[k].generation = s.generation;
        c[k].at = s.fade_at;
        c[k].fade = s.fade;
    }
    return push_all(c.data(), s.parts);
}
// The frame of ran() a music slot's clip began on; NaN before its first block.
double Engine::Impl::slot_origin(int slot) const noexcept {
    if (slot < 0 || mixer == nullptr) return std::numeric_limits<double>::quiet_NaN();
    const auto i = static_cast<std::size_t>(slot);
    if (!slots[i].used || mixer->fb[i].clock_generation.load(std::memory_order_acquire) != slots[i].generation) return std::numeric_limits<double>::quiet_NaN();
    return mixer->fb[i].origin.load(std::memory_order_relaxed);
}
double Engine::Impl::slot_seconds(int slot) const noexcept {
    if (slot < 0 || mixer == nullptr) return 0;
    const SlotRec& s = slots[static_cast<std::size_t>(slot)];
    if (!s.used || s.clip == nullptr || s.clip->info.rate == 0) return 0;
    if (mixer->fb[static_cast<std::size_t>(slot)].clock_generation.load(std::memory_order_acquire) != s.generation) return s.start;  // not begun: the position is another voice's
    return static_cast<double>(mixer->fb[static_cast<std::size_t>(slot)].position.load(std::memory_order_relaxed)) / s.clip->info.rate;
}

void Engine::Impl::poll_slots() {
    if (mixer == nullptr) return;
    for (std::uint32_t i = 0; i < kMaxSlots; ++i) {
        SlotRec& s = slots[i];
        if (!s.used || s.part != 0) continue;
        if (s.clip && s.clip->live && s.clip->live->generated) s.clip->live->report_underrun();
        if (s.stop_pending) s.stop_pending = !push_stop(static_cast<int>(i));
        if (s.fade_pending) s.fade_pending = !push_fade(static_cast<int>(i));
        if (!s.measured && mixer->fb[i].started.load(std::memory_order_acquire) == s.generation) {
            s.measured = true;
            const std::int64_t out = mixer->fb[i].start_output_ns.load(std::memory_order_relaxed);
            if (out != 0 && s.issued_ns != 0) last_latency_ns = out - s.issued_ns;
        }
        const std::uint32_t parts = s.parts;
        bool ended = true;
        for (std::uint32_t k = 0; k < parts; ++k) ended = ended && mixer->fb[i + k].ended.load(std::memory_order_acquire) == s.generation;
        if (!ended) continue;
        // the mixer let go: one-shots that ended free their pooled voice, the streams and clips go
        for (Voice& v : pool)
            if (v.active && v.slot == static_cast<int>(i)) {
                v.slot = -1;
                drop_object(v);
                if (!s.stopping && v.parked == 0) v.finish();
            }
        for (std::uint32_t k = 0; k < parts; ++k) {
            if (slots[i + k].stream != nullptr) streamer->close(slots[i + k].stream);
            slots[i + k] = SlotRec{};
        }
    }
}

float Engine::Impl::chain_authored(BusId b) const noexcept {
    float g = 1;
    for (std::int32_t i = static_cast<std::int32_t>(b), n = 0; i >= 0 && static_cast<std::size_t>(i) < buses.size() && n < static_cast<int>(kMaxBuses); i = buses[static_cast<std::size_t>(i)].parent, ++n)
        g *= std::clamp(buses[static_cast<std::size_t>(i)].desc.volume, 0.0f, 1.0f);
    return g;
}

float Engine::Impl::chain_user(BusId b) const noexcept {
    float g = 1;
    for (std::int32_t i = static_cast<std::int32_t>(b), n = 0; i >= 0 && static_cast<std::size_t>(i) < buses.size() && n < static_cast<int>(kMaxBuses); i = buses[static_cast<std::size_t>(i)].parent, ++n) {
        const auto it = user_volumes.find(buses[static_cast<std::size_t>(i)].desc.id);
        if (it != user_volumes.end()) g *= it->second;
    }
    return g;
}

float Engine::Impl::chain_duck(BusId b) const noexcept {
    float g = 1;
    for (std::int32_t i = static_cast<std::int32_t>(b), n = 0; i >= 0 && static_cast<std::size_t>(i) < buses.size() && n < static_cast<int>(kMaxBuses); i = buses[static_cast<std::size_t>(i)].parent, ++n)
        g = std::min(g, buses[static_cast<std::size_t>(i)].duck_target);
    return g;
}

float Engine::Impl::chain_snapshot(BusId b) const noexcept {
    float g = 1;
    for (std::int32_t i = static_cast<std::int32_t>(b), n = 0; i >= 0 && static_cast<std::size_t>(i) < buses.size() && n < static_cast<int>(kMaxBuses); i = buses[static_cast<std::size_t>(i)].parent, ++n)
        g *= db_to_gain(buses[static_cast<std::size_t>(i)].snapshot_db + buses[static_cast<std::size_t>(i)].zone_db);
    return g;
}

void Engine::Impl::tick_ducking(double dt) {
    // sidechain triggers: every bus chain that carries an audible voice this frame
    active_buses.assign(buses.size(), 0);
    for (const Voice& v : pool) {
        if (!v.active || (v.parked & (kParkedDistance | kParkedSilent | kParkedWindow)) != 0 || v.music) continue;
        for (std::int32_t i = static_cast<std::int32_t>(v.bus), n = 0; i >= 0 && static_cast<std::size_t>(i) < buses.size() && n < static_cast<int>(kMaxBuses); i = buses[static_cast<std::size_t>(i)].parent, ++n)
            active_buses[static_cast<std::size_t>(i)] = 1;
    }
    for (std::size_t s = 0; s < buses.size(); ++s) {
        if (active_buses[s] == 0) continue;
        for (const DuckRule& r : buses[s].desc.ducks) {
            BusId target = 0xFFFFFFFFu;
            for (std::size_t t = 0; t < buses.size(); ++t) if (buses[t].desc.id == r.target || (r.target == "master" && t == 0)) { target = static_cast<BusId>(t); break; }
            if (target == 0xFFFFFFFFu) continue;
            const bool known = std::any_of(envelopes.begin(), envelopes.end(), [&](const Envelope& e) { return e.source == s && e.target == target; });
            if (!known) envelopes.push_back(Envelope{static_cast<BusId>(s), target, std::clamp(r.duck_to, 0.0f, 1.0f), std::max(0.0f, r.attack), std::max(0.0f, r.hold), std::max(0.0f, r.release), 1, 0});
        }
    }
    for (BusRec& b : buses) b.duck_target = 1;
    const float fdt = static_cast<float>(dt);
    for (auto it = envelopes.begin(); it != envelopes.end();) {
        Envelope& e = *it;
        const bool triggered = e.source < active_buses.size() && active_buses[e.source] != 0;
        if (triggered) {
            e.hold_left = e.hold;
            e.gain = e.attack <= 0 ? e.duck_to : move_towards(e.gain, e.duck_to, fdt * (1 - e.duck_to) / e.attack);
        } else if (e.hold_left > 0) {
            e.hold_left -= fdt;
        } else {
            e.gain = e.release <= 0 ? 1.0f : move_towards(e.gain, 1, fdt * (1 - e.duck_to) / e.release);
        }
        if (!triggered && e.gain >= 1 && e.hold_left <= 0) { it = envelopes.erase(it); continue; }
        if (e.target < buses.size()) buses[e.target].duck_target = std::min(buses[e.target].duck_target, e.gain);
        ++it;
    }
}

void Engine::Impl::tick_snapshots(double dt) {
    if (transition_length <= 0 && transition >= 1) return;
    transition = transition_length <= 0 ? 1.0f : std::min(1.0f, transition + static_cast<float>(dt) / transition_length);
    for (BusRec& b : buses) {
        b.manual_db = lerp(b.from_db, b.to_db, transition);
        b.manual_lp = transition >= 1 ? b.to_lp : (b.from_lp == 0 && b.to_lp == 0 ? 0.0f : lerp(b.from_lp > 0 ? b.from_lp : 22000.0f, b.to_lp > 0 ? b.to_lp : 22000.0f, transition));
        b.manual_hp = transition >= 1 ? b.to_hp : lerp(b.from_hp, b.to_hp, transition);
    }
    if (transition >= 1) transition_length = 0;
}

void Engine::Impl::tick_layers() {
    // each weighted snapshot pulls its buses towards its values by its weight over the transitions' state (over 1 in sum: shared out)
    layer_weights.assign(snapshots.size(), 0.0f);
    for (std::size_t i = 0; i < snapshots.size(); ++i)
        if (snapshots[i].weight.bound()) layer_weights[i] = std::clamp(snapshots[i].weight.evaluate(parameter_value(snapshots[i].weight.parameter)), 0.0f, 1.0f);
    for (const ZoneLayer& z : zone_layers) if (z.snapshot < layer_weights.size()) layer_weights[z.snapshot] = std::min(1.0f, layer_weights[z.snapshot] + z.weight);
    for (BusRec& b : buses) {
        float total = 0;
        for (std::size_t i = 0; i < snapshots.size(); ++i) {
            if (!(layer_weights[i] > 0)) continue;
            for (const SnapshotBus& sb : snapshots[i].buses)
                if (sb.bus == b.desc.id) total += layer_weights[i];
        }
        if (total <= 0) { b.snapshot_db = b.manual_db; b.snapshot_lp = b.manual_lp; b.snapshot_hp = b.manual_hp; continue; }
        const float scale = total > 1 ? 1.0f / total : 1.0f;
        const float rest = 1 - std::min(1.0f, total);
        float db = rest * b.manual_db, lp = rest * (b.manual_lp > 0 ? b.manual_lp : 22000.0f), hp = rest * b.manual_hp;
        for (std::size_t i = 0; i < snapshots.size(); ++i) {
            if (!(layer_weights[i] > 0)) continue;
            for (const SnapshotBus& sb : snapshots[i].buses) {
                if (sb.bus != b.desc.id) continue;
                const float w = layer_weights[i] * scale;
                db += w * sb.volume_db;
                lp += w * (sb.lowpass_hz > 0 ? sb.lowpass_hz : 22000.0f);
                hp += w * sb.highpass_hz;
            }
        }
        b.snapshot_db = db;
        b.snapshot_lp = lp >= 21999.0f ? 0.0f : lp;
        b.snapshot_hp = hp;
    }
}

void Engine::Impl::push_buses() {
    if (topology_dirty) {
        Command c;
        c.type = CommandType::Topology;
        c.topology.count = static_cast<std::uint8_t>(buses.size());
        for (std::size_t i = 0; i < buses.size(); ++i) c.topology.parent[i] = static_cast<std::int8_t>(i == 0 ? -1 : std::max(0, buses[i].parent));
        push(c);
        topology_dirty = false;
        for (BusRec& b : buses) b.sent_gain = -1;
    }
    const bool solo = any_solo();
    for (std::size_t i = 0; i < buses.size(); ++i) {
        BusRec& b = buses[i];
        const auto [game, gain] = bus_gain(i, solo);
        float lp = b.snapshot_lp > 0 ? (b.desc.lowpass_hz > 0 ? std::min(b.snapshot_lp, b.desc.lowpass_hz) : b.snapshot_lp) : b.desc.lowpass_hz;
        if (b.zone_lp > 0) lp = lp > 0 ? std::min(lp, b.zone_lp) : b.zone_lp;
        const float hp = std::max({b.snapshot_hp, b.desc.highpass_hz, b.zone_hp});
        if (gain == b.sent_gain && lp == b.sent_lp && hp == b.sent_hp) continue;
        Command c;
        c.type = CommandType::Bus;
        // the snapshots' ramps (a timed transition, a weighted snapshot's parameter) span the frame up to 50 ms; the rest lands within a block
        const bool ramped = frame_dt > 0 && !b.fresh && !snapshot_jump && game == b.sent_game;
        c.at = ramped ? frame_at(std::min(frame_dt, kSnapshotRampSeconds)) : 0;
        c.bus.bus = static_cast<std::uint8_t>(i);
        c.bus.snap = b.fresh;
        c.bus.gain = gain;
        c.bus.lowpass_hz = lp;
        c.bus.highpass_hz = hp;
        if (!push(c)) continue;  // a full ring: sent again next frame, still fresh
        b.fresh = false;
        b.sent_game = game;
        b.sent_gain = gain;
        b.sent_lp = lp;
        b.sent_hp = hp;
    }
    push_fx();
    snapshot_jump = false;
    push_master();
}

void Engine::Impl::push_master() {
    const float master = std::clamp(listener.volume, 0.0f, 1.0f) * listener_volume;
    if (master == sent_master) return;
    Command c;
    c.type = CommandType::Master;
    c.master.gain = master;
    if (push(c)) sent_master = master;
}

bool Engine::Impl::any_solo() const noexcept {
    return std::any_of(buses.begin(), buses.end(), [](const BusRec& b) { return b.solo; });
}

Engine::Impl::BusGain Engine::Impl::bus_gain(std::size_t i, bool solo) const noexcept {
    const BusRec& b = buses[i];
    const auto uv = user_volumes.find(b.desc.id);
    const float user = uv != user_volumes.end() ? uv->second : 1.0f;
    // the mixer multiplies along the chain, so each bus carries its share of the chain's deepest duck
    const float duck_here = chain_duck(static_cast<BusId>(i));
    const float duck_parent = b.parent >= 0 ? chain_duck(static_cast<BusId>(b.parent)) : 1.0f;
    const float duck = duck_parent > 0 ? duck_here / duck_parent : 0.0f;
    bool audible_solo = !solo || i == 0;
    if (solo && i != 0) {
        // a soloed bus, its ancestors and its descendants stay audible
        for (std::int32_t a = static_cast<std::int32_t>(i), n = 0; a >= 0 && n < static_cast<int>(kMaxBuses); a = buses[static_cast<std::size_t>(a)].parent, ++n) if (buses[static_cast<std::size_t>(a)].solo) audible_solo = true;
        for (std::size_t d = 0; d < buses.size() && !audible_solo; ++d) {
            if (!buses[d].solo) continue;
            for (std::int32_t a = static_cast<std::int32_t>(d), n = 0; a >= 0 && n < static_cast<int>(kMaxBuses); a = buses[static_cast<std::size_t>(a)].parent, ++n) if (a == static_cast<std::int32_t>(i)) audible_solo = true;
        }
    }
    BusGain g;
    g.game = b.mute || !audible_solo ? 0.0f : std::clamp(b.desc.volume, 0.0f, 1.0f) * user * duck;
    g.gain = g.game * db_to_gain(b.snapshot_db + b.zone_db);
    return g;
}

float Engine::Impl::chain_heard(BusId b) const noexcept {
    const bool solo = any_solo();
    for (std::int32_t i = static_cast<std::int32_t>(b), n = 0; i >= 0 && static_cast<std::size_t>(i) < buses.size() && n < static_cast<int>(kMaxBuses); i = buses[static_cast<std::size_t>(i)].parent, ++n)
        if (!(bus_gain(static_cast<std::size_t>(i), solo).gain > 0)) return 0;
    return 1;
}

void Engine::Impl::tick_heard() {
    // every bus's own share once, then each chain from those: the gain the mixer applies is 0 exactly where a share is
    const bool solo = any_solo();
    for (std::size_t i = 0; i < buses.size(); ++i) buses[i].open = bus_gain(i, solo).gain > 0;
    for (std::size_t i = 0; i < buses.size(); ++i) {
        float heard = 1;
        for (std::int32_t a = static_cast<std::int32_t>(i), n = 0; a >= 0 && static_cast<std::size_t>(a) < buses.size() && n < static_cast<int>(kMaxBuses); a = buses[static_cast<std::size_t>(a)].parent, ++n)
            if (!buses[static_cast<std::size_t>(a)].open) heard = 0;
        buses[i].heard = heard;
    }
}

VoiceParams Engine::Impl::voice_params(const Voice& v) const {
    VoiceParams p{};
    p.return_ms = v.return_ms;
    const std::uint32_t src = v.clip != nullptr ? v.clip->info.channels : 1;
    const bool bed = v.clip != nullptr && !v.clip->parts.empty();  // part_params reads these values
    const bool spatial = v.params.spatial == SpatialMode::ThreeD;
    const float blend = spatial ? std::clamp(v.params.spatial_blend, 0.0f, 1.0f) : 0.0f;
    float base = v.variation_volume * v.volume_scale * (v.params.occludable && spatial ? lerp(v.params.occluded_volume, 1, v.clarity) : 1.0f);
    if (v.window_gain != 1) base *= v.window_gain;
    const PanGains flat = balance(v.params.stereo_pan, channels);
    const bool path = spatial && v.path_valid && !v.path.same_room && v.path.room != env.listener_room && !env.room_zones.empty();
    const Vec3 local = has_listener ? listener_local(listener, path ? v.path.pan : v.position) : Vec3{};
    const PanGains around = pan(local, channels, path ? v.path.spread : v.params.spread);
    const float g3 = v.distance_gain;
    if (v.object >= 0) {
        const float metres = path ? v.path.length : has_listener ? distance(listener.position, v.position) : 0.0f;
        p.object = static_cast<std::uint8_t>(v.object + 1);
        p.delay[0] = local.x * metres;
        p.delay[1] = local.y * metres;
        p.shadow_hz[0] = local.z * metres;
        p.shadow_hz[1] = base * g3;
    } else if (head_model() && blend >= 0.5f && channels >= 2) {
        const Binaural b = audio::binaural(local);
        p.binaural = true;
        p.gains[0][0] = base * g3 * b.gain_left;
        p.gains[0][1] = base * g3 * b.gain_right;
        p.delay[0] = b.delay_left;
        p.delay[1] = b.delay_right;
        p.shadow_hz[0] = b.shadow_left_hz;
        p.shadow_hz[1] = b.shadow_right_hz;
        if (bed) p.gains[0][3] = 1;
    } else if (bed) {
        const PanGains sides = balance(v.params.stereo_pan, 2);
        p.gains[0][0] = base * (1 - blend) * sides.g[0];
        p.gains[0][1] = base * (1 - blend) * sides.g[1];
        p.gains[0][2] = 0.5f * (p.gains[0][0] + p.gains[0][1]);
        p.gains[0][3] = blend;
        for (std::uint32_t o = 0; o < channels; ++o) p.gains[1][o] = base * blend * around.g[o] * g3;
        p.shadow_hz[0] = p.shadow_hz[1] = 20000;
    } else {
        for (std::uint32_t o = 0; o < channels; ++o) {
            const float three = around.g[o] * g3;
            if (src == 1) {
                p.gains[0][o] = base * ((1 - blend) * flat.g[o] + blend * three);
            } else if (channels == 1) {
                p.gains[0][o] = p.gains[1][o] = base * 0.5f * ((1 - blend) + blend * three);
            } else {
                // stereo: 2D keeps its sides on the front pair, 3D pans the downmix
                p.gains[0][o] = base * ((1 - blend) * (o == 0 ? flat.g[0] : 0.0f) + blend * three * 0.5f);
                p.gains[1][o] = base * ((1 - blend) * (o == 1 ? flat.g[1] : 0.0f) + blend * three * 0.5f);
            }
        }
        p.shadow_hz[0] = p.shadow_hz[1] = 20000;
    }
    const double clip_rate = v.clip != nullptr ? v.clip->info.rate : rate;
    p.step = clip_rate / rate * static_cast<double>(v.pitch);
    p.lowpass_hz = v.lowpass;
    std::array<Send, kVoiceSends> sends{};
    const std::uint32_t n = voice_sends(v, base, 1 - blend + blend * g3, sends);
    for (std::uint32_t k = 0; k < n; ++k) {
        p.send_slot[k] = sends[k].slot;
        p.send[k] = sends[k].weight;
    }
    return p;
}

void Engine::Impl::start_voice(std::uint32_t index, double start_time) {
    Voice& v = pool[index];
    // no mixer yet (a device opening beside): the delay and the call's time stay for the start after the device is taken
    if (v.clip == nullptr || mixer == nullptr) return;
    const std::uint64_t frames = v.clip->info.frames;
    std::uint64_t start = static_cast<std::uint64_t>(std::max(0.0, start_time) * v.clip->info.rate);
    if (frames > 0) start = v.params.loop ? start % frames : std::min(start, frames);
    const std::uint64_t at = v.at != 0 ? v.at : v.delay > 0 ? frame_at(v.delay) : 0;
    const std::int64_t issued = v.issued_ns != 0 ? v.issued_ns : now_ns();
    v.delay = 0;
    v.at = 0;
    v.issued_ns = 0;
    v.effects_unsent = false;
    if (takes_object(v)) give_object(v, index);
    v.slot = start_slot(v.clip, v.bus, v.params.loop, !v.params.ignore_pause, start, at, voice_params(v), issued, v.volume_curve, v.pitch_curve, start != 0 || v.fade_in, false, &v.effects);
    if (v.slot < 0) drop_object(v);
    else v.return_ms = 0;
}

bool Engine::Impl::takes_object(const Voice& v) const {
    if (object_count == 0 || (speaker_choice != 0 && speaker_choice < channels) || !has_listener || v.music || v.clip == nullptr || !v.clip->parts.empty()) return false;
    if (v.params.spatial != SpatialMode::ThreeD || v.params.spatial_blend < 0.5f) return false;
    // an object passes no bus: one that filters or has effects keeps its voices
    for (std::int32_t i = static_cast<std::int32_t>(v.bus), n = 0; i >= 0 && static_cast<std::size_t>(i) < buses.size() && n < static_cast<int>(kMaxBuses); i = buses[static_cast<std::size_t>(i)].parent, ++n) {
        const BusRec& b = buses[static_cast<std::size_t>(i)];
        if (!b.desc.effects.empty() || b.desc.lowpass_hz > 0 || b.desc.highpass_hz > 0 || b.snapshot_lp > 0 || b.snapshot_hp > 0 || b.zone_lp > 0 || b.zone_hp > 0) return false;
    }
    return true;
}

void Engine::Impl::give_object(Voice& v, std::uint32_t index) {
    for (std::uint32_t id = 0; id < object_places; ++id) {
        ObjectRec& r = object_recs[id];
        if (r.voice != 0 || time < r.free_at) continue;
        r = ObjectRec{index + 1, v.generation, 0};
        v.object = static_cast<int>(id);
        return;
    }
}

void Engine::Impl::drop_object(Voice& v) noexcept {
    if (v.object < 0) return;
    object_recs[static_cast<std::size_t>(v.object)] = ObjectRec{0, 0, time + kObjectRelease};
    v.object = -1;
}

void Engine::Impl::tick_objects() {
    if (object_count == 0) return;
    object_places = std::min(mixer->objects()->places(), object_count);
    for (std::uint32_t i = 0; i < pool.size(); ++i) {
        Voice& v = pool[i];
        if (!v.active || v.slot < 0) continue;
        const bool takes = takes_object(v) && (v.object < 0 || static_cast<std::uint32_t>(v.object) < object_places);
        if (v.object >= 0 && !takes) drop_object(v);
        else if (v.object < 0 && takes) give_object(v, i);
    }
}

bool Engine::Impl::release_hold(std::uint32_t index) {
    Voice& v = pool[index];
    if (!v.active || !v.held) return v.active;
    v.held = false;
    if (v.at == 0 && v.delay > 0) v.delay = std::max(0.0, v.delay - (time - v.held_time));
    // the refusal of a far one-shot, where the position is known
    const bool spatial = v.params.spatial == SpatialMode::ThreeD && (v.group != 0 || v.params.spatial_blend > 0.999f);
    if (!v.params.loop && spatial && has_listener && distance(listener.position, v.position) > v.params.max_distance * kVirtualizeMargin && !in_away_room(v.position)) {
        v.active = false;
        return false;
    }
    update_voice(v, index, 0, true);
    v.clarity = v.clarity_target;
    update_voice(v, index, 0, false);
    if ((v.parked & kParkedPending) == 0) {
        const bool silent = !(v.audibility * chain_heard(v.bus) > 0);  // gain 0 where it is placed, whatever the call's place said
        v.parked = static_cast<std::uint8_t>((v.parked & ~kParkedSilent) | (silent ? kParkedSilent : 0));
    }
    return v.active;
}

void Engine::Impl::hold_voice(Voice& v, const PlayOptions& options) {
    // the call's mixer frame and time: a held PlayDelayed stays sample-exact against its call
    v.held = true;
    // without a mixer the delay stays in seconds and counts from the call (release_hold)
    v.at = options.delay > 0 && mixer != nullptr ? frame_at(options.delay) : 0;
    v.held_time = time;
    v.issued_ns = now_ns();
}

void Engine::Impl::keep_clock(Voice& v) noexcept {
    if (v.slot < 0) return;
    v.clock = slot_seconds(v.slot);
    const auto i = static_cast<std::size_t>(v.slot);
    if (mixer == nullptr) return;
    if (mixer->fb[i].clock_generation.load(std::memory_order_acquire) != slots[i].generation) {
        // not begun: the rest of its delay stays
        v.delay = slots[i].at > clock() ? static_cast<double>(slots[i].at - clock()) / rate : 0.0;
        return;
    }
    if (!v.params.loop || v.clip == nullptr || v.clip->info.frames == 0 || v.clip->info.rate == 0) return;
    // both from one reading, so a wrap between two readings adds no pass
    const std::uint64_t frame = mixer->fb[i].absolute_frame.load(std::memory_order_acquire);
    v.clock = static_cast<double>(frame % v.clip->info.frames) / v.clip->info.rate;
    v.passed += static_cast<double>(frame / v.clip->info.frames) * v.clip->info.seconds();
}

void Engine::Impl::release_voice(Voice& v, bool window_stop) {
    stop_slot(v.slot, window_stop);
    v.slot = -1;
    drop_object(v);
}

bool Engine::Impl::full(const SoundGroupDesc* group) const noexcept {
    int active = 0, in_group = 0;
    const GroupId gid = group != nullptr ? static_cast<GroupId>(group - groups.data()) + 1 : 0;
    for (const Voice& v : pool) {
        active += v.active ? 1 : 0;
        in_group += v.active && gid != 0 && v.group == gid ? 1 : 0;
    }
    return active >= max_voices || (group != nullptr && in_group >= group->voice_limit);
}

bool Engine::Impl::reserve(const SoundGroupDesc* group, int priority, std::uint32_t& index) {
    if (group != nullptr) {
        const GroupId gid = static_cast<GroupId>(group - groups.data()) + 1;
        int count = 0;
        for (const Voice& v : pool) count += v.active && v.group == gid ? 1 : 0;
        if (count >= group->voice_limit) {
            // the group limit first: an idle pooled voice never lets a group exceed it
            int victim = -1;
            for (std::size_t i = 0; i < pool.size(); ++i) {
                const Voice& v = pool[i];
                if (!v.active || v.group != gid) continue;
                if (group->stealing == VoiceStealing::None) return false;
                if (victim < 0) { victim = static_cast<int>(i); continue; }
                const Voice& w = pool[static_cast<std::size_t>(victim)];
                if (group->stealing == VoiceStealing::Oldest ? v.started_at < w.started_at : v.current_gain < w.current_gain) victim = static_cast<int>(i);
            }
            if (victim < 0) return false;
            release_voice(pool[static_cast<std::size_t>(victim)]);
            pool[static_cast<std::size_t>(victim)].finish();
            index = static_cast<std::uint32_t>(victim);
            return true;
        }
    }
    int active = 0, idle = -1;
    for (std::size_t i = 0; i < pool.size(); ++i) {
        if (pool[i].active) ++active;
        else if (idle < 0 && pool[i].slot < 0) idle = static_cast<int>(i);
    }
    if (active >= max_voices) {
        // the global cap: steal the worst voice (higher priority value, then the oldest) when the new play is at least as important
        int worst = -1;
        for (std::size_t i = 0; i < pool.size(); ++i) {
            const Voice& v = pool[i];
            if (!v.active || v.music) continue;
            if (worst < 0) { worst = static_cast<int>(i); continue; }
            const Voice& w = pool[static_cast<std::size_t>(worst)];
            if (v.params.priority > w.params.priority || (v.params.priority == w.params.priority && v.started_at < w.started_at)) worst = static_cast<int>(i);
        }
        if (worst < 0 || pool[static_cast<std::size_t>(worst)].params.priority < priority) return false;
        release_voice(pool[static_cast<std::size_t>(worst)]);
        pool[static_cast<std::size_t>(worst)].finish();
        index = static_cast<std::uint32_t>(worst);
        return true;
    }
    if (idle >= 0) { index = static_cast<std::uint32_t>(idle); return true; }
    if (pool.size() >= kMaxPool) return false;
    pool.emplace_back();
    index = static_cast<std::uint32_t>(pool.size() - 1);
    return true;
}

void Engine::Impl::drop_shot(const Clip& clip) {
    const std::string name = pending_clip_name(clip);
    if (dropped_shots.insert(name).second)
        core::emit(core::Severity::Warning, "audio", "a one-shot of clip " + name + " was left out: the clip did not finish loading within the one-shot limit");
}

bool Engine::Impl::settle_clip(Voice& v, double dt, bool& just_settled) {
    just_settled = false;
    const bool was_pending = (v.parked & kParkedPending) != 0;
    if (v.clip == nullptr || v.clip->pending == nullptr) {
        v.parked = static_cast<std::uint8_t>(v.parked & ~kParkedPending);
        return true;
    }
    if (ClipRef made = settled_clip(v.clip); made != nullptr) {
        v.clip = std::move(made);
        v.parked = static_cast<std::uint8_t>(v.parked & ~kParkedPending);
        just_settled = was_pending;
        if (v.at != 0 && v.at < clock()) v.at = 0;
        return true;
    }
    if (clip_state(*v.clip) == ClipState::Failed) {
        v.finish();
        v.parked = 0;
        return false;
    }
    // a one-shot drops once its lateness limit expires while the clip still loads; a loop waits and starts on arrival
    if (!v.params.loop && !v.music) {
        // a frame's seconds may lie before the call, all of them or the game's step of the frame that asked
        const double step = (paused || holds != 0) && !v.params.ignore_pause ? 0.0 : std::min(dt, static_cast<double>(now_ns() - v.asked_ns) / 1e9);
        v.delay = std::max(0.0, v.delay - step);
        v.pending_budget -= step;
        if (v.pending_budget <= 0.0) {
            drop_shot(*v.clip);
            v.finish();
            v.parked = 0;
            return false;
        }
    }
    v.parked = static_cast<std::uint8_t>(v.parked | kParkedPending);
    return false;
}

void Engine::Impl::run_clock(Voice& v, double seconds, double output_rate) noexcept {
    if (v.delay > 0) {
        const double waited = std::min(v.delay, seconds);
        v.delay -= waited;
        seconds -= waited;
    }
    // the mixer's rate: source frames per output frame clamped to 1/64 to 64 for the pitch, then again for the curve's factor
    const double ratio = (v.clip != nullptr ? static_cast<double>(v.clip->info.rate) : output_rate) / std::max(1.0, output_rate);
    const double step = std::clamp(std::clamp(ratio * static_cast<double>(v.pitch), 1.0 / 64, 64.0) * static_cast<double>(v.param_pitch), 1.0 / 64, 64.0);
    v.clock += seconds * step / std::max(ratio, 1e-9);
    const double length = v.clip != nullptr ? v.clip->info.seconds() : 0;
    if (!v.params.loop && v.clock >= length) { v.active = false; return; }
    if (v.params.loop && length > 0 && v.clock >= length) {
        const double inside = std::fmod(v.clock, length);
        v.passed += v.clock - inside;
        v.clock = inside;
    }
}

Quiet Engine::Impl::waited(const SlotRec& s) const noexcept { return s.quiet.spell == quiet.spell ? s.quiet : Quiet{}; }

double Engine::Impl::missed(int slot, bool pausable) const noexcept {
    if (slot < 0 || mixer == nullptr || quiet.all < kQuietStepNs) return 0;
    const auto i = static_cast<std::size_t>(slot);
    // one asked for in the quiet waits since its call
    const bool begun = mixer->fb[i].clock_generation.load(std::memory_order_acquire) == slots[i].generation;
    const Quiet before = begun ? Quiet{} : waited(slots[i]);
    return static_cast<double>(std::max<std::int64_t>(0, pausable ? quiet.ran - before.ran : quiet.all - before.all)) / 1e9;
}

void Engine::Impl::update_voice(Voice& v, std::uint32_t index, double dt, bool occlusion_round) {
    bool just_settled = false;
    if (!settle_clip(v, dt, just_settled)) return;
    const bool spatial = v.params.spatial == SpatialMode::ThreeD;
    const float dist = has_listener ? distance(listener.position, v.position) : 0.0f;
    // loops out of range park and come back with their phase
    if (v.params.loop && spatial) {
        const float threshold = v.params.max_distance * kVirtualizeMargin;
        if (v.room_audibility > 0) {
            // heard through its room's reverb: never parked for its distance
            v.parked = static_cast<std::uint8_t>(v.parked & ~kParkedDistance);
        } else if ((v.parked & kParkedDistance) == 0 && dist > threshold) {
            keep_clock(v);
            release_voice(v);
            v.parked = static_cast<std::uint8_t>(v.parked | kParkedDistance);
        } else if ((v.parked & kParkedDistance) != 0 && dist <= threshold) {
            v.parked = static_cast<std::uint8_t>(v.parked & ~kParkedDistance);
        }
    }
    v.param_gain = curve_value(v.volume_curve);
    v.param_pitch = curve_value(v.pitch_curve);
    if ((v.parked != 0 || v.slot < 0) && !v.held && !std::exchange(v.lifted, false) && !just_settled) {
        // it stands under a pause or a host's hold as the mixer holds a pausable voice
        run_clock(v, (paused || holds != 0) && !v.params.ignore_pause ? 0.0 : dt, rate);
        if (!v.active) return;
    }
    // rooms: membership at its start and on a new room set, again in an occlusion round after it or a portal moved; a moved path waits for the budget
    const bool rooms = spatial && has_listener && !env.room_zones.empty();
    if (rooms) {
        const float threshold = std::max(0.0f, desc.move_threshold);
        if (!v.path_valid || v.member_serial != room_serial) voice_path(v);
        else if (occlusion_round && (v.member_openings != openings_hash || distance(v.position, v.member_at) > threshold)) voice_membership(v);
        if (distance(v.position, v.path_at) > threshold) v.path_serial = 0;
    } else if (v.path_valid) {
        v.path = PathResult{};
        v.path_valid = false;
    }
    const bool other_room = rooms && v.path.room != env.listener_room && !v.path.same_room;
    const bool unheard = (v.parked & (kParkedDistance | kParkedSilent)) != 0;
    if (other_room) {
        // its path decides: diffraction through clarity, no ray
        v.clarity_target = v.params.occludable && !v.path.through_walls ? 1 - v.path.clarity_loss : 1.0f;
    } else if (occlusion_round && has_listener && !unheard && v.params.occludable && spatial) {
        float hit = 0;
        const Vec3 d = sub(v.position, listener.position);
        const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        v.clarity_target = len > 1e-4f && cast(listener.position, {d.x / len, d.y / len, d.z / len}, len, 0xFFFFFFFFu, hit) ? 0.0f : 1.0f;
    }
    if (!unheard) v.clarity = move_towards(v.clarity, v.clarity_target, static_cast<float>(dt) * std::max(0.01f, desc.occlusion_smooth));
    v.duck = chain_duck(v.bus);
    const float occlusion = v.params.occludable && spatial ? lerp(v.params.occluded_volume, 1, v.clarity) : 1.0f;
    v.current_gain = v.variation_volume * v.volume_scale * chain_authored(v.bus) * chain_user(v.bus) * v.duck * occlusion * v.param_gain;
    v.lowpass = v.params.occludable && spatial && v.clarity < 0.999f ? lerp(v.params.occluded_lowpass_hz, 22000, v.clarity) : 0.0f;
    if (v.own_lowpass > 0) v.lowpass = v.lowpass > 0 ? std::min(v.lowpass, v.own_lowpass) : v.own_lowpass;
    v.distance_gain = spatial ? distance_gain(v.params.rolloff, other_room ? v.path.length : dist, v.params.min_distance, v.params.max_distance, v.params.curve) : 1.0f;
    if (other_room) {
        // the portals' gains and low-pass as they are now, or the walls'
        float gain = 1, lowpass = 0;
        if (v.path.through_walls) {
            const std::uint32_t wall = v.path.room != 0 ? v.path.room : env.listener_room;
            const RoomInfo* r = wall != 0 && wall - 1 < env.rooms.size() ? &env.rooms[wall - 1] : nullptr;
            gain = r != nullptr && r->wall_transmission_db > -80 ? std::pow(10.0f, r->wall_transmission_db / 20.0f) : 0.0f;
            lowpass = r != nullptr && r->wall_lowpass_hz > 0 ? r->wall_lowpass_hz : v.params.occluded_lowpass_hz;
        } else {
            for (std::uint32_t k = 0; k < v.path.portals && k < kMaxPortalDepth; ++k) {
                const auto it = std::lower_bound(env.portals.begin(), env.portals.end(), v.path.portal_entity[k], [](const PortalInfo& p, std::uint64_t e) { return p.entity < e; });
                if (it == env.portals.end() || it->entity != v.path.portal_entity[k]) { v.path_serial = 0; continue; }
                gain *= it->gain;
                if (it->lowpass_hz > 0) lowpass = lowpass > 0 ? std::min(lowpass, it->lowpass_hz) : it->lowpass_hz;
            }
        }
        v.distance_gain *= gain;
        if (lowpass > 0) v.lowpass = v.lowpass > 0 ? std::min(v.lowpass, lowpass) : lowpass;
    }
    const float doppler = spatial && has_listener ? doppler_factor(listener, v.position, v.velocity, v.params.doppler) : 1.0f;
    v.pitch = v.rolled_pitch * v.pitch_scale * doppler;
    const float blend = spatial ? std::clamp(v.params.spatial_blend, 0.0f, 1.0f) : 0.0f;
    v.audibility = v.current_gain * (1 - blend + blend * v.distance_gain);
    // heard through a room's reverb: an own-room send into a slot whose return reaches the listener
    v.room_audibility = 0;
    if (rooms) {
        const float own = std::max(0.0f, v.params.reverb_send) * v.variation_volume * v.volume_scale * chain_authored(v.bus) * chain_user(v.bus) * v.param_gain;
        const std::uint32_t nodes[2] = {v.path.room, v.path.second_room};
        const float weights[2] = {v.path.weight, 1 - v.path.weight};
        for (int k = 0; k < 2; ++k) {
            if (nodes[k] == 0 || nodes[k] - 1 >= env.rooms.size() || !(weights[k] > 0)) continue;
            const RoomInfo& r = env.rooms[nodes[k] - 1];
            if (r.slot >= 0) v.room_audibility = std::max(v.room_audibility, own * weights[k] * std::max(r.listener_share, r.return_gain));
        }
        v.audibility = std::max(v.audibility, v.room_audibility);
    }
    (void)index;
}

void Engine::Impl::tick_silence(Voice& v, double dt) {
    const bool silent = !(v.audibility * buses[v.bus < buses.size() ? v.bus : 0].heard > 0);  // a NaN, which the mixer plays as 0, too
    if (!silent) {
        v.silent_for = -1;
        v.parked = static_cast<std::uint8_t>(v.parked & ~kParkedSilent);
        return;
    }
    if ((v.parked & kParkedSilent) != 0) return;
    if (v.slot < 0) {
        v.parked = static_cast<std::uint8_t>(v.parked | kParkedSilent);  // nothing runs that the hold would keep
        return;
    }
    // a volume curve's director value is its target, seconds ahead of the mixer: the mixer's own value at its last block decides
    if (v.volume_curve.bound() && mixer != nullptr &&
        std::max(0.0f, v.volume_curve.evaluate(mixer->param_fb[static_cast<std::size_t>(v.volume_curve.param)].load(std::memory_order_relaxed))) > 0) {
        v.silent_for = -1;
        return;
    }
    // the hold counts from the frame the voice fell silent in, not that frame's own seconds
    v.silent_for = v.silent_for < 0 ? 0.0f : v.silent_for + static_cast<float>(dt);
    if (static_cast<double>(v.silent_for) < kSilentHold) return;
    keep_clock(v);
    release_voice(v);
    v.parked = static_cast<std::uint8_t>(v.parked | kParkedSilent);
}

void Engine::Impl::tick_environment(double dt) {
    // bounce-ray probing: a slice of the fan per frame, an estimate per completed fan
    if (probe.enabled && has_listener) {
        if (fan.size() != static_cast<std::size_t>(std::max(1, probe.ray_count))) {
            fan = direction_fan(probe.ray_count);
            rays.assign(fan.size(), ProbeRay{});
            probe_cursor = 0;
            has_estimate = false;
        }
        for (int i = 0; i < std::max(1, probe.rays_per_frame); ++i) {
            const Vec3 dir = fan[probe_cursor];
            float hit = 0;
            const bool h = cast(listener.position, dir, probe.distance, probe.layers, hit);
            rays[probe_cursor] = ProbeRay{dir, h, h ? hit : probe.distance};
            if (++probe_cursor >= rays.size()) {
                probe_cursor = 0;
                estimate = EnvironmentEstimate::from_rays(rays, probe.distance);
                has_estimate = true;
                ++estimates;
            }
        }
        if (has_estimate) {
            const float speed = std::min(1.0f, static_cast<float>(dt) / std::max(0.05f, probe.smoothing));
            smoothed_decay = lerp(smoothed_decay, estimate.decay_seconds(probe.distance), speed);
            smoothed_level = lerp(smoothed_level, estimate.level_mb(), speed);
        }
    }
    // the probe's reverb sits under every zone with the fold's base share (tick_slots)
    env.probe = false;
    if (probe.enabled && has_estimate && smoothed_level > -9500) {
        env.probe_params = dsp::ReverbParams{};
        env.probe_params.decay = smoothed_decay;
        env.probe_params.wet = std::pow(10.0f, smoothed_level / 2000.0f) * 0.5f;
        env.probe_params.size = std::clamp(estimate.mean_free_path / 10.0f, 0.3f, 2.0f);
        env.probe = env.probe_params.wet > 0.0001f;
    }
}

void Engine::Impl::drain_capture() {
    if (mixer == nullptr) return;
    const std::uint64_t w = mixer->capture_written.load(std::memory_order_acquire);
    std::uint64_t r = mixer->capture_read.load(std::memory_order_relaxed);
    const std::size_t cap = mixer->capture_ring.size();
    while (r < w) {
        const std::size_t at = static_cast<std::size_t>(r % cap);
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(w - r, cap - at));
        if (capture.is_open()) capture.write(mixer->capture_ring.data() + at, n);
        if (tap) tap(std::span<const float>(mixer->capture_ring.data() + at, n));
        r += n;
    }
    mixer->capture_read.store(r, std::memory_order_release);
    // a dropped block comes back as silence of its length, so a recording's sound keeps its time against the video
    static constexpr float kSilence[840] = {};  // whole frames of 1 to 8 channels
    for (std::uint64_t lost = mixer->capture_dropped.exchange(0, std::memory_order_relaxed); lost > 0;) {
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(lost, std::size(kSilence)));
        if (capture.is_open()) capture.write(kSilence, n);
        if (tap) tap(std::span<const float>(kSilence, n));
        lost -= n;
    }
}

// ---------- Engine ----------

Engine::Engine() : impl_(std::make_unique<Impl>()) {
    impl_->music = std::make_unique<Music>(*impl_);
    impl_->voice_over = std::make_unique<VoiceOver>(*this);
}
Engine::~Engine() { stop(); }

namespace {
void link_backends() noexcept {
#if defined(__ANDROID__)
    link_aaudio();
    link_opensles();
#elif JAGE_OS_MACOS
    link_coreaudio();
    link_apple_objects();
#elif defined(_WIN32)
    link_wasapi();
#elif defined(__linux__)
    link_linux_devices();
#elif defined(__EMSCRIPTEN__)
    link_webaudio();
#endif
}

bool cancelled(const std::atomic<bool>* cancel) noexcept { return cancel != nullptr && cancel->load(std::memory_order_acquire); }

void start_desc_capture(Engine& e) {
    std::string error;
    if (!e.desc().capture.empty() && !e.start_capture(e.desc().capture, error)) core::emit(core::Severity::Warning, "audio", "capture: " + error);
}

void drop_output(Output& out) noexcept {
    if (out.device != nullptr) out.device->stop();
    if (out.target != nullptr) out.target->mixer.store(nullptr, std::memory_order_release);
    out.device.reset();
    out.mixer.reset();
    out.objects.reset();
    out.target.reset();
}

// The device of `desc` started with a fresh mixer behind its own callback target; a native device that runs no I/O gives way to the null device.
bool open_output(EngineDesc desc, Output& out, std::string& error, const std::atomic<bool>* cancel, bool again = false, bool look = false) {
    // a test's stand-in for a slow system device: the open waits this long first
    std::string stall;
    if (platform::get_fault_switch("JAGE_AUDIO_OPEN_STALL_MS", stall)) {
        const std::int64_t until = platform::monotonic_ns() + std::strtoll(stall.c_str(), nullptr, 10) * 1'000'000;
        while (platform::monotonic_ns() < until && !cancelled(cancel)) platform::sleep_ns(1'000'000);
    }
    for (;;) {
        DeviceDesc d;
        d.backend = desc.device;
        d.rate = desc.rate;
        d.channels = desc.channels;
        d.period_frames = desc.period_frames;
        d.objects = desc.object_audio && desc.object_renderer.empty();
        d.again = again;
        d.look = look;
        out.target = std::make_unique<CallbackTarget>();
        out.device = open_device(d, &device_callback, out.target.get(), error);
        if (out.device == nullptr) { out.target.reset(); return false; }
        if (cancelled(cancel)) { drop_output(out); error = "the open was cancelled"; return false; }
        const DeviceInfo info = out.device->info();
        const std::uint32_t mixed = desc.channels != 0 ? std::min(desc.channels, kMaxOutputChannels) : mixer_channels(info.speakers, info.channels);
        out.mixer = std::make_unique<Mixer>(info.rate, mixed, std::clamp<std::uint32_t>(desc.reverb_slots, 1, kMaxReverbSlots));
        out.target->speakers = info.speakers;
        out.target->limiter.release = std::exp(-1.0f / (0.04f * static_cast<float>(info.rate)));  // the mixer's
        const bool straight = mixed == info.channels && fold(layout_mask(mixed), device_mask(info.speakers, info.channels)).straight;
        out.target->block.assign(std::size_t{straight ? kMaxBlock : kFoldFrames} * mixed, 0.0f);
        if (desc.object_audio) {
            ObjectRenderer* renderer = out.device->objects();
            // nobody hears a null or an offline output: a render is the same on every machine unless it names a renderer
            const bool heard = info.backend != "null" && info.backend != "offline";
            if (renderer == nullptr) {
                std::string why = "the " + info.backend + " output takes a renderer by its name only";
                if (heard || !desc.object_renderer.empty()) out.objects = open_object_renderer(desc.object_renderer, ObjectRendererDesc{info.rate, mixed, desc.binaural}, why);
                renderer = out.objects.get();
                if (renderer == nullptr && !again) core::emit(core::Severity::Info, "audio", "object audio: " + why + (mixed == 2 ? "; 3D sounds run the head model" : "; 3D sounds are panned"));
            }
            out.mixer->set_objects(renderer);
        }
        out.target->mixer.store(out.mixer.get(), std::memory_order_release);
        if (!out.device->start(error)) { drop_output(out); return false; }
        out.stands_in = out.stands_in || (desc.device.empty() && info.backend == "null");
        if (out.device->pulled() || out.device->suspended()) return true;
        // a device that opened but runs no I/O (a closed laptop lid, a session without audio) would never start a voice
        const std::int64_t until = platform::monotonic_ns() + kFirstCallbackNs;
        while (out.mixer->callbacks.load(std::memory_order_relaxed) == 0 && !out.device->suspended() && platform::monotonic_ns() < until && !cancelled(cancel)) platform::sleep_ns(1'000'000);
        if (cancelled(cancel)) { drop_output(out); error = "the open was cancelled"; return false; }
        if (out.mixer->callbacks.load(std::memory_order_relaxed) != 0 || out.device->suspended()) return true;
        drop_output(out);
        const std::string silent = " ran no output callback within " + std::to_string(kFirstCallbackNs / 1'000'000'000) + " s";
        if (!desc.device.empty() || info.backend == "null" || look) { error = info.backend + silent; return false; }  // no device name: callers put it into lines of their own
        if (!again) {
            const core::RecentLineName device_name(info.name == info.backend ? std::string_view() : info.name, "<device>");
            core::emit(core::Severity::Warning, "audio", info.backend + " (" + info.name + ")" + silent + ": the null device takes over");
        }
        desc.device = "null";
        out.stands_in = true;
    }
}

void open_beside(BesideOpen& b) {
    drop_output(b.gone_output);
    b.ok = open_output(b.desc, b.out, b.error, &b.cancel, b.again, b.look);
    const DeviceInfo info = b.ok ? b.out.device->info() : DeviceInfo{};
    {
        // a stop that came first gets no call: its caller may be gone
        const std::lock_guard lock(b.mutex);
        if (b.cancel.load(std::memory_order_acquire)) {
            drop_output(b.out);
            b.ok = false;
        } else if (b.opened) {
            b.opened(b.ok ? &info : nullptr, b.error);
        }
    }
    b.done.store(true, std::memory_order_release);
}

// A finished open is dropped. A system open that does not return soon never holds a quit: its thread drops what it opens when the call returns.
void abandon(std::shared_ptr<BesideOpen>& open) {
    if (open == nullptr) return;
    {
        const std::lock_guard lock(open->mutex);
        open->cancel.store(true, std::memory_order_release);
    }
    if (open->done.load(std::memory_order_acquire)) {
        platform::join_thread(open->thread);
        drop_output(open->out);
    } else {
        platform::detach_thread(open->thread);
    }
    open.reset();
}

void open_beside_thread(void* user) {
    auto* held = static_cast<std::shared_ptr<BesideOpen>*>(user);
    const std::shared_ptr<BesideOpen> b = std::move(*held);
    delete held;
    platform::set_current_thread_name("jage-audio-open");
    open_beside(*b);
}
}  // namespace

void Engine::Impl::configure(const EngineDesc& d) {
    desc = d;
    max_voices = d.max_voices;
    real_voices = std::clamp(d.real_voices, 1, static_cast<int>(kMaxSlots));
    binaural = d.binaural;
    clock_base = 0;
    reopen_at = 0;
    reopen_refused = reopen_misfit = false;
    pool.reserve(kMaxPool);
    order.reserve(kMaxPool);
    envelopes.reserve(kMaxBuses * 4);
    active_buses.reserve(kMaxBuses);
}

void Engine::Impl::take_output(Output&& out) {
    callback_target = std::move(out.target);
    device = std::move(out.device);
    objects = std::move(out.objects);
    mixer = std::move(out.mixer);
    music_base -= static_cast<std::int64_t>(ran());
    stands_in = out.stands_in;
    if (stands_in) reopen_at = time + kReopenSeconds;
    end_quiet();
    watched_callbacks = mixer->callbacks.load(std::memory_order_relaxed);
    watched_at = platform::monotonic_ns();
    rate = mixer->rate;
    channels = mixer->channels;
    mixer->speaker_channels.store(speaker_choice, std::memory_order_relaxed);
    const ObjectInfo renders = mixer->objects() != nullptr ? mixer->objects()->info() : ObjectInfo{};
    object_count = object_places = std::min(renders.objects, kMaxObjects);
    object_recs = {};
    own_head = desc.object_audio && channels == 2 && (object_count == 0 || renders.output == "headphones");
    if (streamer == nullptr) streamer = std::make_unique<Streamer>();
    // a generator that waits for its first start runs at the mixer's rate, one that runs keeps its own
    for (Voice& v : pool)
        if (v.active && v.clip != nullptr && v.clip->live != nullptr && v.clip->live->fill != nullptr && v.clip->info.rate != rate) v.clip = generator_clip(v.clip->live, rate);
    topology_dirty = true;
    sent_master = -1;
    for (ReverbSlot& r : reverb_slots) r = ReverbSlot{};  // a new mixer's slots start empty
    // a new mixer: every bus's first gain lands within a block, as after its definition, and its chain is built for it
    for (BusRec& b : buses) { b.sent_gain = -1; b.sent_game = -1; b.fresh = true; b.chain = nullptr; b.chain_dirty = !b.desc.effects.empty(); for (BusRec::FxParam& f : b.fx) f.fresh = true; }
    for (SlotChain& sc : slot_chains) sc = SlotChain{};
    std::erase_if(irs, [&](const IrEntry& x) { return x.rate != rate; });  // their spectra are another rate's
    frame_dt = 0;
    pulled = 0;
    pull_time = 0;
    push_buses();
    for (std::uint32_t i = 0; i < param_recs.size(); ++i) push_param(i, true, 0);
    if (paused || holds != 0) {
        Command c;
        c.type = CommandType::Pause;
        c.pause.paused = true;
        push(c);
    }
    running = true;
    const DeviceInfo current = device->info();
    std::string line = "output " + current.backend + " (" + current.name + "), " + std::to_string(rate) + " Hz, " + std::to_string(current.channels) + " channels, " +
                       std::to_string(current.period_frames) + " frame period, " + std::to_string(static_cast<int>(current.output_latency() * 1000 + 0.5)) + " ms output latency";
    if (current.channels != channels) line += ", mixed in " + std::string(layout_name(channels));
    if (object_count != 0) line += ", " + std::to_string(object_count) + " objects by " + renders.name + " for " + renders.output;
    if (current.frames_per_burst != 0) line += ", burst " + std::to_string(current.frames_per_burst) + " frames, measured latency " +
        std::to_string(current.measured_output_latency < 0 ? -1.0 : current.measured_output_latency * 1000) + " ms";
    const core::RecentLineName device_name(current.name == current.backend ? std::string_view() : current.name, "<device>");
    core::emit(core::Severity::Info, "audio", line);
}

void Engine::Impl::watch_output() {
    const std::int64_t now = platform::monotonic_ns();
    const std::uint64_t callbacks = mixer->callbacks.load(std::memory_order_relaxed);
    if (callbacks != watched_callbacks || device->suspended()) {
        end_quiet();
    } else {
        const std::int64_t step = std::min(now - watched_at, kQuietStepNs);
        quiet.all += step;
        if (!paused && holds == 0) quiet.ran += step;
    }
    watched_callbacks = callbacks;
    watched_at = now;
}

void Engine::Impl::tick_output() {
    const bool recorded = capture.is_open() || static_cast<bool>(tap);  // it keeps the format it began with
    if (!recorded) reopen_misfit = false;
    if (running && !device->pulled()) watch_output();
    const bool gone = quiet.all >= kFirstCallbackNs && !stands_in && desc.device != "null";
    if (reopen != nullptr) {
        if (!reopen->done.load(std::memory_order_acquire)) return;
        platform::join_thread(reopen->thread);
        const std::shared_ptr<BesideOpen> b = std::move(reopen);
        reopen_at = time + kReopenSeconds;
        // the null device is taken for a lost output, and first, so the next open can end that one; it is never taken for one that runs
        const bool taken = b->ok && b->stand_in == b->out.stands_in && b->stand_in == gone;
        reopen_refused = !taken;
        reopen_misfit = taken && recorded && (b->out.mixer->rate != rate || b->out.mixer->channels != channels);
        if (!taken || reopen_misfit) { drop_output(b->out); return; }
        if (!move_output(std::move(b->out), b->stand_in) || !b->stand_in) return;
        const DeviceInfo info = gone_output.device->info();
        const core::RecentLineName device_name(info.name == info.backend ? std::string_view() : info.name, "<device>");
        core::emit(core::Severity::Warning, "audio", "output " + info.backend + " (" + info.name + ") went quiet: the null device keeps the time until an output opens");
        reopen_at = time;
        return;
    }
    if (!running || device->pulled()) return;
    if (gone) {
        if (time >= reopen_at) open_again(true);
        return;
    }
    if (!stands_in && !device->changed()) { reopen_refused = false; return; }
    if ((recorded && (!stands_in || reopen_misfit)) || time < reopen_at) return;
    open_again(false);
}

void Engine::Impl::open_again(bool stand_in) {
    reopen = std::make_shared<BesideOpen>();
    reopen->desc = desc;
    reopen->again = reopen_refused || stands_in;
    reopen->stand_in = stand_in;
    reopen->look = !stand_in;
    if (stand_in) {
        // the format that runs, so a recording goes on in it
        reopen->desc.device = "null";
        reopen->desc.rate = rate;
        reopen->desc.channels = channels;
        reopen->out.stands_in = true;
    }
    reopen->gone_output = std::move(gone_output);
    auto* held = new std::shared_ptr<BesideOpen>(reopen);
    if (platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{1} << 20, &open_beside_thread, held, reopen->thread)) return;
    delete held;
    gone_output = std::move(reopen->gone_output);
    reopen.reset();
    reopen_at = time + kReopenSeconds;
}

bool Engine::Impl::move_output(Output&& out, bool left) {
    if (left && !leave_callback(*callback_target)) { drop_output(out); return false; }
    const bool recorded = capture.is_open() || static_cast<bool>(tap);
    // the time nothing rendered, for all and for the music
    const double gap = quiet.all < kQuietStepNs ? 0.0 : static_cast<double>(quiet.all) / 1e9, music_gap = quiet.all < kQuietStepNs ? 0.0 : static_cast<double>(quiet.ran) / 1e9;
    const std::uint64_t now = clock();
    for (Voice& v : pool) {
        if (v.active && v.held && v.at != 0) {
            // its start was a frame of the old mixer: the rest of its delay from now
            v.delay = std::max(0.0, (v.at > now ? static_cast<double>(v.at - now) / rate : 0.0) - std::min(gap, time - v.held_time));
            v.at = 0;
            v.held_time = time;
        }
        if (v.active) {
            keep_clock(v);
            if (const double waited = missed(v.slot, !v.params.ignore_pause); waited > 0) run_clock(v, waited, rate);
            v.lifted = v.slot >= 0;
        }
        v.slot = -1;
        v.object = -1;
    }
    music->lift(music_gap);
    if (!left && device != nullptr) device->stop();
    drain_trace();
    if (recorded) {
        mixer->capture_dropped.fetch_add(jage::core::saturate_cast<std::uint64_t>(std::round(gap * rate)) * channels, std::memory_order_relaxed);
        drain_capture();
    }
    const double frames = static_cast<double>(clock_base + clock()) / rate + gap;
    music_base += static_cast<std::int64_t>(ran() + jage::core::saturate_cast<std::uint64_t>(std::round(music_gap * rate)));
    // the streamer stays: it feeds the procedural voices
    if (callback_target != nullptr) callback_target->mixer.store(nullptr, std::memory_order_release);
    for (SlotRec& s : slots) {
        if (s.stream != nullptr) streamer->close(s.stream);
        s = SlotRec{};
    }
    gone_output = Output{std::move(callback_target), std::move(device), std::move(objects), std::move(mixer), false};
    if (!left) drop_output(gone_output);
    take_output(std::move(out));
    if (recorded) mixer->capture_on.store(true, std::memory_order_release);
    // the new mixer has run since its open
    clock_base = static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round(frames * rate))) - clock();
    return true;
}

void Engine::Impl::take_beside() {
    if (beside == nullptr || !beside->done.load(std::memory_order_acquire)) return;
    platform::join_thread(beside->thread);
    const std::shared_ptr<BesideOpen> b = std::move(beside);
    opening.store(false, std::memory_order_release);
    if (!b->ok) {
        core::emit(core::Severity::Warning, "audio", "the audio device did not open beside the start: " + b->error + "; the run has no sound");
        output_did_not_open(b->error);  // a game's next audio call opens no device on its own thread
        return;
    }
    take_output(std::move(b->out));
}

void Engine::Impl::cancel_beside() {
    if (beside == nullptr) return;
    abandon(beside);
    opening.store(false, std::memory_order_release);
    // voices played while it opened go as a running engine's do at its stop
    for (Voice& v : pool) { v.finish(); v.slot = -1; }
}

bool Engine::start(const EngineDesc& desc, std::string& error) {
    link_backends();
    const std::lock_guard lock(director_mutex());
    static const bool registered = std::atexit(&stop_at_exit) == 0;
    (void)registered;
    Impl& m = *impl_;
    // a restart does not wait for the default output again that was silent a moment ago: the director looks for one at once
    const bool stood_in = m.running && m.stands_in && desc.device.empty();
    if (m.running || m.beside != nullptr) stop();
    m.configure(desc);
    Output out;
    EngineDesc first = desc;
    if (stood_in) first.device = "null";
    if (!open_output(first, out, error, nullptr)) return false;
    out.stands_in = out.stands_in || stood_in;
    m.take_output(std::move(out));
    if (stood_in) m.reopen_at = m.time;
    start_desc_capture(*this);
    return true;
}

void Engine::start_beside(const EngineDesc& desc, OpenedFn opened) {
    link_backends();
    const std::lock_guard lock(director_mutex());
    static const bool registered = std::atexit(&stop_at_exit) == 0;
    (void)registered;
    Impl& m = *impl_;
    if (m.running || m.beside != nullptr) stop();
    m.configure(desc);
    m.beside = std::make_shared<BesideOpen>();
    m.beside->desc = desc;
    m.beside->opened = std::move(opened);
    m.opening.store(true, std::memory_order_release);
    auto* held = new std::shared_ptr<BesideOpen>(m.beside);
    if (platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{1} << 20, &open_beside_thread, held, m.beside->thread)) return;
    delete held;
    // no thread: the open runs here, as start() does it
    open_beside(*m.beside);
    m.take_beside();
    if (m.running) start_desc_capture(*this);
}

void Engine::take_opened() {
    const std::lock_guard lock(director_mutex());
    Impl& m = *impl_;
    if (m.beside == nullptr) return;
    m.take_beside();
    if (m.running) start_desc_capture(*this);
}

bool Engine::opening() const noexcept { return impl_->opening.load(std::memory_order_acquire); }

void Engine::stop() noexcept {
    const std::lock_guard lock(director_mutex());
    if (this == g_engine) stop_voice_chat();
    Impl& m = *impl_;
    m.cancel_beside();
    abandon(m.reopen);
    if (!m.running) return;
    m.voice_over->stop_all();
    if (m.device != nullptr) m.device->stop();
    m.drain_capture();
    m.capture.close();
    m.tap = nullptr;
    if (m.callback_target != nullptr) m.callback_target->mixer.store(nullptr, std::memory_order_release);
    for (Impl::Voice& v : m.pool) { v.finish(); v.slot = -1; v.object = -1; }
    m.streamer.reset();
    for (Impl::SlotRec& s : m.slots) s = Impl::SlotRec{};
    m.device.reset();
    m.music_base += static_cast<std::int64_t>(m.ran());
    m.mixer.reset();
    m.objects.reset();
    m.object_recs = {};
    m.object_count = m.object_places = 0;
    m.own_head = false;
    // the mixer freed the chains it ran
    for (Impl::BusRec& b : m.buses) { b.chain = nullptr; b.chain_dirty = !b.desc.effects.empty(); }
    m.slot_chains = {};
    m.callback_target.reset();
    drop_output(m.gone_output);
    m.stands_in = false;
    m.end_quiet();
    m.running = false;
}

bool Engine::running() const noexcept { return impl_->running; }
const EngineDesc& Engine::desc() const noexcept JAGE_LIFETIMEBOUND { return impl_->desc; }

void Engine::reset() {
    std::unique_lock lock(director_mutex());
    Impl& m = *impl_;
    m.music->reset();
    m.voice_over->reset();
    stop_all();
    for (Impl::Voice& v : m.pool) { v = Impl::Voice{}; }
    m.pool.clear();
    m.groups.clear();
    m.window = {};
    m.group_keys.clear();
    m.group_plays.clear();
    m.group_ids.clear();
    m.last_start.clear();
    m.dropped_shots.clear();
    // the mixer lets go of every chain; the director frees them as they come back
    for (std::size_t i = 0; i < m.buses.size() && m.mixer != nullptr; ++i) {
        if (m.buses[i].chain == nullptr) continue;
        Command c;
        c.type = CommandType::Chain;
        c.chain = ChainCommand{0, static_cast<std::uint8_t>(i), nullptr, -1};
        m.push(c);
    }
    for (std::size_t s = 0; s < m.slot_chains.size() && m.mixer != nullptr; ++s) {
        if (m.slot_chains[s].live == nullptr) continue;
        Command c;
        c.type = CommandType::Chain;
        c.chain = ChainCommand{1, static_cast<std::uint8_t>(s), nullptr, -1};
        m.push(c);
    }
    for (Impl::SlotChain& sc : m.slot_chains) sc = Impl::SlotChain{};
    m.chain_descs.clear();
    m.chain_serials.clear();
    m.irs.clear();
    m.return_bus = kMasterBus;
    m.convolution = m.desc.convolution;
    m.fx_dirty = true;
    m.buses.resize(1);
    m.buses[0] = Impl::BusRec{};
    m.buses[0].desc.id = "master";
    m.topology_dirty = true;
    m.envelopes.clear();
    m.snapshots.clear();
    m.active_snapshot.clear();
    // the game's parameters go with its groups; the weather's come back at their defaults
    m.param_recs.clear();
    m.define_weather_parameters();
    for (std::uint32_t i = 0; i < kMaxParameters; ++i) m.push_param(i, true, 0);
    m.trace.clear();
    m.user_volumes.clear();
    set_speaker_channels(0);
    ++m.user_serial;
    m.tracks.clear();
    m.track_ids.clear();
    m.occluders.clear();
    m.zone_states.clear();
    m.zone_depth = nullptr;
    m.zone_depth_user = nullptr;
    m.zone_world = 0;
    m.env.listener.clear();
    m.env.issues.clear();
    m.env.probe = false;
    m.zone_warned.clear();
    m.zone_layers.clear();
    for (Impl::Ambience& a : m.ambiences) stop(a.voice);
    m.ambiences.clear();
    // the slots' tails end with the reset: cleared and returned to nothing until a new owner sets them
    for (std::size_t s = 0; s < m.reverb_slots.size(); ++s) {
        m.reverb_slots[s] = Impl::ReverbSlot{};
        if (m.mixer == nullptr) continue;
        Command c;
        c.type = CommandType::Slot;
        c.slot_cmd = SlotCommand{};
        c.slot_cmd.slot = static_cast<std::uint8_t>(s);
        c.slot_cmd.reset = true;
        m.push(c);
    }
    m.listener_send_count = 0;
    m.env.sends = 0;
    m.portal_states.clear();
    m.portal_sides.clear();
    m.env.rooms.clear();
    m.env.room_zones.clear();
    m.env.portals.clear();
    m.env.chains.clear();
    m.env.listener_room = 0;
    m.env.diffraction = {{0, 0}, {1, 1}};
    m.tree_valid = false;
    m.room_demand.clear();
    m.room_demand_next.clear();
    m.room_returns.clear();
    m.env.slots.clear();
    m.refused_before.clear();
    m.probe = ProbeDesc{};
    m.fan.clear();
    m.has_estimate = false;
    m.estimates = 0;
    m.smoothed_decay = 0.2f;
    m.smoothed_level = -10000;
    m.estimate = EnvironmentEstimate{};
    m.has_listener = false;
    m.listener = m.body = Listener{};
    m.head = HeadPose{};
    m.head_tracked = false;
    m.listener_volume = 1.0f;
    m.paused = false;
    m.holds = 0;
    m.max_voices = m.desc.max_voices;
    m.real_voices = std::clamp(m.desc.real_voices, 1, static_cast<int>(kMaxSlots));
    m.roll = nullptr;
    Command c;
    c.type = CommandType::Pause;
    c.pause.paused = false;
    m.push(c);
    m.push_buses();
    const EngineDesc base = m.desc;
    lock.unlock();
    if (this == g_engine) apply_active_audio_limits(base);
}

void Engine::frame(double dt) {
    JAGE_PROFILE_ZONE("audio.director", "audio");
    Impl& m = *impl_;
    if (m.beside != nullptr) take_opened();
    dt = std::max(0.0, dt);
    if (m.running && m.device->pulled()) {
        m.pull_time += dt;
        const std::uint64_t target = static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round(m.pull_time * m.rate)));
        // period by period: a frame may count more than a streamed clip's ring holds
        const std::uint64_t period = target > m.pulled ? std::max(1u, m.device->info().period_frames) : 1u;
        const bool wait_for_streams = !core::on_frame_thread();
        for (; m.pulled < target; m.pulled += std::min(period, target - m.pulled)) {
            if (wait_for_streams) m.streamer->wait_offline();
            m.device->pull(static_cast<std::uint32_t>(std::min(period, target - m.pulled)));
        }
    }
    m.poll_slots();
    m.tick_output();
    m.time += dt;
    m.frame_dt = dt;
    m.tick_ducking(dt);
    m.tick_snapshots(dt);
    m.tick_zones();
    m.tick_layers();
    m.tick_fx();
    m.tick_heard();
    m.music->update(m.paused || m.holds != 0 ? 0.0 : dt);  // its fades and playlist entries stand while its voices do
    m.voice_over->update(dt);
    m.tick_environment(dt);
    m.tick_rooms();
    m.tick_slots();
    m.tick_chains();
    tick_ambience(*this, dt);
    m.tick_paths();
    const bool occlusion_round = m.time >= m.next_occlusion;
    if (occlusion_round) m.next_occlusion = m.time + static_cast<double>(std::max(0.02f, m.desc.occlusion_interval));
    int real_budget = m.real_voices;
    for (std::uint32_t i = 0; i < m.pool.size(); ++i) {
        Impl::Voice& v = m.pool[i];
        if (!v.active || v.music) continue;
        m.update_voice(v, i, dt, occlusion_round);
        if ((v.parked & Impl::kParkedPending) != 0) continue;
        if (v.held && !m.release_hold(i)) continue;  // a hold no read released (a host without one, a detached world)
        if (v.active) m.tick_silence(v, dt);
        // a room's claim on a slot: its voices' own-room sends by its return, parked voices included
        if (v.active && v.path_valid) {
            const std::uint32_t nodes[2] = {v.path.room, v.path.second_room};
            const float weights[2] = {v.path.weight, 1 - v.path.weight};
            const float own = std::max(0.0f, v.params.reverb_send) * v.variation_volume * v.volume_scale * m.chain_authored(v.bus) * m.chain_user(v.bus);
            for (int k = 0; k < 2; ++k) {
                if (nodes[k] == 0 || nodes[k] - 1 >= m.env.rooms.size() || !(weights[k] > 0)) continue;
                const RoomInfo& r = m.env.rooms[nodes[k] - 1];
                const float d = own * weights[k] * std::max(r.listener_share, r.return_gain);
                if (!(d > 0)) continue;
                auto it = std::find_if(m.room_demand_next.begin(), m.room_demand_next.end(), [&](const Impl::RoomDemand& x) { return x.entity == r.entity; });
                if (it == m.room_demand_next.end()) m.room_demand_next.push_back(Impl::RoomDemand{r.entity, d});
                else it->value += d;
            }
        }
    }
    m.room_demand.swap(m.room_demand_next);
    m.room_demand_next.clear();
    if (m.window.settings.enabled) m.tick_window(dt);
    // the real voice budget: the least audible voices beyond it virtualise
    std::vector<std::uint32_t>& order = m.order;
    order.clear();
    for (std::uint32_t i = 0; i < m.pool.size(); ++i)
        if (m.pool[i].active && (m.pool[i].parked & (Impl::kParkedDistance | Impl::kParkedSilent | Impl::kParkedPending | Impl::kParkedWindow)) == 0 && !m.pool[i].music) order.push_back(i);
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        const Impl::Voice& x = m.pool[a];
        const Impl::Voice& y = m.pool[b];
        if (x.params.priority != y.params.priority) return x.params.priority < y.params.priority;
        if (!m.window.top_db) return x.audibility > y.audibility;
        const float left = std::max(0.0f, x.audibility * x.window_gain), right = std::max(0.0f, y.audibility * y.window_gain);
        return left == right ? a < b : left > right;
    });
    m.tick_objects();
    int stream_starts = 0;
    for (std::uint32_t i : order) {
        Impl::Voice& v = m.pool[i];
        const bool keep = real_budget > 0;
        if (keep) --real_budget;
        if (!keep && (v.parked & Impl::kParkedBudget) == 0) {
            m.keep_clock(v);
            m.release_voice(v);
            v.parked = static_cast<std::uint8_t>(v.parked | Impl::kParkedBudget);
        } else if (keep && (v.parked & Impl::kParkedBudget) != 0) {
            v.parked = static_cast<std::uint8_t>(v.parked & ~Impl::kParkedBudget);
        }
        if (v.parked == 0 && v.slot < 0 && v.active) {
            // reopen a few streams per frame, by priority and audibility
            const bool streamed = v.clip != nullptr && v.clip->info.streamed();
            if (streamed && stream_starts >= kStreamResumesPerFrame) continue;
            stream_starts += streamed ? 1 : 0;
            m.start_voice(i, v.clock);
        } else if (v.slot >= 0) {
            if (v.effects_unsent) v.effects_unsent = !m.push_voice_chain(v.slot, v.effects);
            m.slot_params(v.slot, m.voice_params(v));
        }
    }
    m.push_buses();
    m.drain_capture();
    m.drain_trace();
    int voices = 0, real = 0, silent = 0, chained = 0, placed = 0, parts = 0;
    for (const Impl::Voice& v : m.pool) {
        placed += v.active && v.object >= 0 ? 1 : 0;
        voices += v.active && !v.music ? 1 : 0;
        real += v.active && !v.music && v.slot >= 0 ? 1 : 0;
        silent += v.active && !v.music && v.slot < 0 && (v.parked & Impl::kParkedSilent) != 0 ? 1 : 0;
        chained += v.active && v.slot >= 0 && !v.effects.empty() ? 1 : 0;
    }
    core::counter("audio-voices", "audio", voices);
    core::counter("audio-real", "audio", real);
    core::counter("audio-virtual", "audio", voices - real);
    core::counter("audio-silent", "audio", silent);
    core::counter("audio-window-hidden", "audio", m.window.hidden);
    core::counter("audio-chained", "audio", chained);
    for (const Impl::SlotRec& s : m.slots) parts += s.used && s.parts > 1 ? 1 : 0;
    core::counter("audio-objects", "audio", placed);
    core::counter("audio-bed-parts", "audio", parts);
    core::counter("audio-cpu-permille", "audio", m.mixer != nullptr ? m.mixer->load_permille.load(std::memory_order_relaxed) : 0);
    core::counter("audio-stream-underruns", "audio", m.mixer ? static_cast<std::int64_t>(m.mixer->stream_underruns.load(std::memory_order_relaxed)) : 0);
    core::counter("audio-mix-ns", "audio", m.mixer != nullptr ? m.mixer->mix_ns.load(std::memory_order_relaxed) : 0);
}

double Engine::time() const noexcept { return impl_->time; }
std::uint64_t Engine::mixer_frames() const noexcept { return impl_->clock_base + impl_->clock(); }

BusId Engine::define_bus(const BusDesc& desc) {
    Impl& m = *impl_;
    BusId id = find_bus(desc.id);
    if (id == 0xFFFFFFFFu) {
        if (m.buses.size() >= kMaxBuses) { core::emit(core::Severity::Error, "audio", "bus " + desc.id + ": at most 64 buses"); return kMasterBus; }
        m.buses.emplace_back();
        id = static_cast<BusId>(m.buses.size() - 1);
    }
    Impl::BusRec& b = m.buses[id];
    // the same chain's structure takes its values as parameter commands, so no tail is cut; another structure is built again
    const bool same = desc.effects.size() <= kMaxChainEffects && same_structure(b.desc.effects, desc.effects);
    const std::vector<EffectDesc> before = b.desc.effects;
    b.desc = desc;
    if (b.desc.effects.size() > kMaxChainEffects) b.desc.effects.resize(kMaxChainEffects);
    // the snapshots' parameters follow their effect to its new place
    std::erase_if(b.fx, [&](Impl::BusRec::FxParam& f) {
        for (std::size_t i = 0; f.effect < before.size() && i < b.desc.effects.size(); ++i)
            if (b.desc.effects[i].id == before[f.effect].id && b.desc.effects[i].type == before[f.effect].type) { f.effect = static_cast<std::uint32_t>(i); return false; }
        return true;
    });
    if (!same) b.chain_dirty = true;
    else if (m.mixer != nullptr && b.chain != nullptr)
        changed_values(before, desc.effects, [&](std::uint32_t effect, std::uint32_t param, float value) {
            if (std::any_of(b.fx.begin(), b.fx.end(), [&](const Impl::BusRec::FxParam& f) { return f.effect == effect && f.param == param; })) return;  // tick_fx sends those
            Command c;
            c.type = CommandType::EffectParam;
            c.effect = EffectParamCommand{0, static_cast<std::uint8_t>(id), static_cast<std::uint8_t>(effect), param, value};
            m.push(c);
        });
    m.fx_dirty = true;
    if (id == 0) b.desc.id = "master";
    BusId parent = id == 0 ? 0xFFFFFFFFu : find_bus(desc.parent);
    if (id != 0 && (parent == 0xFFFFFFFFu || parent == id)) parent = kMasterBus;
    // a parent loop is cut at the master
    for (std::int32_t p = static_cast<std::int32_t>(parent), n = 0; id != 0 && p > 0 && n < static_cast<int>(kMaxBuses); p = m.buses[static_cast<std::size_t>(p)].parent, ++n)
        if (p == static_cast<std::int32_t>(id)) { parent = kMasterBus; break; }
    b.parent = id == 0 ? -1 : static_cast<std::int32_t>(parent);
    m.topology_dirty = true;
    return id;
}

BusId Engine::find_bus(std::string_view id) const noexcept {
    if (id.empty() || id == "master") return kMasterBus;
    for (std::size_t i = 1; i < impl_->buses.size(); ++i) if (impl_->buses[i].desc.id == id) return static_cast<BusId>(i);
    return 0xFFFFFFFFu;
}

void Engine::set_bus_volume(BusId bus, float volume) { if (bus < impl_->buses.size()) impl_->buses[bus].desc.volume = std::clamp(volume, 0.0f, 1.0f); }
void Engine::set_bus_mute(BusId bus, bool mute) { if (bus < impl_->buses.size()) impl_->buses[bus].mute = mute; }
void Engine::set_bus_solo(BusId bus, bool solo) { if (bus < impl_->buses.size()) impl_->buses[bus].solo = solo; }

std::vector<BusState> Engine::buses() const {
    const Impl& m = *impl_;
    std::vector<BusState> out;
    for (std::size_t i = 0; i < m.buses.size(); ++i) {
        const Impl::BusRec& b = m.buses[i];
        BusState s;
        s.id = b.desc.id;
        s.parent = b.parent >= 0 ? m.buses[static_cast<std::size_t>(b.parent)].desc.id : std::string();
        s.volume = b.desc.volume;
        const auto uv = m.user_volumes.find(b.desc.id);
        s.user_volume = uv != m.user_volumes.end() ? uv->second : 1.0f;
        s.duck_gain = m.chain_duck(static_cast<BusId>(i));
        s.snapshot_db = b.snapshot_db;
        s.zone_db = b.zone_db;
        s.zone_lowpass_hz = b.zone_lp;
        s.zone_highpass_hz = b.zone_hp;
        if (b.chain != nullptr) for (std::uint32_t k = 0; k < b.chain->size(); ++k) s.effects.push_back(b.chain->level(k));
        s.effective = m.chain_authored(static_cast<BusId>(i)) * m.chain_user(static_cast<BusId>(i)) * s.duck_gain * m.chain_snapshot(static_cast<BusId>(i));
        s.mute = b.mute;
        s.bypass_window = b.desc.bypass_window;
        s.solo = b.solo;
        if (m.mixer != nullptr) {
            s.meter.peak = m.mixer->bus_fb[i].peak.load(std::memory_order_relaxed);
            s.meter.rms = m.mixer->bus_fb[i].rms.load(std::memory_order_relaxed);
        }
        for (const Impl::Voice& v : m.pool) s.voices += v.active && v.parked == 0 && v.bus == i ? 1 : 0;
        for (const Impl::SlotRec& sl : m.slots) s.voices += sl.used && sl.part == 0 && !sl.stopping && sl.music && sl.bus == i ? 1 : 0;
        out.push_back(std::move(s));
    }
    return out;
}

void Engine::set_user_volume(std::string_view bus_id, float volume) {
    if (bus_id.empty()) return;
    impl_->user_volumes[std::string(bus_id)] = std::clamp(volume, 0.0f, 1.0f);
    ++impl_->user_serial;
}
float Engine::user_volume(std::string_view bus_id) const noexcept {
    const auto it = impl_->user_volumes.find(std::string(bus_id));
    return it != impl_->user_volumes.end() ? it->second : 1.0f;
}
void Engine::set_speaker_channels(std::uint32_t count) noexcept {
    impl_->speaker_choice = count;
    if (impl_->mixer) impl_->mixer->speaker_channels.store(count, std::memory_order_relaxed);
}

void Engine::reset_user_volumes() { impl_->user_volumes.clear(); ++impl_->user_serial; }
std::uint64_t Engine::user_volume_serial() const noexcept { return impl_->user_serial; }
float Engine::chain_authored(BusId bus) const noexcept { return impl_->chain_authored(bus); }
float Engine::chain_user(BusId bus) const noexcept { return impl_->chain_user(bus); }
float Engine::duck_gain(BusId bus) const noexcept { return impl_->chain_duck(bus); }

void Engine::define_snapshot(const Snapshot& s) {
    (void)impl_->voice_curve(s.weight);  // defines the curve's parameter when nothing has
    impl_->fx_dirty = true;
    for (Snapshot& x : impl_->snapshots) if (x.name == s.name) { x = s; return; }
    impl_->snapshots.push_back(s);
}

bool Engine::transition_weighted(std::span<const std::string> names, std::span<const float> weights, float seconds) {
    Impl& m = *impl_;
    if (names.empty() || names.size() != weights.size()) return false;
    std::vector<const Snapshot*> chosen;
    float total = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (names.size() == 1 && names[i].empty()) break;
        const auto it = std::find_if(m.snapshots.begin(), m.snapshots.end(), [&](const Snapshot& s) { return s.name == names[i]; });
        if (it == m.snapshots.end()) return false;
        // a snapshot with a weight curve is a layer its parameter drives: a transition to it would apply it twice
        if (it->weight.bound()) {
            core::emit(core::Severity::Warning, "audio", "snapshot " + it->name + " has a weight_curve: its parameter " + it->weight.parameter + " drives it, the transition changes nothing");
            return false;
        }
        chosen.push_back(&*it);
        total += std::max(0.0f, weights[i]);
    }
    for (Impl::BusRec& b : m.buses) {
        b.from_db = b.manual_db;
        b.from_lp = b.manual_lp;
        b.from_hp = b.manual_hp;
        float db = 0, lp = 0, hp = 0, lp_weight = 0;
        for (std::size_t i = 0; i < chosen.size(); ++i) {
            const float w = total > 0 ? std::max(0.0f, weights[i]) / total : 1.0f / static_cast<float>(chosen.size());
            for (const SnapshotBus& sb : chosen[i]->buses)
                if (sb.bus == b.desc.id) {
                    db += sb.volume_db * w;
                    if (sb.lowpass_hz > 0) { lp += sb.lowpass_hz * w; lp_weight += w; }
                    hp += sb.highpass_hz * w;
                }
        }
        b.to_db = db;
        b.to_lp = lp_weight > 0 ? lp / lp_weight : 0.0f;
        b.to_hp = hp;
    }
    {
        std::vector<float> ws(weights.begin(), weights.end());
        m.fx_transition(chosen, ws, total);
    }
    m.transition = 0;
    m.transition_length = std::max(0.0f, seconds);
    if (m.transition_length <= 0) {
        m.tick_snapshots(0);
        m.tick_layers();
        m.tick_fx();
        m.snapshot_jump = true;
    }
    m.active_snapshot = names.size() == 1 ? names[0] : names[0] + "+";
    return true;
}

bool Engine::transition_to(std::string_view snapshot, float seconds) {
    const std::string names[1] = {std::string(snapshot)};
    const float weights[1] = {1};
    return transition_weighted(names, weights, seconds);
}

std::string Engine::active_snapshot() const { return impl_->active_snapshot; }
std::vector<std::string> Engine::snapshots() const {
    std::vector<std::string> out;
    for (const Snapshot& s : impl_->snapshots) out.push_back(s.name);
    return out;
}

GroupId Engine::define_group(const SoundGroupDesc& desc) {
    if (desc.loudness_db && !(*desc.loudness_db >= -160 && *desc.loudness_db <= 160)) return 0;
    Impl& m = *impl_;
    // the curves' parameters exist from the definition on, so a game sets them before the first play
    (void)m.voice_curve(desc.volume_curve);
    (void)m.voice_curve(desc.pitch_curve);
    if (const auto it = m.group_ids.find(desc.id); it != m.group_ids.end() && !desc.id.empty()) {
        m.groups[it->second - 1] = desc;
        return it->second;
    }
    m.groups.push_back(desc);
    const GroupId id = static_cast<GroupId>(m.groups.size());
    if (!desc.id.empty()) m.group_ids[desc.id] = id;
    m.group_keys.push_back(desc.id.empty() ? id : core::fnv1a64(desc.id));
    m.group_plays.push_back(0);
    return id;
}
GroupId Engine::find_group(std::string_view id) const noexcept {
    const auto it = impl_->group_ids.find(id);
    return it != impl_->group_ids.end() ? it->second : 0;
}
const SoundGroupDesc* Engine::group(GroupId id) const noexcept JAGE_LIFETIMEBOUND { return id >= 1 && id <= impl_->groups.size() ? &impl_->groups[id - 1] : nullptr; }
std::vector<std::string> Engine::group_ids() const {
    std::vector<std::string> out;
    for (const SoundGroupDesc& g : impl_->groups) out.push_back(g.id);
    return out;
}

namespace {
bool voice_chain(const std::vector<EffectDesc>& effects) {
    return effects.size() <= kMaxChainEffects && std::none_of(effects.begin(), effects.end(), [](const EffectDesc& e) { return e.type == dsp::EffectType::Convolution; });
}
void take_effects(Engine::Impl::Voice& v, const PlayOptions& options) {
    if (options.effects.empty()) return;
    if (voice_chain(options.effects)) v.effects = options.effects;
    else core::emit(core::Severity::Error, "audio", "a sound's own chain holds at most 8 effects and no convolution; it plays without");
}
}  // namespace

VoiceHandle Engine::play(GroupId gid, const PlayOptions& options) {
    Impl& m = *impl_;
    const SoundGroupDesc* g = group(gid);
    if (g == nullptr) return {};
    core::Rng r = core::Rng::stream(kRollSeed, kRollStream, m.group_keys[gid - 1], m.group_plays[gid - 1]++);
    const float variation_roll = m.roll ? m.roll() : r.uniform_f32();
    const float pitch_roll = m.roll ? m.roll() : r.uniform_f32();
    const float volume_roll = m.roll ? m.roll() : r.uniform_f32();
    const Variation* var = g->pick(variation_roll);
    if (var == nullptr || var->clip == nullptr || clip_state(*var->clip) == ClipState::Failed) return {};
    if (g->min_retrigger > 0) {
        const auto it = m.last_start.find(gid);
        if (it != m.last_start.end() && m.time - it->second < static_cast<double>(g->min_retrigger)) return {};
    }
    // a 3D one-shot nobody could hear never takes a voice; a held one is judged at its read unless it would steal one now
    if (!g->params.loop && !options.loop && g->params.spatial == SpatialMode::ThreeD && m.has_listener && distance(m.listener.position, options.position) > g->params.max_distance * kVirtualizeMargin && !m.in_away_room(options.position) &&
        (!options.hold || m.full(g)))
        return {};
    std::uint32_t index = 0;
    if (!m.reserve(g, g->params.priority, index)) return {};
    m.last_start[gid] = m.time;
    Impl::Voice& v = m.pool[index];
    v = Impl::Voice{};
    v.generation = ++m.generation == 0 ? ++m.generation : m.generation;
    v.active = true;
    v.group = gid;
    v.params = g->params;
    v.params.loop = v.params.loop || options.loop;
    v.bus = find_bus(g->params.bus) == 0xFFFFFFFFu ? kMasterBus : find_bus(g->params.bus);
    v.clip = var->clip;
    v.variation_volume = lerp(var->volume_min, var->volume_max, volume_roll);
    v.rolled_pitch = lerp(var->pitch_min, var->pitch_max, pitch_roll);
    v.volume_scale = std::max(0.0f, options.volume_scale);
    v.pitch_scale = std::max(0.01f, options.pitch_scale);
    v.started_at = m.time;
    v.position = options.position;
    v.velocity = options.velocity;
    v.delay = options.delay;
    v.pending_budget = options.delay + kOneShotPendingLimitSeconds;
    v.asked_ns = now_ns();
    v.clock = options.start_time;
    v.fade_in = options.fade_in;
    v.own_lowpass = std::isfinite(options.lowpass_hz) && options.lowpass_hz > 0 ? options.lowpass_hz : 0.0f;
    take_effects(v, options);
    v.volume_curve = m.voice_curve(g->volume_curve);
    v.pitch_curve = m.voice_curve(g->pitch_curve);
    m.update_voice(v, index, 0, true);
    v.clarity = v.clarity_target;
    m.update_voice(v, index, 0, false);
    if (!options.hold && (v.parked & Impl::kParkedPending) == 0 && !(v.audibility * m.chain_heard(v.bus) > 0)) v.parked = static_cast<std::uint8_t>(v.parked | Impl::kParkedSilent);  // gain 0 at the play: no mixer voice
    if (options.hold) m.hold_voice(v, options);
    else if (v.parked == 0) {
        if (m.window.settings.enabled && g->loudness_db) m.window_start(v);
        if (v.parked == 0) m.start_voice(index, options.start_time);
    }
    return VoiceHandle{index, v.generation};
}

VoiceHandle Engine::play(const ClipRef& clip, const PlaybackParams& params, const PlayOptions& options) {
    Impl& m = *impl_;
    if (clip == nullptr || clip_state(*clip) == ClipState::Failed) return {};
    if (!params.loop && params.spatial == SpatialMode::ThreeD && params.spatial_blend > 0.999f && m.has_listener && distance(m.listener.position, options.position) > params.max_distance * kVirtualizeMargin && !m.in_away_room(options.position) &&
        (!options.hold || m.full(nullptr)))
        return {};
    std::uint32_t index = 0;
    if (!m.reserve(nullptr, params.priority, index)) return {};
    Impl::Voice& v = m.pool[index];
    v = Impl::Voice{};
    v.generation = ++m.generation == 0 ? ++m.generation : m.generation;
    v.active = true;
    v.params = params;
    v.params.loop = v.params.loop || options.loop;
    v.bus = find_bus(params.bus) == 0xFFFFFFFFu ? kMasterBus : find_bus(params.bus);
    v.clip = clip;
    v.volume_scale = std::max(0.0f, options.volume_scale);
    v.pitch_scale = std::max(0.01f, options.pitch_scale);
    v.started_at = m.time;
    v.position = options.position;
    v.velocity = options.velocity;
    v.delay = options.delay;
    v.pending_budget = options.delay + kOneShotPendingLimitSeconds;
    v.asked_ns = now_ns();
    v.clock = options.start_time;
    v.fade_in = options.fade_in;
    v.own_lowpass = std::isfinite(options.lowpass_hz) && options.lowpass_hz > 0 ? options.lowpass_hz : 0.0f;
    take_effects(v, options);
    m.update_voice(v, index, 0, true);
    v.clarity = v.clarity_target;
    m.update_voice(v, index, 0, false);
    if (!options.hold && (v.parked & Impl::kParkedPending) == 0 && !(v.audibility * m.chain_heard(v.bus) > 0)) v.parked = static_cast<std::uint8_t>(v.parked | Impl::kParkedSilent);  // gain 0 at the play: no mixer voice
    if (options.hold) m.hold_voice(v, options);
    else if (v.parked == 0) m.start_voice(index, options.start_time);
    return VoiceHandle{index, v.generation};
}

namespace {
Engine::Impl::Voice* find(Engine::Impl& m, VoiceHandle h) {
    if (!h.valid() || h.index >= m.pool.size()) return nullptr;
    Engine::Impl::Voice& v = m.pool[h.index];
    return v.generation == h.generation ? &v : nullptr;
}
}  // namespace

void Engine::stop(VoiceHandle h) {
    if (Impl::Voice* v = find(*impl_, h)) {
        impl_->release_voice(*v);
        v->finish();
        v->parked = 0;
    }
}

void Engine::stop_all() {
    for (Impl::Voice& v : impl_->pool) {
        if (v.music) continue;
        impl_->release_voice(v);
        v.finish();
        v.parked = 0;
    }
}

int Engine::stop_group(GroupId group) {
    if (group == 0) return 0;
    int stopped = 0;
    for (Impl::Voice& v : impl_->pool) {
        if (!v.active || v.music || v.group != group) continue;
        impl_->release_voice(v);
        v.finish();
        v.parked = 0;
        ++stopped;
    }
    return stopped;
}

void Engine::set_position(VoiceHandle h, Vec3 position, Vec3 velocity) {
    if (Impl::Voice* v = find(*impl_, h)) { v->position = position; v->velocity = velocity; }
}
void Engine::set_volume_scale(VoiceHandle h, float scale) {
    if (Impl::Voice* v = find(*impl_, h)) {
        v->volume_scale = std::max(0.0f, scale);
        impl_->update_voice(*v, h.index, 0, false);
        if (v->slot >= 0) impl_->slot_params(v->slot, impl_->voice_params(*v));
    }
}
void Engine::set_lowpass(VoiceHandle h, float hz) {
    if (Impl::Voice* v = find(*impl_, h)) {
        v->own_lowpass = std::isfinite(hz) && hz > 0 ? hz : 0.0f;
        impl_->update_voice(*v, h.index, 0, false);
        if (v->slot >= 0) impl_->slot_params(v->slot, impl_->voice_params(*v));
    }
}
void Engine::set_pitch_scale(VoiceHandle h, float scale) {
    if (Impl::Voice* v = find(*impl_, h)) {
        v->pitch_scale = std::max(0.01f, scale);
        impl_->update_voice(*v, h.index, 0, false);
        if (v->slot >= 0) impl_->slot_params(v->slot, impl_->voice_params(*v));
    }
}
void Engine::set_params(VoiceHandle h, const PlaybackParams& params) {
    if (Impl::Voice* v = find(*impl_, h)) {
        const bool loop_changed = v->params.loop != params.loop;
        if (loop_changed) impl_->keep_clock(*v);
        v->params = params;
        v->bus = find_bus(params.bus) == 0xFFFFFFFFu ? kMasterBus : find_bus(params.bus);
        if (loop_changed && v->slot >= 0) impl_->release_voice(*v);
    }
}
bool Engine::set_effects(VoiceHandle h, const std::vector<EffectDesc>& effects) {
    Impl::Voice* v = find(*impl_, h);
    if (v == nullptr || !voice_chain(effects)) return false;
    impl_->voice_effects(*v, effects);
    return true;
}
bool Engine::start_held(VoiceHandle h) {
    Impl::Voice* v = find(*impl_, h);
    if (v == nullptr || !v->active) return false;
    if (!v->held) return true;
    if (!impl_->release_hold(h.index)) return false;
    if (impl_->window.settings.enabled && v->parked == 0) impl_->window_start(*v);
    if (v->parked == 0 && v->slot < 0) impl_->start_voice(h.index, v->clock);
    return true;
}

void Engine::seek(VoiceHandle h, double seconds) {
    if (Impl::Voice* v = find(*impl_, h)) {
        if (v->clip && v->clip->live && v->clip->live->generated) return;
        v->clock = std::max(0.0, seconds);
        v->passed = 0;
        if (v->slot >= 0) {
            impl_->release_voice(*v);
            impl_->start_voice(h.index, v->clock);
        }
    }
}

bool Engine::active(VoiceHandle h) const noexcept {
    const Impl::Voice* v = find(*impl_, h);
    return v != nullptr && v->active;
}

double Engine::audible_seconds(VoiceHandle h) const noexcept {
    const Impl::Voice* v = find(*impl_, h);
    if (v == nullptr) return 0;
    if (v->slot < 0 || !impl_->mixer || !v->clip || !v->clip->info.rate) return v->passed + v->clock;
    const auto i = static_cast<std::size_t>(v->slot);
    const auto& fb = impl_->mixer->fb[i];
    if (fb.clock_generation.load(std::memory_order_acquire) != impl_->slots[i].generation) return v->passed + v->clock;
    const double position = static_cast<double>(fb.absolute_frame.load(std::memory_order_acquire)) / v->clip->info.rate;
    const auto end = fb.end_output_ns.load(std::memory_order_relaxed);
    const double ahead = end > 0 ? std::max(0.0, static_cast<double>(end - now_ns()) * 1e-9) : 0;
    return std::max(0.0, v->passed + position - ahead * static_cast<double>(v->pitch));
}

std::int64_t Engine::audible_until_ns(VoiceHandle h) const noexcept {
    const Impl::Voice* v = find(*impl_, h);
    if (v == nullptr || v->slot < 0 || !impl_->mixer) return 0;
    const auto i = static_cast<std::size_t>(v->slot);
    const auto& fb = impl_->mixer->fb[i];
    return fb.clock_generation.load(std::memory_order_acquire) == impl_->slots[i].generation ? fb.end_output_ns.load(std::memory_order_relaxed) : 0;
}

VoiceState Engine::voice(VoiceHandle h) const noexcept {
    VoiceState s;
    const Impl::Voice* v = find(*impl_, h);
    if (v == nullptr) return s;
    s.active = v->active;
    s.virtualized = v->parked != 0;
    s.looping = v->params.loop;
    s.group = v->group;
    s.started_at = v->started_at;
    s.time = v->slot >= 0 ? impl_->slot_seconds(v->slot) : v->clock;
    s.length = v->clip != nullptr ? v->clip->info.seconds() : 0;
    s.current_gain = v->current_gain * v->window_gain;
    s.duck_gain = v->duck;
    s.occlusion_clarity = v->clarity;
    s.occlusion_target = v->clarity_target;
    s.lowpass_hz = v->lowpass;
    s.volume_scale = v->volume_scale;
    s.pitch_scale = v->pitch_scale;
    s.pitch = v->rolled_pitch * v->pitch_scale;
    s.distance_gain = v->distance_gain;
    s.parameter_gain = v->param_gain;
    s.parameter_pitch = v->param_pitch;
    s.position = v->position;
    s.real = v->slot >= 0;
    const EnvironmentState& env = impl_->env;
    if (v->path_valid && v->path.room != 0 && v->path.room - 1 < env.rooms.size()) s.room = env.rooms[v->path.room - 1].entity;
    const bool other = v->path_valid && !v->path.same_room && v->path.room != env.listener_room;
    s.path_length = other ? v->path.length : (impl_->has_listener ? distance(impl_->listener.position, v->position) : 0.0f);
    s.diffraction = other ? v->path.diffraction : 0.0f;
    s.portals = other ? v->path.portals : 0;
    s.through_walls = other && v->path.through_walls;
    return s;
}

std::size_t Engine::pool_size() const noexcept {
    std::size_t n = 0;
    for (const Impl::Voice& v : impl_->pool) n += v.music ? 0 : 1;
    return n;
}
int Engine::active_voices(GroupId group) const noexcept {
    if (group == 0) return 0;
    int n = 0;
    for (const Impl::Voice& v : impl_->pool) n += v.active && v.group == group ? 1 : 0;
    return n;
}
void Engine::set_roll_source(std::function<float()> roll) {
    impl_->roll = std::move(roll);
}
void Engine::set_max_voices(int n) { impl_->max_voices = std::max(1, n); }
void Engine::set_real_voices(int n) { impl_->real_voices = std::clamp(n, 1, static_cast<int>(kMaxSlots)); }

void Engine::set_listener(const Listener& l, bool present) {
    impl_->body = l;
    impl_->has_listener = present;
    impl_->hear();
}
const Listener& Engine::listener() const noexcept JAGE_LIFETIMEBOUND { return impl_->body; }
void Engine::Impl::hear() { listener = head_tracked && !head.in_listener ? with_head(body, head) : body; }
void Engine::set_head_pose(const HeadPose& pose) {
    Impl& m = *impl_;
    m.head = pose;
    m.head.rotation = normalized(pose.rotation);
    if (!std::isfinite(pose.position.x) || !std::isfinite(pose.position.y) || !std::isfinite(pose.position.z)) m.head.position = Vec3{};
    m.head_tracked = true;
    m.hear();
}
void Engine::clear_head_pose() {
    impl_->head = HeadPose{};
    impl_->head_tracked = false;
    impl_->hear();
}
bool Engine::head_tracked() const noexcept { return impl_->head_tracked; }
const HeadPose& Engine::head_pose() const noexcept JAGE_LIFETIMEBOUND { return impl_->head; }
void Engine::set_listener_volume(float volume) {
    impl_->listener_volume = std::isnan(volume) ? 1.0f : std::clamp(volume, 0.0f, 1.0f);
    if (impl_->running) impl_->push_master();  // before the starts of this frame
}
float Engine::listener_volume() const noexcept { return impl_->listener_volume; }
void Engine::set_paused(bool paused) {
    impl_->paused = paused;
    Command c;
    c.type = CommandType::Pause;
    c.pause.paused = paused || impl_->holds != 0;
    impl_->push(c);
}
bool Engine::paused() const noexcept { return impl_->paused; }
void Engine::hold(HoldReason reason, bool held) {
    const std::uint8_t bit = static_cast<std::uint8_t>(reason);
    const std::uint8_t holds = held ? static_cast<std::uint8_t>(impl_->holds | bit) : static_cast<std::uint8_t>(impl_->holds & ~bit);
    if (holds == impl_->holds) return;
    const bool before = impl_->holds != 0;
    impl_->holds = holds;
    if ((holds != 0) == before) return;
    Command c;
    c.type = CommandType::Pause;
    c.pause.paused = impl_->paused || holds != 0;
    impl_->push(c);
}
bool Engine::held(HoldReason reason) const noexcept { return (impl_->holds & static_cast<std::uint8_t>(reason)) != 0; }
bool Engine::silenced() const noexcept { return impl_->paused || impl_->holds != 0; }
void Engine::set_binaural(bool on) { impl_->binaural = on; }

bool Engine::Impl::cast(Vec3 o, Vec3 d, float max_distance, std::uint32_t mask, float& hit) const {
    bool any = false;
    float best = max_distance;
    for (const OccluderBox& b : occluders) {
        if ((b.layers & mask) == 0) continue;
        float t = 0;
        if (ray_box(b, o, d, best, t) && t <= best) { best = t; any = true; }
    }
    float extra = 0;
    const bool met = ray_fn != nullptr ? ray_fn(ray_user, o, d, best, mask, extra) : world_ray(o, d, best, mask, extra);
    if (met && extra <= best) { best = extra; any = true; }
    if (any) hit = best;
    return any;
}

void set_ray_query(RayQueryFn fn, void* user) noexcept {
    Engine::Impl& m = engine().impl();
    m.ray_fn = fn;
    m.ray_user = fn != nullptr ? user : nullptr;
}

void Engine::set_occluders(std::span<const OccluderBox> boxes) { impl_->occluders.assign(boxes.begin(), boxes.end()); }
bool Engine::ray(Vec3 origin, Vec3 direction, float max_distance, std::uint32_t mask, float& d) const { return impl_->cast(origin, direction, max_distance, mask, d); }
void Engine::set_probe(const ProbeDesc& probe) {
    const bool changed = probe.ray_count != impl_->probe.ray_count;
    impl_->probe = probe;
    if (changed) impl_->fan.clear();
}
const EnvironmentEstimate& Engine::estimate() const noexcept JAGE_LIFETIMEBOUND { return impl_->estimate; }
std::uint64_t Engine::estimates() const noexcept { return impl_->estimates; }

Music& Engine::music() noexcept JAGE_LIFETIMEBOUND { return *impl_->music; }
VoiceOver& Engine::voice_over() noexcept JAGE_LIFETIMEBOUND { return *impl_->voice_over; }
TrackId Engine::define_track(const MusicTrackDesc& given) {
    Impl& m = *impl_;
    MusicTrackDesc desc = given;
    if (std::string error; !check_music_time(desc, error)) {
        core::emit(core::Severity::Error, "audio", error + "; it plays without bars and markers");
        desc.tempo.clear();
        desc.markers.clear();
        desc.offset = 0;
    }
    for (const Stem& s : desc.stems) (void)m.voice_curve(s.volume_curve);  // defines the curve's parameter when nothing has
    if (const auto it = m.track_ids.find(desc.id); it != m.track_ids.end() && !desc.id.empty()) {
        m.tracks[it->second - 1] = desc;
        return it->second;
    }
    m.tracks.push_back(desc);
    const TrackId id = static_cast<TrackId>(m.tracks.size());
    if (!desc.id.empty()) m.track_ids[desc.id] = id;
    return id;
}
TrackId Engine::find_track(std::string_view id) const noexcept {
    const auto it = impl_->track_ids.find(std::string(id));
    return it != impl_->track_ids.end() ? it->second : 0;
}
const MusicTrackDesc* Engine::track(TrackId id) const noexcept JAGE_LIFETIMEBOUND { return id >= 1 && id <= impl_->tracks.size() ? &impl_->tracks[id - 1] : nullptr; }

bool Engine::start_capture(std::string_view path, std::string& error) {
    Impl& m = *impl_;
    if (m.mixer == nullptr) { error = "the audio engine is not running"; return false; }
    m.drain_capture();
    if (!m.capture.open(std::string(path), m.rate, m.channels, error)) return false;
    if (!m.tap) m.mixer->capture_read.store(m.mixer->capture_written.load(std::memory_order_acquire), std::memory_order_release);
    m.mixer->capture_on.store(true, std::memory_order_release);
    return true;
}
void Engine::stop_capture() {
    Impl& m = *impl_;
    if (m.mixer != nullptr) {
        m.drain_capture();
        if (!m.tap) m.mixer->capture_on.store(false, std::memory_order_release);
    }
    m.capture.close();
}
bool Engine::start_tap(TapSink sink, std::uint32_t& rate, std::uint32_t& channels, std::string& error) {
    Impl& m = *impl_;
    if (m.mixer == nullptr) { error = "the audio engine is not running"; return false; }
    if (m.tap) { error = "the master output already has a tap"; return false; }
    if (!sink) { error = "the tap has no sink"; return false; }
    m.drain_capture();
    if (!m.capture.is_open()) m.mixer->capture_read.store(m.mixer->capture_written.load(std::memory_order_acquire), std::memory_order_release);
    m.tap = std::move(sink);
    rate = m.rate;
    channels = m.channels;
    m.mixer->capture_on.store(true, std::memory_order_release);
    return true;
}
void Engine::stop_tap() {
    Impl& m = *impl_;
    if (!m.tap) return;
    if (m.mixer != nullptr) {
        m.drain_capture();
        if (!m.capture.is_open()) m.mixer->capture_on.store(false, std::memory_order_release);
    }
    m.tap = nullptr;
}
bool Engine::capturing() const noexcept { return impl_->capture.is_open(); }

Stats Engine::stats() const {
    const Impl& m = *impl_;
    Stats s;
    if (m.device != nullptr) {
        const DeviceInfo i = m.device->info();
        s.device_alive = m.device->alive();
        s.backend = i.backend;
        s.device = i.name;
        s.rate = i.rate;
        s.channels = i.channels;
        s.period_frames = i.period_frames;
        s.buffer_frames = i.buffer_frames;
        s.frames_per_burst = i.frames_per_burst;
        s.measured_output_latency = i.measured_output_latency;
        s.output_latency = i.output_latency();
    }
    if (m.mixer != nullptr) {
        s.cpu = m.mixer->load_permille.load(std::memory_order_relaxed) / 1000.0;
        s.mix_ns = m.mixer->mix_ns.load(std::memory_order_relaxed);
        s.mix_total_ns = m.mixer->mix_total_ns.load(std::memory_order_relaxed);
        s.callbacks = m.mixer->callbacks.load(std::memory_order_relaxed);
        s.frames = mixer_frames();
        s.mix_channels = m.channels;
        if (m.mixer->objects() != nullptr) s.object_renderer = m.mixer->objects()->info().name;
        s.stream_underruns = m.mixer->stream_underruns.load(std::memory_order_relaxed);
        s.underruns = s.stream_underruns + (m.device != nullptr ? m.device->xruns() : 0);
    }
    s.dropped_commands = m.dropped_commands;
    s.slots_refused = m.env.slots_refused;
    s.tree_builds = m.env.tree_builds;
    s.path_updates = m.env.path_updates_total;
    surface_stats(s);
    for (const Impl::Voice& v : m.pool) {
        if (!v.active) continue;
        if (v.music) { ++s.music; continue; }
        ++s.voices;
        s.objects += v.object >= 0 ? 1 : 0;
        if (v.slot >= 0) ++s.real;
        else ++s.virtualized;
        if (v.slot < 0 && (v.parked & Impl::kParkedSilent) != 0) ++s.silent;
    }
    for (const Impl::SlotRec& sl : m.slots) {
        s.music += sl.used && sl.part == 0 && !sl.stopping && sl.music ? 1 : 0;
        s.bed_parts += sl.used && sl.parts > 1 ? 1 : 0;
    }
    s.head_tracked = m.head_tracked;
    s.streams = m.streamer != nullptr ? static_cast<int>(m.streamer->count()) : 0;
    s.time = m.time;
    return s;
}

DeviceInfo Engine::device_info() const { return impl_->device != nullptr ? impl_->device->info() : DeviceInfo{}; }
std::uint32_t Engine::mix_channels() const noexcept { return impl_->mixer != nullptr ? impl_->channels : 0; }
ObjectInfo Engine::object_renderer() const { return impl_->mixer != nullptr && impl_->mixer->objects() != nullptr ? impl_->mixer->objects()->info() : ObjectInfo{}; }
std::vector<Engine::ObjectState> Engine::objects() const {
    const Impl& m = *impl_;
    std::vector<ObjectState> out;
    for (std::uint32_t id = 0; id < m.object_count && m.mixer != nullptr; ++id) {
        const ObjectFeedback& f = m.mixer->object_fb[id];
        if (!f.active.load(std::memory_order_acquire)) continue;
        ObjectState s;
        s.object = id;
        if (m.object_recs[id].voice != 0) s.voice = VoiceHandle{m.object_recs[id].voice - 1, m.object_recs[id].generation};
        s.position = {f.x.load(std::memory_order_relaxed), f.y.load(std::memory_order_relaxed), f.z.load(std::memory_order_relaxed)};
        s.peak = f.peak.load(std::memory_order_relaxed);
        out.push_back(s);
    }
    return out;
}
std::int64_t Engine::last_start_latency_ns() const noexcept { return impl_->last_latency_ns; }

Engine& engine() noexcept {
    if (g_engine == nullptr) g_engine = new Engine();
    return *g_engine;
}

}  // namespace jage::audio
