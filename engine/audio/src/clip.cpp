// Runtime clips: in-memory PCM16, IMA ADPCM and float with random access, Opus streamed through the streamer thread.
#include <opus.h>
#include "jage/core/memory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>

#include "internal.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::audio {
namespace {
std::atomic<std::uint64_t> clip_bytes{0};
}
Clip::Clip(const Clip& other)
    : info(other.info), live(other.live), pending(other.pending), data(other.data), seek(other.seek),
      packets(other.packets), preskip(other.preskip), mapped(other.mapped), wav_layout(other.wav_layout), channel(other.channel), parts(other.parts) {
    charged = data.capacity();
    clip_bytes.fetch_add(charged,std::memory_order_relaxed);
}

Clip::~Clip() {
    if (charged) clip_bytes.fetch_sub(charged,std::memory_order_relaxed);
}
JAGE_MEMORY_POOL("audio-clips", "audio", "resident clip payload capacity without mapped sources", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return clip_bytes.load(std::memory_order_relaxed); });

namespace {
constexpr int kImaIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
constexpr int kImaStep[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr std::uint32_t kOpusPacket = 960;   // 20 ms at 48 kHz, the derivation's packet size
constexpr std::uint32_t kOpusPreroll = 4;    // packets decoded and dropped before a seek target

// The channels a clip of `source` channels plays with: a bed's own, every other count above two as a stereo fold.
std::uint32_t clip_channels(std::uint32_t source) noexcept { return assets::audio_bed(source) ? source : std::min(source, kMaxClipChannels); }

assets::AudioClip downmix(const assets::AudioClip& in) {
    if (clip_channels(in.channels) == in.channels) return in;
    assets::AudioClip out;
    out.sample_rate = in.sample_rate;
    out.channels = 2;
    const std::size_t frames = in.frames();
    out.samples.resize(frames * 2);
    for (std::size_t f = 0; f < frames; ++f) {
        float l = 0, r = 0;
        for (std::uint16_t c = 0; c < in.channels; ++c) {
            const float s = in.samples[f * in.channels + c];
            const assets::StereoShare share = assets::stereo_share(in.channels, c);
            l += s * share.left;
            r += s * share.right;
        }
        out.samples[f * 2] = l;
        out.samples[f * 2 + 1] = r;
    }
    return out;
}

// A bed of made parts: they hold its samples, it their names in common.
ClipRef make_bed(std::vector<ClipRef> parts) {
    auto bed = std::make_shared<Clip>();
    bed->info = parts.front()->info;
    bed->info.channels = static_cast<std::uint32_t>(parts.size());
    bed->info.bytes = 0;
    for (const ClipRef& p : parts) bed->info.bytes += p->info.bytes;
    bed->parts = std::move(parts);
    return bed;
}

// A bed played from its file: `whole` once per channel, each reading its own one of the same mapped bytes.
ClipRef stream_bed(const Clip& whole, std::uint32_t channels) {
    std::vector<ClipRef> parts;
    for (std::uint32_t c = 0; c < channels; ++c) {
        auto part = std::make_shared<Clip>();
        part->info = whole.info;
        part->info.channels = 1;
        part->info.bytes = c == 0 ? whole.info.bytes : 0;  // one file
        part->mapped = whole.mapped;
        part->wav_layout = whole.wav_layout;
        part->channel = static_cast<std::int32_t>(c);
        parts.push_back(std::move(part));
    }
    return make_bed(std::move(parts));
}

// One clip's samples laid out as channel `c` of `channels`.
void interleave(std::span<const float> one, std::uint32_t c, std::uint32_t channels, float* out) noexcept {
    for (std::size_t f = 0; f < one.size(); ++f) out[f * channels + c] = one[f];
}

std::uint8_t nibble(const Clip& c, std::uint64_t k) noexcept {
    const std::uint8_t b = c.data[static_cast<std::size_t>(k >> 1)];
    return (k & 1) == 0 ? static_cast<std::uint8_t>(b & 15) : static_cast<std::uint8_t>(b >> 4);
}
}  // namespace

std::int64_t now_ns() noexcept { return platform::monotonic_ns(); }

int ima_decode(ImaState& s, std::uint8_t code) noexcept {
    const int step = kImaStep[s.index];
    int delta = step / 8;
    if ((code & 4) != 0) delta += step;
    if ((code & 2) != 0) delta += step / 2;
    if ((code & 1) != 0) delta += step / 4;
    s.predictor += (code & 8) != 0 ? -delta : delta;
    s.predictor = std::clamp(s.predictor, -32768, 32767);
    s.index = std::clamp(s.index + kImaIndex[code], 0, 88);
    return s.predictor;
}

const ClipInfo& clip_info(const Clip& clip JAGE_LIFETIMEBOUND) noexcept { return clip.info; }

ClipRef make_clip(const assets::AudioBlob& blob, std::string_view name, std::string& error) {
    assets::AudioBlob copy = blob;
    return make_clip(std::move(copy), name, error);
}

ClipRef make_clip(assets::AudioBlob&& blob, std::string_view name, std::string& error) {
    if (blob.channels == 0 || clip_channels(blob.channels) != blob.channels) { error = "audio clip: one or two channels, or a bed's 6 or 8 (mix any other source down first)"; return nullptr; }
    if (blob.frames == 0) { error = "audio clip: no frames"; return nullptr; }
    if (assets::audio_bed(blob.channels)) {
        std::vector<assets::AudioBlob> blobs;
        std::vector<ClipRef> parts;
        if (!assets::split_bed_blob(blob, blobs, error)) return nullptr;
        for (assets::AudioBlob& one : blobs) {
            ClipRef made = make_clip(std::move(one), name, error);
            if (made == nullptr) return nullptr;
            parts.push_back(std::move(made));
        }
        return make_bed(std::move(parts));
    }
    auto c = std::make_shared<Clip>();
    c->info.name = std::string(name);
    c->info.rate = blob.sample_rate;
    c->info.channels = blob.channels;
    c->info.frames = blob.frames;
    c->data = std::move(blob.bytes);
    c->info.bytes = c->data.size();
    c->charged = c->data.capacity();
    clip_bytes.fetch_add(c->charged,std::memory_order_relaxed);
    switch (blob.format) {
        case assets::AudioFormat::Pcm16:
            c->info.format = ClipFormat::Pcm16;
            if (c->data.size() < c->info.frames * c->info.channels * 2) { error = "audio clip: short PCM data"; return nullptr; }
            break;
        case assets::AudioFormat::Float32:
            c->info.format = ClipFormat::Float32;
            if (c->data.size() < c->info.frames * c->info.channels * 4) { error = "audio clip: short float data"; return nullptr; }
            for (std::uint64_t i = 0, n = c->info.frames * c->info.channels; i < n; ++i) {
                float v;
                std::memcpy(&v, c->data.data() + i * 4, 4);
                if (!std::isfinite(v)) { error = "audio clip: a float sample is not finite"; return nullptr; }
            }
            break;
        case assets::AudioFormat::AdpcmIma: {
            c->info.format = ClipFormat::Adpcm;
            if (c->data.size() * 2 < c->info.frames * c->info.channels) { error = "audio clip: short ADPCM data"; return nullptr; }
            // the derivation stored the decoder's state at every seek step, so nothing is decoded here
            const std::uint64_t states = (c->info.frames + kAdpcmSeekStep - 1) / kAdpcmSeekStep;
            if (blob.seek.size() != states * c->info.channels) {
                error = "audio clip " + std::string(name) + ": " + std::to_string(blob.seek.size() / c->info.channels) + " ADPCM seek states for " + std::to_string(c->info.frames) +
                        " frames, " + std::to_string(states) + " expected (derive it again)";
                return nullptr;
            }
            c->seek.resize(static_cast<std::size_t>(states));
            for (std::size_t s = 0; s < c->seek.size(); ++s)
                for (std::uint32_t ch = 0; ch < c->info.channels; ++ch) c->seek[s][ch] = ImaState{blob.seek[s * c->info.channels + ch].predictor, blob.seek[s * c->info.channels + ch].index};
            break;
        }
        case assets::AudioFormat::Opus: {
            c->info.format = ClipFormat::Opus;
            if (c->data.size() < 4) { error = "audio clip: no Opus header"; return nullptr; }
            c->preskip = c->data[0] | static_cast<std::uint32_t>(c->data[1]) << 8;
            std::size_t p = 4;
            while (p + 2 <= c->data.size()) {
                const std::size_t len = c->data[p] | static_cast<std::size_t>(c->data[p + 1]) << 8;
                if (p + 2 + len > c->data.size()) { error = "audio clip: truncated Opus packet"; return nullptr; }
                c->packets.push_back(static_cast<std::uint32_t>(p));
                p += 2 + len;
            }
            if (c->packets.empty()) { error = "audio clip: no Opus packets"; return nullptr; }
            if (std::uint64_t{blob.frames} + c->preskip > c->packets.size() * std::uint64_t{kOpusMaxPacketFrames}) { error = "audio clip: the Opus packets cannot decode its frames and pre-skip"; return nullptr; }
            break;
        }
        default:
            error = "audio clip: unknown format";
            return nullptr;
    }
    return c;
}

ClipRef make_clip(const assets::AudioClip& pcm_in, ClipFormat format, std::string_view name, std::string& error) {
    const assets::AudioClip pcm = downmix(pcm_in);
    if (pcm.channels == 0 || pcm.sample_rate == 0) { error = "audio clip: no channels or rate"; return nullptr; }
    assets::AudioTarget t;
    t.format = format == ClipFormat::Pcm16 ? assets::AudioFormat::Pcm16 : format == ClipFormat::Adpcm ? assets::AudioFormat::AdpcmIma : format == ClipFormat::Opus ? assets::AudioFormat::Opus : assets::AudioFormat::Float32;
    assets::AudioBlob blob;
    if (!assets::encode_audio(pcm, t, blob, error)) return nullptr;
    return make_clip(std::move(blob), name, error);
}

std::uint32_t read_memory(const Clip& clip, std::uint64_t& frame, ImaState* ima, bool& ima_valid, float* out, std::uint32_t frames, bool loop) noexcept {
    const std::uint32_t ch = clip.info.channels;
    const std::uint64_t total = clip.info.frames;
    std::uint32_t existed = 0;
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (frame >= total) {
            if (!loop || total == 0) {
                for (std::uint32_t c = 0; c < ch; ++c) out[i * ch + c] = 0;
                continue;
            }
            frame = 0;
            ima_valid = false;
        }
        switch (clip.info.format) {
            case ClipFormat::Pcm16:
                for (std::uint32_t c = 0; c < ch; ++c) {
                    std::int16_t v;
                    std::memcpy(&v, clip.data.data() + (frame * ch + c) * 2, 2);
                    out[i * ch + c] = static_cast<float>(v) * (1.0f / 32767.0f);
                }
                break;
            case ClipFormat::Float32:
                std::memcpy(out + i * ch, clip.data.data() + frame * ch * 4, ch * 4);
                break;
            case ClipFormat::Adpcm: {
                if (!ima_valid) {
                    // the nearest stored state at or before the frame, then decode forward to it
                    const std::uint64_t s = frame / kAdpcmSeekStep;
                    for (std::uint32_t c = 0; c < ch; ++c) ima[c] = clip.seek[static_cast<std::size_t>(s)][c];
                    for (std::uint64_t f = s * kAdpcmSeekStep; f < frame; ++f)
                        for (std::uint32_t c = 0; c < ch; ++c) (void)ima_decode(ima[c], nibble(clip, f * ch + c));
                    ima_valid = true;
                }
                for (std::uint32_t c = 0; c < ch; ++c) out[i * ch + c] = static_cast<float>(ima_decode(ima[c], nibble(clip, frame * ch + c))) * (1.0f / 32767.0f);
                break;
            }
            case ClipFormat::Opus:
            case ClipFormat::VorbisStream:
            case ClipFormat::WavStream:
                for (std::uint32_t c = 0; c < ch; ++c) out[i * ch + c] = 0;
                break;
        }
        ++frame;
        ++existed;
    }
    return existed;
}

Stream::~Stream() {
    if (decoder != nullptr) {
        opus_decoder_destroy(decoder);
        decoder = nullptr;
    }
}

bool Stream::decode_some(std::uint32_t max_frames) {
    std::uint32_t done = 0;
    const std::uint64_t total = clip->info.frames;
    const ClipFormat fmt = clip->info.format;
    if (fmt == ClipFormat::VorbisStream || fmt == ClipFormat::WavStream) {
        while (done < max_frames) {
            const std::uint64_t w = written.load(std::memory_order_relaxed);
            const std::uint64_t r = read.load(std::memory_order_acquire);
            if (w - r >= capacity) break;
            if (end.load(std::memory_order_relaxed) != UINT64_MAX) break;
            if (loop_frames != 0) {
                const std::uint32_t take = std::min(max_frames - done, capacity - static_cast<std::uint32_t>(w - r));
                for (std::uint32_t f = 0; f < take; ++f) {
                    const float* src = ring.data() + ((w + f - loop_frames) % capacity) * channels;
                    float* dst = ring.data() + ((w + f) % capacity) * channels;
                    for (std::uint32_t c = 0; c < channels; ++c) dst[c] = src[c];
                }
                written.store(w + take, std::memory_order_release);
                done += take;
                continue;
            }
            const std::uint32_t room = static_cast<std::uint32_t>(capacity - (w - r));
            const std::uint32_t want = std::min<std::uint32_t>(std::min(max_frames - done, room), 2048u);
            if (want == 0) break;
            bool at_end = next_frame >= total;
            if (!at_end) {
                const std::uint32_t cap = static_cast<std::uint32_t>(std::min<std::uint64_t>(want, total - next_frame));
                const std::size_t need = static_cast<std::size_t>(cap) * channels;
                if (float_scratch.size() < need) float_scratch.resize(need);
                std::uint32_t got = 0;
                if (fmt == ClipFormat::VorbisStream) {
                    got = vorbis == nullptr ? 0 : clip->channel >= 0 ? vorbis->read_channel(float_scratch.data(), cap, static_cast<std::uint32_t>(clip->channel)) : vorbis->read(float_scratch.data(), cap, channels);
                } else if (clip->mapped != nullptr) {
                    got = clip->channel >= 0 ? assets::decode_wav_channel(clip->mapped->bytes(), clip->wav_layout, next_frame, cap, float_scratch.data(), static_cast<std::uint32_t>(clip->channel))
                                             : assets::decode_wav_frames(clip->mapped->bytes(), clip->wav_layout, next_frame, cap, float_scratch.data(), channels);
                }
                if (got > cap) got = cap;
                if (got == 0) {
                    return false;
                } else {
                    for (std::uint32_t f = 0; f < got; ++f) {
                        float* dst = ring.data() + ((w + f) % capacity) * channels;
                        for (std::uint32_t c = 0; c < channels; ++c) dst[c] = float_scratch[static_cast<std::size_t>(f) * channels + c];
                    }
                    next_frame += got;
                    written.store(w + got, std::memory_order_release);
                    done += got;
                    continue;
                }
            }
            if (at_end) {
                if (!loop || (whole_pass && w == pass_start)) { end.store(w, std::memory_order_release); break; }
                if (whole_pass && w - pass_start <= capacity) {
                    loop_frames = static_cast<std::uint32_t>(w - pass_start);
                    continue;
                }
                if (fmt == ClipFormat::VorbisStream && (vorbis == nullptr || !vorbis->seek(0))) {
                    end.store(w, std::memory_order_release);
                    return false;
                }
                next_frame = 0;
                whole_pass = true;
                pass_start = w;
            }
        }
        return true;
    }
    while (done < max_frames) {
        const std::uint64_t w = written.load(std::memory_order_relaxed);
        const std::uint64_t r = read.load(std::memory_order_acquire);
        if (w - r + kOpusPacket > capacity) break;
        if (end.load(std::memory_order_relaxed) != UINT64_MAX) break;
        if (loop_frames != 0) {
            const std::uint32_t take = std::min(max_frames - done, capacity - static_cast<std::uint32_t>(w - r));
            for (std::uint32_t f = 0; f < take; ++f) {
                const float* src = ring.data() + ((w + f - loop_frames) % capacity) * channels;
                float* dst = ring.data() + ((w + f) % capacity) * channels;
                for (std::uint32_t c = 0; c < channels; ++c) dst[c] = src[c];
            }
            written.store(w + take, std::memory_order_release);
            done += take;
            continue;
        }
        if (next_frame >= total || packet >= clip->packets.size()) {
            if (!loop || (whole_pass && w == pass_start)) { end.store(w, std::memory_order_release); break; }
            if (whole_pass && w - pass_start <= capacity) {
                loop_frames = static_cast<std::uint32_t>(w - pass_start);
                continue;
            }
            opus_decoder_ctl(decoder, OPUS_RESET_STATE);
            packet = 0;
            drop = clip->preskip;
            next_frame = 0;
            whole_pass = true;
            pass_start = w;
        }
        const std::uint32_t p = clip->packets[packet++];
        const int len = clip->data[p] | clip->data[p + 1] << 8;
        const int got = opus_decode(decoder, clip->data.data() + p + 2, len, scratch.data(), static_cast<int>(kOpusMaxPacketFrames), 0);
        if (got <= 0) { end.store(w, std::memory_order_release); return false; }
        std::uint32_t start = std::min<std::uint32_t>(drop, static_cast<std::uint32_t>(got));
        drop -= start;
        std::uint64_t wr = w;
        for (std::uint32_t f = start; f < static_cast<std::uint32_t>(got) && next_frame < total; ++f, ++next_frame, ++wr) {
            float* dst = ring.data() + (wr % capacity) * channels;
            for (std::uint32_t c = 0; c < channels; ++c) dst[c] = static_cast<float>(scratch[f * channels + c]) * (1.0f / 32767.0f);
        }
        done += static_cast<std::uint32_t>(wr - w);
        written.store(wr, std::memory_order_release);
    }
    return true;
}

Streamer::Streamer() : feed_(make_generator_feed()) {
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{2} << 20, &Streamer::main, this, thread_)) thread_ = {};
}

Streamer::~Streamer() {
    stop();
    stop_generators(*feed_);
}

void Streamer::stop() {
    {
        const std::lock_guard lock(mutex_);
        quit_.store(true);
    }
    wake_.notify_one();
    if (thread_.joinable) platform::join_thread(thread_);
}

void Streamer::main(void* self) { static_cast<Streamer*>(self)->run(); }

void Streamer::run() {
    platform::set_current_thread_name("jage-audio-stream");
    if (!platform::set_current_thread_priority(platform::ThreadPriority::High))
        core::emit(core::Severity::Info, "audio", "the streaming thread keeps its priority: the system refused High");
    std::vector<Stream*> work;
    std::vector<std::unique_ptr<Stream>> dead;
    for (;;) {
        bool pull, stopping;
        // only this thread frees streams, so the list is copied under the lock and decoded and destroyed without it
        work.clear();
        dead.clear();
        {
            const std::lock_guard lock(mutex_);
            pull = refill_;
            stopping = quit_.load();
            for (auto it = streams_.begin(); it != streams_.end();) {
                Stream& s = **it;
                if (s.closing.load(std::memory_order_acquire)) {
                    dead.push_back(std::move(*it));
                    it = streams_.erase(it);
                    continue;
                }
                work.push_back(&s);
                ++it;
            }
            count_.store(streams_.size(), std::memory_order_relaxed);
        }
        dead.clear();
        for (Stream* s : work) {
            const bool held = hold_for_test.load(std::memory_order_acquire);
            if (held && !pull && !stopping) break;
            if (s->end.load(std::memory_order_relaxed) != UINT64_MAX) continue;
            const bool prime = s->priming.load(std::memory_order_relaxed);
            const auto frames = pull ? s->capacity : s->capacity / (prime ? 4u : 2u);
            if (stopping || held || (prime && !s->prepare()) || !s->decode_some(frames)) {
                if (!stopping) {
                    core::emit(core::Severity::Error, "audio", "could not stream " + s->clip->info.name +
                               (held ? ": streaming thread unavailable" : ": decoder failed"));
                }
                s->end.store(s->written.load(), std::memory_order_release);
            }
            if (prime) s->priming.store(false, std::memory_order_release);
        }
        std::unique_lock lock(mutex_);
        if (pull || stopping) {
            refill_ = false;
            stopped_ = stopping;
            filled_.notify_all();
        }
        if (stopping) return;
        wake_.wait_for(lock, std::chrono::milliseconds(4), [&] { return refill_ || quit_.load(); });
    }
}

void Streamer::wait_offline() {
    std::unique_lock lock(mutex_);
    for (const auto& s : streams_) {
        if (s->closing.load(std::memory_order_acquire)) continue;
        if (!s->priming.load(std::memory_order_acquire) &&
            (s->end.load(std::memory_order_acquire) != UINT64_MAX ||
             s->written.load(std::memory_order_acquire) - s->read.load() >= s->capacity / 2)) continue;
        const core::LoadWait wait("offline audio stream", s->clip->info.name);
        refill_ = true;
        wake_.notify_one();
        filled_.wait(lock, [&] { return !refill_ || stopped_; });
        break;
    }
}

bool Stream::prepare() {
    ring.resize(static_cast<std::size_t>(capacity) * channels);
    whole_pass = next_frame == 0;
    if (clip->info.format == ClipFormat::VorbisStream) {
        std::string error;
        vorbis = std::make_unique<assets::VorbisStream>();
        if (!vorbis->open(clip->mapped->bytes(), error)) return false;
        if (next_frame > 0 && next_frame < clip->info.frames && !vorbis->seek(next_frame)) return false;
    } else if (clip->info.format != ClipFormat::WavStream) {
        int error = 0;
        decoder = opus_decoder_create(48000, static_cast<int>(channels), &error);
        if (decoder == nullptr || error != OPUS_OK) return false;
        scratch.resize(std::size_t{kOpusMaxPacketFrames} * kMaxClipChannels);
        const std::uint64_t target = next_frame + clip->preskip;
        const std::uint64_t first = target / kOpusPacket;
        const std::uint64_t from = first > kOpusPreroll ? first - kOpusPreroll : 0;
        packet = static_cast<std::uint32_t>(std::min<std::uint64_t>(from, clip->packets.size()));
        drop = static_cast<std::uint32_t>(target - from * kOpusPacket);
        whole_pass = packet == 0 && next_frame == 0;
    }
    return true;
}

Stream* Streamer::open(ClipRef clip, std::uint64_t start_frame, bool loop) JAGE_LIFETIMEBOUND {
    if (clip == nullptr) return nullptr;
    if (!thread_.joinable || quit_.load()) {
        core::emit(core::Severity::Error, "audio", "could not stream " + clip->info.name + ": streaming thread unavailable");
        return nullptr;
    }
    if ((clip->info.format == ClipFormat::VorbisStream || clip->info.format == ClipFormat::WavStream) &&
        (clip->mapped == nullptr || !clip->mapped->is_open())) return nullptr;
    auto s = std::make_unique<Stream>();
    s->channels = clip->info.channels;
    s->capacity = std::max<std::uint32_t>(clip->info.rate / 2, 4096u);
    s->loop = loop;
    s->next_frame = std::min(start_frame, clip->info.frames);
    s->clip = std::move(clip);
    s->priming.store(true, std::memory_order_relaxed);
    Stream* raw = s.get();
    const std::lock_guard lock(mutex_);
    streams_.push_back(std::move(s));
    count_.store(streams_.size(), std::memory_order_relaxed);
    return raw;
}

void Streamer::close(Stream* s) {
    if (s != nullptr) s->closing.store(true, std::memory_order_release);
}

void Streamer::collect() {}

std::size_t Streamer::count() const { return count_.load(std::memory_order_relaxed) + generators_running(*feed_); }

bool clip_read_samples(const Clip& clip, std::uint64_t offset, std::uint32_t frames, float* out, std::string& error) {
    if (clip.pending != nullptr) { error = "the clip is still being made"; return false; }
    if (out == nullptr || frames == 0) return true;
    const std::uint32_t ch = clip.info.channels;
    if (!clip.parts.empty()) {
        std::vector<float> one(frames);
        for (std::uint32_t c = 0; c < ch; ++c) {
            if (!clip_read_samples(*clip.parts[c], offset, frames, one.data(), error)) return false;
            interleave(one, c, ch, out);
        }
        return true;
    }
    if (ch == 0 || ch > kMaxClipChannels) { error = "audio clip: invalid channel count"; return false; }
    std::memset(out, 0, static_cast<std::size_t>(frames) * ch * sizeof(float));
    if (offset >= clip.info.frames) return true;
    const std::uint32_t want = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, clip.info.frames - offset));
    if (clip.info.format == ClipFormat::WavStream) {
        if (clip.mapped == nullptr || !clip.mapped->is_open()) { error = "audio clip: missing mapped wav stream"; return false; }
        if (clip.channel >= 0) (void)assets::decode_wav_channel(clip.mapped->bytes(), clip.wav_layout, offset, want, out, static_cast<std::uint32_t>(clip.channel));
        else (void)assets::decode_wav_frames(clip.mapped->bytes(), clip.wav_layout, offset, want, out, ch);
        return true;
    }
    if (clip.info.format == ClipFormat::VorbisStream) {
        if (clip.mapped == nullptr || !clip.mapped->is_open()) { error = "audio clip: missing mapped vorbis stream"; return false; }
        assets::VorbisStream vs;
        if (!vs.open(clip.mapped->bytes(), error)) return false;
        if (offset > 0 && !vs.seek(offset)) { error = "vorbis: seek failed"; return false; }
        std::uint32_t done = 0;
        while (done < want) {
            float* const to = out + static_cast<std::size_t>(done) * ch;
            const std::uint32_t got = clip.channel >= 0 ? vs.read_channel(to, want - done, static_cast<std::uint32_t>(clip.channel)) : vs.read(to, want - done, ch);
            if (got == 0) break;
            done += got;
        }
        return true;
    }
    if (clip.info.format == ClipFormat::Opus) {
        assets::AudioClip pcm;
        if (!clip_samples(clip, pcm, error)) return false;
        for (std::uint32_t f = 0; f < want; ++f) {
            for (std::uint32_t c = 0; c < ch; ++c) {
                const std::size_t idx = (static_cast<std::size_t>(offset) + f) * ch + c;
                out[static_cast<std::size_t>(f) * ch + c] = idx < pcm.samples.size() ? pcm.samples[idx] : 0.0f;
            }
        }
        return true;
    }
    std::uint64_t frame = offset;
    ImaState ima[2]{};
    bool valid = false;
    (void)read_memory(clip, frame, ima, valid, out, want, false);
    return true;
}

bool clip_samples(const Clip& clip, assets::AudioClip& out, std::string& error) {
    if (clip.pending != nullptr) { error = "the clip is still being made"; return false; }
    out.sample_rate = clip.info.rate;
    out.channels = static_cast<std::uint16_t>(clip.info.channels);
    if (!clip.parts.empty()) {
        out.samples.clear();
        for (std::uint32_t c = 0; c < clip.info.channels; ++c) {
            assets::AudioClip one;
            if (!clip_samples(*clip.parts[c], one, error)) return false;
            if (c == 0) out.samples.assign(one.samples.size() * clip.info.channels, 0.0f);
            interleave(one.samples, c, clip.info.channels, out.samples.data());
        }
        return true;
    }
    if (clip.info.format == ClipFormat::Opus) {
        assets::AudioBlob blob;
        blob.format = assets::AudioFormat::Opus;
        blob.sample_rate = clip.info.rate;
        blob.channels = static_cast<std::uint16_t>(clip.info.channels);
        blob.frames = static_cast<std::uint32_t>(clip.info.frames);
        blob.bytes = clip.data;
        return assets::decode_audio_blob(blob, out, error);
    }
    if (clip.info.format == ClipFormat::WavStream || clip.info.format == ClipFormat::VorbisStream) {
        if (clip.info.frames > static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) { error = "audio clip: too many frames"; return false; }
        out.samples.assign(static_cast<std::size_t>(clip.info.frames) * clip.info.channels, 0.0f);
        return clip_read_samples(clip, 0, static_cast<std::uint32_t>(clip.info.frames), out.samples.data(), error);
    }
    out.samples.assign(static_cast<std::size_t>(clip.info.frames) * clip.info.channels, 0.0f);
    std::uint64_t frame = 0;
    ImaState ima[2]{};
    bool valid = false;
    (void)read_memory(clip, frame, ima, valid, out.samples.data(), static_cast<std::uint32_t>(clip.info.frames), false);
    return true;
}

namespace {
std::atomic<std::uint64_t> g_derived_at_load{0};
std::atomic<std::uint64_t> g_encoder_thread{0};
std::atomic<std::int64_t> g_worker_delay_ns{0};

// The clip worker: one thread, started on the first derive, that runs the derives in the order they were asked for; it lives with the process.
class ClipWorker {
public:
    explicit ClipWorker(bool fail_start) : fail_start_(fail_start) {}
    void post(std::function<void()> job) {
        std::unique_lock lock(mutex_);
        if (!tried_) {
            tried_ = true;
            started_ = !fail_start_ && platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, &ClipWorker::main, this, thread_);
            if (!started_) core::emit(core::Severity::Warning, "audio", "the clip worker thread did not start: clip loads fail on frame threads and run on the caller elsewhere");
        }
        if (!started_ || stopping_) {
            lock.unlock();
            job();
            return;
        }
        jobs_.emplace_back(std::move(job));  // with the confinement of the thread that asks
        wake_.notify_one();
    }
    void hold(bool on) {
        {
            const std::lock_guard lock(mutex_);
            held_ = on;
        }
        if (!on) wake_.notify_all();
    }
    // Runs the jobs asked for so far and joins the thread; the worker takes no job after it.
    void stop() {
        bool started = false;
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
            held_ = false;
            started = started_;
        }
        wake_.notify_all();
        if (started) platform::join_thread(thread_);
    }
private:
    static void main(void* self) { static_cast<ClipWorker*>(self)->run(); }
    void run() {
        platform::set_current_thread_name("jage-clips");
        for (;;) {
            platform::Carried<std::function<void()>> job;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return (!held_ && !jobs_.empty()) || stopping_; });
                if (jobs_.empty()) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            if (const std::int64_t delay = g_worker_delay_ns.load(std::memory_order_relaxed); delay > 0) platform::sleep_ns(delay);
            job.run([](std::function<void()>& f) { f(); });
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<platform::Carried<std::function<void()>>> jobs_;
    platform::ThreadHandle thread_{};
    bool fail_start_ = false, tried_ = false, started_ = false, stopping_ = false, held_ = false;
};
std::atomic<ClipWorker*> g_worker{nullptr};
ClipWorker& clip_worker() {
    ClipWorker* w = g_worker.load(std::memory_order_acquire);
    if (w != nullptr) return *w;
    auto* made = new ClipWorker(false);
    if (g_worker.compare_exchange_strong(w, made, std::memory_order_acq_rel)) return *made;
    delete made;
    return *w;
}

std::shared_ptr<Clip> make_pending_shell(std::string name, const ClipInfo& facts) {
    auto c = std::make_shared<Clip>();
    c->info.rate = facts.rate;
    c->info.channels = facts.channels;
    c->info.frames = facts.frames;
    c->info.name = std::move(name);
    c->pending = std::make_shared<ClipPending>();
    return c;
}

void post_pending_make(const std::shared_ptr<Clip>& c, std::function<ClipRef(std::string& error, bool& encoded, ClipPending& pending)> make) {
    clip_worker().post([pending = c->pending, make = std::move(make), name = c->info.name] {
        std::string error;
        bool encoded = false;
        ClipRef made;
        if (core::on_frame_thread()) error = "clip worker unavailable";
        else {
            const core::LoadWait held("audio clip", name);
            made = make(error, encoded, *pending);
        }
        if (encoded) {
            g_derived_at_load.fetch_add(1, std::memory_order_relaxed);
            g_encoder_thread.store(platform::current_thread_id(), std::memory_order_relaxed);
        }
        const bool failed = made == nullptr;
        const std::string err_copy = failed ? error : std::string();
        std::string shown = name;
        {
            const std::lock_guard lock(pending->mutex);
            if (!pending->resolved_name.empty()) shown = pending->resolved_name;
            pending->clip = std::move(made);
            pending->error = std::move(error);
            pending->done = true;
            pending->finished.notify_all();
        }
        if (failed)
            core::emit(core::Severity::Warning, "audio", "clip " + shown + ": " + (err_copy.starts_with("cannot read ") || err_copy.starts_with("key not in") ? err_copy : "decode failed: " + err_copy));
    });
}

// A clip whose `make` runs on the worker; the encode is counted with its thread when `encoded` says one ran.
ClipRef pending_clip(std::string name, const ClipInfo& facts, std::function<ClipRef(std::string& error, bool& encoded, ClipPending& pending)> make) {
    auto c = make_pending_shell(std::move(name), facts);
    post_pending_make(c, std::move(make));
    return c;
}

// The folder above a file that holds project.json, or "".
std::string project_root_of(std::string_view path) {
    for (std::string dir(platform::parent_path(path)); !dir.empty() && dir != platform::parent_path(dir); dir = std::string(platform::parent_path(dir)))
        if (platform::exists(platform::join(dir, "project.json"))) return dir;
    return {};
}

std::string policy_text(const ClipPolicy& p) {
    const char* memory = p.memory_format == ClipFormat::Pcm16 ? "pcm16" : p.memory_format == ClipFormat::Float32 ? "float32" : p.memory_format == ClipFormat::Opus ? "opus" : "adpcm";
    char seconds[32];
    std::snprintf(seconds, sizeof seconds, "%.6g", p.stream_seconds);
    return std::string(memory) + " " + seconds + " " + std::to_string(p.opus_bitrate) + " " + std::to_string(assets::kAudioEncoderVersion);
}

bool parse_key(std::string_view hex, core::Sha256& out) {
    if (hex.size() != 64) return false;
    auto nibble = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nibble(hex[2 * i]), lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.bytes[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return true;
}

struct ClipTable {
    std::string policy;
    std::map<std::string, core::Sha256, std::less<>> keys;
    std::set<std::string, std::less<>> sources;  // Ogg files the build shipped as they are
    ClipHeaders playback;
};

assets::AudioHeader audio_header(const core::json::Value& fields) {
    const auto number = [&](std::string_view key) -> std::uint64_t {
        const auto* v = fields.find(key);
        return v && v->type() == core::json::Type::Int && v->as_int() > 0 ? v->as_uint() : 0;
    };
    const auto rate = number("sample_rate"), channels = number("channels"), frames = number("frames");
    if (!rate || !channels || !frames || rate > UINT32_MAX || channels > UINT16_MAX || frames > UINT32_MAX) return {};
    return {static_cast<std::uint32_t>(rate), static_cast<std::uint16_t>(channels), frames};
}

// A built game's clip table and its sealed parts, read again when the mounted tree grows.
std::shared_ptr<const ClipTable> clip_table(const std::string& root) {
    struct Slot { std::weak_ptr<const platform::MountedTree> tree; std::uint64_t revision = 0; std::shared_ptr<const ClipTable> table; };
    static std::mutex mutex;
    static auto* slots = new std::map<std::string, Slot, std::less<>>();
    const platform::detail::MountHit hit = platform::detail::mounted(platform::join(root, kClipTablePath));
    if (!hit) return nullptr;
    const std::lock_guard lock(mutex);
    const std::uint64_t revision = hit.tree->revision();
    if (const auto it = slots->find(root); it != slots->end() && it->second.tree.lock() == hit.tree && it->second.revision == revision) return it->second.table;
    Slot& slot = (*slots)[root];
    slot = Slot{hit.tree, revision, nullptr};
    auto table = std::make_shared<ClipTable>();
    bool any = false;
    for (const std::string& file : assets::part_files(root, kClipTablePath)) {
        std::string text;
        core::json::Value doc;
        core::json::ParseError pe;
        if (!platform::read_text(file, text)) continue;
        if (!core::json::parse(text, doc, pe) || doc.type() != core::json::Type::Object) continue;
        std::string policy;
        if (const core::json::Value* p = doc.find("policy"); p != nullptr && p->type() == core::json::Type::String) policy = p->as_string();
        if (any && policy != table->policy) { core::emit(core::Severity::Error, "audio", file + " was made under policy " + policy + ", not " + table->policy + ": its clips derive at their load"); continue; }
        std::map<std::string, core::Sha256, std::less<>> keys;
        std::set<std::string, std::less<>> shipped;
        if (const core::json::Value* clips = doc.find("clips"); clips != nullptr && clips->type() == core::json::Type::Object)
            for (const auto& [name, key] : clips->as_object()) if (core::Sha256 k; key.type() == core::json::Type::String && parse_key(key.as_string(), k)) keys.emplace(name, k);
        if (const core::json::Value* sources = doc.find("sources"); sources != nullptr && sources->type() == core::json::Type::Array)
            for (const core::json::Value& name : sources->as_array()) if (name.type() == core::json::Type::String) shipped.insert(name.as_string());
        // a part that names a clip the table already has is refused whole, as the other tables refuse one
        const auto twice = std::ranges::find_if(keys, [&](const auto& k) { return table->keys.contains(k.first) || table->sources.contains(k.first); });
        const auto twice_source = std::ranges::find_if(shipped, [&](const std::string& f) { return table->keys.contains(f) || table->sources.contains(f); });
        if (twice != keys.end() || twice_source != shipped.end()) {
            core::emit(core::Severity::Error, "audio", file + " names " + (twice != keys.end() ? twice->first : *twice_source) + " a second time: its clips derive at their load");
            continue;
        }
        table->policy = policy;
        any = true;
        if (const auto* facts = doc.find("playback"); facts && facts->type() == core::json::Type::Object) {
            for (const auto& [name, fields] : facts->as_object()) {
                if (!keys.contains(name) && !shipped.contains(name)) continue;
                const auto header = audio_header(fields);
                if (header.frames && clip_channels(header.channels) == header.channels) table->playback.emplace(name, header);
            }
        }
        table->keys.merge(keys);
        table->sources.merge(shipped);
    }
    if (any) slot.table = std::move(table);
    return slot.table;
}

assets::AudioTarget clip_target(double seconds, const ClipPolicy& policy) {
    assets::AudioTarget t;
    const bool stream = !policy.keep_in_memory && seconds > policy.stream_seconds;
    t.format = stream ? assets::AudioFormat::Opus : policy.memory_format == ClipFormat::Pcm16 ? assets::AudioFormat::Pcm16 : policy.memory_format == ClipFormat::Float32 ? assets::AudioFormat::Float32 : assets::AudioFormat::AdpcmIma;
    t.bitrate = policy.opus_bitrate;
    return t;
}

std::string relative_to_root(std::string_view root, std::string_view path) {
    std::string rel(path.substr(std::min(path.size(), root.size())));
    while (!rel.empty() && (rel.front() == '/' || rel.front() == '\\')) rel.erase(rel.begin());
    std::replace(rel.begin(), rel.end(), '\\', '/');
    return rel;
}
}  // namespace

std::uint64_t clips_derived_at_load() noexcept { return g_derived_at_load.load(std::memory_order_relaxed); }

std::string clip_table_json(const ClipPolicy& policy, const std::map<std::string, core::Sha256, std::less<>>& clips,
                            const std::set<std::string, std::less<>>& sources, const ClipHeaders& playback) {
    core::json::Object keys;
    for (const auto& [file, key] : clips) keys.emplace_back(file, core::json::Value(key.hex()));
    core::json::Array shipped;
    for (const std::string& file : sources) shipped.emplace_back(core::json::Value(file));
    core::json::Object facts;
    for (const auto& [file, h] : playback)
        facts.emplace_back(file, core::json::Object{{"frames", h.frames}, {"channels", static_cast<int>(h.channels)}, {"sample_rate", static_cast<std::int64_t>(h.sample_rate)}});
    core::json::Object o;
    o.emplace_back("format", core::json::Value("jage-clips"));
    o.emplace_back("version", 3);
    o.emplace_back("policy", core::json::Value(policy_text(policy)));
    o.emplace_back("clips", core::json::Value(std::move(keys)));
    o.emplace_back("sources", core::json::Value(std::move(shipped)));
    o.emplace_back("playback", std::move(facts));
    return core::json::write(core::json::Value(std::move(o))) + "\n";
}

bool clip_table_has(std::string_view root, std::string_view rel_asset_path) {
    if (root.empty() || rel_asset_path.empty()) return false;
    const std::shared_ptr<const ClipTable> table = clip_table(std::string(root));
    if (table == nullptr) return false;
    const std::string rel(rel_asset_path);
    const std::string full = rel.starts_with("assets/") ? rel : "assets/" + rel;
    return table->keys.contains(full) || table->sources.contains(full) || table->keys.contains(rel) || table->sources.contains(rel);
}

namespace {
// The derivation's input key. A source of more than two channels has one of its own: a cache may hold a stereo fold of it by another rule.
core::Sha256 clip_input(const core::Sha256& source, std::uint32_t channels) {
    return channels <= 2 ? source : core::sha256(std::string_view(source.hex() + " wave order, beds"));
}

// The one derivation of a clip file, the build's and the load's: decoded, a bed or a fold to two channels, the policy's target, through `cache`.
bool derive_clip(std::span<const std::uint8_t> bytes, const core::Sha256& source, const ClipPolicy& policy, assets::DerivationCache& cache, core::Sha256& key, assets::AudioBlob& blob, std::string& error) {
    assets::AudioClip pcm;
    if (!assets::decode_audio(bytes, pcm, error)) return false;
    const assets::AudioClip mixed = downmix(pcm);
    const assets::AudioTarget t = clip_target(mixed.seconds(), policy);
    // the downmix is relaxed code: its key carries the cache's floating-point configuration
    const core::Sha256 input = cache.relaxed_key(clip_input(source, pcm.channels));
    if (!assets::derive_audio(cache, mixed, input, t, blob, error)) return false;
    key = assets::audio_derivation_key(input, t);
    return true;
}

std::mutex& load_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
}  // namespace

bool derive_clip_file(std::string_view path, const ClipPolicy& policy, assets::DerivationCache& cache, core::Sha256& key, std::string& error, assets::AudioHeader* playback) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    assets::AudioBlob blob;
    if (!derive_clip(bytes, core::sha256(bytes), policy, cache, key, blob, error)) return false;
    if (playback) *playback = {blob.sample_rate, blob.channels, blob.frames};
    return true;
}

bool clip_load_type(const core::json::Value& settings, ClipLoadType& out, std::string& error) {
    out = ClipLoadType::DecompressOnLoad;
    const core::json::Value* v = settings.type() == core::json::Type::Object ? settings.find("load_type") : nullptr;
    if (v == nullptr) return true;
    const std::string_view name = v->type() == core::json::Type::String ? std::string_view(v->as_string()) : std::string_view();
    if (name == "decompress_on_load") return true;
    if (name == "compressed_in_memory") { out = ClipLoadType::CompressedInMemory; return true; }
    if (name == "streaming") { out = ClipLoadType::Streaming; return true; }
    error = "load_type is not decompress_on_load, compressed_in_memory or streaming";
    return false;
}

bool clip_settings(const core::json::Value& settings, ClipPolicy& policy, ClipLoadType& load, std::string& error) {
    if (!clip_load_type(settings, load, error)) return false;
    if (const auto* keep = settings.find("keep_in_memory")) {
        if (keep->type() != core::json::Type::Bool) { error = "keep_in_memory is not a boolean"; return false; }
        policy.keep_in_memory |= keep->as_bool();
    }
    if (policy.keep_in_memory) load = ClipLoadType::DecompressOnLoad;
    return true;
}

bool check_source_clip(std::string_view path, std::string& error, assets::AudioHeader* playback) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    assets::AudioHeader header;
    if (bytes.size() < 4 || std::memcmp(bytes.data(), "OggS", 4) != 0) { error = "its load type plays an Ogg Vorbis file as it is, and this is none"; return false; }
    if (!assets::probe_audio(bytes, header, error)) return false;
    if (header.channels == 0 || header.channels > kMaxClipChannels) { error = "its load type plays an Ogg of one or two channels as it is, and this has " + std::to_string(header.channels); return false; }
    if (playback) *playback = header;
    return true;
}

void post_clip_job(std::function<void()> job) { clip_worker().post(std::move(job)); }

void restart_clip_worker_for_test(bool fail_start) {
    ClipWorker* replaced = g_worker.exchange(new ClipWorker(fail_start), std::memory_order_acq_rel);
    if (replaced == nullptr) return;
    replaced->stop();
    delete replaced;
}

void hold_clip_worker_for_test(bool hold) {
    clip_worker().hold(hold);
}

void delay_clip_worker_for_test(std::int64_t ns) { g_worker_delay_ns.store(ns, std::memory_order_relaxed); }

std::uint64_t clip_encoder_thread() noexcept { return g_encoder_thread.load(std::memory_order_relaxed); }

ClipState clip_state(const Clip& clip) noexcept {
    if (clip.pending == nullptr) return ClipState::Ready;
    const std::lock_guard lock(clip.pending->mutex);
    return !clip.pending->done ? ClipState::Pending : clip.pending->clip != nullptr ? ClipState::Ready : ClipState::Failed;
}

ClipRef settled_clip(const ClipRef& clip) {
    if (clip == nullptr || clip->pending == nullptr) return clip;
    const std::lock_guard lock(clip->pending->mutex);
    if (!clip->pending->done || clip->pending->clip == nullptr) return nullptr;
    // the ids a handle or a document gave the pending clip go with the made one
    Clip& made = const_cast<Clip&>(*clip->pending->clip);
    if (made.info.asset == 0) made.info.asset = clip->info.asset;
    if (made.info.runtime_id == 0) made.info.runtime_id = clip->info.runtime_id;
    return clip->pending->clip;
}

std::string pending_clip_name(const Clip& clip) {
    if (clip.pending != nullptr) {
        const std::lock_guard lock(clip.pending->mutex);
        if (clip.pending->done && clip.pending->clip != nullptr && !clip.pending->clip->info.name.empty()) return clip.pending->clip->info.name;
        if (!clip.pending->resolved_name.empty()) return clip.pending->resolved_name;
    }
    return clip.info.name;
}

bool wait_clip(ClipRef& clip, std::string& error) {
    if (clip == nullptr) return false;
    if (clip->pending == nullptr) return true;
    if (clip_state(*clip) == ClipState::Pending) {
        const core::LoadWait held("audio clip", pending_clip_name(*clip));
        std::unique_lock lock(clip->pending->mutex);
        clip->pending->finished.wait(lock, [&] { return clip->pending->done; });
    }
    {
        const std::lock_guard lock(clip->pending->mutex);
        if (clip->pending->clip == nullptr) { error = clip->pending->error; return false; }
    }
    clip = settled_clip(clip);
    return clip != nullptr;
}

namespace {
// An Ogg Vorbis file as a clip streamed from its bytes: its headers read, its packets decoded on the streamer thread.
ClipRef vorbis_stream_clip(std::shared_ptr<platform::MappedFile> mapped, std::string name, std::string& error) {
    assets::VorbisStream vs;
    if (!vs.open(mapped->bytes(), error)) return nullptr;
    std::array<float, 64> probe{};
    if (vs.read(probe.data(), 64, 1) == 0) {
        error = "vorbis: stream decoded no samples";
        return nullptr;
    }
    auto c = std::make_shared<Clip>();
    c->info.name = std::move(name);
    c->info.format = ClipFormat::VorbisStream;
    c->info.rate = vs.sample_rate();
    c->info.channels = clip_channels(vs.channels());
    c->info.frames = vs.frames();
    c->info.bytes = mapped->bytes().size();
    c->mapped = std::move(mapped);
    if (assets::audio_bed(c->info.channels)) return stream_bed(*c, c->info.channels);
    return c;
}

ClipInfo source_facts(const assets::AudioHeader& h) {
    ClipInfo f;
    f.channels = clip_channels(h.channels);
    f.rate = h.sample_rate;
    f.frames = h.frames;
    return f;
}

// What the derived clip will say: its channels as it plays, an Opus stream at 48 kHz.
ClipInfo derived_facts(const assets::AudioHeader& h, const ClipPolicy& policy) {
    ClipInfo f = source_facts(h);
    if (clip_target(h.seconds(), policy).format == assets::AudioFormat::Opus && h.sample_rate != 48000 && h.sample_rate != 0) {
        f.frames = static_cast<std::uint64_t>(static_cast<double>(h.frames) * 48000 / h.sample_rate);
        f.rate = 48000;
    }
    return f;
}
}  // namespace

namespace {
template <class Check>
bool through_root(std::string_view project, const Check& check) {
    const std::shared_ptr<const platform::ResolvedRoot> held = project_root();
    if (held != nullptr && platform::normalize(held->as_given()) == platform::normalize(project)) return check(*held);
    const platform::ResolvedRoot root{std::string(project)};
    return check(root);
}
}  // namespace

bool project_asset_file(std::string_view project, std::string_view relative, std::string& full, std::string& error) {
    return through_root(project, [&](const platform::ResolvedRoot& root) { return assets::project_file(root, relative, full, error); });
}
bool project_manifest_file(std::string_view project, std::string& full, std::string& error) {
    return through_root(project, [&](const platform::ResolvedRoot& root) { return assets::manifest_file(root, full, error); });
}

namespace {
// A project's asset manifest, parsed again when its content changed; a built game's with its sealed parts, again when its mount grew.
std::shared_ptr<const assets::Manifest> project_manifest(std::string_view project, std::string& error) {
    struct Parsed { std::uint64_t hash = 0; std::shared_ptr<const assets::Manifest> manifest; };
    static auto* manifests = new std::map<std::string, Parsed, std::less<>>();
    std::string file;
    if (!project_manifest_file(project, file, error)) return nullptr;
    const bool fixed = !platform::read_only_root(file).empty();
    // one reader at a time: a load that comes while prepare_clip_loads reads waits for it and reads nothing twice
    static auto* reading = new std::mutex();
    const std::lock_guard one(*reading);
    std::shared_ptr<const assets::Manifest> manifest;
    std::uint64_t hash = fixed ? platform::mount_revision(file) : 0;
    {
        const std::lock_guard lock(load_mutex());
        if (const auto it = manifests->find(file); it != manifests->end() && fixed && it->second.hash == hash) manifest = it->second.manifest;
    }
    if (manifest == nullptr && !fixed) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(file, bytes)) { error = "no manifest at " + file; return nullptr; }
        hash = core::xxh64(bytes.data(), bytes.size());
        const std::lock_guard lock(load_mutex());
        if (const auto it = manifests->find(file); it != manifests->end() && it->second.hash == hash) manifest = it->second.manifest;
    }
    if (manifest == nullptr) {
        auto loaded = std::make_shared<assets::Manifest>();
        if (!loaded->load(file)) { error = "no manifest at " + file; return nullptr; }
        std::vector<std::string> taken;
        if (std::string refused; fixed && !assets::add_manifest_parts(platform::parent_path(file), *loaded, taken, refused)) core::emit(core::Severity::Error, "audio", refused);
        manifest = loaded;
        const std::lock_guard lock(load_mutex());
        (*manifests)[file] = Parsed{hash, manifest};
    }
    return manifest;
}
}  // namespace

namespace {
bool source_settings(const std::string& root, const std::string& rel, const assets::ManifestEntry* entry, bool looked_up,
                     ClipPolicy& policy, ClipLoadType& load, std::string& error) {
    std::shared_ptr<const assets::Manifest> manifest;
    std::string ignored;
    if (!looked_up && !root.empty() && rel.starts_with("assets/") && (manifest = project_manifest(root, ignored)) != nullptr) entry = manifest->find_path(std::string_view(rel).substr(7));
    return entry == nullptr || clip_settings(entry->settings, policy, load, error);
}

ClipRef load_clip(std::string_view path, ClipPolicy policy, const assets::ManifestEntry* entry, bool looked_up, std::string& error) {
    const core::LoadWait held("audio clip", platform::file_name(path));
    // the project's derivation cache when the file sits in one, else the user cache
    const std::string root = project_root_of(path);
    const std::string dir = root.empty() ? platform::join(platform::engine_cache_directory(), "derived") : platform::join(platform::join(root, "cache"), "derived");
    // a built game's packs: the table names what the build derived; a source project never reads it, its edits key the cache anew
    const bool built = !root.empty() && !platform::read_only_root(dir).empty();
    const std::string rel = root.empty() ? std::string(path) : relative_to_root(root, path);
    if (built && policy.keep_in_memory) return load_clip_file_async(path, policy);
    const std::string memo = rel + "\n" + policy_text(policy);
    if (built) {
        const std::shared_ptr<const ClipTable> table = clip_table(root);
        if (table != nullptr && table->policy == policy_text(policy)) {
            // an Ogg the build shipped as it is: streamed from its own bytes, nothing decoded or encoded at the load
            if (table->sources.contains(rel)) {
                auto mapped = std::make_shared<platform::MappedFile>();
                if (!mapped->open(path)) { error = "cannot read " + std::string(path); return nullptr; }
                return vorbis_stream_clip(std::move(mapped), std::string(platform::file_name(path)), error);
            }
            if (const auto it = table->keys.find(rel); it != table->keys.end()) {
                assets::DerivationCache cache(dir);
                std::vector<std::uint8_t> bytes;
                assets::AudioBlob blob;
                if (cache.read(it->second, bytes) && assets::deserialize_audio_blob(bytes, blob)) return make_clip(std::move(blob), platform::file_name(path), error);
            }
        }
    }
    static auto* derived = new std::map<std::string, std::weak_ptr<const Clip>, std::less<>>();
    static auto* warned = new std::set<std::string, std::less<>>();
    if (built) {
        // the build left it out: read, probed, hashed and derived on the worker, once per clip and process
        const std::lock_guard lock(load_mutex());
        if (const auto it = derived->find(memo); it != derived->end())
            if (ClipRef alive = it->second.lock(); alive != nullptr && clip_state(*alive) != ClipState::Failed) return alive;
        if (warned->insert(rel).second)
            core::emit(core::Severity::Warning, "audio", "clip " + rel + " is not in the build's clip table: derived on a worker at its load, silent until it is made");
        ClipRef c = pending_clip(std::string(platform::file_name(path)), ClipInfo{}, [file = std::string(path), dir, policy](std::string& e, bool& encoded, ClipPending& pending) -> ClipRef {
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(file, bytes)) { e = "cannot read " + file; return nullptr; }
            assets::AudioHeader header;
            if (!assets::probe_audio(bytes, header, e)) return nullptr;
            {
                const std::lock_guard facts_lock(pending.mutex);
                pending.facts = derived_facts(header, policy);
                pending.probed = true;
            }
            assets::DerivationCache cache(dir);
            const std::uint64_t hits = cache.hits();
            core::Sha256 key;
            assets::AudioBlob blob;
            if (!derive_clip(bytes, core::sha256(bytes), policy, cache, key, blob, e)) return nullptr;
            encoded = cache.hits() == hits;
            return make_clip(std::move(blob), platform::file_name(file), e);
        });
        (*derived)[memo] = c;
        return c;
    }
    // a source run: an Ogg its load type plays as it is streams from the file, as in the build
    ClipLoadType load = ClipLoadType::DecompressOnLoad;
    if (!source_settings(root, rel, entry, looked_up, policy, load, error)) return nullptr;
    if (load != ClipLoadType::DecompressOnLoad) {
        auto mapped = std::make_shared<platform::MappedFile>();
        if (!mapped->open(path)) { error = "cannot read " + std::string(path); return nullptr; }
        if (mapped->bytes().size() >= 4 && std::memcmp(mapped->bytes().data(), "OggS", 4) == 0) return vorbis_stream_clip(std::move(mapped), std::string(platform::file_name(path)), error);
    }
    // the source read and hashed here, a derivation the cache holds made at once, only a miss derived on the worker
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return nullptr; }
    assets::AudioHeader header;
    if (!assets::probe_audio(bytes, header, error)) return nullptr;
    const core::Sha256 source = core::sha256(bytes);
    if (header.frames != 0 && std::abs(header.seconds() - static_cast<double>(policy.stream_seconds)) > 0.1) {
        const auto cache = source_cache(dir);
        std::vector<std::uint8_t> cached;
        assets::AudioBlob blob;
        if (cache->read(assets::audio_derivation_key(cache->relaxed_key(clip_input(source, header.channels)), clip_target(header.seconds(), policy)), cached) && assets::deserialize_audio_blob(cached, blob))
            if (ClipRef c = make_clip(std::move(blob), platform::file_name(path), error)) return c;
    }
    return pending_clip(std::string(platform::file_name(path)), derived_facts(header, policy),
                        [file = std::string(path), bytes = std::move(bytes), source, dir, policy](std::string& e, bool& encoded, ClipPending&) -> ClipRef {
        assets::DerivationCache cache(dir);
        const std::uint64_t hits = cache.hits();
        core::Sha256 key;
        assets::AudioBlob blob;
        if (!derive_clip(bytes, source, policy, cache, key, blob, e)) return nullptr;
        encoded = cache.hits() == hits;
        return make_clip(std::move(blob), platform::file_name(file), e);
    });
}

// on a fixed clock a derive ends at its load, so the frame a clip is ready in is the same on every machine
ClipRef settled_on_fixed_clock(ClipRef clip) {
    if (clip == nullptr || clip->pending == nullptr || !scripting::fixed_clock()) return clip;
    ClipRef made = clip;
    std::string ignored;
    return wait_clip(made, ignored) ? made : clip;
}

struct PrewarmCache {
    std::mutex mutex;
    const assets::Database* database = nullptr;
    std::uint64_t generation = 0;
    std::string project;
    std::shared_ptr<const assets::Manifest> manifest;
    std::shared_ptr<const ClipTable> table;
    ClipHeaders observed;
    std::map<std::string, ClipRef, std::less<>> clips;
    std::map<std::string, ClipRef, std::less<>> files;
    std::map<std::string, SoundGroupDesc, std::less<>> groups;
    std::map<std::string, EffectChainDesc, std::less<>> chains;
    std::map<std::string, std::weak_ptr<const Clip>, std::less<>> inflight;
};
PrewarmCache& prewarm_cache() { static auto* c = new PrewarmCache(); return *c; }

// Only published data here. The table reader holds its own lock across pack reads.
ClipInfo project_facts(const PrewarmCache& pc, std::string_view project, assets::AssetId id, std::string_view path,
                       const std::optional<ClipPolicy>& policy, bool direct = false) {
    if (project.empty()) return {};
    const auto* db = pc.database && pc.database->root() == project ? pc.database : nullptr;
    const auto* table = pc.project == project ? pc.table.get() : nullptr;
    if (!table && !db) return {};
    const auto lookup = [&](const assets::Manifest& manifest) {
        return id.valid() ? manifest.find(id) : manifest.find_path(path);
    };
    if (table && pc.manifest && (!policy || table->policy == policy_text(*policy))) {
        if (const auto* entry = lookup(*pc.manifest); entry && !entry->missing) {
            const auto it = table->playback.find("assets/" + entry->path);
            if (it != table->playback.end() && (!direct || table->sources.contains(it->first))) return source_facts(it->second);
        }
    }
    if (!db) return {};
    const auto manifest = db->manifest_snapshot();
    const auto* entry = manifest ? lookup(*manifest) : nullptr;
    if (!entry || entry->missing) return {};
    const auto r = db->find(entry->id);
    if (!r || !r->imported || r->kind != assets::Kind::Audio || r->metadata.find("role")) return {};
    const auto header = audio_header(r->metadata);
    ClipLoadType type;
    std::string ignored;
    if (direct) return source_facts(header);
    ClipPolicy effective = policy.value_or(ClipPolicy{});
    if (!clip_settings(entry->settings, effective, type, ignored)) return {};
    if (type != ClipLoadType::DecompressOnLoad) return source_facts(header);
    return policy ? derived_facts(header, effective) : ClipInfo{};
}

ClipInfo file_facts(const PrewarmCache& pc, std::string_view project, std::string_view path, const std::optional<ClipPolicy>& policy) {
    if (project.empty() || !platform::is_absolute(path)) return {};
    const std::string normalized = platform::normalize(path);
    const std::string prefix = platform::join(project, "assets") + "/";
    if (!normalized.starts_with(prefix)) return {};
    return project_facts(pc, project, {}, std::string_view(normalized).substr(prefix.size()), policy, !policy);
}

std::string asset_cache_key(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy) {
    return platform::normalize(project) + "\n" + assets::AssetId{asset_id}.str() + "\n" + policy_text(policy) + (policy.keep_in_memory ? " resident" : "");
}
std::string file_cache_key(std::string_view path, const ClipPolicy& policy) {
    return platform::normalize(path) + "\n" + policy_text(policy) + (policy.keep_in_memory ? " resident" : "");
}
std::string doc_cache_key(std::string_view project, std::uint64_t asset_id) {
    return platform::normalize(project) + "\n" + assets::AssetId{asset_id}.str();
}

std::string ascii_lower_str(std::string_view text) {
    std::string out(text);
    for (char& ch : out) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
    return out;
}

bool is_audio_clip_path(std::string_view path) {
    const std::string low = ascii_lower_str(path);
    return low.ends_with(".wav") || low.ends_with(".flac") || low.ends_with(".ogg") || low.ends_with(".mp3");
}

// A pack may contain only a stream. Expand that copy on the worker for a resident request.
ClipRef packaged_clip(ClipRef clip, const ClipPolicy& policy, std::string& error) {
    if (!policy.keep_in_memory || clip == nullptr || !clip->info.streamed()) return clip;
    assets::AudioClip pcm;
    if (!clip_samples(*clip, pcm, error)) return nullptr;
    return make_clip(pcm, policy.memory_format, clip->info.name, error);
}

// Synchronous worker-side clip read, cache check and derivation (never posts back onto clip_worker).
ClipRef load_clip_on_worker(std::string_view path, ClipPolicy policy, const assets::ManifestEntry* entry, bool looked_up, std::string& error, bool& encoded, ClipPending* pending) {
    encoded = false;
    const std::string root = project_root_of(path);
    const std::string dir = root.empty() ? platform::join(platform::engine_cache_directory(), "derived") : platform::join(platform::join(root, "cache"), "derived");
    const bool built = !root.empty() && !platform::read_only_root(dir).empty();
    const std::string rel = root.empty() ? std::string(path) : relative_to_root(root, path);
    if (built) {
        const std::shared_ptr<const ClipTable> table = clip_table(root);
        if (table != nullptr && table->policy == policy_text(policy)) {
            if (table->sources.contains(rel)) {
                auto mapped = std::make_shared<platform::MappedFile>();
                if (!mapped->open(path)) { error = "cannot read " + std::string(path); return nullptr; }
                return packaged_clip(vorbis_stream_clip(std::move(mapped), std::string(platform::file_name(path)), error), policy, error);
            }
            if (const auto it = table->keys.find(rel); it != table->keys.end()) {
                assets::DerivationCache cache(dir);
                std::vector<std::uint8_t> bytes;
                assets::AudioBlob blob;
                if (cache.read(it->second, bytes) && assets::deserialize_audio_blob(bytes, blob)) return packaged_clip(make_clip(std::move(blob), platform::file_name(path), error), policy, error);
            }
        }
        static auto* warned = new std::set<std::string, std::less<>>();
        {
            const std::lock_guard lock(load_mutex());
            if (warned->insert(rel).second)
                core::emit(core::Severity::Warning, "audio", "clip " + rel + " is not in the build's clip table: derived on a worker at its load, silent until it is made");
        }
    }
    ClipLoadType load = ClipLoadType::DecompressOnLoad;
    if (!built && !source_settings(root, rel, entry, looked_up, policy, load, error)) return nullptr;
    if (load != ClipLoadType::DecompressOnLoad) {
        auto mapped = std::make_shared<platform::MappedFile>();
        if (!mapped->open(path)) { error = "cannot read " + std::string(path); return nullptr; }
        if (mapped->bytes().size() >= 4 && std::memcmp(mapped->bytes().data(), "OggS", 4) == 0) return vorbis_stream_clip(std::move(mapped), std::string(platform::file_name(path)), error);
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return nullptr; }
    assets::AudioHeader header;
    if (!assets::probe_audio(bytes, header, error)) return nullptr;
    if (pending != nullptr) {
        const std::lock_guard lock(pending->mutex);
        if (header.frames != 0) {
            pending->facts = derived_facts(header, policy);
            pending->probed = true;
        }
    }
    const core::Sha256 source = core::sha256(bytes);
    if (!built && header.frames != 0 && std::abs(header.seconds() - static_cast<double>(policy.stream_seconds)) > 0.1) {
        const auto cache = source_cache(dir);
        std::vector<std::uint8_t> cached;
        assets::AudioBlob blob;
        if (cache->read(assets::audio_derivation_key(cache->relaxed_key(clip_input(source, header.channels)), clip_target(header.seconds(), policy)), cached) && assets::deserialize_audio_blob(cached, blob))
            if (ClipRef c = make_clip(std::move(blob), platform::file_name(path), error)) return c;
    }
    assets::DerivationCache cache(dir);
    const std::uint64_t hits = cache.hits();
    core::Sha256 key;
    assets::AudioBlob blob;
    if (!derive_clip(bytes, source, policy, cache, key, blob, error)) return nullptr;
    encoded = cache.hits() == hits;
    return make_clip(std::move(blob), platform::file_name(path), error);
}

ClipRef prewarm_clip_ref_on_worker(std::string_view project, const std::shared_ptr<const assets::Manifest>& manifest, std::string_view ref, const ClipPolicy& policy) {
    if (ref.empty() || ref.starts_with("handle:")) return nullptr;
    const assets::AssetId id = assets::AssetId::parse(ref);
    std::string file, error;
    const assets::ManifestEntry* entry = nullptr;
    bool looked_up = false;
    if (id.value != 0) {
        if (ClipRef ready = find_prewarmed_clip(project, id.value, policy)) return ready;
        entry = manifest != nullptr ? manifest->find(id) : nullptr;
        looked_up = true;
        if (entry == nullptr || entry->missing || !project_asset_file(project, entry->path, file, error)) return nullptr;
    } else {
        if (!project_asset_file(project, ref, file, error)) return nullptr;
        const std::string fkey = file_cache_key(file, policy);
        PrewarmCache& pc = prewarm_cache();
        const std::lock_guard lock(pc.mutex);
        if (const auto it = pc.files.find(fkey); it != pc.files.end()) return it->second;
    }
    bool encoded = false;
    ClipRef made = load_clip_on_worker(file, policy, entry, looked_up, error, encoded, nullptr);
    if (encoded) {
        g_derived_at_load.fetch_add(1, std::memory_order_relaxed);
        g_encoder_thread.store(platform::current_thread_id(), std::memory_order_relaxed);
    }
    if (made == nullptr) return nullptr;
    if (id.value != 0) const_cast<Clip&>(*made).info.asset = id.value;
    PrewarmCache& pc = prewarm_cache();
    const std::lock_guard lock(pc.mutex);
    if (id.value != 0) pc.clips[asset_cache_key(project, id.value, policy)] = made;
    pc.files[file_cache_key(file, policy)] = made;
    return made;
}

void collect_asset_ref(const core::json::Value* val, std::vector<std::uint64_t>& out) {
    if (val == nullptr) return;
    if (val->type() == core::json::Type::String) {
        const assets::AssetId id = assets::AssetId::parse(val->as_string());
        if (id.valid()) out.push_back(id.value);
    } else if (val->is_number()) {
        const auto v = static_cast<std::uint64_t>(val->as_int());
        if (v != 0) out.push_back(v);
    }
}

}  // namespace

void bind_clip_assets(const assets::Database* database) {
    PrewarmCache& pc = prewarm_cache();
    const std::lock_guard lock(pc.mutex);
    pc.database = database;
}

void clear_clip_prewarm() {
    PrewarmCache& pc = prewarm_cache();
    const std::lock_guard lock(pc.mutex);
    ++pc.generation;
    pc.project.clear();
    pc.table.reset();
    pc.manifest.reset();
    pc.observed.clear();
    pc.clips.clear();
    pc.files.clear();
    pc.groups.clear();
    pc.chains.clear();
    pc.inflight.clear();
}

ClipRef find_prewarmed_clip(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy) {
    if (project.empty() || asset_id == 0) return nullptr;
    const std::string key = asset_cache_key(project, asset_id, policy);
    PrewarmCache& pc = prewarm_cache();
    const std::lock_guard lock(pc.mutex);
    if (const auto it = pc.clips.find(key); it != pc.clips.end()) return it->second;
    return nullptr;
}

bool find_prewarmed_group(std::string_view project, std::uint64_t asset_id, SoundGroupDesc& out) {
    if (project.empty() || asset_id == 0) return false;
    const std::string key = doc_cache_key(project, asset_id);
    PrewarmCache& pc = prewarm_cache();
    const std::lock_guard lock(pc.mutex);
    const auto it = pc.groups.find(key);
    if (it == pc.groups.end()) return false;
    out = it->second;
    return true;
}

bool find_prewarmed_chain(std::string_view project, std::uint64_t asset_id, EffectChainDesc& out) {
    if (project.empty() || asset_id == 0) return false;
    const std::string key = doc_cache_key(project, asset_id);
    PrewarmCache& pc = prewarm_cache();
    const std::lock_guard lock(pc.mutex);
    const auto it = pc.chains.find(key);
    if (it == pc.chains.end()) return false;
    out = it->second;
    return true;
}

namespace {
ClipRef request_asset(std::string_view project, std::uint64_t asset_id, std::optional<ClipPolicy> known, bool resident = false) {
    if (asset_id == 0) return nullptr;
    if (ClipRef made = runtime_clip(asset_id)) return made;
    if (project.empty()) return nullptr;
    if (known && resident) known->keep_in_memory = true;
    const std::string key = known ? asset_cache_key(project, asset_id, *known) :
        platform::normalize(project) + "\n" + assets::AssetId{asset_id}.str() + (resident ? "\nproject policy resident" : "\nproject policy");
    std::shared_ptr<Clip> shell;
    std::uint64_t generation;
    {
        PrewarmCache& pc = prewarm_cache();
        std::unique_lock lock(pc.mutex);
        if (const auto it = pc.clips.find(key); it != pc.clips.end() && it->second != nullptr) return it->second;
        if (const auto it = pc.inflight.find(key); it != pc.inflight.end()) {
            if (ClipRef alive = it->second.lock(); alive != nullptr && clip_state(*alive) != ClipState::Failed) {
                ClipRef ready = settled_clip(alive);
                lock.unlock();
                return settled_on_fixed_clock(ready != nullptr ? std::move(ready) : std::move(alive));
            }
        }
        generation = pc.generation;
        ClipInfo facts = project_facts(pc, project, assets::AssetId{asset_id}, {}, known);
        if (!facts.frames) {
            if (const auto it = pc.observed.find(key); it != pc.observed.end()) facts = source_facts(it->second);
        }
        shell = make_pending_shell(assets::AssetId{asset_id}.str(), facts);
        shell->info.asset = asset_id;
        pc.inflight[key] = shell;
    }
    post_pending_make(shell, [proj = std::string(project), asset_id, known, resident, key, generation, learn = !shell->info.frames](std::string& e, bool& encoded, ClipPending& pending) -> ClipRef {
        ClipPolicy policy = known ? *known : run_engine_desc(proj).clips;
        policy.keep_in_memory |= resident;
        if (ClipRef ready = find_prewarmed_clip(proj, asset_id, policy)) return ready;
        const std::shared_ptr<const assets::Manifest> manifest = project_manifest(proj, e);
        if (manifest == nullptr) return nullptr;
        const assets::ManifestEntry* me = manifest->find(assets::AssetId{asset_id});
        if (me == nullptr || me->missing) { e = "key not in the manifest (" + assets::AssetId{asset_id}.str() + ")"; return nullptr; }
        {
            const std::lock_guard lock(pending.mutex);
            pending.resolved_name = std::string(platform::file_name(me->path));
        }
        std::string file;
        if (!project_asset_file(proj, me->path, file, e)) return nullptr;
        ClipRef made = load_clip_on_worker(file, policy, me, true, e, encoded, &pending);
        if (made != nullptr) const_cast<Clip&>(*made).info.asset = asset_id;
        if (made && learn) {
            PrewarmCache& pc = prewarm_cache();
            const std::lock_guard lock(pc.mutex);
            if (pc.generation == generation) pc.observed[key] = {made->info.rate, static_cast<std::uint16_t>(made->info.channels), made->info.frames};
        }
        return made;
    });
    return settled_on_fixed_clock(std::move(shell));
}
}  // namespace

ClipRef load_clip_asset_async(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy) {
    return request_asset(project, asset_id, policy);
}

ClipRef load_script_asset_async(std::string_view project, std::uint64_t asset_id, bool resident) {
    const auto policy = engine().running() ? std::optional(engine().desc().clips) : loaded_clip_policy(project);
    return request_asset(project, asset_id, policy, resident);
}

ClipRef queue_clip_read(std::string_view project, std::string_view path, std::function<ClipRef(std::string&)> read) {
    ClipInfo facts;
    {
        PrewarmCache& pc = prewarm_cache();
        const std::lock_guard lock(pc.mutex);
        facts = file_facts(pc, project, path, std::nullopt);
    }
    return pending_clip(std::string(platform::file_name(path)), facts, [read = std::move(read)](std::string& error, bool&, ClipPending&) { return read(error); });
}

ClipRef load_clip_file_async(std::string_view path, const ClipPolicy& policy) {
    if (path.empty()) return nullptr;
    const std::string key = file_cache_key(path, policy);
    const std::string project = bound_project_folder();
    std::shared_ptr<Clip> shell;
    {
        PrewarmCache& pc = prewarm_cache();
        std::unique_lock lock(pc.mutex);
        if (const auto it = pc.files.find(key); it != pc.files.end() && it->second != nullptr) return it->second;
        if (const auto it = pc.inflight.find(key); it != pc.inflight.end()) {
            if (ClipRef alive = it->second.lock(); alive != nullptr && clip_state(*alive) != ClipState::Failed) {
                ClipRef ready = settled_clip(alive);
                lock.unlock();
                return settled_on_fixed_clock(ready != nullptr ? std::move(ready) : std::move(alive));
            }
        }
        shell = make_pending_shell(std::string(platform::file_name(path)), file_facts(pc, project, path, policy));
        pc.inflight[key] = shell;
    }
    post_pending_make(shell, [file = std::string(path), policy](std::string& e, bool& encoded, ClipPending& pending) -> ClipRef {
        return load_clip_on_worker(file, policy, nullptr, false, e, encoded, &pending);
    });
    return settled_on_fixed_clock(std::move(shell));
}

void prewarm_assets(std::string_view project, std::span<const std::uint64_t> ids) {
    if (project.empty() || ids.empty()) return;
    std::vector<std::uint64_t> unique;
    unique.reserve(ids.size());
    for (const std::uint64_t id : ids) if (id != 0) unique.push_back(id);
    if (unique.empty()) return;
    std::sort(unique.begin(), unique.end());
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    const bool has_running = engine().running();
    const ClipPolicy running_policy = has_running ? engine().desc().clips : ClipPolicy{};
    post_clip_job([proj = std::string(project), list = std::move(unique), has_running, running_policy] {
        std::string ignored;
        const std::shared_ptr<const assets::Manifest> manifest = project_manifest(proj, ignored);
        if (manifest == nullptr) return;
        const ClipPolicy policy = has_running ? running_policy : run_engine_desc(proj).clips;
        for (const std::uint64_t id : list) {
            const assets::ManifestEntry* me = manifest->find(assets::AssetId{id});
            if (me == nullptr || me->missing) continue;
            const std::string low = ascii_lower_str(me->path);
            if (is_audio_clip_path(low)) {
                (void)prewarm_clip_ref_on_worker(proj, manifest, assets::AssetId{id}.str(), policy);
                continue;
            }
            if (low.ends_with(".soundgroup.json")) {
                const std::string dkey = doc_cache_key(proj, id);
                {
                    PrewarmCache& pc = prewarm_cache();
                    const std::lock_guard lock(pc.mutex);
                    if (pc.groups.contains(dkey)) continue;
                }
                std::string file, text;
                core::json::Value doc;
                core::json::ParseError pe;
                if (!project_asset_file(proj, me->path, file, ignored) || !platform::read_text(file, text) || !core::json::parse(text, doc, pe)) continue;
                if (const core::json::Value* vars = doc.find("variations"); vars != nullptr && vars->type() == core::json::Type::Array) {
                    for (const core::json::Value& v : vars->as_array())
                        if (const core::json::Value* c = v.find("clip"); c != nullptr && c->type() == core::json::Type::String)
                            (void)prewarm_clip_ref_on_worker(proj, manifest, c->as_string(), policy);
                }
                SoundGroupDesc g;
                if (group_from_json(doc, proj, policy, g, ignored)) {
                    PrewarmCache& pc = prewarm_cache();
                    const std::lock_guard lock(pc.mutex);
                    pc.groups[dkey] = std::move(g);
                }
                continue;
            }
            if (low.ends_with(".effectchain.json")) {
                const std::string dkey = doc_cache_key(proj, id);
                {
                    PrewarmCache& pc = prewarm_cache();
                    const std::lock_guard lock(pc.mutex);
                    if (pc.chains.contains(dkey)) continue;
                }
                std::string file, text;
                core::json::Value doc;
                core::json::ParseError pe;
                EffectChainDesc chain;
                if (project_asset_file(proj, me->path, file, ignored) && platform::read_text(file, text) && core::json::parse(text, doc, pe) && chain_from_json(doc, chain, ignored)) {
                    if (chain.id.empty()) chain.id = me->path;
                    PrewarmCache& pc = prewarm_cache();
                    const std::lock_guard lock(pc.mutex);
                    pc.chains[dkey] = std::move(chain);
                }
                continue;
            }
            if (low.ends_with(".music.json")) {
                std::string file, text;
                core::json::Value doc;
                core::json::ParseError pe;
                if (!project_asset_file(proj, me->path, file, ignored) || !platform::read_text(file, text) || !core::json::parse(text, doc, pe)) continue;
                if (const core::json::Value* stems = doc.find("stems"); stems != nullptr && stems->type() == core::json::Type::Array) {
                    for (const core::json::Value& s : stems->as_array())
                        if (const core::json::Value* c = s.find("clip"); c != nullptr && c->type() == core::json::Type::String)
                            (void)prewarm_clip_ref_on_worker(proj, manifest, c->as_string(), policy);
                }
            }
        }
    });
}

void prewarm_document(std::string_view project, const scene::Document& doc) {
    if (project.empty()) return;
    std::vector<std::uint64_t> ids;
    for (const scene::LocalId lid : doc.all()) {
        const scene::Entity* e = doc.find(lid);
        if (e == nullptr) continue;
        if (const auto it = e->components.find("AudioSource"); it != e->components.end()) {
            collect_asset_ref(it->second.find("clip"), ids);
            collect_asset_ref(it->second.find("group"), ids);
        }
        if (const auto it = e->components.find("AudioZone"); it != e->components.end()) {
            collect_asset_ref(it->second.find("ambience"), ids);
            collect_asset_ref(it->second.find("chain"), ids);
        }
    }
    if (!ids.empty()) prewarm_assets(project, ids);
}

ClipRef load_clip_file(std::string_view path, const ClipPolicy& policy, std::string& error) { return settled_on_fixed_clock(load_clip(path, policy, nullptr, false, error)); }

ClipInfo clip_facts(const Clip& clip) {
    if (clip.pending == nullptr) return clip.info;
    const std::lock_guard lock(clip.pending->mutex);
    if (clip.pending->done && clip.pending->clip != nullptr) return clip.pending->clip->info;
    return clip.pending->probed ? clip.pending->facts : clip.info;
}

ClipRef load_clip_asset(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy, std::string& error) {
    return ClipLoadBatch{}.load(project, asset_id, policy, error);
}

ClipRef ClipLoadBatch::load(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy, std::string& error) {
    if (manifest_ == nullptr || project_ != project) {
        manifest_ = project_manifest(project, error);
        if (manifest_ == nullptr) return nullptr;
        project_ = project;
    }
    const assets::ManifestEntry* e = manifest_->find(assets::AssetId{asset_id});
    if (e == nullptr || e->missing) { error = "key not in the manifest (" + assets::AssetId{asset_id}.str() + ")"; return nullptr; }
    std::string file;
    if (!project_asset_file(project, e->path, file, error)) return nullptr;
    ClipRef loaded = load_clip(file, policy, e, true, error);
    if (loaded == nullptr) {
        const std::string detail = error.empty() ? std::string("decode failed") : error.starts_with("cannot read ") ? error : "decode failed: " + error;
        error = e->path + ": " + detail;
        return nullptr;
    }
    return settled_on_fixed_clock(std::move(loaded));
}

bool clip_source_file(std::string_view project, std::string_view ref, std::string& file, std::string& error) {
    const assets::AssetId id = assets::AssetId::parse(ref);
    if (!id.valid()) return project_asset_file(project, ref, file, error);
    const std::shared_ptr<const assets::Manifest> manifest = project_manifest(project, error);
    const assets::ManifestEntry* e = manifest != nullptr ? manifest->find(id) : nullptr;
    if (e == nullptr) {
        if (manifest != nullptr) error = "key not in the manifest (" + id.str() + ")";
        return false;
    }
    return project_asset_file(project, e->path, file, error);
}

void prepare_clip_loads() {
    PrewarmCache& pc = prewarm_cache();
    std::uint64_t generation;
    {
        const std::lock_guard lock(pc.mutex);
        generation = pc.generation;
    }
    const std::string project = project_folder();
    if (project.empty()) return;
    std::string ignored;
    const auto manifest = project_manifest(project, ignored);
    // the root as a load of one of the project's assets names it
    const std::string root = project_root_of(platform::join(platform::join(project, "assets"), "a"));
    if (root.empty()) return;
    const std::string dir = platform::join(platform::join(root, "cache"), "derived");
    if (const auto mount = platform::detail::mounted(dir)) {
        const std::shared_ptr<const ClipTable> table = clip_table(root);
        if (table == nullptr || mount.root != platform::normalize(root)) return;
        {
            const std::lock_guard lock(pc.mutex);
            if (pc.generation != generation) return;
            pc.project = project;
            pc.manifest = manifest;
            pc.table = table;
        }
        if (table->keys.size() + table->sources.size() > platform::MountedTree::kPrefetchLimit) return;
        std::vector<std::string> paths(table->sources.begin(), table->sources.end());
        const assets::DerivationCache cache(dir);
        for (const auto& [path, key] : table->keys) paths.push_back(relative_to_root(root, cache.path_of(key)));
        if (!paths.empty()) mount.tree->prefetch(paths);
    } else {
        std::string resolved;
        if (through_root(project, [&](const platform::ResolvedRoot& held) { return held.inside("cache/derived", resolved, ignored); }) && platform::is_directory(resolved))
            prepare_source_cache(project, std::move(resolved));
    }
}


namespace {
std::string normalized_basename(std::string_view path) {
    std::string p(path);
    std::replace(p.begin(), p.end(), '\\', '/');
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    const std::size_t slash = p.rfind('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}
}  // namespace

ClipRef load_runtime_clip_file(std::string_view path, const ClipPolicy& policy, std::string& error) {
    error.clear();
    if (path.empty()) { error = "audio clip path is empty"; return nullptr; }
    const core::LoadWait held("audio clip", normalized_basename(path));
    if (platform::is_directory(path)) { error = "cannot read directory as audio file: " + std::string(path); return nullptr; }
    auto mapped = std::make_shared<platform::MappedFile>();
    if (!mapped->open(path)) { error = "cannot open audio file: " + std::string(path); return nullptr; }
    const std::span<const std::uint8_t> bytes = mapped->bytes();
    if (bytes.empty()) { error = "audio file is empty"; return nullptr; }

    const bool is_wav = bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 && std::memcmp(bytes.data() + 8, "WAVE", 4) == 0;
    const bool is_ogg = bytes.size() >= 4 && std::memcmp(bytes.data(), "OggS", 4) == 0;
    if (!is_wav && !is_ogg) {
        error = "unsupported audio format (expected Ogg Vorbis or WAV)";
        return nullptr;
    }

    const std::string name = normalized_basename(path);
    if (is_wav) {
        assets::WavLayout layout;
        if (!assets::parse_wav_layout(bytes, layout, error)) return nullptr;
        if (layout.sample_rate < 1000 || layout.sample_rate > 384000) { error = "wav: unsupported sample rate " + std::to_string(layout.sample_rate); return nullptr; }
        if (layout.channels == 0 || layout.channels > 16) { error = "wav: unsupported channel count " + std::to_string(layout.channels); return nullptr; }
        if (layout.frames == 0 || layout.frames > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            error = layout.frames == 0 ? "wav: no frames" : "wav: frame count exceeds limit";
            return nullptr;
        }
        const double seconds = static_cast<double>(layout.frames) / static_cast<double>(layout.sample_rate);
        if (policy.keep_in_memory || seconds <= policy.stream_seconds) {
            assets::AudioClip pcm;
            if (!assets::decode_wav(bytes, pcm, error)) return nullptr;
            return make_clip(pcm, ClipFormat::Pcm16, name, error);
        }
        auto c = std::make_shared<Clip>();
        c->info.name = name;
        c->info.format = ClipFormat::WavStream;
        c->info.rate = layout.sample_rate;
        c->info.channels = clip_channels(layout.channels);
        c->info.frames = layout.frames;
        c->info.bytes = bytes.size();
        c->mapped = std::move(mapped);
        c->wav_layout = layout;
        if (assets::audio_bed(c->info.channels)) return stream_bed(*c, c->info.channels);
        return c;
    }

    assets::VorbisStream vs;
    if (!vs.open(bytes, error)) return nullptr;
    const double seconds = static_cast<double>(vs.frames()) / static_cast<double>(vs.sample_rate());
    if (policy.keep_in_memory || seconds <= policy.stream_seconds) {
        vs.close();
        assets::AudioClip pcm;
        if (!assets::decode_vorbis(bytes, pcm, error)) return nullptr;
        return make_clip(pcm, ClipFormat::Pcm16, name, error);
    }
    vs.close();
    return vorbis_stream_clip(std::move(mapped), name, error);
}

namespace {
constexpr std::size_t kPlainHeader = 44, kSpeakerHeader = 68;  // more than two channels name their speakers
std::size_t header_bytes(std::uint32_t channels) noexcept { return channels > 2 ? kSpeakerHeader : kPlainHeader; }
}  // namespace

bool WavWriter::open(const std::string& path, std::uint32_t rate, std::uint32_t channels, std::string& error) {
    close();
    (void)platform::create_directories(platform::parent_path(path));
    if (!file_.open(path)) { error = "cannot write " + path; return false; }
    rate_ = rate;
    channels_ = channels;
    samples_ = 0;
    const char header[kSpeakerHeader] = {};
    (void)file_.write(std::string_view(header, header_bytes(channels)));
    return true;
}

void WavWriter::write(const float* data, std::size_t samples) {
    if (!file_.is_open() || samples == 0) return;
    std::vector<std::int16_t> pcm(samples);
    for (std::size_t i = 0; i < samples; ++i) pcm[i] = static_cast<std::int16_t>(jage::core::saturate_cast<long>(std::round(std::clamp(data[i], -1.0f, 1.0f) * 32767.0f)));
    (void)file_.write(std::string_view(reinterpret_cast<const char*>(pcm.data()), samples * 2));
    samples_ += samples;
}

void WavWriter::close() {
    if (!file_.is_open()) return;
    const std::uint32_t data_bytes = static_cast<std::uint32_t>(samples_ * 2);
    std::uint8_t h[kSpeakerHeader];
    const std::size_t bytes = header_bytes(channels_);
    const bool named = bytes == kSpeakerHeader;
    auto u32 = [&](std::size_t at, std::uint32_t v) { for (std::size_t i = 0; i < 4; ++i) h[at + i] = static_cast<std::uint8_t>(v >> (8 * i)); };
    auto u16 = [&](std::size_t at, std::uint32_t v) { h[at] = static_cast<std::uint8_t>(v); h[at + 1] = static_cast<std::uint8_t>(v >> 8); };
    std::memcpy(h, "RIFF", 4);
    u32(4, static_cast<std::uint32_t>(bytes) - 8 + data_bytes);
    std::memcpy(h + 8, "WAVEfmt ", 8);
    u32(16, named ? 40 : 16);
    u16(20, named ? 0xFFFE : 1);
    u16(22, channels_);
    u32(24, rate_);
    u32(28, rate_ * channels_ * 2);
    u16(32, channels_ * 2);
    u16(34, 16);
    if (named) {
        // WAVE_FORMAT_EXTENSIBLE: 16 valid bits, the speakers, KSDATAFORMAT_SUBTYPE_PCM
        static constexpr std::uint8_t kPcm[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
        u16(36, 22);
        u16(38, 16);
        u32(40, layout_mask(channels_));
        std::memcpy(h + 44, kPcm, sizeof kPcm);
    }
    std::memcpy(h + bytes - 8, "data", 4);
    u32(bytes - 4, data_bytes);
    (void)file_.write_at(0, std::string_view(reinterpret_cast<const char*>(h), bytes));
    file_.close();
}

}  // namespace jage::audio
