#include "mp4.hpp"
#include "jage/core/saturate.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace jage::video {
namespace {
std::uint32_t word(Bytes bytes, std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4) return 0;
    return (std::uint32_t{bytes[offset]} << 24) | (std::uint32_t{bytes[offset+1]} << 16) |
           (std::uint32_t{bytes[offset+2]} << 8) | bytes[offset+3];
}
std::uint64_t wide(Bytes bytes, std::size_t offset) {
    return (std::uint64_t{word(bytes, offset)} << 32) | word(bytes, offset + 4);
}
Bytes take(Bytes& parent, const char* type) {
    while (parent.size() >= 8) {
        const auto length = word(parent, 0);
        const std::size_t header = length == 1 ? 16 : 8;
        const std::uint64_t total = length == 1 ? wide(parent, 8) : length == 0 ? parent.size() : length;
        if (total < header || total > parent.size()) break;
        const auto box = parent.first(static_cast<std::size_t>(total));
        parent = parent.subspan(box.size());
        if (!std::memcmp(box.data()+4, type, 4)) return box.subspan(header);
    }
    parent = {};
    return {};
}
Bytes child(Bytes parent, const char* type) { return take(parent, type); }
bool table(Bytes data, std::size_t stride) {
    const auto count = word(data, 4);
    return count && count <= 150000 && data.size() == 8 + count * stride;
}
// A track's edit list: at most one empty edit, which delays the track, then the media from `from` on.
struct Edit {
    double delay = 0, length = 0;
    std::uint64_t from = 0;
    bool any = false;
};
bool edits(Bytes trak, std::uint32_t movie_scale, Edit& out) {
    const auto edts = child(trak, "edts");
    if (edts.empty()) return true;
    const auto list = child(edts, "elst");
    const auto count = word(list, 4);
    if (list.empty() || list[0] > 1 || !movie_scale || count < 1 || count > 2) return false;
    const bool large = list[0] == 1;
    const std::size_t stride = large ? 20 : 12;
    if (list.size() != 8 + count * stride) return false;
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t at = 8 + i * stride;
        const auto length = large ? wide(list, at) : word(list, at);
        const auto start = large ? wide(list, at + 8) : word(list, at + 4);
        const bool empty = start == (large ? ~std::uint64_t{0} : std::uint64_t{0xFFFFFFFF});
        // plain speed, the empty edit first, the media last
        if (word(list, at + (large ? 16 : 8)) != 0x10000 || empty != (i + 1 < count)) return false;
        if (empty) out.delay = static_cast<double>(length) / movie_scale;
        else { out.from = start; out.length = static_cast<double>(length) / movie_scale; }
    }
    out.any = true;
    return out.delay <= 600 && out.from <= 48000 * 10;
}
bool samples(Bytes stbl, Bytes media, std::size_t base, unsigned scale, std::vector<Sample>& track, double& duration) {
    const auto sizes = child(stbl, "stsz"), map = child(stbl, "stsc"), times = child(stbl, "stts"), keys = child(stbl, "stss");
    auto offsets = child(stbl, "stco");
    const bool large = offsets.empty();
    if (large) offsets = child(stbl, "co64");
    const auto count = word(sizes, 8), fixed = word(sizes, 4);
    if (!scale || !count || count > 150000 || sizes.size() != 12 + (fixed ? 0u : count * 4) ||
        !table(map, 12) || !table(times, 8) || !table(offsets, large ? 8 : 4) ||
        (!keys.empty() && !table(keys, 4)) || !child(stbl, "ctts").empty()) return false;
    track.reserve(count);
    const auto chunks = word(offsets, 4);
    if (word(map, 8) != 1) return false;
    std::size_t row = 8;
    for (unsigned chunk = 1; chunk <= chunks; ++chunk) {
        if (row + 12 < map.size() && word(map, row + 12) == chunk) row += 12;
        const auto n = word(map, row + 4);
        if (!n || n > count - track.size() || word(map, row + 8) != 1) return false;
        const auto pos = large ? wide(offsets, 8 * chunk) : word(offsets, 4 * chunk + 4);
        if (pos < base || pos - base >= media.size()) return false;
        auto at = static_cast<std::size_t>(pos - base);
        for (unsigned i = 0; i < n; ++i) {
            const auto length = fixed ? fixed : word(sizes, 12 + track.size() * 4);
            if (!length || length > (32u << 20) || length > media.size() - at) return false;
            track.push_back({media.subspan(at, length), 0, keys.empty()});
            at += length;
        }
    }
    if (track.size() != count || row + 12 != map.size()) return false;
    std::size_t index = 0;
    std::uint64_t ticks = 0;
    for (std::size_t i = 8; i < times.size(); i += 8) {
        const auto n = word(times, i), delta = word(times, i + 4);
        if (!n || !delta || n > count - index) return false;
        for (unsigned j = 0; j < n; ++j) {
            track[index++].pts = static_cast<double>(ticks) / scale;
            ticks += delta;
        }
    }
    for (std::size_t i = 8; i < keys.size(); i += 4) {
        const auto sync = word(keys, i);
        if (!sync || sync > count) return false;
        track[sync - 1].sync = true;
    }
    duration = static_cast<double>(ticks) / scale;
    return index == count && track.front().sync && duration <= 601;
}
TrackEdit track_edit(Bytes file, const char* type) {
    auto moov = child(file, "moov");
    const auto movie = child(moov, "mvhd");
    const auto movie_scale = movie.empty() || movie[0] > 1 ? 0 : word(movie, movie[0] ? 20 : 12);
    while (!moov.empty()) {
        const auto trak = take(moov, "trak");
        if (trak.empty()) break;
        const auto mdia = child(trak, "mdia"), header = child(mdia, "mdhd"), kind = child(mdia, "hdlr");
        if (kind.size() < 12 || std::memcmp(kind.data() + 8, type, 4)) continue;
        const auto scale = header.empty() || header[0] > 1 ? 0 : word(header, header[0] ? 20 : 12);
        Edit edit;
        if (!edits(trak, movie_scale, edit) || (edit.any && !scale)) return {.understood = false};
        if (!edit.any) return {};
        return {edit.delay, static_cast<double>(edit.from) / scale, edit.length > 0 ? edit.delay + edit.length : 0};
    }
    return {};
}
}
TrackEdit sound_edit(Bytes file) { return track_edit(file, "soun"); }
TrackEdit picture_edit(Bytes file) { return track_edit(file, "vide"); }
std::vector<std::size_t> edit_lists(Bytes file) {
    std::vector<std::size_t> names;
    auto moov = child(file, "moov");
    while (!moov.empty()) {
        const auto edts = child(take(moov, "trak"), "edts");
        if (edts.empty()) continue;
        // the name ends the box's header, or stands before its 64 bit length
        const auto end = static_cast<std::size_t>(edts.data() - file.data());
        names.push_back(std::memcmp(edts.data() - 4, "edts", 4) == 0 ? end - 4 : end - 12);
    }
    return names;
}
bool TrackEdit::write_sound(jage::assets::AudioClip& pcm, double pts, Bytes packet) const {
    if (!(pts >= -1 && pts <= 601) || !(skip >= 0 && skip <= 600) || !(delay >= 0 && delay <= 600) || !(end >= 0 && end <= 601)) return false;
    const auto rate = pcm.sample_rate;
    const std::size_t channels = pcm.channels, stride = channels * sizeof(float);
    if (!rate || rate > 96000 || !channels || channels > 2 || packet.size() % stride) return false;
    const auto frame = [rate](double seconds) { return jage::core::saturate_cast<std::size_t>(std::round(seconds * rate)); };
    // Clip to the media edit before adding silence in movie time.
    const std::size_t trim = frame(std::max(0.0, skip - pts));
    if (trim >= packet.size() / stride) return true;
    const std::size_t start = frame(delay) + frame(std::max(0.0, pts - skip));
    if (end > 0 && start >= frame(end)) return true;
    const std::size_t frames = packet.size() / stride - trim;
    const std::size_t count = end > 0 ? std::min(frames, frame(end) - start) : frames;
    if (start + count > std::size_t{601} * rate) return false;
    pcm.samples.resize(std::max(pcm.samples.size(), (start + count) * channels));
    std::memcpy(pcm.samples.data() + start * channels, packet.data() + trim * stride, count * stride);
    return true;
}
bool demux(Bytes file, Tracks& tracks, Info& info) {
    tracks = {};
    info = {};
    auto moov = child(file, "moov");
    const auto media = child(file, "mdat");
    if (media.empty()) return false;
    const auto base = static_cast<std::size_t>(media.data() - file.data());
    double sound_end = 0;
    const auto movie = child(moov, "mvhd");
    const auto movie_scale = movie.empty() ? 0 : word(movie, movie[0] ? 20 : 12);
    while (!moov.empty()) {
        const auto trak = take(moov, "trak");
        if (trak.empty()) break;
        const auto mdia = child(trak, "mdia"), header = child(mdia, "mdhd");
        const auto stbl = child(child(mdia, "minf"), "stbl"), formats = child(stbl, "stsd");
        Edit edit;
        if (header.empty() || header[0] > 1 || word(formats, 4) != 1 || !edits(trak, movie_scale, edit)) return false;
        const auto scale = word(header, header[0] ? 20 : 12);
        const auto video = child(formats.subspan(8), "av01"), audio = child(formats.subspan(8), "Opus");
        if (video.size() >= 78) {
            if (!tracks.pictures.empty() || edit.from || !samples(stbl, media, base, scale, tracks.pictures, info.duration)) return false;
            const auto size = word(video, 24);
            info.width = size >> 16;
            info.height = size & 65535;
            if (info.duration <= 0) return false;
            info.fps = static_cast<double>(tracks.pictures.size()) / info.duration;
            for (Sample& picture : tracks.pictures) picture.pts += edit.delay;
            info.duration += edit.delay;
        } else if (audio.size() >= 28) {
            const auto config = child(audio.subspan(28), "dOps");
            double duration = 0;
            if (config.size() != 11 || config[0] || config[1] != 2 || config[10] || scale != 48000 ||
                !tracks.audio.empty() || !samples(stbl, media, base, scale, tracks.audio, duration) || tracks.audio.size() > 31000) return false;
            // the edit list, where there is one, already counts the pre-skip of the codec's header
            tracks.skip = edit.any ? static_cast<unsigned>(edit.from) : word(config, 0) & 65535;
            tracks.delay = edit.delay;
            const double left = duration - tracks.skip / 48000.0;
            sound_end = edit.delay + (edit.length > 0 ? std::min(edit.length, left) : left);
            info.sound = true;
        } else return false;
    }
    // the movie is as long as its longer track
    info.duration = std::max(info.duration, sound_end);
    return info.valid();
}
}  // namespace jage::video
