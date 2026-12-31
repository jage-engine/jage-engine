#include "jage/assets/speech.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/unicode.hpp"
#include "speech_letters.hpp"

namespace jage::assets {
namespace {
using speech::Chunk;
using speech::Letters;
using speech::Pause;
using speech::Sound;

constexpr const char* kVisemeNames[kVisemeCount] = {"sil", "PP", "FF", "TH", "DD", "kk", "CH", "SS", "nn", "RR", "aa", "E", "ih", "oh", "ou"};
constexpr std::uint32_t kPauseWindows = 15;      // a silence this long ends a span
constexpr std::size_t kMostSpans = 64, kMostChunks = 1024;
constexpr std::size_t kMostCells = std::size_t{1} << 25;  // of one span's sounds against its windows

std::uint32_t root_of(std::uint64_t v) noexcept {
    std::uint64_t r = 0;
    for (std::uint64_t bit = std::uint64_t{1} << 31; bit != 0; bit >>= 1)
        if ((r + bit) * (r + bit) <= v) r += bit;
    return static_cast<std::uint32_t>(r);
}

// The level nineteen of twenty windows stay under: what loud means in this recording.
std::uint32_t loud_level(const SpeechEnvelope& e) {
    if (e.level.empty()) return 0;
    std::vector<std::uint16_t> sorted = e.level;
    const std::size_t at = (sorted.size() - 1) * 19 / 20;
    std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(at), sorted.end());
    return sorted[at];
}

struct Timing { std::vector<std::uint32_t> begin, end; };  // of each chunk, in windows
struct Aligned {
    Timing chunks;
    std::vector<std::uint32_t> sounds;        // the window each sound begins in
    std::vector<std::uint8_t> without_words;  // spans no chunk fell into
};

// Which chunks each span speaks: the split whose lengths fit the spans best, a pause inside a phrase only for a reason.
std::vector<std::uint32_t> split_chunks(const Letters& text, std::span<const SpeechSpan> spans) {
    const std::size_t n = text.chunks.size(), s = spans.size();
    std::vector<std::int64_t> sum(n + 1, 0);
    for (std::size_t i = 0; i < n; ++i) sum[i + 1] = sum[i] + std::max<std::uint32_t>(1, text.chunks[i].length);
    std::int64_t spoken = 0;
    for (const SpeechSpan& p : spans) spoken += p.end - p.begin;
    std::vector<std::uint32_t> last(s, 0);
    if (n > kMostChunks) {
        std::int64_t passed = 0;
        for (std::size_t j = 0, i = 0; j < s; ++j) {
            passed += spans[j].end - spans[j].begin;
            while (i < n && sum[i + 1] * spoken <= passed * sum[n]) ++i;
            last[j] = static_cast<std::uint32_t>(j + 1 == s ? n : i);
        }
        return last;
    }
    constexpr std::int64_t kNever = std::numeric_limits<std::int64_t>::max() / 4;
    std::vector<std::int64_t> cost(n + 1, kNever), next(n + 1);
    std::vector<std::uint16_t> from(s * (n + 1), 0);
    cost[0] = 0;
    for (std::size_t j = 0; j < s; ++j) {
        const std::int64_t length = spans[j].end - spans[j].begin;
        std::ranges::fill(next, kNever);
        for (std::size_t i = 0; i <= n; ++i) {
            const std::int64_t torn = i == 0 || i == n || text.chunks[i - 1].pause != Pause::None ? 0 : 240;
            for (std::size_t k = 0; k <= i; ++k) {
                if (cost[k] >= kNever) continue;
                const std::int64_t off = (sum[i] - sum[k]) * spoken / sum[n] - length;
                const std::int64_t c = cost[k] + off * off * 16 / (length + 20) + torn;
                if (c < next[i]) { next[i] = c; from[j * (n + 1) + i] = static_cast<std::uint16_t>(k); }
            }
        }
        cost.swap(next);
    }
    std::size_t i = n;
    for (std::size_t j = s; j-- > 0;) {
        last[j] = static_cast<std::uint32_t>(i);
        i = from[j * (n + 1) + i];
    }
    return last;
}

// How little a window sounds like a mouth shape: whole numbers, about 30 for a clear mismatch.
std::int32_t mismatch(Viseme shape, std::int32_t level, std::int32_t hiss) noexcept {
    const auto over = [](std::int32_t v, std::int32_t edge, std::int32_t most, std::int32_t by) { return v > edge ? (std::min(v, most) - edge) / by : 0; };
    switch (shape) {
        case Viseme::SS: case Viseme::CH: return hiss < 60 ? (60 - hiss) / 2 : 0;
        case Viseme::FF: case Viseme::TH: return over(level, 150, 255, 4);
        case Viseme::PP: case Viseme::DD: case Viseme::KK: return over(level, 110, 255, 6);
        case Viseme::NN: case Viseme::RR: return over(hiss, 60, 120, 3);
        case Viseme::Sil: return over(level, 20, 255, 6);
        default: return over(hiss, 40, 120, 2) + (level < 90 ? (90 - level) / 4 : 0);
    }
}

// The windows `count` sounds begin in inside a span: by their lengths, then moved to where the sound fits them.
void place_sounds(std::span<const Sound> sounds, const SpeechSpan& span, const SpeechEnvelope& e, std::uint32_t loud, std::uint32_t* out) {
    const std::size_t n = sounds.size(), windows = span.end - span.begin;
    std::vector<std::int64_t> sum(n + 1, 0);
    for (std::size_t i = 0; i < n; ++i) sum[i + 1] = sum[i] + sounds[i].length;
    for (std::size_t i = 0; i < n; ++i) out[i] = span.begin + static_cast<std::uint32_t>(sum[i] * static_cast<std::int64_t>(windows) / sum[n]);
    if (windows < n || windows * n > kMostCells) return;
    constexpr std::int64_t kNever = std::numeric_limits<std::int64_t>::max() / 4;
    std::vector<std::int64_t> cost(n, kNever);
    std::vector<std::uint8_t> entered(windows * n, 0);
    for (std::size_t w = 0; w < windows; ++w) {
        const std::int32_t level = static_cast<std::int32_t>(std::min<std::uint32_t>(255, std::uint32_t{e.level[span.begin + w]} * 255 / loud)), hiss = e.hiss[span.begin + w];
        for (std::size_t u = std::min(n, w + 1); u-- > 0;) {
            const std::int64_t stay = w == 0 ? kNever : cost[u], enter = u == 0 ? (w == 0 ? 0 : kNever) : cost[u - 1];
            const std::int64_t best = std::min(stay, enter);
            if (best >= kNever) { cost[u] = kNever; continue; }
            entered[w * n + u] = enter < stay ? 1 : 0;
            // eighths of a window from where the lengths alone put the sound
            const std::int64_t at = static_cast<std::int64_t>(w) * 8 + 4, first = sum[u] * static_cast<std::int64_t>(windows) * 8 / sum[n], end = sum[u + 1] * static_cast<std::int64_t>(windows) * 8 / sum[n];
            const std::int64_t off = at < first ? first - at : at > end ? at - end : 0;
            cost[u] = best + mismatch(sounds[u].shape, level, hiss) + off * off / 768;
        }
    }
    for (std::size_t w = windows, u = n - 1; w-- > 0;) {
        if (entered[w * n + u] == 0) continue;
        out[u] = span.begin + static_cast<std::uint32_t>(w);
        if (u == 0) break;
        --u;
    }
}

Aligned align(const Letters& text, std::span<const SpeechSpan> spans, const SpeechEnvelope& e, std::uint32_t loud) {
    Aligned out;
    const std::size_t n = text.chunks.size();
    out.chunks.begin.assign(n, 0);
    out.chunks.end.assign(n, 0);
    out.sounds.assign(text.sounds.size(), 0);
    out.without_words.assign(spans.size(), 0);
    if (n == 0) { std::ranges::fill(out.without_words, std::uint8_t{1}); return out; }
    const std::vector<std::uint32_t> last = split_chunks(text, spans);
    std::uint32_t first = 0;
    for (std::size_t j = 0; j < spans.size(); ++j) {
        const std::uint32_t end = last[j];
        const SpeechSpan& span = spans[j];
        if (first == end) { out.without_words[j] = 1; continue; }
        std::int64_t whole = 0, passed = 0;
        for (std::uint32_t i = first; i < end; ++i) whole += std::max<std::uint32_t>(1, text.chunks[i].length);
        for (std::uint32_t i = first; i < end; ++i) {
            out.chunks.begin[i] = span.begin + static_cast<std::uint32_t>(passed * (span.end - span.begin) / whole);
            passed += std::max<std::uint32_t>(1, text.chunks[i].length);
        }
        const Chunk &from = text.chunks[first], &to = text.chunks[end - 1];
        if (const std::uint32_t sounds = to.first_sound + to.sounds - from.first_sound; sounds != 0) {
            place_sounds(std::span(text.sounds).subspan(from.first_sound, sounds), span, e, loud, out.sounds.data() + from.first_sound);
            for (std::uint32_t i = first; i < end; ++i) if (text.chunks[i].sounds != 0) out.chunks.begin[i] = out.sounds[text.chunks[i].first_sound];
        }
        out.chunks.begin[first] = span.begin;
        for (std::uint32_t i = first; i < end; ++i) out.chunks.end[i] = i + 1 < end ? std::max(out.chunks.begin[i], out.chunks.begin[i + 1]) : span.end;
        first = end;
    }
    return out;
}

void add_key(std::vector<VisemeKey>& keys, std::uint32_t window, Viseme shape, std::uint32_t weight) {
    const std::uint32_t at = window * 10;
    const auto w = static_cast<std::uint8_t>(std::min<std::uint32_t>(weight, 255));
    if (!keys.empty() && keys.back().at_ms == at) { keys.back().shape = shape; keys.back().weight = w; return; }
    if (!keys.empty() && keys.back().shape == shape) { keys.back().weight = std::max(keys.back().weight, w); return; }
    keys.push_back({at, shape, w});
}

std::uint32_t mean_level(const SpeechEnvelope& e, std::uint32_t begin, std::uint32_t end, std::uint32_t loud) noexcept {
    std::uint64_t sum = 0;
    for (std::uint32_t w = begin; w < end; ++w) sum += e.level[w];
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(255, sum * 255 / (std::uint64_t{loud} * std::max<std::uint32_t>(1, end - begin))));
}

// The mouth by the sound alone: a hiss, and how loud a vowel is.
void hear_shapes(const SpeechSpan& span, const SpeechEnvelope& e, std::uint32_t loud, std::vector<VisemeKey>& keys) {
    for (std::uint32_t w = span.begin; w < span.end; w += 6) {
        const std::uint32_t end = std::min(span.end, w + 6), level = mean_level(e, w, end, loud);
        std::uint32_t hiss = 0;
        for (std::uint32_t i = w; i < end; ++i) hiss += e.hiss[i];
        hiss /= end - w;
        const Viseme shape = hiss > 90 ? Viseme::SS : level > 170 ? Viseme::AA : level > 100 ? (hiss < 8 ? Viseme::OH : Viseme::E) : level > 45 ? (hiss < 8 ? Viseme::OU : Viseme::IH) : Viseme::NN;
        add_key(keys, w, shape, 96 + level * 159 / 255);
    }
}

std::vector<VisemeKey> shapes_of(const Letters& text, const Aligned& placed, std::span<const SpeechSpan> spans, const SpeechEnvelope& e, std::uint32_t loud) {
    std::vector<VisemeKey> keys;
    if (spans.empty() || spans.front().begin > 0) keys.push_back({});
    std::size_t s = 0;
    for (std::size_t j = 0; j < spans.size(); ++j) {
        const SpeechSpan& span = spans[j];
        if (text.sounds.empty() || placed.without_words[j] != 0) {
            hear_shapes(span, e, loud, keys);
        } else {
            for (; s < text.sounds.size() && placed.sounds[s] < span.end; ++s) {
                const std::uint32_t begin = placed.sounds[s], end = s + 1 < text.sounds.size() ? std::clamp(placed.sounds[s + 1], begin, span.end) : span.end;
                const Viseme shape = text.sounds[s].shape;
                const bool vowel = shape >= Viseme::AA;
                if (end > begin) add_key(keys, begin, shape, vowel ? 96 + mean_level(e, begin, end, loud) * 159 / 255 : shape == Viseme::PP || shape == Viseme::FF ? 255 : 210);
            }
        }
        add_key(keys, span.end, Viseme::Sil, 0);
    }
    return keys;
}

std::string text_of(const Letters& text, std::size_t first, std::size_t last) {
    std::uint32_t begin = text.chunks[first].begin, end = text.chunks[last].end;
    const auto blank = [](char32_t c) { return c == U' ' || c == U'\t' || c == U'\n' || c == 0xA0 || c == 0x3000 || c == 0x200B; };
    while (begin < end && blank(text.text[begin])) ++begin;
    while (end > begin && blank(text.text[end - 1])) --end;
    return text::utf8_encode(std::span(text.text).subspan(begin, end - begin));
}

std::vector<SubtitleCue> cues_of(const Letters& text, const Timing& time, const SpeechEnvelope& e) {
    std::vector<SubtitleCue> cues;
    const std::size_t n = text.chunks.size();
    if (n == 0) return cues;
    std::vector<std::size_t> starts{0};
    std::vector<std::uint32_t> marked;  // the starts a marker names, by cue
    if (!e.markers_ms.empty()) {
        std::size_t m = 0;
        std::uint32_t first = time.begin[0] * 10;
        while (m < e.markers_ms.size() && e.markers_ms[m] <= time.begin[0] * 10 + 300) first = e.markers_ms[m++];
        marked.push_back(first);
        for (; m < e.markers_ms.size() && starts.back() + 1 < n; ++m) {
            const std::int64_t at = e.markers_ms[m];
            std::size_t best = 0;
            std::int64_t least = std::numeric_limits<std::int64_t>::max();
            for (std::size_t i = starts.back() + 1; i < n; ++i) {
                const std::int64_t off = static_cast<std::int64_t>(time.begin[i]) * 10 - at, c = (off < 0 ? -off : off) + (text.chunks[i - 1].pause == Pause::None ? 250 : 0);
                if (c < least) { least = c; best = i; }
            }
            starts.push_back(best);
            marked.push_back(static_cast<std::uint32_t>(at));
        }
    } else {
        const auto quiet = [&](std::size_t i) { return time.begin[i + 1] - std::min(time.begin[i + 1], time.end[i]); };
        const auto cells = [&](std::size_t first, std::size_t end) { std::uint32_t c = 0; for (std::size_t i = first; i < end; ++i) c += text.chunks[i].cells; return c; };
        for (std::size_t first = 0; first < n;) {
            std::size_t end = first;
            std::uint32_t wide = 0;
            for (; end < n; ++end) {
                wide += text.chunks[end].cells;
                if (end + 1 == n) continue;
                const Pause p = text.chunks[end].pause;
                const bool sentence = p == Pause::Sentence && text.chunks[end + 1].capital && (quiet(end) >= kPauseWindows || wide >= 20);
                if (p == Pause::Line || sentence || quiet(end) >= 70) { ++end; break; }
            }
            // a stretch too wide for one cue: equal parts, moved to a clause or a pause nearby
            const std::uint32_t parts = (wide + kCueCells - 1) / kCueCells;
            std::size_t part_from = first;
            for (std::uint32_t p = 1; p < parts; ++p) {
                const std::int64_t aim = static_cast<std::int64_t>(cells(part_from, end)) / (parts - p + 1);
                std::size_t best = 0;
                std::int64_t least = std::numeric_limits<std::int64_t>::max();
                std::uint32_t held = 0;
                for (std::size_t i = part_from; i + 1 < end; ++i) {
                    held += text.chunks[i].cells;
                    const std::int64_t off = static_cast<std::int64_t>(held) - aim;
                    std::int64_t c = (off < 0 ? -off : off) - (text.chunks[i].pause != Pause::None ? 15 : 0) - (quiet(i) >= kPauseWindows ? 15 : 0);
                    if (held > kCueCells) c += 1000;
                    if (c < least) { least = c; best = i + 1; }
                }
                if (best == 0) break;
                starts.push_back(best);
                part_from = best;
            }
            first = end;
            if (first < n) starts.push_back(first);
        }
    }
    for (std::size_t c = 0; c < starts.size(); ++c) {
        const std::size_t last = (c + 1 < starts.size() ? starts[c + 1] : n) - 1;
        SubtitleCue cue;
        cue.start_ms = marked.empty() ? time.begin[starts[c]] * 10 : marked[c];
        const std::uint32_t until = c + 1 < starts.size() ? (marked.empty() ? time.begin[starts[c + 1]] * 10 : marked[c + 1]) : std::max(e.duration_ms, cue.start_ms);
        cue.end_ms = std::min(until, std::max(time.end[last] * 10 + 300, cue.start_ms + 1000));
        cue.text = text_of(text, starts[c], last);
        if (!cue.text.empty()) cues.push_back(std::move(cue));
    }
    return cues;
}

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
struct Bytes {
    std::span<const std::uint8_t> data;
    std::size_t at = 0;
    bool ok = true;
    std::uint32_t u32() noexcept {
        if (data.size() - at < 4) { ok = false; at = data.size(); return 0; }
        const std::uint32_t v = std::uint32_t{data[at]} | std::uint32_t{data[at + 1]} << 8 | std::uint32_t{data[at + 2]} << 16 | std::uint32_t{data[at + 3]} << 24;
        at += 4;
        return v;
    }
    std::span<const std::uint8_t> take(std::uint64_t n) noexcept {
        if (data.size() - at < n) { ok = false; at = data.size(); return {}; }
        const auto part = data.subspan(at, static_cast<std::size_t>(n));
        at += static_cast<std::size_t>(n);
        return part;
    }
    bool magic(std::string_view name) noexcept {
        const auto m = take(name.size());
        return ok && std::memcmp(m.data(), name.data(), name.size()) == 0;
    }
};
void put_magic(std::vector<std::uint8_t>& out, std::string_view name) { out.insert(out.end(), name.begin(), name.end()); }
constexpr std::string_view kEnvelopeMagic = "JAGESPE1", kTrackMagic = "JAGESPK1", kTableMagic = "JAGESPT1";

std::vector<std::uint8_t> serialize_envelope(const SpeechEnvelope& e) {
    std::vector<std::uint8_t> out;
    out.reserve(24 + e.level.size() * 3 + e.markers_ms.size() * 4);
    put_magic(out, kEnvelopeMagic);
    put32(out, e.duration_ms);
    put32(out, static_cast<std::uint32_t>(e.level.size()));
    put32(out, static_cast<std::uint32_t>(e.markers_ms.size()));
    for (const std::uint16_t v : e.level) { out.push_back(static_cast<std::uint8_t>(v & 255)); out.push_back(static_cast<std::uint8_t>(v >> 8)); }
    out.insert(out.end(), e.hiss.begin(), e.hiss.end());
    for (const std::uint32_t m : e.markers_ms) put32(out, m);
    return out;
}
bool deserialize_envelope(std::span<const std::uint8_t> bytes, SpeechEnvelope& out) {
    Bytes b{bytes};
    if (!b.magic(kEnvelopeMagic)) return false;
    out = {};
    out.duration_ms = b.u32();
    const std::uint32_t windows = b.u32(), markers = b.u32();
    const auto levels = b.take(std::uint64_t{windows} * 2), hiss = b.take(windows);
    if (!b.ok || bytes.size() - b.at != std::uint64_t{markers} * 4) return false;
    out.level.resize(windows);
    for (std::size_t i = 0; i < windows; ++i) out.level[i] = static_cast<std::uint16_t>(levels[i * 2] | levels[i * 2 + 1] << 8);
    out.hiss.assign(hiss.begin(), hiss.end());
    for (std::uint32_t i = 0; i < markers; ++i) out.markers_ms.push_back(b.u32());
    return b.ok;
}
}  // namespace

std::string_view viseme_name(Viseme shape) noexcept { return static_cast<std::size_t>(shape) < kVisemeCount ? kVisemeNames[static_cast<std::size_t>(shape)] : "sil"; }

void viseme_weights(std::span<const VisemeKey> keys, double seconds, std::span<float, kVisemeCount> out) noexcept {
    // the keys' mean over a window of 50 ms, most of it ahead
    constexpr double kWindowMs = 50, kPastMs = 15;
    std::ranges::fill(out, 0.0f);
    const double begin = seconds * 1000 - kPastMs, end = begin + kWindowMs;
    auto key = std::ranges::upper_bound(keys, begin, {}, [](const VisemeKey& k) { return static_cast<double>(k.at_ms); });
    if (key != keys.begin()) --key;
    for (; key != keys.end() && static_cast<double>(key->at_ms) < end; ++key) {
        const double from = std::max(begin, static_cast<double>(key->at_ms)), to = key + 1 != keys.end() ? std::min(end, static_cast<double>((key + 1)->at_ms)) : end;
        if (to > from) out[static_cast<std::size_t>(key->shape)] += static_cast<float>((to - from) / kWindowMs) * static_cast<float>(key->weight) / 255.0f;
    }
}

int subtitle_at(std::span<const SubtitleCue> cues, double seconds) noexcept {
    const double at = seconds * 1000;
    for (std::size_t i = 0; i < cues.size(); ++i)
        if (at >= static_cast<double>(cues[i].start_ms) && at < static_cast<double>(cues[i].end_ms)) return static_cast<int>(i);
    return -1;
}

SpeechEnvelope speech_envelope(const AudioClip& clip) {
    SpeechEnvelope e;
    const std::uint64_t frames = clip.frames(), rate = clip.sample_rate;
    if (frames == 0 || rate < 1000) return e;
    e.duration_ms = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames * 1000 / rate, 0xFFFFFFFFu));
    const std::uint64_t windows = std::max<std::uint64_t>(1, frames * 100 / rate), lag = std::max<std::uint64_t>(1, (rate + 8000) / 16000);
    e.level.reserve(static_cast<std::size_t>(windows));
    e.hiss.reserve(static_cast<std::size_t>(windows));
    const float share = 1.0f / static_cast<float>(clip.channels);
    std::vector<std::int32_t> mono(static_cast<std::size_t>(frames));
    for (std::size_t f = 0; f < mono.size(); ++f) {
        float sum = 0;
        for (std::size_t c = 0; c < clip.channels; ++c) sum += clip.samples[f * clip.channels + c];
        mono[f] = static_cast<std::int32_t>(std::clamp(sum * share, -1.0f, 1.0f) * 32767.0f);
    }
    for (std::uint64_t w = 0; w < windows; ++w) {
        const std::size_t begin = static_cast<std::size_t>(w * rate / 100), end = static_cast<std::size_t>(std::min(frames, (w + 1) * rate / 100));
        std::uint64_t energy = 0, high = 0;
        for (std::size_t f = begin; f < end; ++f) {
            const std::int64_t v = mono[f], step = f >= lag ? v - mono[f - static_cast<std::size_t>(lag)] : 0;
            energy += static_cast<std::uint64_t>(v * v);
            high += static_cast<std::uint64_t>(step * step);
        }
        const std::uint32_t level = root_of(energy / std::max<std::size_t>(1, end - begin));
        e.level.push_back(static_cast<std::uint16_t>(std::min<std::uint32_t>(level, 32767)));
        e.hiss.push_back(level < 8 ? std::uint8_t{0} : static_cast<std::uint8_t>(std::min<std::uint64_t>(255, high * 64 / energy)));
    }
    return e;
}

std::vector<SpeechSpan> speech_spans(const SpeechEnvelope& e) {
    std::vector<SpeechSpan> spans;
    const std::uint32_t loud = loud_level(e), n = static_cast<std::uint32_t>(e.level.size());
    if (loud < 16) return spans;
    const std::uint32_t enter = std::max<std::uint32_t>(loud / 10, 12), stay = std::max<std::uint32_t>(loud / 25, 8);
    for (std::uint32_t w = 0; w < n; ++w) {
        if (e.level[w] < enter) continue;
        std::uint32_t begin = w, end = w + 1;
        while (begin > 0 && e.level[begin - 1] >= stay) --begin;
        while (end < n && e.level[end] >= stay) ++end;
        if (!spans.empty() && begin < spans.back().end + kPauseWindows) spans.back().end = end;
        else spans.push_back({begin, end});
        w = end;
    }
    std::erase_if(spans, [](const SpeechSpan& s) { return s.end - s.begin < 4; });
    while (spans.size() > kMostSpans) {
        std::size_t least = 1;
        for (std::size_t i = 2; i < spans.size(); ++i) if (spans[i].begin - spans[i - 1].end < spans[least].begin - spans[least - 1].end) least = i;
        spans[least - 1].end = spans[least].end;
        spans.erase(spans.begin() + static_cast<std::ptrdiff_t>(least));
    }
    return spans;
}

std::uint32_t speech_cells(std::string_view text) {
    std::uint32_t n = 0;
    for (const speech::Chunk& c : speech::read_letters(text, {}).chunks) n += c.cells;
    return n;
}

SpeechTrack derive_speech_track(const SpeechEnvelope& e, const SpeechText& text) {
    SpeechTrack track;
    track.duration_ms = e.duration_ms;
    const std::uint32_t loud = std::max<std::uint32_t>(1, loud_level(e));
    const std::vector<SpeechSpan> spans = speech_spans(e);
    // a clip nobody is heard in spreads its cues over its whole length
    const std::vector<SpeechSpan> read = spans.empty() && !e.level.empty() ? std::vector<SpeechSpan>{{0, static_cast<std::uint32_t>(e.level.size())}} : spans;
    const Letters spoken = speech::read_letters(text.spoken, text.spoken_language);
    const Aligned heard = align(spoken, read, e, loud);
    track.visemes = shapes_of(spoken, heard, spans, e, loud);
    if (text.shown == text.spoken && text.shown_language == text.spoken_language) {
        track.cues = cues_of(spoken, heard.chunks, e);
    } else {
        const Letters shown = speech::read_letters(text.shown, text.shown_language);
        track.cues = cues_of(shown, align(shown, read, e, loud).chunks, e);
    }
    return track;
}

bool derive_speech_file(std::string_view path, const SpeechText& text, DerivationCache& cache, SpeechTrack& out, std::string& error) {
    std::vector<std::uint8_t> bytes, blob;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    core::Sha256Stream h;
    h.update("jage-speech-envelope");
    h.update(std::to_string(kSpeechVersion));
    h.update(core::sha256(bytes).hex());
    const bool ok = cache.derive(h.finish(), [&](std::vector<std::uint8_t>& produced) {
        AudioClip clip;
        if (!decode_audio(bytes, clip, error)) return false;
        SpeechEnvelope e = speech_envelope(clip);
        for (const WavMarker& m : wav_markers(bytes)) e.markers_ms.push_back(static_cast<std::uint32_t>(std::min<std::uint64_t>(m.frame * 1000 / clip.sample_rate, e.duration_ms)));
        produced = serialize_envelope(e);
        return true;
    }, blob);
    SpeechEnvelope e;
    if (!ok || !deserialize_envelope(blob, e)) {
        if (error.empty()) error = "the speech of " + std::string(path) + " does not derive";
        return false;
    }
    out = derive_speech_track(e, text);
    return true;
}

core::json::Value speech_track_json(const SpeechTrack& track) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Array cues, visemes;
    for (const SubtitleCue& c : track.cues) cues.emplace_back(Object{{"start", Value(c.start_ms * 0.001)}, {"end", Value(c.end_ms * 0.001)}, {"text", Value(c.text)}});
    for (const VisemeKey& k : track.visemes) visemes.emplace_back(Object{{"at", Value(k.at_ms * 0.001)}, {"shape", Value(std::string(viseme_name(k.shape)))}, {"weight", Value(static_cast<double>(k.weight) / 255)}});
    return Value(Object{{"seconds", Value(track.duration_ms * 0.001)}, {"cues", Value(std::move(cues))}, {"visemes", Value(std::move(visemes))}});
}

std::vector<std::uint8_t> serialize_speech_track(const SpeechTrack& track) {
    std::vector<std::uint8_t> out;
    put_magic(out, kTrackMagic);
    put32(out, track.duration_ms);
    put32(out, static_cast<std::uint32_t>(track.cues.size()));
    put32(out, static_cast<std::uint32_t>(track.visemes.size()));
    for (const SubtitleCue& c : track.cues) {
        put32(out, c.start_ms);
        put32(out, c.end_ms);
        put32(out, static_cast<std::uint32_t>(c.text.size()));
        put_magic(out, c.text);
    }
    for (const VisemeKey& k : track.visemes) {
        put32(out, k.at_ms);
        out.push_back(static_cast<std::uint8_t>(k.shape));
        out.push_back(k.weight);
    }
    return out;
}

bool deserialize_speech_track(std::span<const std::uint8_t> bytes, SpeechTrack& out) {
    Bytes b{bytes};
    if (!b.magic(kTrackMagic)) return false;
    SpeechTrack track;
    track.duration_ms = b.u32();
    const std::uint32_t cues = b.u32(), keys = b.u32();
    for (std::uint32_t i = 0; i < cues && b.ok; ++i) {
        SubtitleCue c;
        c.start_ms = b.u32();
        c.end_ms = b.u32();
        const auto text = b.take(b.u32());
        c.text.assign(text.begin(), text.end());
        track.cues.push_back(std::move(c));
    }
    if (!b.ok || bytes.size() - b.at != std::uint64_t{keys} * 6) return false;
    track.visemes.reserve(keys);
    for (std::uint32_t i = 0; i < keys; ++i) {
        const std::uint32_t at = b.u32();
        const auto rest = b.take(2);
        if (rest[0] >= kVisemeCount) return false;
        track.visemes.push_back({at, static_cast<Viseme>(rest[0]), rest[1]});
    }
    out = std::move(track);
    return true;
}

std::vector<std::uint8_t> speech_table(const std::map<std::string, SpeechTrack, std::less<>>& tracks) {
    std::vector<std::uint8_t> out, data;
    put_magic(out, kTableMagic);
    put32(out, static_cast<std::uint32_t>(tracks.size()));
    const std::uint32_t base = static_cast<std::uint32_t>(kTableMagic.size() + 4 + tracks.size() * 16);
    for (const auto& [term, track] : tracks) {
        const std::vector<std::uint8_t> bytes = serialize_speech_track(track);
        put32(out, base + static_cast<std::uint32_t>(data.size()));
        put32(out, static_cast<std::uint32_t>(term.size()));
        put_magic(data, term);
        put32(out, base + static_cast<std::uint32_t>(data.size()));
        put32(out, static_cast<std::uint32_t>(bytes.size()));
        data.insert(data.end(), bytes.begin(), bytes.end());
    }
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

bool find_speech_track(std::span<const std::uint8_t> table, std::string_view term, SpeechTrack& out) {
    Bytes head{table};
    if (!head.magic(kTableMagic)) return false;
    const std::uint32_t count = head.u32();
    if (!head.ok || (table.size() - head.at) / 16 < count) return false;
    const auto part = [&](std::size_t at) -> std::span<const std::uint8_t> {
        Bytes b{table, at};
        const std::uint32_t offset = b.u32(), size = b.u32();
        return offset <= table.size() && table.size() - offset >= size ? table.subspan(offset, size) : std::span<const std::uint8_t>();
    };
    std::size_t low = 0, high = count;
    while (low < high) {
        const std::size_t mid = (low + high) / 2, row = head.at + mid * 16;
        const auto key = part(row);
        const std::string_view name(reinterpret_cast<const char*>(key.data()), key.size());
        if (name == term) return deserialize_speech_track(part(row + 8), out);
        if (name < term) low = mid + 1; else high = mid;
    }
    return false;
}

}  // namespace jage::assets
