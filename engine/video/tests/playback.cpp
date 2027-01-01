#include "mp4.hpp"
#include "track.hpp"
#include "video_encode.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

#include "jage/video/video.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/platform/time.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace jage::video;
using namespace jage;
namespace {
#if defined(__linux__) && !defined(__ANDROID__)
constexpr auto movie = JAGE_VIDEO_FILES "linux.mp4";
constexpr auto late = JAGE_VIDEO_FILES "linux-late.mp4";
constexpr const char* timed_movies[] = {movie};
#else
constexpr auto movie = JAGE_VIDEO_FILES "2.mp4";
constexpr auto late = JAGE_VIDEO_FILES "late.mp4";
constexpr const char* timed_movies[] = {movie, JAGE_VIDEO_FILES "bframes.mp4"};
#endif
// A player on a mixer that renders only when stepped.
struct Stage {
    audio::Engine mixer;
    Player player{mixer};
    Frame frame;
    Stage() {
        audio::EngineDesc desc;
        desc.device = "offline";
        std::string error;
        JAGE_CHECK(mixer.start(desc, error));
    }
    double media() const { return player.stats().clock + static_cast<double>(player.stats().loops) * player.info().duration; }
};

int number(const Frame& f, std::size_t width) {
    int value = 0;
    for (unsigned i = 0; i < 16; ++i)
        if (f.rgba[4 * ((2 * i + 1) * width / 32)] > 128) value |= 1 << i;
    return value;
}
bool next(Player& player, Frame& f) {
    test::HangDeadline wait;
    while (wait.open() && !player.stats().finished) {
        if (player.update(0, f)) return true;
        platform::sleep_ns(1000000);
    }
    return false;
}
void check_timing(const char* path) {
    auto decoder = platform_decoder();
    Info info;
    assets::AudioClip pcm;
    std::string error;
    JAGE_CHECK(decoder->open(path, info, pcm, error));
    JAGE_CHECK(info.width == 320 && info.height == 180 && std::abs(info.fps - 30) < 0.1);
    JAGE_CHECK(info.sound && std::abs(pcm.seconds() - 2) < 0.05 && pcm.channels == 2);
    if (!info.valid() || pcm.samples.empty()) return;
    auto first = std::find_if(pcm.samples.begin(), pcm.samples.end(), [](float v) { return std::abs(v) > 0.1f; });
    JAGE_CHECK(first - pcm.samples.begin() < 3840);
    Frame frame;
    int count = 0;
    while (decoder->read(frame, error)) {
        JAGE_CHECK(frame.rgba.size() == 320 * 180 * 4);
        if (frame.rgba.size() < 1280) break;
        JAGE_CHECK(std::abs(frame.pts * 30 - count) < 0.5);
        JAGE_CHECK(number(frame, 320) == count);
        ++count;
    }
    JAGE_CHECK(count == 60 && error.empty());
}
JAGE_TEST(playback, timed_frames_and_audio) {
    for (const auto* path : timed_movies) check_timing(path);
}
void check_seek_and_loop(const char* path) {
    audio::Engine mixer;
    audio::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    JAGE_CHECK(mixer.start(desc, error));
    Player player(mixer);
    Options options;
    options.loop = true;
    JAGE_CHECK(player.play(path, options));
    Frame f;
    if (!next(player, f)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(number(f, 320) == 0);
    JAGE_CHECK(!player.seek(std::nan("")));
    JAGE_CHECK(player.seek(1.5));
    if (!next(player, f)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(number(f, 320) == 45);
    for (int i = 1; i <= 20; ++i) {
        mixer.frame(1.0 / 30);
        if (!next(player, f)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(number(f, 320) == (45 + i) % 60);
        JAGE_CHECK(std::abs(player.stats().offset_ms) <= 40);
    }
    JAGE_CHECK(player.stats().loops == 1 && player.stats().dropped == 0);
    player.stop();
    JAGE_CHECK(player.stats().finished);
}
JAGE_TEST(playback, seek_and_loop_follow_the_mixer) {
    for (const auto* path : timed_movies) check_seek_and_loop(path);
}
// Bug: a voice at gain 0 lost its passes, so a muted loop stood on its last picture.
JAGE_TEST(playback, a_muted_loop_runs_on) {
    for (const bool from_the_start : {true, false}) {
        Stage s;
        Options options;
        options.loop = true;
        options.volume = from_the_start ? 0.0f : 1.0f;
        JAGE_CHECK(s.player.play(movie, options));
        if (!next(s.player, s.frame)) { JAGE_CHECK(false); return; }
        int wrong = 0;
        for (int i = 1; i <= 150; ++i) {  // two passes and a half; muted in the second one, heard again in the third
            if (!from_the_start && i == 70) s.player.volume(0);
            if (!from_the_start && i == 130) s.player.volume(1);
            s.mixer.frame(1.0 / 30);
            if (!next(s.player, s.frame)) { JAGE_CHECK(false); return; }
            wrong += number(s.frame, 320) != i % 60 || std::abs(s.media() * 30 - i) > 1 ? 1 : 0;
        }
        JAGE_CHECK(wrong == 0 && s.player.stats().loops == 2 && s.player.stats().dropped == 0);
    }
}
JAGE_TEST(playback, a_seek_is_clamped_to_the_track) {
    Stage s;
    Options options;
    options.loop = true;
    JAGE_CHECK(s.player.play(movie, options));
    if (!next(s.player, s.frame)) { JAGE_CHECK(false); return; }
    for (const double at : {-1.0, 5.0}) {
        JAGE_CHECK(s.player.seek(at));
        JAGE_CHECK(next(s.player, s.frame) && number(s.frame, 320) == 0);
    }
    options.loop = false;
    JAGE_CHECK(s.player.play(movie, options));
    if (!next(s.player, s.frame)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(s.player.seek(5));
    test::HangDeadline wait;
    while (wait.open() && !s.player.stats().finished) {
        JAGE_CHECK(!s.player.update(1.0 / 30, s.frame));
        s.mixer.frame(1.0 / 30);
    }
    JAGE_CHECK(s.player.stats().finished && s.player.error().empty());
}
JAGE_TEST(playback, sound_keeps_its_own_start) {
    const auto check_start = [](const char* file, std::size_t expected) {
        auto decoder = platform_decoder();
        Info info;
        assets::AudioClip pcm;
        std::string error;
        if (!decoder->open(file, info, pcm, error) || !info.sound || !pcm.channels || pcm.sample_rate != 48000) {
            JAGE_CHECK(false);
            return;
        }
        const auto tone = std::find_if(pcm.samples.begin(), pcm.samples.end(), [](float v) { return std::abs(v) > 0.1f; });
        const auto start = static_cast<std::size_t>(tone - pcm.samples.begin()) / pcm.channels;
        std::printf("    %s first tone at frame %zu, expected %zu at 48 kHz\n", file, start, expected);
        JAGE_CHECK(tone != pcm.samples.end() && start < expected + 256 && expected < start + 256);
    };
    check_start(movie, 0);
    check_start(late, 24000);
}
JAGE_TEST(playback, sound_edits_trim_priming_before_placing_the_track) {
    const auto read = [](const char* path) {
        platform::MappedFile file;
        if (!file.open(path)) { JAGE_CHECK(false); return TrackEdit{}; }
        JAGE_CHECK(sound_edit(file.bytes().first(200)).end == 0);
        return sound_edit(file.bytes());
    };
    const auto ordinary = read(JAGE_VIDEO_FILES "2.mp4");
    const auto delayed = read(JAGE_VIDEO_FILES "late.mp4");
    JAGE_CHECK(ordinary.understood && delayed.understood);
    JAGE_CHECK(ordinary.delay == 0 && std::round(ordinary.skip * 48000) == 1024 && ordinary.end == 2);
    JAGE_CHECK(std::round(delayed.delay * 48000) == 22976 && delayed.skip == 0 && std::round(delayed.end * 48000) == 53696);
    assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 2;
    const float samples[] = {1, 1, 2, 2, 3, 3};
    const Bytes packet{reinterpret_cast<const std::uint8_t*>(samples), sizeof(samples)};
    const TrackEdit both{1.0 / 48000, 4.0 / 48000, 2.0 / 48000};
    JAGE_CHECK(both.write_sound(pcm, 0, packet) && pcm.samples.empty());
    JAGE_CHECK(both.write_sound(pcm, 3.0 / 48000, packet));
    JAGE_CHECK(pcm.samples == std::vector<float>({0, 0, 2, 2}));
    JAGE_CHECK(!both.write_sound(pcm, 0, packet.first(3)));
}
JAGE_TEST(playback, picture_edits_recover_presentation_time) {
    platform::MappedFile file;
    if (!file.open(JAGE_VIDEO_FILES "bframes.mp4")) { JAGE_CHECK(false); return; }
    const auto edit = picture_edit(file.bytes());
    JAGE_CHECK(edit.understood && edit.delay == 0 && edit.end == 2);
    JAGE_CHECK(std::abs(edit.movie_time(2.0 / 30)) < 1e-7);
    JAGE_CHECK(std::abs(edit.media_time(1.5) - 47.0 / 30) < 1e-7);
    const TrackEdit delayed{0.033, edit.skip, 2.033};
    JAGE_CHECK(std::abs(delayed.movie_time(2.0 / 30) - 0.033) < 1e-7);
    JAGE_CHECK(std::abs(delayed.media_time(1.533) - 47.0 / 30) < 1e-7);
}
// Bug: where the system applies an edit list itself it was applied twice, so its reader gets the file without them.
JAGE_TEST(playback, each_track_s_edit_list_is_found) {
    platform::MappedFile file;
    if (!file.open(JAGE_VIDEO_FILES "bframes.mp4")) { JAGE_CHECK(false); return; }
    const auto lists = edit_lists(file.bytes());
    JAGE_CHECK(lists.size() == 2);
    for (const auto at : lists) JAGE_CHECK(std::memcmp(file.bytes().data() + at, "edts", 4) == 0);
    JAGE_CHECK(edit_lists(file.bytes().first(200)).empty());
}
// Bug: a seek behind the last picture found none and failed the movie.
JAGE_TEST(playback, a_seek_into_the_sound_after_the_pictures) {
    for (const bool loop : {false, true}) {
        Stage s;
        Options options;
        options.loop = loop;
        JAGE_CHECK(s.player.play(late, options));
        if (!next(s.player, s.frame)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(s.player.info().duration > 1.05 && s.player.seek(1.05));
        test::HangDeadline wait;
        bool picture = false;
        while (wait.open() && !picture && !s.player.stats().finished) {
            picture = s.player.update(1.0 / 240, s.frame);
            s.mixer.frame(1.0 / 240);
            platform::sleep_ns(100000);
        }
        JAGE_CHECK(s.player.error().empty() && picture == loop && s.player.stats().finished == !loop);
        if (loop && picture) JAGE_CHECK(number(s.frame, 320) == 0 && s.frame.wrap);
    }
}
// Bug: a stop waited until the whole sound track was decoded.
JAGE_TEST(playback, a_stop_ends_an_open_that_still_decodes) {
    static std::atomic<bool> entered, left_early;
    entered = left_early = false;
    class Slow final : public Decoder {
        bool open(const std::string&, Info&, assets::AudioClip&, std::string&) override {
            test::HangDeadline wait;
            entered = true;
            while (!stopped() && wait.open()) platform::sleep_ns(100000);
            left_early = stopped();
            return false;
        }
        bool seek(double, std::string&) override { return false; }
        bool read(Frame&, std::string&) override { return false; }
    };
    audio::Engine mixer;
    Player player(mixer, +[]() -> std::unique_ptr<Decoder> { return std::make_unique<Slow>(); });
    JAGE_CHECK(player.play(movie));
    test::HangDeadline wait;
    while (!entered && wait.open()) platform::sleep_ns(100000);
    player.stop();
    JAGE_CHECK(entered && left_early);
}
JAGE_TEST(playback, a_stopped_decoder_reads_no_sound) {
    const std::atomic<bool> stop{true};
    auto decoder = platform_decoder();
    Info info;
    assets::AudioClip pcm;
    std::string error;
    decoder->watch(stop);
    JAGE_CHECK(!decoder->open(movie, info, pcm, error) && pcm.samples.empty());
}
JAGE_TEST(playback, sound_is_placed_by_time) {
    assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 2;
    const auto put = [&](double seconds, std::size_t frames) {
        float* to = place_sound(pcm, seconds, frames * 2);
        if (to != nullptr) std::fill_n(to, frames * 2, 1.0f);
        return to == nullptr ? std::size_t{0} : static_cast<std::size_t>(to - pcm.samples.data()) / 2;
    };
    JAGE_CHECK(put(0.5, 1024) == 24000 && pcm.samples[47999] == 0.0f && pcm.samples[48000] == 1.0f);
    JAGE_CHECK(put(0.5427, 1024) == 25024);  // a trimmed priming stamps the next samples late
    JAGE_CHECK(put(1.0, 1024) == 48000 && pcm.samples[95999] == 0.0f);
    const std::size_t size = pcm.samples.size();
    JAGE_CHECK(place_sound(pcm, 602, 2) == nullptr && place_sound(pcm, std::nan(""), 2) == nullptr && pcm.samples.size() == size);
}
// A track without a colour tag follows its height: BT.709 from 720 lines on.
JAGE_TEST(playback, untagged_colour_follows_the_height) {
    JAGE_CHECK(bt709(Matrix::Unnamed, 720) && bt709(Matrix::Unnamed, 1080) && !bt709(Matrix::Unnamed, 576));
    JAGE_CHECK(bt709(Matrix::Bt709, 360) && !bt709(Matrix::Other, 1080));
    const auto red = [](bool hd, std::uint8_t y, std::uint8_t u, std::uint8_t v) {
        const std::vector<std::uint8_t> luma(4, y);
        std::vector<std::uint8_t> out;
        to_rgba({luma.data(), &u, &v, 2, 1, 1}, 2, 2, hd, out);
        return out.size() == 16 && out[12] >= 253 && out[13] <= 2 && out[14] <= 2 && out[15] == 255;
    };
    JAGE_CHECK(red(true, 63, 102, 240) && red(false, 81, 90, 240) && !red(false, 63, 102, 240));
}
JAGE_TEST(playback, reads_the_packaged_bytes) {
    class MountedMovie final : public platform::MountedTree {
        bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
            return relative == "intro.mp4" && platform::read_file(movie, out);
        }
        bool stat(std::string_view, platform::FileInfo&) const override { return false; }
        bool list(std::string_view, std::vector<platform::FileInfo>&) const override { return false; }
    };
    test::TempDir dir("mounted-movie");
    const auto root = dir.child("movie");
    platform::mount(root, std::make_shared<MountedMovie>());
    audio::Engine mixer;
    Player player(mixer);
    Frame frame;
    JAGE_CHECK(player.play(platform::join(root, "intro.mp4")));
    JAGE_CHECK(next(player, frame) && number(frame, 320) == 0);
    player.stop();
    platform::unmount(root);
}
JAGE_TEST(playback, refuses_invalid_media) {
    audio::Engine mixer;
    Player player(mixer);
    Frame f;
    JAGE_CHECK(player.play(JAGE_VIDEO_FILES "playback.cpp"));
    JAGE_CHECK(!next(player, f) && !player.error().empty());
}
JAGE_TEST(playback, bounded_mp4_tables) {
    platform::MappedFile file;
    JAGE_CHECK(file.open(JAGE_VIDEO_FILES "linux.mp4"));
    Tracks tracks;
    Info info;
    const auto bytes = file.bytes();
    JAGE_CHECK(demux(bytes, tracks, info) && tracks.pictures.size() == 60 && !tracks.audio.empty());
    if (bytes.empty()) return;
    JAGE_CHECK(!demux(bytes.first(bytes.size()/2), tracks, info));
    std::vector<std::uint8_t> corrupt(bytes.begin(), bytes.end());
    constexpr std::string_view type = "stsz";
    const auto where = std::search(corrupt.begin(), corrupt.end(), type.begin(), type.end());
    JAGE_CHECK(corrupt.end() - where >= 16);
    if (corrupt.end() - where < 16) return;
    std::fill_n(where + 12, 4, std::uint8_t{255});
    JAGE_CHECK(!demux(corrupt, tracks, info));
}
// Bug: the reader knew no edit list, so sound that starts at 0.5 s played with the first picture.
JAGE_TEST(playback, an_edit_list_delays_its_track) {
    platform::MappedFile file;
    JAGE_CHECK(file.open(JAGE_VIDEO_FILES "linux-late.mp4"));
    std::vector<std::uint8_t> bytes(file.bytes().begin(), file.bytes().end());
    Tracks tracks;
    Info info;
    JAGE_CHECK(demux(bytes, tracks, info) && tracks.pictures.size() == 30 && tracks.pictures.front().pts <= 0);
    JAGE_CHECK(std::abs(tracks.delay + 312.0 / 48000 - 0.5) < 0.001 && tracks.skip == 0);
    JAGE_CHECK(info.duration > 1.05 && info.duration < 2 && std::abs(info.fps - 30) < 0.01);  // the sound outlasts the pictures
    constexpr std::string_view type = "elst";
    const auto video = std::search(bytes.begin(), bytes.end(), type.begin(), type.end());
    if (bytes.end() - video < 64) { JAGE_CHECK(false); return; }
    const auto sound = std::search(video + 4, bytes.end(), type.begin(), type.end());
    if (bytes.end() - sound < 40) { JAGE_CHECK(false); return; }
    const auto refused = [&](std::ptrdiff_t at, std::uint8_t value) {
        auto changed = bytes;
        changed[static_cast<std::size_t>(sound - bytes.begin() + at)] = value;
        return !sound_edit(changed).understood && !demux(changed, tracks, info);
    };
    JAGE_CHECK(refused(11, 3) && refused(11, 0) && refused(4, 2));    // a third entry, none, an unknown version
    JAGE_CHECK(refused(12, 255) && refused(21, 2) && refused(16, 0));  // a delay past the longest movie, twice the speed, no empty edit first
}
JAGE_TEST(playback, build_rendition) {
    platform::ScopedTempDir dir("video-encode", false);
    std::string error;
    std::string file = JAGE_VIDEO_FILES "2.mp4";
    JAGE_CHECK(jage::build::encode_movie("macos", file, dir, 0, error) && file == JAGE_VIDEO_FILES "2.mp4");
    std::string tool;
    if (!platform::get_env("JAGE_FFMPEG", tool) || tool.empty()) {
        std::string missing = dir.child("missing.mp4");
        JAGE_CHECK(!jage::build::encode_movie("linux", missing, dir, 1, error) && !error.empty());
        return;
    }
    std::string second = file;
    JAGE_CHECK(jage::build::encode_movie("linux", file, dir, 1, error));
    JAGE_CHECK(jage::build::encode_movie("linux", second, dir, 2, error));
    platform::MappedFile a, b;
    Tracks tracks;
    Info info;
    JAGE_CHECK(a.open(file) && b.open(second) && std::ranges::equal(a.bytes(), b.bytes()));
    JAGE_CHECK(demux(a.bytes(), tracks, info) && info.sound && tracks.pictures.size() == 60);
}

#if defined(__APPLE__) || defined(__ANDROID__) || defined(_WIN32)
JAGE_TEST(numbered_minute, every_picture_in_order_through_the_loop) {
    Stage s;
    Options options;
    options.loop = true;
    JAGE_CHECK(s.player.play(JAGE_VIDEO_FILES "60.mp4", options));
    int wrong = 0;
    for (int i = 0; i <= 1802; ++i) {
        if (i > 0) s.mixer.frame(1.0 / 30);
        if (!next(s.player, s.frame)) { JAGE_CHECK(false); return; }
        wrong += number(s.frame, 1920) != i % 1800 || s.frame.wrap != (i == 1800) || std::abs(s.media() * 30 - i) > 1 ? 1 : 0;
    }
    JAGE_CHECK(wrong == 0 && s.player.stats().loops == 1 && s.player.stats().dropped == 0);
    JAGE_CHECK(s.player.seek(30.5));
    JAGE_CHECK(next(s.player, s.frame) && number(s.frame, 1920) == 915 && s.player.stats().seek_pictures <= 30);
}
JAGE_TEST(synchronisation, numbered_frames_against_master_tap) {
    JAGE_CHECK(test::timing_holds("1080p30 movie", "40 ms p95, 1% drops, 1 ms CPU, one frame loop, 250 ms CPU seek", [] {
        return verify(JAGE_VIDEO_FILES "60.mp4", Verify::Suite);
    }));
}
#endif
}
int main(int argc, char** argv) { return test::run(argc, argv); }
