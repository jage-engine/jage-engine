#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/platform/file.hpp"
#include "jage/replication/bench.hpp"
#include "jage/replication/view.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

BenchOptions short_zone() {
    BenchOptions o;
    o.clients = 6;
    o.npcs = 60;
    o.area = 300;
    o.radius = 70;
    o.seconds = 3;
    o.repeats = 1;
    o.predict = true;
    o.push_every = 20;
    o.world_hash = true;
    return o;
}

std::vector<std::vector<std::string>> read_csv(const std::string& path) {
    std::vector<std::uint8_t> bytes;
    std::vector<std::vector<std::string>> rows;
    if (!platform::read_file(path, bytes)) return rows;
    std::vector<std::string> row(1);
    for (const std::uint8_t c : bytes) {
        if (c == '\n') { rows.push_back(row); row.assign(1, {}); }
        else if (c == ',') row.emplace_back();
        else row.back().push_back(static_cast<char>(c));
    }
    return rows;
}

}  // namespace

// A short predicting zone drawn offscreen: PNG frames come out with bodies and the overlay, the overlay's values are the
// bench's own seconds, and the world of every tick is the same as without the view.
JAGE_TEST(view, draws_a_session_and_leaves_it_as_it_was) {
    if (!jage::test::require_graphics_device(jage::test::try_create_native_device("view-tests"), "the session view")) return;
    BenchOptions o = short_zone();
    const BenchReport plain = run_bench(o);
    check(plain.ok && plain.repeats.size() == 1 && plain.repeats[0].world_hashes.size() == 6 * 30, "the bench without the view: " + plain.error);
    if (!plain.ok) return;

    const jage::test::TempDir dir("net-view", true);
    ViewOptions vo;
    vo.width = 480;
    vo.height = 270;
    vo.fps = 30;
    vo.capture = platform::join(dir.path(), "frames");
    vo.csv = platform::join(dir.path(), "view.csv");
    vo.camera = ViewCamera::Follow;
    vo.clients = o.clients;
    vo.npcs = o.npcs;
    vo.area = o.area;
    vo.radius = o.radius;
    std::string error;
    std::unique_ptr<SessionViewer> viewer = make_viewer(vo, error);
    check(viewer != nullptr, "the view starts: " + error);
    if (!viewer) return;
    o.viewer = viewer.get();
    const BenchReport viewed = run_bench(o);
    const ViewReport vr = viewer->finish();
    std::printf("    %llu frames, %llu captured, %.2f ms per frame, %u warnings\n", static_cast<unsigned long long>(vr.frames), static_cast<unsigned long long>(vr.captured), vr.frame_ms_mean, vr.warnings);
    check(viewed.ok && vr.error.empty() && vr.warnings == 0, "the viewed run ends clean: " + viewed.error + vr.error);
    check(vr.frames == 90 && vr.captured == 90, "three measured seconds at 30 frames a second, every one captured");
    check(viewed.repeats[0].world_hashes == plain.repeats[0].world_hashes, "every tick's world is the same with the view as without");
    check(viewed.repeats[0].kbps_per_client_mean == plain.repeats[0].kbps_per_client_mean && viewed.repeats[0].resimulated_ticks == plain.repeats[0].resimulated_ticks,
          "the bandwidth and the replays are the same");

    // the overlay shows the second the bench closed last, as its CSV holds it
    const std::vector<std::vector<std::string>> rows = read_csv(vo.csv);
    check(rows.size() == 91, "a CSV row per captured frame");
    std::size_t compared = 0;
    for (std::size_t i = 1; i < rows.size(); ++i) {
        const std::vector<std::string>& r = rows[i];
        if (r.size() < 12) continue;
        const long second = std::strtol(r[5].c_str(), nullptr, 10);
        if (second < 0 || static_cast<std::size_t>(second) >= viewed.series.size()) continue;
        const BenchSecond& s = viewed.series[static_cast<std::size_t>(second)];
        const bool same = std::fabs(std::strtod(r[6].c_str(), nullptr) - s.server_ms) < 1e-4 && std::fabs(std::strtod(r[7].c_str(), nullptr) - s.kbps_per_client) < 0.006 &&
                          std::fabs(std::strtod(r[8].c_str(), nullptr) - s.corrections_per_client) < 6e-4;
        check(same, "frame " + r[0] + " shows second " + r[5] + " as the bench measured it");
        ++compared;
    }
    check(compared >= 50, "the frames after the first second compare");

    // a frame holds the dark ground, the connection hues and the overlay's light text
    std::vector<std::uint8_t> png;
    check(platform::read_file(platform::join(vo.capture, "frame-000060.png"), png), "a frame was written");
    assets::Image img;
    std::string why;
    check(assets::decode_png(png, img, why) && img.width == vo.width && img.height == vo.height, "the frame decodes at the view's size: " + why);
    std::set<std::uint32_t> colours;
    std::size_t dark = 0, light = 0;
    for (std::size_t i = 0; i + 3 < img.pixels.size(); i += 4) {
        const std::uint8_t* p = &img.pixels[i];
        colours.insert(static_cast<std::uint32_t>(p[0] >> 3) << 10 | static_cast<std::uint32_t>(p[1] >> 3) << 5 | static_cast<std::uint32_t>(p[2] >> 3));
        if (p[0] < 40 && p[1] < 40 && p[2] < 48) ++dark;
        if (p[0] > 220 && p[1] > 220 && p[2] > 220) ++light;
    }
    const std::size_t pixels = img.pixels.size() / 4;
    std::printf("    frame 60: %zu colours, %.1f %% dark, %.2f %% light\n", colours.size(), 100.0 * static_cast<double>(dark) / static_cast<double>(pixels),
                100.0 * static_cast<double>(light) / static_cast<double>(pixels));
    check(dark * 2 > pixels && light > 200 && colours.size() > 60, "a dark ground under bodies and light text");
}

// `net session play --world-hash` writes the same world-hashes.csv with the view on as without it, and its JSON carries the view's report.
JAGE_TEST(view, play_hashes_the_same_world_with_the_view_on) {
    if (!jage::test::require_graphics_device(jage::test::try_create_native_device("view-tests"), "the session view")) return;
    const std::string self = platform::executable_path();
    const jage::test::TempDir dir("net-view-play", true);
    const std::string off = platform::join(dir.path(), "off"), on = platform::join(dir.path(), "on"), csv = platform::join(dir.path(), "view.csv");
    platform::ProcessResult r;
    const std::string_view plain[] = {"net", "session", "play", "--clients", "2", "--seconds", "6", "--world-hash", "--out", off, "--json"};
    check(jage::test::run_process(self, plain, r) && r.stdout_text.find("\"match\":true") != std::string::npos && r.stdout_text.find("\"view\"") == std::string::npos,
          "play without the view: no view report");
    const std::string_view viewed[] = {"net", "session", "play", "--clients", "2", "--seconds", "6", "--world-hash", "--out", on, "--view-csv", csv, "--view-size", "320x180", "--view-fps", "30", "--json"};
    check(jage::test::run_process(self, viewed, r) && r.stdout_text.find("\"match\":true") != std::string::npos, "play with the view");
    std::printf("    %s\n", r.stdout_text.substr(r.stdout_text.find("\"view\"") == std::string::npos ? 0 : r.stdout_text.find("\"view\"")).c_str());
    check(r.stdout_text.find("\"view\":{\"frames\":") != std::string::npos && r.stdout_text.find("\"warnings\":0") != std::string::npos &&
              r.stdout_text.find("\"stopped\":false") != std::string::npos,
          "the JSON carries the view's frames, cost, warnings and whether it stopped the run");
    std::vector<std::uint8_t> a, b;
    check(platform::read_file(platform::join(off, "world-hashes.csv"), a) && platform::read_file(platform::join(on, "world-hashes.csv"), b) && a.size() > 100 && a == b,
          "every tick's world hash is the same with the view on");
}

// Far out the picture stands about the session's own centre: the bodies are in it as they are about zero.
JAGE_TEST(view, a_session_far_out_is_drawn_about_its_centre) {
    if (!jage::test::require_graphics_device(jage::test::try_create_native_device("view-tests"), "the session view")) return;
    for (const bool distant : {false, true}) {
        BenchOptions o = short_zone();
        o.seconds = 1;
        o.has_origin = distant;
        if (distant) o.origin[0] = o.origin[2] = 806'000;
        const jage::test::TempDir dir(distant ? "net-view-far" : "net-view-near", true);
        ViewOptions vo;
        vo.width = 480;
        vo.height = 270;
        vo.fps = 4;  // the second starts at a tick, not at a frame: three or four of them
        vo.capture = dir.path();
        vo.camera = ViewCamera::Top;
        vo.overlay = false;
        vo.clients = o.clients;
        vo.npcs = o.npcs;
        vo.area = o.area;
        vo.radius = o.radius;
        vo.centre = {o.origin[0], o.origin[1], o.origin[2]};
        std::string error;
        std::unique_ptr<SessionViewer> viewer = make_viewer(vo, error);
        check(viewer != nullptr, "the view starts: " + error);
        if (!viewer) return;
        o.viewer = viewer.get();
        const BenchReport run = run_bench(o);
        const ViewReport vr = viewer->finish();
        check(run.ok && vr.error.empty() && vr.captured >= 3, "the run ends clean with its frames, " + std::to_string(vr.captured) + ": " + run.error + vr.error);
        std::vector<std::uint8_t> png;
        assets::Image img;
        std::string why;
        check(platform::read_file(platform::join(vo.capture, "frame-000001.png"), png) && assets::decode_png(png, img, why), "the frame reads: " + why);
        std::size_t lit = 0;
        for (std::size_t i = 0; i + 3 < img.pixels.size(); i += 4)
            if (std::max({img.pixels[i], img.pixels[i + 1], img.pixels[i + 2]}) > 110) ++lit;
        std::printf("    %s: %zu lit pixels\n", distant ? "806 km out" : "about zero", lit);
        check(lit > 500, std::string("the bodies stand in the picture ") + (distant ? "far out" : "about zero"));
    }
}

// The bench without a viewer and with one that is refused: the factory names why, and a run never needs it.
JAGE_TEST(view, options_are_checked) {
    ViewOptions vo;
    vo.camera_script = "/nonexistent/camera.json";
    vo.capture = "";
    std::string error;
    check(make_viewer(vo, error) == nullptr && error.find("camera script") != std::string::npos, "a camera script that does not read is refused: " + error);
    ViewCamera c{};
    check(view_camera_from("follow", c) && c == ViewCamera::Follow && !view_camera_from("spin", c), "the camera presets by name");
}
