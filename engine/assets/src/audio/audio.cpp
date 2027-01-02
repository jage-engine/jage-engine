#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <opus.h>

#include "jage/assets/audio.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/core/command.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {

bool decode_audio(std::span<const std::uint8_t> b, AudioClip& out, std::string& error) {
    if (b.size() >= 4 && std::memcmp(b.data(), "RIFF", 4) == 0) return decode_wav(b, out, error);
    if (b.size() >= 4 && std::memcmp(b.data(), "fLaC", 4) == 0) return decode_flac(b, out, error);
    if (b.size() >= 4 && std::memcmp(b.data(), "OggS", 4) == 0) return decode_vorbis(b, out, error);
    if (is_mp3(b)) return decode_mp3(b, out, error);
    error = "unknown audio format";
    return false;
}

bool probe_audio(std::span<const std::uint8_t> b, AudioHeader& out, std::string& error) {
    if (b.size() >= 4 && std::memcmp(b.data(), "RIFF", 4) == 0) return probe_wav(b, out, error);
    if (b.size() >= 4 && std::memcmp(b.data(), "fLaC", 4) == 0) return probe_flac(b, out, error);
    if (b.size() >= 4 && std::memcmp(b.data(), "OggS", 4) == 0) return probe_vorbis(b, out, error);
    if (is_mp3(b)) {
        Mp3Info info;
        if (!probe_mp3(b, info, error)) return false;
        out = info;
        return true;
    }
    error = "audio: not WAV, FLAC, Ogg Vorbis or MP3";
    return false;
}

std::vector<std::uint8_t> serialize_audio(const AudioClip& clip) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEAUD1"), reinterpret_cast<const std::uint8_t*>("JAGEAUD1") + 8);
    const std::uint32_t h[3] = {clip.sample_rate, clip.channels, static_cast<std::uint32_t>(clip.frames())};
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(h), reinterpret_cast<const std::uint8_t*>(h) + 12);
    if (!clip.samples.empty()) out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(clip.samples.data()), reinterpret_cast<const std::uint8_t*>(clip.samples.data()) + clip.samples.size() * 4);
    return out;
}
bool deserialize_audio(std::span<const std::uint8_t> b, AudioClip& out) {
    if (b.size() < 20 || std::memcmp(b.data(), "JAGEAUD1", 8) != 0) return false;
    std::uint32_t h[3];
    std::memcpy(h, b.data() + 8, 12);
    if (h[1] > 0xFFFF) return false;
    out.sample_rate = h[0]; out.channels = static_cast<std::uint16_t>(h[1]);
    const std::size_t n = static_cast<std::size_t>(h[2]) * h[1];
    if (n > (b.size() - 20) / 4) return false;
    out.samples.resize(n);
    if (n != 0) std::memcpy(out.samples.data(), b.data() + 20, n * 4);
    return true;
}

std::vector<std::uint8_t> serialize_audio_blob(const AudioBlob& blob) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGESND2"), reinterpret_cast<const std::uint8_t*>("JAGESND2") + 8);
    const std::uint32_t states = blob.channels == 0 ? 0 : static_cast<std::uint32_t>(blob.seek.size() / blob.channels);
    const std::uint32_t h[5] = {static_cast<std::uint32_t>(blob.format), blob.sample_rate, blob.channels, blob.frames, states};
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(h), reinterpret_cast<const std::uint8_t*>(h) + 20);
    for (std::size_t i = 0; i < static_cast<std::size_t>(states) * blob.channels; ++i) {
        const auto p = static_cast<std::uint16_t>(blob.seek[i].predictor);
        out.insert(out.end(), {static_cast<std::uint8_t>(p & 0xFF), static_cast<std::uint8_t>(p >> 8), blob.seek[i].index, 0});
    }
    out.insert(out.end(), blob.bytes.begin(), blob.bytes.end());
    return out;
}
bool deserialize_audio_blob(std::span<const std::uint8_t> b, AudioBlob& out) {
    if (b.size() < 28 || std::memcmp(b.data(), "JAGESND2", 8) != 0) return false;
    std::uint32_t h[5];
    std::memcpy(h, b.data() + 8, 20);
    if (h[0] > static_cast<std::uint32_t>(AudioFormat::Opus) || h[2] > 0xFFFF) return false;
    if (h[4] != 0 && h[0] != static_cast<std::uint32_t>(AudioFormat::AdpcmIma)) return false;
    const std::uint64_t seek = std::uint64_t{h[4]} * h[2];
    if (seek > (b.size() - 28) / 4) return false;
    out.format = static_cast<AudioFormat>(h[0]); out.sample_rate = h[1]; out.channels = static_cast<std::uint16_t>(h[2]); out.frames = h[3];
    out.seek.resize(static_cast<std::size_t>(seek));
    for (std::size_t i = 0; i < out.seek.size(); ++i) {
        const std::uint8_t* q = b.data() + 28 + i * 4;
        if (q[2] > 88 || q[3] != 0) return false;
        out.seek[i] = ImaSeek{static_cast<std::int16_t>(static_cast<std::uint16_t>(q[0] | q[1] << 8)), q[2]};
    }
    out.bytes.assign(b.begin() + static_cast<std::ptrdiff_t>(28 + seek * 4), b.end());
    return true;
}

namespace {
constexpr int kImaIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
constexpr int kImaStep[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
struct ImaState { int predictor = 0, index = 0; };
std::uint8_t ima_encode(ImaState& s, int sample) {
    const int step = kImaStep[s.index];
    int diff = sample - s.predictor;
    std::uint8_t code = 0;
    if (diff < 0) { code = 8; diff = -diff; }
    int delta = 0;
    if (diff >= step) { code |= 4; diff -= step; delta += step; }
    if (diff >= step / 2) { code |= 2; diff -= step / 2; delta += step / 2; }
    if (diff >= step / 4) { code |= 1; delta += step / 4; }
    delta += step / 8;
    s.predictor += (code & 8) ? -delta : delta;
    s.predictor = std::clamp(s.predictor, -32768, 32767);
    s.index = std::clamp(s.index + kImaIndex[code], 0, 88);
    return code;
}
int ima_decode(ImaState& s, std::uint8_t code) {
    const int step = kImaStep[s.index];
    int delta = step / 8;
    if (code & 4) delta += step;
    if (code & 2) delta += step / 2;
    if (code & 1) delta += step / 4;
    s.predictor += (code & 8) ? -delta : delta;
    s.predictor = std::clamp(s.predictor, -32768, 32767);
    s.index = std::clamp(s.index + kImaIndex[code], 0, 88);
    return s.predictor;
}
}  // namespace

AudioClip resample(const AudioClip& clip, std::uint32_t rate) {
    if (rate == 0 || rate == clip.sample_rate || clip.channels == 0) return clip;
    AudioClip out;
    out.sample_rate = rate; out.channels = clip.channels;
    const std::size_t frames = static_cast<std::size_t>(static_cast<double>(clip.frames()) * rate / clip.sample_rate);
    out.samples.resize(frames * clip.channels);
    for (std::size_t f = 0; f < frames; ++f) {
        const double src = static_cast<double>(f) * clip.sample_rate / rate;
        const std::size_t i0 = std::min(static_cast<std::size_t>(src), clip.frames() - 1), i1 = std::min(i0 + 1, clip.frames() - 1);
        const float t = static_cast<float>(src - static_cast<double>(i0));
        for (std::uint16_t c = 0; c < clip.channels; ++c) out.samples[f * clip.channels + c] = clip.samples[i0 * clip.channels + c] * (1 - t) + clip.samples[i1 * clip.channels + c] * t;
    }
    return out;
}

StereoShare stereo_share(std::uint32_t channels, std::uint32_t channel) noexcept {
    constexpr float kSide = 0.70710678f;
    enum : std::uint8_t { L, R, C, W, SL, SR, B };  // W: the LFE, B: the back centre
    static constexpr std::uint8_t k3[3] = {L, R, C}, k5[5] = {L, R, C, SL, SR}, k6[6] = {L, R, C, W, SL, SR}, k7[7] = {L, R, C, W, B, SL, SR}, k8[8] = {L, R, C, W, SL, SR, SL, SR};
    const auto of = [](std::uint8_t speaker, float scale) noexcept {
        switch (speaker) {
            case L: return StereoShare{scale, 0};
            case R: return StereoShare{0, scale};
            case C: return StereoShare{kSide * scale, kSide * scale};
            case SL: return StereoShare{kSide * scale, 0};
            case SR: return StereoShare{0, kSide * scale};
            case B: return StereoShare{0.5f * scale, 0.5f * scale};
            default: return StereoShare{};
        }
    };
    if (channel >= channels) return {};
    switch (channels) {
        case 1: return {1, 1};
        case 2: return of(channel == 0 ? L : R, 1);
        case 3: return of(k3[channel], 1 / (1 + kSide));
        case 5: return of(k5[channel], 1 / (1 + 2 * kSide));
        case 6: return of(k6[channel], 1 / (1 + 2 * kSide));
        case 7: return of(k7[channel], 1 / (1.5f + 2 * kSide));
        case 8: return of(k8[channel], 1 / (1 + 3 * kSide));
        default: {
            // a quad's channels weigh the same, and so do those of a count no layout names
            const float share = 1.0f / static_cast<float>(channel % 2 == 0 ? (channels + 1) / 2 : channels / 2);
            return channel % 2 == 0 ? StereoShare{share, 0} : StereoShare{0, share};
        }
    }
}

namespace {
bool encode_bed(const AudioClip& source, const AudioTarget& target, AudioBlob& out, std::string& error) {
    out = AudioBlob{};
    AudioClip one;
    one.sample_rate = source.sample_rate;
    one.channels = 1;
    one.samples.resize(source.frames());
    AudioTarget t = target;
    t.bitrate = std::max<std::uint32_t>(target.bitrate / 2, 6000);  // a channel's share of the stereo rate
    std::vector<std::vector<ImaSeek>> seek(source.channels);
    for (std::uint32_t c = 0; c < source.channels; ++c) {
        for (std::size_t f = 0; f < one.samples.size(); ++f) one.samples[f] = source.samples[f * source.channels + c];
        AudioBlob part;
        if (!encode_audio(one, t, part, error)) return false;
        if (part.bytes.size() > UINT32_MAX) { error = "audio blob: a bed's channel is larger than 4 GiB"; return false; }
        const auto n = static_cast<std::uint32_t>(part.bytes.size());
        for (int shift = 0; shift < 32; shift += 8) out.bytes.push_back(static_cast<std::uint8_t>(n >> shift & 0xFF));
        out.bytes.insert(out.bytes.end(), part.bytes.begin(), part.bytes.end());
        out.format = part.format;
        out.sample_rate = part.sample_rate;
        out.frames = part.frames;
        seek[c] = std::move(part.seek);
    }
    out.channels = source.channels;
    for (std::size_t s = 0; s < seek[0].size(); ++s) for (const auto& states : seek) out.seek.push_back(states[s]);
    return true;
}
}  // namespace

bool split_bed_blob(const AudioBlob& bed, std::vector<AudioBlob>& parts, std::string& error) {
    parts.clear();
    if (!audio_bed(bed.channels)) { error = "audio blob: a bed has 6 or 8 channels"; return false; }
    if (bed.seek.size() % bed.channels != 0) { error = "audio blob: a bed's seek states do not divide by its channels"; return false; }
    std::size_t p = 0;
    for (std::uint32_t c = 0; c < bed.channels; ++c) {
        if (bed.bytes.size() - p < 4) { parts.clear(); error = "audio blob: short"; return false; }
        const std::uint32_t n = bed.bytes[p] | static_cast<std::uint32_t>(bed.bytes[p + 1]) << 8 | static_cast<std::uint32_t>(bed.bytes[p + 2]) << 16 | static_cast<std::uint32_t>(bed.bytes[p + 3]) << 24;
        p += 4;
        if (n > bed.bytes.size() - p) { parts.clear(); error = "audio blob: short"; return false; }
        AudioBlob one;
        one.format = bed.format;
        one.sample_rate = bed.sample_rate;
        one.channels = 1;
        one.frames = bed.frames;
        one.bytes.assign(bed.bytes.begin() + static_cast<std::ptrdiff_t>(p), bed.bytes.begin() + static_cast<std::ptrdiff_t>(p + n));
        for (std::size_t s = c; s < bed.seek.size(); s += bed.channels) one.seek.push_back(bed.seek[s]);
        parts.push_back(std::move(one));
        p += n;
    }
    if (p != bed.bytes.size()) { parts.clear(); error = "audio blob: bytes behind a bed's last channel"; return false; }
    return true;
}

bool encode_audio(const AudioClip& source, const AudioTarget& target, AudioBlob& out, std::string& error) {
    if (audio_bed(source.channels)) return encode_bed(source, target, out, error);
    const AudioClip clip = resample(source, target.sample_rate);
    out.format = target.format; out.sample_rate = clip.sample_rate; out.channels = clip.channels; out.frames = static_cast<std::uint32_t>(clip.frames());
    out.bytes.clear();
    out.seek.clear();
    switch (target.format) {
        case AudioFormat::Float32: if (!clip.samples.empty()) out.bytes.assign(reinterpret_cast<const std::uint8_t*>(clip.samples.data()), reinterpret_cast<const std::uint8_t*>(clip.samples.data()) + clip.samples.size() * 4); return true;
        case AudioFormat::Pcm16:
            out.bytes.resize(clip.samples.size() * 2);
            for (std::size_t i = 0; i < clip.samples.size(); ++i) { const auto v = static_cast<std::int16_t>(jage::core::saturate_cast<long>(std::round(std::clamp(clip.samples[i], -1.0f, 1.0f) * 32767.0f))); std::memcpy(out.bytes.data() + i * 2, &v, 2); }
            return true;
        case AudioFormat::Opus: {
            if (clip.channels != 1 && clip.channels != 2) { error = "opus: one or two channels"; return false; }
            const AudioClip at48 = resample(clip, 48000);
            out.sample_rate = 48000;
            out.frames = static_cast<std::uint32_t>(at48.frames());
            int err = 0;
            OpusEncoder* enc = opus_encoder_create(48000, at48.channels, OPUS_APPLICATION_AUDIO, &err);
            if (enc == nullptr || err != OPUS_OK) { error = "opus: encoder failed"; return false; }
            opus_encoder_ctl(enc, OPUS_SET_BITRATE(static_cast<opus_int32>(target.bitrate)));
            opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(10));
            opus_int32 lookahead = 0;
            opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&lookahead));
            // stream header: the pre-skip the decoder drops, then packets with 16-bit length prefixes
            out.bytes.push_back(static_cast<std::uint8_t>(lookahead & 0xFF));
            out.bytes.push_back(static_cast<std::uint8_t>((lookahead >> 8) & 0xFF));
            out.bytes.push_back(0);
            out.bytes.push_back(0);
            const std::size_t frame = 960;  // 20 ms
            std::vector<opus_int16> pcm(frame * at48.channels, 0);
            std::vector<unsigned char> packet(4000);
            const std::size_t total = at48.frames() + static_cast<std::size_t>(lookahead);  // one extra frame flushes the lookahead
            for (std::size_t f = 0; f < total; f += frame) {
                std::fill(pcm.begin(), pcm.end(), opus_int16{0});
                const std::size_t n = f < at48.frames() ? std::min(frame, at48.frames() - f) : 0;
                for (std::size_t i = 0; i < n * at48.channels; ++i) pcm[i] = static_cast<opus_int16>(jage::core::saturate_cast<long>(std::round(std::clamp(at48.samples[f * at48.channels + i], -1.0f, 1.0f) * 32767.0f)));
                const int len = opus_encode(enc, pcm.data(), static_cast<int>(frame), packet.data(), static_cast<opus_int32>(packet.size()));
                if (len < 0) { opus_encoder_destroy(enc); error = "opus: encode failed"; return false; }
                out.bytes.push_back(static_cast<std::uint8_t>(len & 0xFF));
                out.bytes.push_back(static_cast<std::uint8_t>(len >> 8));
                out.bytes.insert(out.bytes.end(), packet.begin(), packet.begin() + len);
            }
            opus_encoder_destroy(enc);
            return true;
        }
        case AudioFormat::AdpcmIma: {
            // one IMA stream per channel, interleaved by nibble pairs: channels * 2 samples per byte
            std::vector<ImaState> st(clip.channels);
            std::uint8_t acc = 0;
            int nib = 0;
            // the encoder's state is the decoder's after the same codes: the seek states are taken here
            for (std::size_t f = 0; f < clip.frames(); ++f) for (std::uint16_t c = 0; c < clip.channels; ++c) {
                if (f % kAdpcmSeekFrames == 0) out.seek.push_back(ImaSeek{static_cast<std::int16_t>(st[c].predictor), static_cast<std::uint8_t>(st[c].index)});
                const int s = static_cast<int>(jage::core::saturate_cast<long>(std::round(std::clamp(clip.samples[f * clip.channels + c], -1.0f, 1.0f) * 32767.0f)));
                const std::uint8_t code = ima_encode(st[c], s);
                if (nib == 0) { acc = code; nib = 1; } else { out.bytes.push_back(static_cast<std::uint8_t>(acc | (code << 4))); nib = 0; }
            }
            if (nib == 1) out.bytes.push_back(acc);
            return true;
        }
    }
    error = "encode_audio: unknown format";
    return false;
}

bool decode_audio_blob(const AudioBlob& blob, AudioClip& out, std::string& error, std::size_t max_samples) {
    out.sample_rate = blob.sample_rate; out.channels = blob.channels;
    out.samples.clear();
    const std::uint64_t wanted = std::uint64_t{blob.frames} * blob.channels;
    const std::size_t n = static_cast<std::size_t>(wanted);
    if (wanted > max_samples) { error = "audio blob: more than " + std::to_string(max_samples) + " samples, the decode limit"; return false; }
    if (audio_bed(blob.channels)) {
        std::vector<AudioBlob> parts;
        if (!split_bed_blob(blob, parts, error)) return false;
        std::vector<AudioClip> decoded(parts.size());
        for (std::size_t c = 0; c < parts.size(); ++c) if (!decode_audio_blob(parts[c], decoded[c], error, max_samples)) return false;
        out.samples.resize(n);  // after every channel decoded its share: the header's frame count allocates nothing
        for (std::size_t c = 0; c < parts.size(); ++c)
            for (std::size_t f = 0; f < blob.frames; ++f) out.samples[f * parts.size() + c] = decoded[c].samples[f];
        return true;
    }
    if (blob.format == AudioFormat::Opus && (blob.channels < 1 || blob.channels > 2)) { error = "opus: decoder failed"; return false; }
    // the most samples the payload can hold: 32-bit float, 16-bit PCM, two ADPCM codes per byte, 5760 frames per Opus packet of at least two bytes
    std::size_t capacity = 0;
    switch (blob.format) {
        case AudioFormat::Float32: capacity = blob.bytes.size() / 4; break;
        case AudioFormat::Pcm16: capacity = blob.bytes.size() / 2; break;
        case AudioFormat::AdpcmIma: capacity = blob.bytes.size() * 2; break;
        case AudioFormat::Opus: capacity = blob.bytes.size() < 4 ? 0 : (blob.bytes.size() - 4) / 2 * 5760 * blob.channels; break;
    }
    if (n > capacity) { error = "audio blob: short"; return false; }
    out.samples.clear();
    if (blob.format != AudioFormat::Opus) out.samples.resize(n);
    switch (blob.format) {
        case AudioFormat::Float32: if (blob.bytes.size() < n * 4) { error = "audio blob: short"; return false; } if (n != 0) std::memcpy(out.samples.data(), blob.bytes.data(), n * 4); return true;
        case AudioFormat::Pcm16: if (blob.bytes.size() < n * 2) { error = "audio blob: short"; return false; } for (std::size_t i = 0; i < n; ++i) { std::int16_t v; std::memcpy(&v, blob.bytes.data() + i * 2, 2); out.samples[i] = static_cast<float>(v) / 32767.0f; } return true;
        case AudioFormat::Opus: {
            int err = 0;
            OpusDecoder* dec = opus_decoder_create(48000, blob.channels, &err);
            if (dec == nullptr || err != OPUS_OK) { error = "opus: decoder failed"; return false; }
            std::vector<opus_int16> decoded(static_cast<std::size_t>(5760) * blob.channels);
            std::vector<float> pcm(decoded.size());
            if (blob.bytes.size() < 4) { opus_decoder_destroy(dec); error = "opus: no stream header"; return false; }
            std::size_t skip = (blob.bytes[0] | static_cast<std::size_t>(blob.bytes[1]) << 8) * blob.channels;  // samples to drop
            std::size_t p = 4, written = 0;
            out.samples.reserve(std::min<std::size_t>(n, std::size_t{1} << 20));  // grown per packet: the header's frame count allocates nothing
            while (p + 2 <= blob.bytes.size() && written < n) {
                const std::size_t len = blob.bytes[p] | static_cast<std::size_t>(blob.bytes[p + 1]) << 8;
                p += 2;
                if (len == 0) { opus_decoder_destroy(dec); out.samples.clear(); error = "opus: empty packet"; return false; }  // libopus conceals a whole frame for it
                if (p + len > blob.bytes.size()) { opus_decoder_destroy(dec); out.samples.clear(); error = "opus: truncated packet"; return false; }
                const int got = opus_decode(dec, blob.bytes.data() + p, static_cast<opus_int32>(len), decoded.data(), 5760, 0);
                p += len;
                if (got < 0) { opus_decoder_destroy(dec); out.samples.clear(); error = "opus: decode failed"; return false; }
                for (std::size_t i = 0; i < static_cast<std::size_t>(got) * blob.channels; ++i) pcm[i] = static_cast<float>(decoded[i]) / 32767.0f;
                std::size_t avail = static_cast<std::size_t>(got) * blob.channels, start = 0;
                if (skip > 0) { const std::size_t d = std::min(skip, avail); skip -= d; start = d; avail -= d; }
                const std::size_t take = std::min(avail, n - written);
                out.samples.insert(out.samples.end(), pcm.begin() + static_cast<std::ptrdiff_t>(start), pcm.begin() + static_cast<std::ptrdiff_t>(start + take));
                written += take;
            }
            opus_decoder_destroy(dec);
            if (written < n) { out.samples.clear(); error = "opus: the packets end before the frames the header declares"; return false; }
            return true;
        }
        case AudioFormat::AdpcmIma: {
            std::vector<ImaState> st(blob.channels);
            std::size_t i = 0;
            for (std::size_t k = 0; k < n; ++k) {
                const std::size_t byte = k / 2;
                if (byte >= blob.bytes.size()) { error = "audio blob: short"; return false; }
                const std::uint8_t code = static_cast<std::uint8_t>((k % 2 == 0) ? blob.bytes[byte] & 15 : blob.bytes[byte] >> 4);
                out.samples[i++] = static_cast<float>(ima_decode(st[k % blob.channels], code)) / 32767.0f;
            }
            return true;
        }
    }
    error = "audio blob: unknown format";
    return false;
}

core::Sha256 audio_derivation_key(const core::Sha256& intermediate_hash, const AudioTarget& target) {
    DerivationKey k;
    k.input("intermediate", intermediate_hash);
    k.input("encoder", "jage-audio");
    k.input("version", static_cast<std::uint64_t>(kAudioEncoderVersion));
    k.input("format", static_cast<std::uint64_t>(target.format));
    k.input("rate", static_cast<std::uint64_t>(target.sample_rate));
    k.input("bitrate", static_cast<std::uint64_t>(target.bitrate));
    return k.finish();
}

bool impulse_response_role(const core::json::Value* settings, std::string_view relative) {
    if (settings != nullptr && settings->type() == core::json::Type::Object)
        if (const core::json::Value* r = settings->find("role"); r != nullptr && r->type() == core::json::Type::String) return r->as_string() == "impulse_response";
    return relative.ends_with(".ir.wav") || relative.ends_with(".ir.flac");
}

bool impulse_response_settings(const core::json::Value* settings, ImpulseResponseSettings& out, std::string& error) {
    out = ImpulseResponseSettings{};
    if (settings == nullptr || settings->type() != core::json::Type::Object) return true;
    if (const core::json::Value* v = settings->find("length_seconds")) {
        if (!v->is_number() || !(v->as_double() >= 0) || v->as_double() > 60) { error = "length_seconds is 0 (the whole file) to 60"; return false; }
        out.length_seconds = static_cast<float>(v->as_double());
    }
    if (const core::json::Value* v = settings->find("trim")) {
        if (v->type() != core::json::Type::Bool) { error = "trim is true or false"; return false; }
        out.trim = v->as_bool();
    }
    if (const core::json::Value* v = settings->find("normalize")) {
        if (v->type() != core::json::Type::Bool) { error = "normalize is true or false"; return false; }
        out.normalize = v->as_bool();
    }
    return true;
}

bool derive_impulse_response_file(DerivationCache& cache, std::string_view file, const core::json::Value* settings, core::Sha256& key, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) { error = std::string(file) + " does not read"; return false; }
    ImpulseResponseSettings s;
    if (!impulse_response_settings(settings, s, error)) return false;
    // the key covers the source, the settings and the blob's version, so a new derive or other settings derive again
    core::Sha256Stream h;
    h.update("jage-impulse-response");
    h.update(std::to_string(kImpulseResponseVersion));
    h.update(core::sha256(bytes).hex());
    h.update(std::to_string(std::bit_cast<std::uint32_t>(s.length_seconds)) + (s.trim ? "t" : "f") + (s.normalize ? "n" : "r"));
    key = h.finish();
    std::vector<std::uint8_t> blob;
    const bool ok = cache.derive(key, [&](std::vector<std::uint8_t>& produced) {
        AudioClip clip;
        ImpulseResponseInfo info;
        return decode_audio(bytes, clip, error) && derive_impulse_response(clip.samples, clip.channels, clip.sample_rate, s, produced, info, error);
    }, blob);
    if (!ok && error.empty()) error = "the impulse response does not derive";
    return ok;
}

bool derive_audio(DerivationCache& cache, const AudioClip& clip, const core::Sha256& intermediate_hash, const AudioTarget& target, AudioBlob& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    const bool ok = cache.derive(audio_derivation_key(intermediate_hash, target), [&](std::vector<std::uint8_t>& produced) {
        AudioBlob blob;
        if (!encode_audio(clip, target, blob, error)) return false;
        produced = serialize_audio_blob(blob);
        return true;
    }, bytes);
    if (!ok) { if (error.empty()) error = "audio derivation failed"; return false; }
    if (!deserialize_audio_blob(bytes, out)) { error = "audio derivation: corrupt cache entry"; return false; }
    return true;
}

namespace {

void import_audio(const ImportInput& in, ImportOutput& out) {
    AudioClip clip;
    std::string error;
    if (!decode_audio(in.bytes, clip, error)) { out.error = error; return; }
    if (impulse_response_role(in.settings, in.relative)) {
        // an impulse response: refused unless 1, 2 or 4 channels; its derived blob is the intermediate the engine and a build read
        ImpulseResponseSettings settings;
        if (!impulse_response_settings(in.settings, settings, error)) { out.error = error; return; }
        std::vector<std::uint8_t> blob;
        ImpulseResponseInfo info;
        if (!derive_impulse_response(clip.samples, clip.channels, clip.sample_rate, settings, blob, info, error)) { out.error = error; return; }
        if (const std::string file = platform::join(in.intermediate_dir, "impulse_response.bin"); !platform::write_file(file, blob)) { out.error = "cannot write the intermediate: " + platform::write_failure(file); return; }
        out.kind = Kind::Audio;
        out.files = {"impulse_response.bin"};
        core::json::Object meta;
        meta.emplace_back("role", core::json::Value(std::string("impulse_response")));
        meta.emplace_back("sample_rate", core::json::Value(static_cast<std::int64_t>(clip.sample_rate)));
        meta.emplace_back("channels", core::json::Value(static_cast<std::int64_t>(info.channels)));
        meta.emplace_back("frames", core::json::Value(static_cast<std::int64_t>(info.frames)));
        meta.emplace_back("seconds", core::json::Value(static_cast<double>(info.frames) / static_cast<double>(info.rate)));
        meta.emplace_back("lead_frames", core::json::Value(static_cast<std::int64_t>(info.lead_frames)));
        core::json::Array decay;
        for (const float d : info.band_decay) decay.emplace_back(static_cast<double>(d));
        meta.emplace_back("decay", core::json::Value(std::move(decay)));
        out.metadata = core::json::Value(std::move(meta));
        return;
    }
    if (const std::string file = platform::join(in.intermediate_dir, "audio.bin"); !platform::write_file(file, serialize_audio(clip))) { out.error = "cannot write the intermediate: " + platform::write_failure(file); return; }
    out.kind = Kind::Audio;
    out.files = {"audio.bin"};
    core::json::Object meta;
    meta.emplace_back("sample_rate", core::json::Value(static_cast<std::int64_t>(clip.sample_rate)));
    meta.emplace_back("channels", core::json::Value(static_cast<std::int64_t>(clip.channels)));
    meta.emplace_back("frames", core::json::Value(static_cast<std::int64_t>(clip.frames())));
    meta.emplace_back("seconds", core::json::Value(clip.seconds()));
    Mp3Info mp3;
    if (is_mp3(in.bytes) && probe_mp3(in.bytes, mp3, error) && !mp3.note.empty()) {
        out.warnings.push_back(mp3.note);
        core::json::Array notes;
        notes.emplace_back(mp3.note);
        meta.emplace_back("warnings", core::json::Value(std::move(notes)));
    }
    out.metadata = core::json::Value(std::move(meta));
}

int cmd_audio_info(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage audio-info <file.wav|flac|ogg|mp3> [--derive pcm16|adpcm|float32|opus] [--rate <hz>] [--bitrate <bps>]\n"); return 2; }
    std::vector<std::uint8_t> bytes;
    AudioClip clip;
    std::string error;
    if (!platform::read_file(args[0], bytes) || !decode_audio(bytes, clip, error)) { std::printf("cannot decode: %s\n", error.c_str()); return 1; }
    float peak = 0;
    for (const float v : clip.samples) peak = std::max(peak, std::fabs(v));
    std::printf("%s: %u Hz, %u channels, %zu frames, %.3f s, peak %.3f\n", std::string(args[0]).c_str(), clip.sample_rate, clip.channels, clip.frames(), clip.seconds(), static_cast<double>(peak));
    Mp3Info mp3;
    if (is_mp3(bytes) && probe_mp3(bytes, mp3, error)) std::printf("%s\n", mp3.note.empty() ? "loops without a gap: its LAME header names the encoder's delay and padding, and both are cut" : mp3.note.c_str());
    AudioTarget t;
    bool derive = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--derive" && i + 1 < args.size()) { derive = true; const auto f = args[++i]; t.format = f == "adpcm" ? AudioFormat::AdpcmIma : f == "float32" ? AudioFormat::Float32 : f == "opus" ? AudioFormat::Opus : AudioFormat::Pcm16; }
        else if (args[i] == "--rate" && i + 1 < args.size()) t.sample_rate = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
        else if (args[i] == "--bitrate" && i + 1 < args.size()) t.bitrate = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
    }
    if (derive) {
        DerivationCache cache(platform::join(platform::engine_cache_directory(), "derived"));
        AudioBlob blob;
        if (!derive_audio(cache, clip, core::sha256(bytes), t, blob, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("derived: %zu bytes at %u Hz (%s)\n", blob.bytes.size(), blob.sample_rate, cache.hits() > 0 ? "cache hit" : "cache miss");
    }
    return 0;
}

}  // namespace

void register_audio_importer() {
    register_importer(Importer{"audio", {".wav", ".flac", ".ogg", ".mp3"}, 5, Kind::Audio, &import_audio});
}

}  // namespace jage::assets

JAGE_COMMAND("audio-info", "assets", "decode an audio file and print its format; optionally derive a runtime blob", "<file> [--derive pcm16|adpcm|float32|opus] [--rate <hz>] [--bitrate <bps>]", &jage::assets::cmd_audio_info, None,
             {.values = "derive rate bitrate", .first = 1});
