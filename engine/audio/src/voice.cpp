#include "jage/audio/voice.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <opus.h>

#include "internal.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/replication/session.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/transform.hpp"

namespace jage::audio {
namespace {
namespace a = jage::audio;
namespace r = jage::replication;
namespace ecs = jage::ecs;
constexpr int kRate = 48000, kSamples = 960;
constexpr double kPeriod = 0.020;
constexpr std::uint32_t kSlots = 16;
constexpr float kReplaySpeechRms = 0.01f;
constexpr std::uint32_t kReplayPieceGapFrames = 15;   // 300 ms pause ends a spoken piece
constexpr std::uint32_t kReplayMinPieceFrames = 4;    // 80 ms minimum piece length
VoiceSettings preferences;

// In-memory ring buffer of decoded 20 ms voice frames indexed by wire sequence number.
struct ReplayRing {
    struct Frame {
        std::uint32_t sequence = 0;
        float rms = 0;
        std::array<opus_int16, kSamples> pcm{};
    };
    double configured_seconds = 0;
    std::size_t capacity = 0;
    std::deque<Frame> frames;

    ~ReplayRing() { clear(); }

    void clear() {
        for (Frame& f : frames) f.pcm.fill(0);
        frames.clear();
        frames.shrink_to_fit();
    }

    void configure(double seconds) {
        if (!std::isfinite(seconds) || seconds <= 0.0) {
            configured_seconds = 0;
            capacity = 0;
            clear();
            return;
        }
        const double clamped = std::clamp(seconds, 0.1, kMaxVoiceReplaySeconds);
        const std::size_t cap = std::max<std::size_t>(1, jage::core::saturate_cast<std::size_t>(std::round(clamped / kPeriod)));
        configured_seconds = clamped;
        if (cap == capacity) return;
        capacity = cap;
        while (frames.size() > capacity) {
            frames.front().pcm.fill(0);
            frames.pop_front();
        }
    }

    void push(std::uint32_t sequence, std::span<const opus_int16, kSamples> pcm) {
        if (capacity == 0) return;
        if (!frames.empty()) {
            const std::uint32_t delta = sequence - frames.back().sequence;
            if (delta == 0 || delta >= 0x80000000u) return;
        }
        double sum_sq = 0;
        for (const opus_int16 sample : pcm) sum_sq += static_cast<double>(sample) * static_cast<double>(sample);
        const float rms = static_cast<float>(std::sqrt(sum_sq / kSamples) / 32768.0);
        if (frames.size() >= capacity) {
            frames.front().pcm.fill(0);
            frames.pop_front();
        }
        Frame entry;
        entry.sequence = sequence;
        entry.rms = rms;
        std::copy(pcm.begin(), pcm.end(), entry.pcm.begin());
        frames.push_back(entry);
    }

    void collect_pieces(std::int32_t speaker_id, std::vector<VoicePiece>& out) const {
        if (capacity == 0 || frames.empty()) return;
        bool active = false;
        std::uint32_t start_seq = 0, last_voiced = 0, voiced_count = 0;
        double energy_sum = 0;
        const auto flush = [&] {
            if (!active) return;
            const std::uint32_t len = last_voiced - start_seq + 1;
            if (len >= kReplayMinPieceFrames && voiced_count > 0) {
                VoicePiece piece;
                piece.speaker = speaker_id;
                piece.start_frame = start_seq;
                piece.frame_count = len;
                piece.seconds = static_cast<double>(len) * kPeriod;
                piece.loudness = static_cast<float>(std::sqrt(energy_sum / voiced_count));
                out.push_back(piece);
            }
            active = false;
            voiced_count = 0;
            energy_sum = 0;
        };
        for (const Frame& f : frames) {
            const bool voiced = f.rms >= kReplaySpeechRms;
            if (!active) {
                if (!voiced) continue;
                active = true;
                start_seq = last_voiced = f.sequence;
                voiced_count = 1;
                energy_sum = static_cast<double>(f.rms) * static_cast<double>(f.rms);
                continue;
            }
            const std::uint32_t gap = f.sequence - last_voiced;
            if (gap > kReplayPieceGapFrames) {
                flush();
                if (voiced) {
                    active = true;
                    start_seq = last_voiced = f.sequence;
                    voiced_count = 1;
                    energy_sum = static_cast<double>(f.rms) * static_cast<double>(f.rms);
                }
            } else if (voiced) {
                last_voiced = f.sequence;
                ++voiced_count;
                energy_sum += static_cast<double>(f.rms) * static_cast<double>(f.rms);
            }
        }
        flush();
    }

    bool extract(std::uint32_t start_frame, std::uint32_t frame_count, std::vector<float>& out, std::string& reason) const {
        if (capacity == 0 || frames.empty()) {
            reason = "replay buffer is disabled or empty";
            return false;
        }
        if (frame_count == 0) {
            reason = "frame count is zero";
            return false;
        }
        const std::uint32_t oldest = frames.front().sequence;
        const std::uint32_t newest = frames.back().sequence;
        const std::uint32_t end_frame = start_frame + frame_count - 1;
        const std::uint32_t span = newest - oldest;
        const std::uint32_t start_off = start_frame - oldest;
        const std::uint32_t end_off = end_frame - oldest;
        if (frame_count > capacity || start_off > span || end_off > span || end_off < start_off) {
            reason = "frames have already left the replay ring";
            return false;
        }
        bool has_start = false, has_end = false;
        out.assign(std::size_t{frame_count} * kSamples, 0.0f);
        for (const Frame& f : frames) {
            const std::uint32_t off = f.sequence - start_frame;
            if (off >= frame_count) continue;
            if (off == 0) has_start = true;
            if (off == frame_count - 1) has_end = true;
            float* dst = out.data() + std::size_t{off} * kSamples;
            for (int k = 0; k < kSamples; ++k) dst[k] = static_cast<float>(f.pcm[static_cast<std::size_t>(k)]) / 32768.0f;
        }
        if (!has_start || !has_end) {
            out.clear();
            reason = "frames have already left the replay ring";
            return false;
        }
        return true;
    }
};

a::Vec3 entity_position(const ecs::World& world, ecs::Entity entity) {
    const auto* l2w = world.get_read<jage::scene::LocalToWorld>(entity);
    const auto* tr = world.get_read<jage::scene::Transform>(entity);
    if (l2w != nullptr && tr != nullptr && !world.has<ecs::Parent>(entity) && !world.has<jage::scene::AffineTransform>(entity)) {
        const std::uint32_t lv = world.change_version(entity, ecs::type_id<jage::scene::LocalToWorld>());
        const std::uint32_t tv = world.change_version(entity, ecs::type_id<jage::scene::Transform>());
        if (tv > lv || (tv == lv && l2w->value.m[12] == 0.0f && l2w->value.m[13] == 0.0f && l2w->value.m[14] == 0.0f)) return tr->position;
    }
    if (l2w != nullptr) return l2w->position();
    if (tr != nullptr) return tr->position;
    return {};
}

struct Sender {
    std::unique_ptr<Microphone> mic;
    OpusEncoder* codec = nullptr;
    VoiceStats stats;
    std::uint32_t sequence = 0, rate = 0, phase = 0;
    float previous = 0;
    std::array<opus_int16, kSamples> pcm{};
    static constexpr int kPrimary = static_cast<int>((r::kVoiceBytes - 1) / 2);
    std::array<std::uint8_t, kPrimary> backup{};
    std::size_t used = 0, backup_size = 0;
    double indicator = 0;
    bool warned = false;

    ~Sender() { if (codec) opus_encoder_destroy(codec); }

    void unavailable() {
        stats.input = InputState::Unavailable;
        if (!warned) jage::core::emit(jage::core::Severity::Warning, "audio", "voice input is unavailable, listening continues");
        warned = true;
        reset();
    }

    void reset() {
        if (backup_size != 0) sequence += kSlots;
        backup_size = used = phase = 0;
        previous = 0;
        indicator = 0;
        stats.speaking = false;
        if (codec) (void)opus_encoder_ctl(codec, OPUS_RESET_STATE);
    }

    void encode(r::ClientReplication& client, ReplayRing* local_ring) {
        ++sequence;
        if (preferences.activity) {
            double energy = 0;
            for (const double x : pcm) energy += x * x;
            const double level = 32768.0 * static_cast<double>(preferences.threshold);
            if (energy <= level * level * kSamples) { backup_size = 0; return; }
        }
        JAGE_PROFILE_ZONE("audio.voice.encode", "audio");
        std::array<std::uint8_t, r::kVoiceBytes> bytes;
        const int n = opus_encode(codec, pcm.data(), kSamples, bytes.data() + 1, kPrimary);
        if (n <= 0) { backup_size = 0; return; }
        bytes[0] = static_cast<std::uint8_t>(n);
        const auto size = static_cast<std::size_t>(n) + 1 + backup_size;
        std::copy_n(backup.begin(), backup_size, bytes.begin() + 1 + n);
        backup_size = static_cast<std::size_t>(n);
        std::copy_n(bytes.begin() + 1, backup_size, backup.begin());
        if (client.send_voice(sequence, {bytes.data(), size})) {
            if (local_ring != nullptr) local_ring->push(sequence, pcm);
            stats.bytes += size + 4;
            ++stats.packets;
            indicator = 0.12;
        }
    }

    void capture(r::ClientReplication& client, double seconds, bool push, ReplayRing* local_ring) {
        if (!mic) return;
        JAGE_PROFILE_ZONE("audio.voice.capture", "audio");
        stats.input = mic->state();
        if (stats.input == InputState::Unavailable) { unavailable(); return; }
        if (stats.input != InputState::Ready) { reset(); return; }
        if (!codec) {
            int error = 0;
            codec = opus_encoder_create(kRate, 1, OPUS_APPLICATION_VOIP, &error);
            if (!codec) { unavailable(); return; }
            (void)opus_encoder_ctl(codec, OPUS_SET_BITRATE(20000));
            (void)opus_encoder_ctl(codec, OPUS_SET_VBR(0));
            (void)opus_encoder_ctl(codec, OPUS_SET_PACKET_LOSS_PERC(10));
        }
        if (rate != mic->rate()) { rate = mic->rate(); reset(); }
        if (rate < 8000 || rate > 192000) { unavailable(); return; }
        warned = false;
        std::array<float, 4096> input;
        const bool active = client.connection_id() > 0 && client.world().has<r::NetInGame>(client.connection()) &&
                            !preferences.mute && (preferences.activity || push);
        if (!active) reset();
        indicator -= seconds;
        for (int batch = 0; batch < 4; ++batch) {
            const std::size_t n = mic->read(input);
            if (n == 0 || n > input.size()) break;
            if (!active) continue;
            for (std::size_t i = 0; i < n; ++i) {
                const float sample = std::isfinite(input[i]) ? std::clamp(input[i], -1.0f, 1.0f) : 0;
                phase += kRate;
                while (phase >= rate) {
                    phase -= rate;
                    const float x = sample + (previous - sample) * (static_cast<float>(phase) / kRate);
                    pcm[used++] = static_cast<opus_int16>(x * 32767);
                    if (used == pcm.size()) { encode(client, local_ring); used = 0; }
                }
                previous = sample;
            }
        }
        stats.speaking = indicator > 0;
    }
};

struct Peer {
    VoiceSpeaker controls;
    a::Vec3 position;
    bool seen = false, running = false, radio = false;
    OpusDecoder* decoder = nullptr;
    std::array<r::VoicePacket, kSlots> jitter{};
    std::uint32_t next = 0;
    int missing = 0, extra_periods = 0;
    double due = 0, indicator = 0;
    VoiceStats stats;
    a::VoiceHandle voice;
    std::shared_ptr<a::Stream> stream;
    ReplayRing replay;

    ~Peer() {
        silence();
        if (decoder) opus_decoder_destroy(decoder);
    }

    void silence() {
        if (voice.valid()) a::engine().stop(voice);
        voice = {};
        stream.reset();
    }

    float gain() const {
        if (controls.mute || !std::isfinite(controls.volume)) return 0;
        float volume = std::clamp(controls.volume, 0.0f, 2.0f);
        if (controls.seat > 0 && controls.seat <= preferences.volume.size()) {
            const auto i = controls.seat - 1;
            volume *= preferences.muted[i] ? 0 : preferences.volume[i];
        }
        return volume;
    }

    static bool valid(const std::uint8_t* bytes, std::size_t size) {
        if (!size || size > static_cast<std::size_t>(Sender::kPrimary)) return false;
        const auto length = static_cast<opus_int32>(size);
        opus_int16 sizes[48];
        return opus_packet_get_nb_samples(bytes, length, kRate) == kSamples &&
               opus_packet_parse(bytes, length, nullptr, nullptr, sizes, nullptr) > 0;
    }

    void receive(const r::VoicePacket& packet) {
        const auto primary = packet.opus[0];
        if (packet.size > packet.opus.size() || primary >= packet.size || !valid(packet.opus.data() + 1, primary)) return;
        const std::size_t offset = 1u + primary;
        if (offset < packet.size && !valid(packet.opus.data() + offset, packet.size - offset)) return;
        const auto distance = packet.sequence - next;
        if (running && distance >= 0x80000000u) return;
        if (!running || distance >= kSlots) {
            for (auto& slot : jitter) slot.size = 0;
            if (decoder) (void)opus_decoder_ctl(decoder, OPUS_RESET_STATE);
            next = packet.sequence;
            running = true;
            due = 2 * kPeriod;
            extra_periods = 0;
            missing = 0;
        }
        auto& slot = jitter[packet.sequence % kSlots];
        if (slot.size != 0) return;
        slot = packet;
        ++stats.packets;
        stats.bytes += packet.size + 8;
    }

    void play(std::span<const opus_int16> pcm) {
        auto& output = a::engine();
        if (!output.running() || gain() <= 0) return;
        if (!output.active(voice)) {
            stream = std::make_shared<a::Stream>();
            stream->capacity = 6 * kSamples;
            stream->channels = 1;
            stream->ring.resize(stream->capacity);
            auto clip = std::make_shared<a::Clip>();
            clip->live = stream;
            clip->info = {"voice", a::ClipFormat::Float32, kRate, 1, kRate};
            a::PlaybackParams params;
            params.loop = true;
            params.ignore_pause = true;
            params.priority = 16;
            params.reverb_send = 0;
            params.max_distance = std::clamp(controls.range, 1.01f, 1000.0f);
            params.rolloff = a::Rolloff::Linear;
            radio = controls.radio;
            if (radio) {
                params.bus = "jage.radio";
                if (output.find_bus(params.bus) == UINT32_MAX) {
                    a::BusDesc bus;
                    bus.id = params.bus;
                    bus.highpass_hz = 300;
                    bus.lowpass_hz = 3400;
                    (void)output.define_bus(bus);
                }
                params.spatial = a::SpatialMode::TwoD;
                params.occludable = false;
            }
            a::PlayOptions options;
            options.position = position;
            options.volume_scale = gain();
            voice = output.play(clip, params, options);
        }
        if (!voice.valid()) return;
        const auto written = stream->written.load(std::memory_order_relaxed);
        if (written - stream->read.load(std::memory_order_acquire) + pcm.size() > stream->capacity) {
            silence();
            return;
        }
        for (std::size_t i = 0; i < pcm.size(); ++i)
            stream->ring[(written + i) % stream->capacity] = static_cast<float>(pcm[i]) / 32768;
        stream->written.store(written + pcm.size(), std::memory_order_release);
    }

    void frame(double seconds) {
        indicator -= seconds;
        if (voice.valid()) {
            if (controls.radio != radio || gain() <= 0 || (!running && indicator <= 0)) silence();
            else {
                a::engine().set_position(voice, position);
                a::engine().set_volume_scale(voice, gain());
            }
        }
        due -= seconds;
        while (running && due <= 1e-8) {
            JAGE_PROFILE_ZONE("audio.voice.decode", "audio");
            due += kPeriod;
            if (!decoder) {
                int error = 0;
                decoder = opus_decoder_create(kRate, 1, &error);
                if (!decoder) { running = false; break; }
            }
            auto& slot = jitter[next % kSlots];
            // Wait for late arrivals only while no newer frame proves a gap.
            if (!slot.size && extra_periods < 5 && std::none_of(jitter.begin(), jitter.end(), [](const auto& p) { return p.size != 0; })) {
                ++extra_periods;
                continue;
            }
            const std::uint32_t frame_seq = next;
            ++next;
            std::array<opus_int16, kSamples> pcm;
            int n = slot.size ? opus_decode(decoder, slot.opus.data() + 1, slot.opus[0], pcm.data(), kSamples, 0) : 0;
            slot.size = 0;
            if (n != kSamples) {
                if (++missing > 3) { running = false; break; }
                const auto& future = jitter[next % kSlots];
                const std::size_t offset = 1u + future.opus[0];
                if (offset < future.size)
                    n = opus_decode(decoder, future.opus.data() + offset, static_cast<opus_int32>(future.size - offset), pcm.data(), kSamples, 0);
                if (n != kSamples) n = opus_decode(decoder, nullptr, 0, pcm.data(), kSamples, 0);
                ++stats.concealed;
            } else {
                indicator = 0.14;
                missing = 0;
            }
            if (n == kSamples) {
                replay.push(frame_seq, pcm);
                play(pcm);
            }
        }
        stats.speaking = indicator > 0 && gain() > 0;
    }
};

struct ActiveReplay {
    std::int32_t speaker = 0;
    ecs::Entity entity{};
    a::VoiceHandle voice{};
};

struct Room {
    explicit Room(ecs::World& world) : speakers(world, ecs::QueryDesc{{ecs::type_id<VoiceSpeaker>()}, {}, {}, {}, true}) {}
    ~Room() {
        stop_speaker_replays(0);
        local_ring.clear();
        for (auto& [id, peer] : peers) peer.replay.clear();
    }
    ecs::Query speakers;
    Sender sender;
    ReplayRing local_ring;
    std::map<std::int32_t, Peer> peers;
    double default_replay_seconds = 0;
    std::map<std::int32_t, double> replay_opt_in;
    std::vector<ActiveReplay> replays;
    bool default_device = false;
    std::int32_t connection = 0;

    double target_replay_seconds(std::int32_t player) const {
        if (player <= 0) return default_replay_seconds;
        if (const auto it = replay_opt_in.find(player); it != replay_opt_in.end()) return it->second;
        return default_replay_seconds;
    }

    void stop_speaker_replays(std::int32_t speaker) {
        auto& output = a::engine();
        std::erase_if(replays, [&](const ActiveReplay& rp) {
            if (speaker != 0 && rp.speaker != speaker) return false;
            output.stop(rp.voice);
            return true;
        });
    }

    void configure_replay(std::int32_t player, double seconds) {
        const double clean = std::isfinite(seconds) && seconds > 0.0 ? std::clamp(seconds, 0.1, kMaxVoiceReplaySeconds) : 0.0;
        if (player <= 0) {
            default_replay_seconds = clean;
            replay_opt_in.clear();
            local_ring.configure(connection > 0 ? clean : 0.0);
            for (auto& [id, peer] : peers) peer.replay.configure(clean);
            if (clean <= 0.0) stop_speaker_replays(0);
            return;
        }
        replay_opt_in[player] = clean;
        if (player == connection) local_ring.configure(clean);
        if (const auto it = peers.find(player); it != peers.end()) it->second.replay.configure(clean);
        if (clean <= 0.0) stop_speaker_replays(player);
    }

    void update(r::Session& session, double dt, bool push) {
        auto& client = *session.client();
        if (connection != client.connection_id()) {
            stop_speaker_replays(0);
            local_ring.clear();
            for (auto& [id, peer] : peers) peer.replay.clear();
            peers.clear();
            sender.reset();
            connection = client.connection_id();
        }
        const bool admitted = connection > 0 && client.world().has<r::NetInGame>(client.connection());
        local_ring.configure(admitted ? target_replay_seconds(connection) : 0.0);
        sender.capture(client, dt, push && connection > 0, admitted ? &local_ring : nullptr);
        for (auto& [id, peer] : peers) peer.seen = false;
        for (const auto& chunk : speakers.chunks()) {
            const auto rows = chunk.get_read<VoiceSpeaker>();
            const auto* poses = static_cast<const jage::scene::LocalToWorld*>(chunk.column_read(ecs::type_id<jage::scene::LocalToWorld>()));
            const auto* local = static_cast<const jage::scene::Transform*>(chunk.column_read(ecs::type_id<jage::scene::Transform>()));
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                const auto& row = rows[i];
                if (!chunk.enabled(i) || row.player <= 0 || row.player == connection || !std::isfinite(row.range)) continue;
                auto& peer = peers[row.player];
                peer.seen = true;
                peer.replay.configure(target_replay_seconds(row.player));
                if (peer.controls.range != row.range) peer.silence();
                peer.controls = row;
                peer.position = poses ? poses[i].position() : local ? local[i].position : a::Vec3{};
            }
        }
        for (auto it = peers.begin(); it != peers.end();) {
            if (!it->second.seen) {
                stop_speaker_replays(it->first);
                it->second.replay.clear();
                replay_opt_in.erase(it->first);
                it = peers.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& packet : client.take_voice()) {
            auto it = peers.find(packet.speaker);
            if (it != peers.end()) it->second.receive(packet);
        }
        for (auto& [id, peer] : peers) peer.frame(dt);
        auto& output = a::engine();
        const ecs::World& world = session.world();
        std::erase_if(replays, [&](const ActiveReplay& rp) {
            if (!output.active(rp.voice)) return true;
            if (!world.alive(rp.entity) || !world.enabled(rp.entity)) {
                output.stop(rp.voice);
                return true;
            }
            output.set_position(rp.voice, entity_position(world, rp.entity));
            return false;
        });
    }
};

auto& rooms() {
    static auto* list = new std::map<std::uint64_t, std::unique_ptr<Room>>();
    return *list;
}

bool probe_voice() {
    struct Tone final : Microphone {
        bool ready = false;
        InputState state() override { return InputState::Ready; }
        std::uint32_t rate() const override { return kRate; }
        std::size_t read(std::span<float> out) override {
            if (!ready || out.size() < kSamples) return 0;
            ready = false;
            for (int i = 0; i < kSamples; ++i) out[static_cast<std::size_t>(i)] = i % 96 < 48 ? 0.1f : -0.1f;
            return kSamples;
        }
    };
    a::EngineDesc desc;
    desc.device = "offline";
    auto& output = a::engine();
    std::string error;
    if (!output.start(desc, error)) {
        jage::core::emit(jage::core::Severity::Error, "audio", error);
        return false;
    }
    const auto saved = voice_settings();
    set_voice_settings({});
    std::int64_t now = 0;
    r::LocalHostOptions options;
    options.hz = 50;
    options.clock = [&] { return now; };
    r::LocalHost host(options);
    host.server().server()->set_voice_relay(true);
    auto& tx = host.client(0);
    auto& rx = host.client(1);
    for (int step = 0; step < 50; ++step) {
        host.update(now += 20'000'000);
        for (auto* side : {&tx, &rx}) {
            const auto entity = side->client()->connection();
            if (side->client()->connection_id() > 0 && !side->world().has<r::NetInGame>(entity))
                side->world().add(entity, ecs::type_id<r::NetInGame>());
        }
    }
    const auto id = tx.client()->connection_id();
    auto source = std::make_unique<Tone>();
    Tone* tone = source.get();
    start_voice(tx, std::move(source));
    start_voice(rx, std::unique_ptr<Microphone>{});
    const auto actor = rx.world().create<VoiceSpeaker>();
    rx.world().get<VoiceSpeaker>(actor)->player = id;
    float peak = 0;
    std::uint32_t rate = 0, channels = 0;
    const bool tapped = output.start_tap([&](std::span<const float> samples) {
        for (float sample : samples) peak = std::max(peak, std::abs(sample));
    }, rate, channels, error);
    for (int step = 0; step < 12; ++step) {
        tone->ready = true;
        voice_frame(tx, kPeriod, true);
        host.update(now += 20'000'000);
        voice_frame(rx, kPeriod, false);
        output.frame(kPeriod);
    }
    const auto stats = voice_stats(rx, id);
    output.stop();
    set_voice_settings(saved);
    jage::core::set_probe_metric("packets", stats.packets);
    jage::core::set_probe_metric("concealed", stats.concealed);
    const bool ok = tapped && stats.speaking && stats.packets > 0 && stats.concealed == 0 && peak > 0.005f;
    if (!ok) jage::core::emit(jage::core::Severity::Error, "audio", "voice loopback did not play a clean tone");
    return ok;
}

void leave(ecs::World& world) {
    const std::lock_guard lock(a::director_mutex());
    rooms().erase(world.id());
}
const jage::schema::Registration g_voice_cleanup{[] { ecs::on_world_destroy(&leave); }};
}  // namespace

VoiceSettings voice_settings() {
    const std::lock_guard lock(a::director_mutex());
    return preferences;
}

void set_voice_settings(const VoiceSettings& settings) {
    const std::lock_guard lock(a::director_mutex());
    if (preferences.device != settings.device) {
        for (auto& [id, room] : rooms()) {
            if (!room->default_device) continue;
            room->sender.reset();
            room->sender.mic.reset();
            room->sender.mic = open_microphone(settings.device);
            room->sender.stats.input = room->sender.mic ? room->sender.mic->state() : InputState::Unavailable;
        }
    }
    preferences = settings;
    preferences.threshold = std::isfinite(settings.threshold) ? std::clamp(settings.threshold, 0.0f, 1.0f) : 1;
    for (auto& gain : preferences.volume) gain = std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) : 0;
}

void start_voice(r::Session& session, std::unique_ptr<Microphone> source) {
    if (!session.client()) return;
    const std::lock_guard lock(a::director_mutex());
    a::link_components();
    (void)session.client()->take_voice();
    auto room = std::make_unique<Room>(session.world());
    room->sender.mic = std::move(source);
    if (room->sender.mic) room->sender.stats.input = room->sender.mic->state();
    rooms()[session.world().id()] = std::move(room);
}

void start_voice(r::Session& session, const std::string& device) {
    if (!session.client()) return;
    const std::lock_guard lock(a::director_mutex());
    stop_voice(session);
    start_voice(session, open_microphone(device.empty() ? preferences.device : device));
    auto& room = *rooms().find(session.world().id())->second;
    room.default_device = device.empty();
    if (!room.sender.mic) room.sender.stats.input = InputState::Unavailable;
}

void stop_voice(r::Session& session) { leave(session.world()); }

void voice_frame(r::Session& session, double seconds, bool push) {
    const std::lock_guard lock(a::director_mutex());
    auto it = rooms().find(session.world().id());
    if (it == rooms().end()) return;
    if (it->second->connection > 0 && session.client()->connection_id() == 0) { rooms().erase(it); return; }
    if (std::isfinite(seconds) && seconds >= 0) it->second->update(session, std::min(seconds, 0.1), push);
}

VoiceStats voice_stats(r::Session& session, std::int32_t player) {
    const std::lock_guard lock(a::director_mutex());
    const auto it = rooms().find(session.world().id());
    if (it == rooms().end()) return {};
    const auto& room = *it->second;
    if (!player || player == room.connection) return room.sender.stats;
    const auto found = room.peers.find(player);
    return found == room.peers.end() ? VoiceStats{} : found->second.stats;
}

std::vector<VoiceReport> voice_report() {
    const std::lock_guard lock(a::director_mutex());
    std::vector<VoiceReport> report;
    for (const auto& [id, room] : rooms()) {
        report.push_back({id, room->connection, true, room->sender.stats});
        for (const auto& [player, peer] : room->peers) report.push_back({id, player, false, peer.stats});
    }
    return report;
}

void set_voice_replay_buffer(r::Session& client, std::int32_t player, double seconds) {
    const std::lock_guard lock(a::director_mutex());
    const auto it = rooms().find(client.world().id());
    if (it == rooms().end()) return;
    it->second->configure_replay(player, seconds);
}

double voice_replay_buffer(r::Session& client, std::int32_t player) {
    const std::lock_guard lock(a::director_mutex());
    const auto it = rooms().find(client.world().id());
    if (it == rooms().end()) return 0;
    return it->second->target_replay_seconds(player);
}

std::vector<VoicePiece> voice_replay_pieces(r::Session& client, std::int32_t player) {
    const std::lock_guard lock(a::director_mutex());
    std::vector<VoicePiece> out;
    const auto it = rooms().find(client.world().id());
    if (it == rooms().end()) return out;
    const Room& room = *it->second;
    if (player <= 0) {
        if (room.connection > 0) room.local_ring.collect_pieces(room.connection, out);
        for (const auto& [pid, peer] : room.peers) peer.replay.collect_pieces(pid, out);
        return out;
    }
    if (player == room.connection) room.local_ring.collect_pieces(room.connection, out);
    else if (const auto pit = room.peers.find(player); pit != room.peers.end()) pit->second.replay.collect_pieces(player, out);
    return out;
}

a::VoiceHandle replay_voice(
    r::Session& client,
    std::int32_t speaker,
    std::uint32_t start_frame,
    std::uint32_t frame_count,
    ecs::Entity entity,
    const VoiceReplayOptions& options) {
    const std::lock_guard lock(a::director_mutex());
    const auto it = rooms().find(client.world().id());
    if (it == rooms().end()) return {};
    Room& room = *it->second;
    const ecs::World& world = client.world();
    if (!world.alive(entity) || !world.enabled(entity)) return {};
    auto& output = a::engine();
    if (!output.running()) return {};
    const ReplayRing* ring = nullptr;
    if (speaker > 0 && speaker == room.connection) ring = &room.local_ring;
    else if (const auto pit = room.peers.find(speaker); pit != room.peers.end()) ring = &pit->second.replay;
    if (ring == nullptr) {
        jage::core::emit(jage::core::Severity::Warning, "audio", "voice replay for player " + std::to_string(speaker) + ": speaker has no active replay buffer");
        return {};
    }
    std::vector<float> samples;
    std::string reason;
    if (!ring->extract(start_frame, frame_count, samples, reason)) {
        jage::core::emit(jage::core::Severity::Warning, "audio", "voice replay for player " + std::to_string(speaker) + " frames " + std::to_string(start_frame) + ".." + std::to_string(start_frame + frame_count) + ": " + reason);
        return {};
    }
    jage::assets::AudioClip pcm;
    pcm.sample_rate = kRate;
    pcm.channels = 1;
    pcm.samples = std::move(samples);
    std::string error;
    a::ClipRef clip = a::make_clip(pcm, a::ClipFormat::Pcm16, "voice-replay", error);
    if (clip == nullptr) {
        jage::core::emit(jage::core::Severity::Warning, "audio", "voice replay for player " + std::to_string(speaker) + ": " + error);
        return {};
    }
    a::PlaybackParams params;
    params.bus = options.bus;
    params.loop = false;
    params.spatial = a::SpatialMode::ThreeD;
    params.spatial_blend = 1.0f;
    params.min_distance = std::isfinite(options.min_distance) ? std::max(0.01f, options.min_distance) : 1.0f;
    params.max_distance = std::isfinite(options.max_distance) ? std::max(params.min_distance + 0.01f, options.max_distance) : std::max(params.min_distance + 0.01f, 25.0f);
    params.rolloff = a::Rolloff::Logarithmic;
    params.occludable = options.occludable;
    params.reverb_send = std::isfinite(options.reverb_send) ? std::clamp(options.reverb_send, 0.0f, 1.0f) : 1.0f;
    a::PlayOptions play_opts;
    play_opts.position = entity_position(world, entity);
    play_opts.volume_scale = std::isfinite(options.volume) ? std::max(0.0f, options.volume) : 1.0f;
    const a::VoiceHandle voice = output.play(clip, params, play_opts);
    if (voice.valid()) room.replays.push_back(ActiveReplay{speaker, entity, voice});
    return voice;
}
}  // namespace jage::audio

namespace jage::audio {
void stop_voice_chat() { jage::audio::rooms().clear(); }
}  // namespace jage::audio

JAGE_TEST_SCENE_PROBE("voice", "audio", &jage::audio::probe_voice);
