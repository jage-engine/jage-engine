// Musical time: bars, beats and markers of a track as seconds of its clip, and the next such place over the loops.
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

#include "jage/audio/audio.hpp"

namespace jage::audio {
namespace {
constexpr double kTie = 1e-6;  // seconds within which a place counts as reached: a twentieth of a frame
constexpr std::array<std::string_view, 5> kSyncNames{"now", "beat", "bar", "marker", "end"};
constexpr double kInfinity = std::numeric_limits<double>::infinity();

double marker_seconds(const MusicTrackDesc& t, const MusicMarker& m) noexcept { return m.bar > 0 ? music_seconds(t, m.bar, m.beat) : m.seconds; }

// the next beat or bar at or after a second of the clip
double next_beat(const MusicTrackDesc& t, double seconds, bool bar) noexcept {
    const MusicBeat b = music_beat(t, seconds);
    if (b.bar == 0) return t.offset;
    if (b.seconds >= seconds - kTie && (!bar || b.beat == 1)) return music_seconds(t, b.bar, b.beat);  // the same number however it was reached
    return bar ? music_seconds(t, b.bar + 1) : music_seconds(t, b.bar, b.beat + 1);
}
}  // namespace

std::string_view music_sync_name(MusicSync s) noexcept { return static_cast<std::size_t>(s) < kSyncNames.size() ? kSyncNames[static_cast<std::size_t>(s)] : std::string_view(); }

bool parse_music_sync(std::string_view name, MusicSync& out) noexcept {
    for (std::size_t i = 0; i < kSyncNames.size(); ++i)
        if (kSyncNames[i] == name) { out = static_cast<MusicSync>(i); return true; }
    return false;
}

double music_seconds(const MusicTrackDesc& t, int bar, double beat) noexcept {
    double at = t.offset;
    for (std::size_t k = 0; k < t.tempo.size(); ++k) {
        const TempoChange& c = t.tempo[k];
        const double beat_seconds = 60.0 / c.bpm;
        if (k + 1 == t.tempo.size() || bar < t.tempo[k + 1].bar) return at + (static_cast<double>(bar - c.bar) * c.beats + beat - 1) * beat_seconds;
        at += static_cast<double>(t.tempo[k + 1].bar - c.bar) * c.beats * beat_seconds;
    }
    return at;
}

MusicBeat music_beat(const MusicTrackDesc& t, double seconds) noexcept {
    if (t.tempo.empty() || !(seconds >= t.offset - kTie)) return {};
    double at = t.offset;
    for (std::size_t k = 0;; ++k) {
        const TempoChange& c = t.tempo[k];
        const double beat_seconds = 60.0 / c.bpm, beats = std::max(0.0, std::floor((seconds - at + kTie) / beat_seconds));
        const double all = k + 1 == t.tempo.size() ? kInfinity : static_cast<double>(t.tempo[k + 1].bar - c.bar) * c.beats;
        if (beats < all) {
            const double bars = std::floor(beats / c.beats);
            return {c.bar + static_cast<int>(bars), 1 + static_cast<int>(beats - bars * c.beats), at + beats * beat_seconds};
        }
        at += all * beat_seconds;
    }
}

double music_next(const MusicTrackDesc& t, MusicSync sync, std::string_view marker, double seconds, double length) noexcept {
    seconds = std::max(0.0, seconds);
    if (sync == MusicSync::Now) return seconds;
    if (!(length > 0)) return kInfinity;
    const double loops = std::floor((seconds + kTie) / length) * length, local = std::max(0.0, seconds - loops);
    if (sync == MusicSync::End) return local <= kTie ? loops : loops + length;
    double next = kInfinity;
    if (sync == MusicSync::Marker) {
        for (const MusicMarker& m : t.markers) {
            if (!marker.empty() && m.name != marker) continue;
            const double at = marker_seconds(t, m);
            if (!(at >= 0 && at < length - kTie)) continue;
            next = std::min(next, at >= local - kTie ? at : at + length);
        }
        return loops + next;
    }
    if (t.tempo.empty() || !(t.offset < length)) return kInfinity;
    next = next_beat(t, local, sync == MusicSync::Bar);
    return loops + (next < length - kTie ? next : length + t.offset);
}

bool check_music_time(const MusicTrackDesc& t, std::string& error) {
    const auto fail = [&](std::string why) { error = "music track " + t.id + ": " + std::move(why); return false; };
    if (!(t.offset >= 0 && std::isfinite(t.offset))) return fail("the offset is 0 seconds or more");
    for (std::size_t k = 0; k < t.tempo.size(); ++k) {
        const TempoChange& c = t.tempo[k];
        if (k == 0 ? c.bar != 1 : c.bar <= t.tempo[k - 1].bar) return fail("the tempo list starts at bar 1 and its bars ascend");
        if (!(c.bpm >= 1 && c.bpm <= 1000)) return fail("a tempo is 1 to 1000 beats per minute");
        if (c.beats < 1 || c.beats > 64) return fail("a bar has 1 to 64 beats");
    }
    for (const MusicMarker& m : t.markers) {
        if (m.name.empty()) return fail("a marker needs a name");
        if (m.bar < 0 || (m.bar > 0 && t.tempo.empty())) return fail("marker " + m.name + ": a bar needs the track's tempo");
        if (m.bar > 0 ? !(m.beat >= 1 && m.beat < 65) : !(m.seconds >= 0 && std::isfinite(m.seconds))) return fail("marker " + m.name + ": its beat counts from 1, its seconds from 0");
    }
    return true;
}

}  // namespace jage::audio
