#include "jage/player/annotate.hpp"
#include "jage/player/annotate_draft.hpp"
#include "jage/player/annotate_marks.hpp"
#if defined(JAGE_TEST_ANNOTATE_CLIP)
#include "../src/annotate_clip.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/scene/transform.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/physics/physics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/capture.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/bindings.hpp"
#include "jage/text/localization.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/test/test.hpp"
#include "jage/test/git.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/text_layout.hpp"

namespace {
namespace a = jage::player::annotate;
namespace p = jage::platform;

std::vector<std::uint8_t> make_synthetic_rgba(std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0u);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
            px[off + 0] = static_cast<std::uint8_t>((x * 255u) / std::max(1u, w - 1u));
            px[off + 1] = static_cast<std::uint8_t>((y * 255u) / std::max(1u, h - 1u));
            px[off + 2] = static_cast<std::uint8_t>(((x + y) * 127u) / std::max(1u, w + h));
            px[off + 3] = 255u;
        }
    }
    return px;
}

std::vector<std::uint8_t> make_minimal_png(std::uint32_t w, std::uint32_t h) {
    jage::assets::Image img;
    img.width = w;
    img.height = h;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels = make_synthetic_rgba(w, h);
    return jage::assets::encode_png(img);
}

a::Annotation make_sample_annotation() {
    a::Annotation ann;
    ann.project_id = "harbour";
    ann.source = "player";
    ann.status = "inbox";
    ann.category = "look";
    ann.summary = "Cliff seam darkens under low sun";
    ann.created_utc = "2026-12-01T12:10:00Z";
    ann.image.width = 64;
    ann.image.height = 36;
    ann.image.dpi_scale = 1.0f;
    ann.camera.eye = {12.5f, 4.2f, -18.0f};
    ann.camera.forward = {0.0f, -0.25f, 0.968246f};
    ann.camera.up = {0.0f, 0.968246f, 0.25f};
    ann.world.scene = "main";
    ann.world.scenes = {"main"};
    ann.environment.engine_version = "0.1.0";
    ann.environment.engine_commit = "f11d8c256";
    ann.environment.project_commit = "1234567890ab";
    ann.environment.profile = "desktop";
    ann.environment.quality_tier = "high";
    ann.environment.backend = "metal";
    ann.environment.frame = 12;
    ann.environment.sim_step = 12;

    a::Stroke st;
    st.kind = "arrow";
    st.color = "#ff4d4d";
    st.width = 3.0f;
    st.from = {0.2f, 0.3f};
    st.to = {0.6f, 0.7f};
    ann.strokes.push_back(st);

    a::Pin pin;
    pin.number = 1;
    pin.position = {0.5f, 0.5f};
    pin.pixel = {32, 18};
    pin.color = "#ff4d4d";
    pin.note = "Seam visible here";
    ann.pins.push_back(pin);
    return ann;
}

class FakeEncoder final : public jage::player::capture::Encoder {
public:
    explicit FakeEncoder(std::atomic<int>* frames_counter) : frames_(frames_counter) {}

    jage::player::capture::Status open(const std::string& path, const jage::player::capture::RecordingDesc& desc,
                                       const jage::player::capture::AudioFormat&, std::int64_t,
                                       jage::player::capture::RecordingDesc& taken, std::string&) override {
        path_ = path;
        taken = desc;
        return jage::player::capture::Status::Ok;
    }
    p::NativeSurface surface() const noexcept override { return {}; }
    void frame(std::int64_t, std::int64_t, bool) override {
        if (frames_ != nullptr) frames_->fetch_add(1, std::memory_order_relaxed);
    }
    void audio(std::span<const float>, std::uint32_t, std::uint32_t, std::int64_t) override {}
    jage::player::capture::Status poll(std::string&) override { return jage::player::capture::Status::Ok; }
    jage::player::capture::Status finish(std::string& error) override {
        // Write a minimal valid MP4 ftyp header so clip.mp4 is non-empty and verifiable.
        static constexpr std::uint8_t kMp4[] = {0, 0, 0, 16, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0, 0, 0, 0};
        if (!p::write_file(path_, kMp4)) {
            error = "cannot write fake mp4";
            return jage::player::capture::Status::FileError;
        }
        return jage::player::capture::Status::Ok;
    }

private:
    std::string path_;
    std::atomic<int>* frames_ = nullptr;
};

// Minimal valid GLB containing one triangle mesh + one embedded PBR material.
std::vector<std::uint8_t> make_minimal_glb() {
    struct Vert { float x, y, z; };
    const Vert verts[3] = {{-1.0f, -1.0f, 0.0f}, {1.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}};
    const std::uint16_t idx[3] = {0, 1, 2};
    std::vector<std::uint8_t> bin(sizeof(verts) + sizeof(idx) + 2, 0u);
    std::memcpy(bin.data(), verts, sizeof(verts));
    std::memcpy(bin.data() + sizeof(verts), idx, sizeof(idx));

    const std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"name":"TriNode","mesh":0}],)"
        R"("materials":[{"name":"EmbeddedMat","pbrMetallicRoughness":{"baseColorFactor":[0.8,0.2,0.2,1.0],"metallicFactor":0.0,"roughnessFactor":0.5}}],)"
        R"("meshes":[{"name":"TriMesh","primitives":[{"attributes":{"POSITION":0},"indices":1,"material":0}]}],)"
        R"("buffers":[{"byteLength":44}],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36,"target":34962},{"buffer":0,"byteOffset":36,"byteLength":6,"target":34963}],)"
        R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[-1,-1,0],"max":[1,1,0]},{"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}]})";
    std::string jpad = json;
    while (jpad.size() % 4 != 0) jpad.push_back(' ');
    while (bin.size() % 4 != 0) bin.push_back(0u);

    const std::uint32_t total = static_cast<std::uint32_t>(12 + 8 + jpad.size() + 8 + bin.size());
    std::vector<std::uint8_t> out;
    auto push_u32 = [&](std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    };
    push_u32(0x46546C67u);  // glTF
    push_u32(2u);
    push_u32(total);
    push_u32(static_cast<std::uint32_t>(jpad.size()));
    push_u32(0x4E4F534Au);  // JSON
    out.insert(out.end(), jpad.begin(), jpad.end());
    push_u32(static_cast<std::uint32_t>(bin.size()));
    push_u32(0x004E4942u);  // BIN
    out.insert(out.end(), bin.begin(), bin.end());
    return out;
}

}  // namespace

// 1. Store JSON round-trip, validation, bounds, deterministic ID, latest.json, and git commit reader.
JAGE_TEST(annotate, every_kind_of_stroke_keeps_its_note_through_undo_capture_and_storage) {
    a::Marks marks;
    auto annotation = make_sample_annotation();
    annotation.id = "ann-with-note";
    std::string error;
    for (auto tool : {a::Tool::Arrow, a::Tool::Rect, a::Tool::Freehand}) {
        marks.load({}, {});
        marks.tool = tool;
        JAGE_CHECK(marks.press(0.1f, 0.1f, 800, 600, {}) == a::Marks::Pressed::Drawing);
        JAGE_CHECK(marks.drag(0.8f, 0.6f, 800, 600));
        JAGE_CHECK(marks.release(0.8f, 0.6f, 800, 600, {}));
        JAGE_CHECK(marks.set_note("check") && marks.set_note("check this edge"));
        JAGE_CHECK(marks.undo() && marks.count() == 1 && marks.redo());
        annotation.strokes = marks.strokes();
        const auto json = a::to_json(annotation);
        a::Annotation read;
        JAGE_CHECK(a::from_json(json, read, error));
        JAGE_CHECK(jage::core::json::write(a::to_json(read)).contains("check this edge"));
        a::CaptureRequest request;
        const auto* strokes = json.find("strokes");
        JAGE_CHECK(strokes != nullptr);
        if (!strokes) return;
        JAGE_CHECK(a::parse_capture_request_json(R"({"category":"look","strokes":)" + jage::core::json::write(*strokes) + "}", 0, request, error));
        annotation.strokes = request.strokes;
        auto invalid = *strokes;
        invalid.as_array().front().set("note", jage::core::json::Value(std::string(a::kMaxTextBytes + 1, 'x')));
        JAGE_CHECK(!a::parse_capture_request_json(R"({"category":"look","strokes":)" + jage::core::json::write(invalid) + "}", 0, request, error));
        JAGE_CHECK(jage::core::json::write(a::to_json(annotation)).contains("check this edge"));
    }
}

JAGE_TEST(annotate, the_saved_diagnostics_replace_the_longest_folder_and_leave_the_original_line_alone) {
    const jage::test::TempDir tmp("annotation-paths");
    const auto project = tmp.child("nested project");
    JAGE_CHECK(p::create_directories(project));
    const auto make = [&]<class Ring>(std::type_identity<Ring>) {
        if constexpr (std::is_constructible_v<Ring, std::string_view>) return std::make_unique<Ring>(project);
        else return std::make_unique<Ring>();
    };
    auto ring = make(std::type_identity<a::DiagnosticsRing>{});
    const auto home = p::user_home_directory();
    const auto data = p::persistent_data_path();
    const auto temp = p::temp_directory();
    const auto line = p::join(home, "log") + " (" + p::join(data, "crashes/record") + ") " +
                      p::join(project, "cache/file") + " " + p::join(temp, "scratch");
    std::string alternate = line;
    std::replace(alternate.begin(), alternate.end(), '/', '\\');
#if defined(_WIN32) || defined(__APPLE__)
    for (auto& ch : alternate) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
#endif
    const auto original = alternate;
    ring->record(jage::core::Severity::Warning, "assets", line);
    ring->record(jage::core::Severity::Error, "player", alternate);
    ring->record(jage::core::Severity::Error, "player", alternate);
    JAGE_CHECK(alternate == original);
    auto note = make_sample_annotation();
    note.telemetry.diagnostics = ring->snapshot();
    const auto png = make_minimal_png(16, 16);
    std::string folder, error, json;
    JAGE_CHECK(a::write_annotation(tmp.child("notes"), note, png, png, folder, error));
    JAGE_CHECK(p::read_text(p::join(folder, "annotation.json"), json));
    for (const auto& root : {home, data, project, temp}) if (!root.empty()) JAGE_CHECK(!json.contains(root));
    a::Annotation read;
    JAGE_CHECK(a::read_annotation(folder, read, error) && read.telemetry.diagnostics.size() == 2);
    for (const auto& entry : read.telemetry.diagnostics) {
        JAGE_CHECK(entry.message.contains("<data>") && entry.message.contains("<project>") && entry.message.contains("<temp>"));
        if (!home.empty()) JAGE_CHECK(entry.message.contains("<home>"));
        JAGE_CHECK(entry.count == (entry.severity == "error" ? 2u : 1u));
    }
}

JAGE_TEST(annotate, store_json_roundtrip_validation_and_deterministic_ids) {
    JAGE_CHECK(a::valid_id("ann-7c9f2a4b10e3"));
    JAGE_CHECK(!a::valid_id(""));
    JAGE_CHECK(!a::valid_id("../escape"));
    JAGE_CHECK(!a::valid_id("UPPER"));
    JAGE_CHECK(!a::valid_id("with space"));
    JAGE_CHECK(!a::valid_id(std::string(65, 'a')));
    JAGE_CHECK(a::stays_below_relative("inbox/ann-123/raw.png"));
    JAGE_CHECK(!a::stays_below_relative("/abs/path"));
    JAGE_CHECK(!a::stays_below_relative("inbox/../secret"));
    JAGE_CHECK(!a::stays_below_relative("~/home"));
    JAGE_CHECK(!a::stays_below_relative("C:/drive"));
    JAGE_CHECK(a::project_id_slug("My Harbour!! 2026") == "my-harbour-2026");
    JAGE_CHECK(a::project_id_slug("!!!") == "project");

    const jage::test::TempDir tmp("annotate-store");
    const std::string root = tmp.child("annotations");
    const std::vector<std::uint8_t> png = make_minimal_png(16, 16);

    a::Annotation ann1 = make_sample_annotation();
    a::Annotation ann2 = make_sample_annotation();
    ann2.created_utc = "2026-12-02T00:00:00Z";
    ann2.telemetry.gpu_frame_ms = 9.5;
    ann1.image.raw_sha256 = jage::core::sha256(png).hex();
    ann1.image.annotated_sha256 = ann1.image.raw_sha256;
    ann2.image.raw_sha256 = ann1.image.raw_sha256;
    ann2.image.annotated_sha256 = ann1.image.raw_sha256;
    const std::string id1 = a::derive_annotation_id(ann1);
    const std::string id2 = a::derive_annotation_id(ann2);
    JAGE_CHECK(id1 == id2 && id1.starts_with("ann-") && id1.size() == 16);

    std::string pkg_dir, err;
    JAGE_CHECK(a::write_annotation(root, ann1, png, png, pkg_dir, err));
    JAGE_CHECK(ann1.id == id1);

    a::Annotation loaded;
    JAGE_CHECK(a::read_annotation(pkg_dir, loaded, err));
    auto legacy = a::to_json(ann1);
    legacy.find("files")->erase("clip");
    legacy.find("strokes")->as_array().front().erase("note");
    JAGE_CHECK(p::write_text(p::join(pkg_dir, "annotation.json"), jage::core::json::write(legacy)));
    JAGE_CHECK(a::read_annotation(pkg_dir, loaded, err) && loaded.files.clip.empty());
    const auto converted = a::to_json(loaded);
    const auto& strokes = converted.find("strokes")->as_array();
    JAGE_CHECK(strokes.size() == 1 && !strokes.front().find("note"));
    JAGE_CHECK(loaded.id == ann1.id && loaded.summary == ann1.summary && loaded.pins.size() == 1 && loaded.strokes.size() == 1);

    JAGE_CHECK(a::write_latest(root, ann1, "2026-12-01T12:11:00Z", err));
    a::Latest latest;
    JAGE_CHECK(a::read_latest(root, latest, err));
    JAGE_CHECK(latest.id == ann1.id && latest.package_rel == "inbox/" + ann1.id && latest.annotation_rel == "inbox/" + ann1.id + "/annotation.json");

    // Bounds enforcement.
    a::Annotation bad = make_sample_annotation();
    bad.summary = std::string(a::kMaxTextBytes + 1, 'x');
    JAGE_CHECK(!a::write_annotation(root, bad, png, png, pkg_dir, err));
    bad = make_sample_annotation();
    bad.summary = std::string("\xFF\xFE");
    JAGE_CHECK(!a::write_annotation(root, bad, png, png, pkg_dir, err));
    bad = make_sample_annotation();
    bad.pins.resize(a::kMaxPins + 1);
    JAGE_CHECK(!a::write_annotation(root, bad, png, png, pkg_dir, err));
    bad = make_sample_annotation();
    bad.strokes.resize(a::kMaxStrokes + 1);
    JAGE_CHECK(!a::write_annotation(root, bad, png, png, pkg_dir, err));

    const jage::test::GitIsolation isolated;
    JAGE_CHECK(isolated.ok());
    if (!isolated.ok()) return;
    const std::string wt = tmp.child("wt");
    const std::string nested = p::join(wt, "untracked");
    JAGE_CHECK(p::create_directories(nested));
    JAGE_CHECK(p::write_text(p::join(wt, "project.json"), "{}") && p::write_text(p::join(nested, "project.json"), "{}"));
    JAGE_CHECK(a::read_project_git_commit(wt) == "unknown");
    const auto git = [&](std::initializer_list<std::string_view> args) {
        p::ProcessResult result;
        const auto env = p::git_environment();
        JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "git", {args.begin(), args.size()}, result, wt, env, true) && result.exit_code == 0);
        return result.stdout_text;
    };
    (void)git({"init", "-q"});
    (void)git({"add", "project.json"});
    (void)git({"-c", "user.name=test", "-c", "user.email=test", "-c", "commit.gpgsign=false", "commit", "-qm", "base"});
    (void)git({"pack-refs", "--all"});
    const auto head = git({"rev-parse", "HEAD"}).substr(0, 12);
    JAGE_CHECK(head.size() == 12 && a::read_project_git_commit(wt) == head);
    JAGE_CHECK(a::read_project_git_commit(nested) == "unknown");
    const auto linked = tmp.child("linked");
    (void)git({"worktree", "add", "-q", "--detach", linked});
    JAGE_CHECK(a::read_project_git_commit(linked) == head);
    JAGE_CHECK(a::read_project_git_commit(tmp.child("not-a-repo")) == "unknown");
}

// 2. Dual inbox discovery, collision suffixes, non-ASCII UTF-8 import, symlink refusal, and unrelated/dangling file preservation.
static std::string g_inbox;
JAGE_TEST(annotate, a_note_is_saved_without_the_figure_that_cannot_be_written) {
    const jage::test::TempDir tmp("annotate-figure");
    const std::string root = tmp.child("annotations");
    g_inbox = p::join(root, "inbox");
    // a folder lies where the file would go
    a::set_package_companion([]() -> std::vector<std::uint8_t> {
        std::vector<p::FileInfo> notes;
        JAGE_CHECK(p::list_directory(g_inbox, notes) && notes.size() == 1 && p::create_directories(p::join(p::join(g_inbox, notes[0].name), a::kAnimationFile)));
        return {1, 2, 3};
    });
    std::vector<std::string> warnings;
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) { if (d.severity == jage::core::Severity::Warning) static_cast<std::vector<std::string>*>(to)->emplace_back(d.message); }, &warnings);
    a::Annotation note = make_sample_annotation(), back;
    const std::vector<std::uint8_t> png = make_minimal_png(16, 16);
    std::string folder, error;
    const bool saved = a::write_annotation(root, note, png, png, folder, error);
    jage::core::replace_diagnostic_sink(before, user);
    a::set_package_companion(nullptr);
    JAGE_CHECK(saved && a::read_annotation(folder, back, error) && back.summary == note.summary && back.files.animation.empty());
    JAGE_CHECK(warnings.size() == 1 && warnings[0].find("without the figure") != std::string::npos);
}

JAGE_TEST(annotate, a_failed_clip_write_keeps_the_mark_and_a_failed_mark_leaves_no_folder) {
    const jage::test::TempDir tmp("annotation-write");
    const auto root = tmp.child("annotations");
    const auto png = make_minimal_png(16, 16);
    const std::vector<std::uint8_t> clip{1, 2, 3};
    auto note = make_sample_annotation();
    std::string folder, error;
    const auto block = [](void* user, std::string_view path) {
        if (p::file_name(path) == *static_cast<std::string*>(user)) JAGE_CHECK(p::create_directories(path));
    };
    std::string blocked = "clip.mp4";
    p::detail::set_write_pause(block, &blocked);
    std::vector<std::string> warnings;
    void* user = nullptr;
    const auto sink = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        if (d.severity == jage::core::Severity::Warning) static_cast<std::vector<std::string>*>(to)->emplace_back(d.message);
    }, &warnings);
    const bool saved = a::write_annotation(root, note, png, png, folder, error, clip);
    jage::core::replace_diagnostic_sink(sink, user);
    blocked = "annotation.json";
    std::string failed;
    const bool second = a::write_annotation(root, note, png, png, failed, error, clip);
    p::detail::set_write_pause(nullptr, nullptr);
    a::Annotation read;
    JAGE_CHECK(saved && a::read_annotation(folder, read, error) && read.summary == note.summary && read.files.clip.empty());
    JAGE_CHECK(!p::exists(p::join(folder, "clip.mp4")));
    JAGE_CHECK(std::ranges::any_of(warnings, [](const auto& text) { return text.contains("without the clip"); }));
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(!second && p::list_directory(p::join(root, "inbox"), entries) && entries.size() == 1);
}

#if defined(JAGE_TEST_ANNOTATE_CLIP)
JAGE_TEST(annotate, one_frame_skipped_samples_and_a_minute_of_frozen_time) {
    const auto exercise = [](auto& ring) {
        if constexpr (requires { ring.pause(0); ring.time(0); }) {
            constexpr std::int64_t ms = 1'000'000;
            jage::assets::Image image;
            image.width = image.height = 8;
            image.format = jage::assets::PixelFormat::RGBA8;
            image.pixels.assign(8 * 8 * 4, 255);
            const auto jpeg = jage::assets::encode_jpeg(image, 75);
            ring.extent(0, 8, 8, 1);
            ring.append(0, 8, 8, jpeg);
            const auto movie = [&](std::int64_t now) {
                const auto snapshot = ring.snapshot(now);
                JAGE_CHECK(snapshot != nullptr);
                return snapshot ? a::clip_movie(*snapshot) : std::vector<std::uint8_t>{};
            };
            const auto word = [](const auto& bytes, std::string_view box, std::size_t offset) {
                if (bytes.empty()) return 0u;
                const auto start = std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).find(box);
                if (start == std::string_view::npos || start + offset + 4 > bytes.size()) return 0u;
                unsigned value = 0;
                for (unsigned i = 0; i < 4; ++i) value = value * 256 + bytes[start + offset + i];
                return value;
            };
            const auto one = movie(0);
            JAGE_CHECK(word(one, "mvhd", 20) == 1 && word(one, "stts", 8) == 1 && word(one, "stts", 16) == 1);
            JAGE_CHECK(word(one, "stsz", 16) == jpeg.size());
            ring.pause(200 * ms);
            JAGE_CHECK(movie(60200 * ms) == movie(200 * ms));
            ring.resume(60200 * ms);
            ring.append(ring.time(60600 * ms), 8, 8, jpeg);
            const auto two = movie(60800 * ms);
            JAGE_CHECK(word(two, "mvhd", 20) == 800 && word(two, "stts", 8) == 2);
            JAGE_CHECK(word(two, "stts", 16) == 600 && word(two, "stts", 24) == 200);
        } else JAGE_CHECK(false);
    };
    a::ClipRing ring(15, 640);
    exercise(ring);
}

JAGE_TEST(annotate, the_ring_evicts_the_oldest_frame_over_64_mib) {
    const auto exercise = [](auto& ring) {
        if constexpr (requires { ring.append(0, 1, 1, {}); }) {
            ring.extent(0, 1, 1, 1);
            ring.append(0, 1, 1, std::vector<std::uint8_t>((64u << 20) - 3));
            ring.append(200'000'000, 1, 1, {7, 8, 9});
            JAGE_CHECK(ring.snapshot(300'000'000) != nullptr);
            ring.append(400'000'000, 1, 1, {10});
            const auto snapshot = ring.snapshot(600'000'000);
            JAGE_CHECK(snapshot != nullptr);
            if (!snapshot) return;
            const auto movie = a::clip_movie(*snapshot);
            const std::string_view bytes(reinterpret_cast<const char*>(movie.data()), movie.size());
            const auto tag = bytes.find("mdat");
            JAGE_CHECK(tag != bytes.npos && tag >= 4 && bytes.substr(tag - 4, 12) == std::string_view("\0\0\0\x0c" "mdat\x07\x08\x09\x0a", 12));
        } else JAGE_CHECK(false);
    };
    a::ClipRing ring(15, 640);
    exercise(ring);
}
#endif

JAGE_TEST(annotate, store_dual_inbox_collision_and_safe_import_preserve_unrelated_files) {
    const jage::test::TempDir tmp("annotate-import");
    const std::string proj = tmp.child("my_proj");
    JAGE_CHECK(p::create_directories(proj));
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"),
                             R"({"name":"DualInboxProj","settings":{"player":{"product_name":"DualInboxApp"}}})"));

    const std::vector<std::uint8_t> png = make_minimal_png(16, 16);
    a::Annotation a1 = make_sample_annotation();
    a1.id = "ann-aaaa11112222";
    a1.project_id = "dualinboxproj";
    std::string pkg1, err;
    JAGE_CHECK(a::write_annotation(a::project_root(proj), a1, png, png, pkg1, err));

    // External import root with non-ASCII UTF-8 folder name, colliding ID, unrelated sibling file, and dangling symlink.
    const std::string ext_root = tmp.child("import_\xC3\xA4");
    a::Annotation a2 = make_sample_annotation();
    a2.id = "ann-aaaa11112222";
    a2.summary = "Packaged capture colliding ID";
    a2.project_id = "dualinboxproj";
    std::string pkg2;
    JAGE_CHECK(a::write_annotation(ext_root, a2, png, png, pkg2, err));
    const std::string sibling = p::join(pkg2, "notes.txt");
    JAGE_CHECK(p::write_text(sibling, "do not delete"));
#if !defined(_WIN32)
    const std::string dangling = p::join(pkg2, "dangling_link");
    JAGE_CHECK(p::create_symlink(tmp.child("missing_target"), dangling));
#endif

    // Second clean package that should empty and remove its source directory cleanly.
    a::Annotation a3 = make_sample_annotation();
    a3.id = "ann-bbbb33334444";
    a3.project_id = "dualinboxproj";
    std::string pkg3;
    JAGE_CHECK(a::write_annotation(ext_root, a3, png, png, pkg3, err));

    // Symlink package directory that must be skipped without following.
    const std::string link_target = tmp.child("sym_target");
    const std::string link_pkg = p::join(p::join(ext_root, "inbox"), "ann-cccc55556666");
    JAGE_CHECK(p::create_directories(link_target) && p::create_directory_link(link_target, link_pkg));

    a::ImportResult res;
    JAGE_CHECK(a::import_directory(proj, ext_root, res, err));
    JAGE_CHECK(res.imported.size() == 2);
    JAGE_CHECK(!res.skipped.empty());

    bool saw_collided = false, saw_clean = false;
    for (const a::ImportedPackage& ip : res.imported) {
        if (ip.source_id == "ann-aaaa11112222") {
            JAGE_CHECK(ip.id == "ann-aaaa11112222-2");
            a::Annotation reread;
            JAGE_CHECK(a::read_annotation(ip.package_dir, reread, err) && reread.id == "ann-aaaa11112222-2");
            saw_collided = true;
        }
        if (ip.source_id == "ann-bbbb33334444") {
            JAGE_CHECK(ip.id == "ann-bbbb33334444");
            saw_clean = true;
        }
    }
    JAGE_CHECK(saw_collided && saw_clean);
    // Unrelated sibling and dangling symlink preserved; pkg2 still exists; clean pkg3 removed.
    JAGE_CHECK(p::exists(sibling) && p::is_directory(pkg2));
#if !defined(_WIN32)
    JAGE_CHECK(p::is_link(dangling));
#endif
    JAGE_CHECK(!p::exists(pkg3));
    JAGE_CHECK(p::is_link(link_pkg));

    const std::vector<a::InboxEntry> listed = a::list_inbox(proj, "project");
    JAGE_CHECK(listed.size() == 3);
}

// 3. CPU SDF compositor: one binary repeats its bytes; the marks land within tolerance (RELAXED target).
JAGE_TEST(annotate, composite_is_repeatable_and_draws_marks_where_placed) {
    const std::uint32_t w = 160, h = 90;
    const std::vector<std::uint8_t> raw = make_synthetic_rgba(w, h);
    std::vector<a::Stroke> strokes;
    a::Stroke arrow;
    arrow.kind = "arrow";
    arrow.color = "#ff4d4d";
    arrow.width = 3.0f;
    arrow.from = {0.15f, 0.25f};
    arrow.to = {0.55f, 0.65f};
    strokes.push_back(arrow);

    a::Stroke rect;
    rect.kind = "rect";
    rect.color = "#4d9fff";
    rect.width = 2.0f;
    rect.min_pt = {0.50f, 0.15f};
    rect.max_pt = {0.85f, 0.50f};
    strokes.push_back(rect);

    a::Stroke fh;
    fh.kind = "freehand";
    fh.color = "#ffd24d";
    fh.width = 2.5f;
    fh.points = {{0.10f, 0.70f}, {0.20f, 0.80f}, {0.35f, 0.75f}, {0.45f, 0.85f}};
    strokes.push_back(fh);

    std::vector<a::Pin> pins(12);
    for (std::size_t i = 0; i < 12; ++i) {
        pins[i].number = static_cast<std::uint32_t>(i + 1);
        pins[i].position = {0.08f + static_cast<float>(i % 6) * 0.14f, i < 6 ? 0.20f : 0.78f};
        pins[i].color = i == 0 ? "#ff4d4d" : "#5fbf72";
    }

    std::vector<std::uint8_t> out1, out2;
    a::composite_rgba8(raw, w, h, 1.0f, strokes, pins, out1);
    a::composite_rgba8(raw, w, h, 1.0f, strokes, pins, out2);
    JAGE_CHECK(out1 == out2 && out1 != raw);

    const std::size_t on_arrow = (40u * w + 56u) * 4u;
    JAGE_CHECK(out1[on_arrow] >= 253 && out1[on_arrow + 1] >= 74 && out1[on_arrow + 1] <= 80 && out1[on_arrow + 2] >= 74 &&
               out1[on_arrow + 2] <= 80);
    const std::size_t untouched = (86u * w + 156u) * 4u;
    JAGE_CHECK(std::equal(out1.begin() + static_cast<std::ptrdiff_t>(untouched), out1.begin() + static_cast<std::ptrdiff_t>(untouched + 4u),
                          raw.begin() + static_cast<std::ptrdiff_t>(untouched)));
}

JAGE_TEST(annotate, a_ray_from_inside_a_box_finds_the_outside_or_the_wall) {
    if (!jage::test::require_native_backend("picking through a window")) return;
    jage::physics::link_physics_components();
    const jage::test::TempDir tmp("pick-inside");
    JAGE_CHECK(p::create_directories(tmp.child("assets")));
    JAGE_CHECK(p::write_file(tmp.child("assets/wall.glb"), make_minimal_glb()));
    jage::assets::Database db(tmp.path());
    JAGE_CHECK(db.open());
    (void)db.scan();
    const auto* entry = db.manifest().find_path("wall.glb");
    JAGE_CHECK(entry != nullptr);
    if (!entry) return;
    auto mesh = entry->id;
    for (const auto& sub : entry->subassets) if (sub.name.starts_with("mesh:")) mesh = sub.id;
    std::string error;
    std::vector<jage::assets::MeshPrimitive> parts;
    jage::core::Sha256 digest;
    JAGE_CHECK(jage::assets::load_model_primitives(db, mesh, parts, digest, error) && !parts.empty());
    if (parts.empty()) return;
    auto device = jage::rhi::create_device(jage::rhi::DeviceDesc{});
    JAGE_CHECK(device != nullptr);
    if (!device) return;
    jage::renderer::Renderer renderer(*device);
    JAGE_CHECK(renderer.init(error));
    parts.front().bounds_min = {-2, -2, -2};
    parts.front().bounds_max = {2, 2, 2};
    renderer.bind_mesh(mesh.value, renderer.meshes().add_primitive("wall", parts.front()));
    jage::ecs::World w;
    const auto box = w.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer, jage::physics::Collider, jage::ecs::StableId>();
    w.get<jage::scene::Transform>(box)->position = {0, 0, 1};
    w.get<jage::renderer::MeshRenderer>(box)->mesh.id = mesh.value;
    w.get<jage::ecs::StableId>(box)->value = 11;
    const auto outside = w.create<jage::scene::Transform, jage::physics::Collider, jage::ecs::StableId>();
    w.get<jage::scene::Transform>(outside)->position = {0, 0, -6};
    w.get<jage::ecs::StableId>(outside)->value = 12;
    for (auto e : {box, outside}) {
        auto* collider = w.get<jage::physics::Collider>(e);
        collider->shape = jage::physics::ShapeKind::Box;
        collider->size = {4, 4, 4};
    }
    const auto camera = w.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
    w.get<jage::scene::Transform>(camera)->position = {0, 0, 5};
    jage::scene::TransformSystem{}.update(w);
    jage::physics::step(w, 1.0f / 60.0f);
    jage::renderer::RenderSettings settings;
    settings.width = settings.height = 64;
    settings.msaa = 1;
    settings.post = settings.shadows = false;
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(w, settings, pixels, error));
    a::Pick3DContext ctx;
    ctx.world = &w;
    ctx.renderer = &renderer;
    ctx.ray.origin = {0, 0, 0};
    ctx.ray.direction = {0, 0, -1};
    ctx.manifest = &db.manifest();
    a::Pick3D hit;
    JAGE_CHECK(a::pick_3d(ctx, hit) && hit.source == "physics" && std::fabs(hit.distance - 4.0f) < 0.001f);
    ctx.assets_db = &db;
    JAGE_CHECK(a::pick_3d(ctx, hit) && hit.source == "physics" && std::fabs(hit.distance - 4.0f) < 0.001f);
    ctx.ray.direction = {0, 0, 1};
    JAGE_CHECK(a::pick_3d(ctx, hit) && hit.source == "mesh" && std::fabs(hit.distance - 1.0f) < 0.001f);
    jage::physics::release(w);
}

// 4. Unified 3D pick: physics entity, colliderless MeshRenderer (.material.json + ShaderGraph), and embedded model material.
JAGE_TEST(annotate, pick_3d_resolves_mesh_material_shader_graph_and_embedded_model_material) {
    jage::physics::link_physics_components();
    const jage::test::TempDir tmp("annotate-pick3d");
    const std::string proj = tmp.child("proj");
    const std::string assets_dir = p::join(proj, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "models")));
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "materials")));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "models/tri.glb"), make_minimal_glb()));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/cliff.material.json"),
                             R"({"shader":"ShaderGraph","graph":"shaders/cliff.shadergraph.json"})"));

    jage::assets::Database db(proj);
    JAGE_CHECK(db.open());
    (void)db.scan();
    const jage::assets::Manifest& manifest = db.manifest();
    const jage::assets::ManifestEntry* glb_entry = manifest.find_path("models/tri.glb");
    const jage::assets::ManifestEntry* mat_entry = manifest.find_path("materials/cliff.material.json");
    JAGE_CHECK(glb_entry != nullptr && mat_entry != nullptr);
    jage::assets::AssetId mesh_sub_id = glb_entry->id;
    jage::assets::AssetId emb_mat_id{};
    for (const jage::assets::SubAsset& sub : glb_entry->subassets) {
        if (sub.name.starts_with("mesh:")) mesh_sub_id = sub.id;
        if (sub.name.starts_with("material:")) emb_mat_id = sub.id;
    }

    jage::ecs::World w;
    // Case A: physics entity with standalone .material.json + ShaderGraph.
    const jage::ecs::Entity e_phys = w.create<jage::scene::Transform, jage::physics::Collider, jage::renderer::MeshRenderer, jage::ecs::StableId, jage::scene::EntityName>();
    *w.get<jage::scene::Transform>(e_phys) = jage::scene::Transform::from_position({0.0f, 0.0f, -5.0f});
    w.get<jage::physics::Collider>(e_phys)->shape = jage::physics::ShapeKind::Box;
    w.get<jage::physics::Collider>(e_phys)->size = {2.0f, 2.0f, 2.0f};
    w.get<jage::renderer::MeshRenderer>(e_phys)->mesh.id = mesh_sub_id.value;
    w.get<jage::renderer::MeshRenderer>(e_phys)->material.id = mat_entry->id.value;
    w.get<jage::ecs::StableId>(e_phys)->value = 0x000000004000001aULL;
    w.get<jage::scene::EntityName>(e_phys)->name = jage::schema::intern("CliffRock_04");

    // Case B: physics entity using embedded model material sub-asset.
    const jage::ecs::Entity e_emb = w.create<jage::scene::Transform, jage::physics::Collider, jage::renderer::MeshRenderer, jage::ecs::StableId, jage::scene::EntityName>();
    *w.get<jage::scene::Transform>(e_emb) = jage::scene::Transform::from_position({5.0f, 0.0f, -5.0f});
    w.get<jage::physics::Collider>(e_emb)->shape = jage::physics::ShapeKind::Box;
    w.get<jage::physics::Collider>(e_emb)->size = {2.0f, 2.0f, 2.0f};
    w.get<jage::renderer::MeshRenderer>(e_emb)->mesh.id = mesh_sub_id.value;
    w.get<jage::renderer::MeshRenderer>(e_emb)->material.id = emb_mat_id.value;
    w.get<jage::ecs::StableId>(e_emb)->value = 0x000000004000001bULL;
    w.get<jage::scene::EntityName>(e_emb)->name = jage::schema::intern("EmbeddedProp");

    jage::physics::step(w, 1.0f / 60.0f);

    a::Pick3DContext ctx;
    ctx.world = &w;
    ctx.manifest = &manifest;
    ctx.assets_db = &db;
    ctx.project_folder = proj;
    ctx.active_scene_name = "main";
    ctx.ray.origin = {0.0f, 0.0f, 0.0f};
    ctx.ray.direction = {0.0f, 0.0f, -1.0f};
    ctx.far_plane = 100.0f;

    a::Pick3D hit;
    JAGE_CHECK(a::pick_3d(ctx, hit));
    JAGE_CHECK(hit.source == "physics");
    JAGE_CHECK(hit.entity_stable_id == "000000004000001a");
    JAGE_CHECK(hit.entity_name == "CliffRock_04");
    JAGE_CHECK(hit.asset_path == "models/tri.glb");
    JAGE_CHECK(hit.material_path == "materials/cliff.material.json");
    JAGE_CHECK(hit.shader == "ShaderGraph");
    JAGE_CHECK(hit.shader_graph == "shaders/cliff.shadergraph.json");
    JAGE_CHECK(std::fabs(hit.world_pos[2] - (-4.0f)) < 1e-3f);
    JAGE_CHECK(hit.world_normal[2] >= 0.999f);

    if (emb_mat_id.valid()) {
        ctx.ray.origin = {5.0f, 0.0f, 0.0f};
        JAGE_CHECK(a::pick_3d(ctx, hit));
        JAGE_CHECK(hit.entity_stable_id == "000000004000001b");
        JAGE_CHECK(hit.material_path.starts_with("models/tri.glb#material:"));
        JAGE_CHECK(hit.shader == "Lit" && hit.shader_graph.empty());
    }
    jage::physics::release(w);
}

// 5. Static-block StableId + ancestor/descendant MeshRenderer + bounded collider-only fallback vs distant background mesh.
JAGE_TEST(annotate, pick_3d_resolves_static_block_and_bounded_collider_only_fallback) {
    jage::physics::link_physics_components();
    const jage::test::TempDir tmp("annotate-static-block");
    const std::string proj = tmp.child("proj");
    JAGE_CHECK(p::create_directories(p::join(proj, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(proj, "assets/materials/stone.material.json"), R"({"shader":"Lit"})"));
    jage::assets::Database db(proj);
    JAGE_CHECK(db.open());
    (void)db.scan();
    const jage::assets::ManifestEntry* mat = db.manifest().find_path("materials/stone.material.json");
    JAGE_CHECK(mat != nullptr);

    jage::ecs::World w;
    std::string err;
    JAGE_CHECK(jage::physics::reserve_static_blocks(w, 2, 1, err));

    // Static block with two box records: one matched by live parent entity (child carries MeshRenderer), one stripped collider-only wall.
    std::vector<jage::physics::StaticRecord> recs;
    jage::physics::StaticRecord r_live;
    r_live.stable_id = 0x1001ULL;
    r_live.shape = jage::physics::ShapeKind::Box;
    r_live.matrix[9] = 0.0f; r_live.matrix[10] = 0.0f; r_live.matrix[11] = -5.0f;
    r_live.size = {2.0f, 2.0f, 2.0f};
    recs.push_back(r_live);

    jage::physics::StaticRecord r_stripped;
    r_stripped.stable_id = 0x1002ULL;
    r_stripped.shape = jage::physics::ShapeKind::Box;
    r_stripped.matrix[9] = 10.0f; r_stripped.matrix[10] = 0.0f; r_stripped.matrix[11] = -2.0f;
    r_stripped.size = {2.0f, 2.0f, 0.5f};
    recs.push_back(r_stripped);

    jage::physics::StaticBlockDesc blk;
    blk.chunk = 0;
    blk.records = recs;
    jage::physics::PreparedBlock prep;
    JAGE_CHECK(jage::physics::prepare_static_block(blk, prep, err));
    JAGE_CHECK(jage::physics::commit_static_blocks(w, std::span<jage::physics::PreparedBlock>(&prep, 1), err));

    // Parent carries StableId 0x1001; child carries MeshRenderer.
    const jage::ecs::Entity parent = w.create<jage::ecs::StableId, jage::scene::EntityName>();
    w.get<jage::ecs::StableId>(parent)->value = 0x1001ULL;
    w.get<jage::scene::EntityName>(parent)->name = jage::schema::intern("ArchParent");
    const jage::ecs::Entity child = w.create<jage::ecs::Parent, jage::renderer::MeshRenderer>();
    w.get<jage::ecs::Parent>(child)->entity = jage::schema::EntityRef{parent.id()};
    w.get<jage::renderer::MeshRenderer>(child)->material.id = mat->id.value;

    a::Pick3DContext ctx;
    ctx.world = &w;
    ctx.manifest = &db.manifest();
    ctx.assets_db = &db;
    ctx.project_folder = proj;
    ctx.ray.origin = {0.0f, 0.0f, 0.0f};
    ctx.ray.direction = {0.0f, 0.0f, -1.0f};
    ctx.far_plane = 500.0f;

    a::Pick3D hit;
    JAGE_CHECK(a::pick_3d(ctx, hit));
    JAGE_CHECK(hit.source == "physics");
    JAGE_CHECK(hit.entity_stable_id == jage::scene::stable_ref_text(0x1001ULL));
    JAGE_CHECK(hit.entity_name == "ArchParent");
    JAGE_CHECK(hit.material_path == "materials/stone.material.json" && hit.shader == "Lit");

    // Invisible stripped collider-only wall at z=-2 with no visual entity: asset/material/shader stay empty.
    ctx.ray.origin = {10.0f, 0.0f, 0.0f};
    JAGE_CHECK(a::pick_3d(ctx, hit));
    JAGE_CHECK(hit.source == "physics");
    JAGE_CHECK(hit.entity_stable_id == jage::scene::stable_ref_text(0x1002ULL));
    JAGE_CHECK(hit.asset_path.empty() && hit.material_path.empty() && hit.shader.empty() && hit.shader_graph.empty());

    jage::physics::release(w);
}

// 6. Terrain hit classification via physics::is_terrain_hit and far-field/sky miss returning null.
JAGE_TEST(annotate, pick_3d_classifies_terrain_hit_via_physics_and_far_field_miss) {
    jage::physics::link_physics_components();
    jage::ecs::World w;
    std::string err;
    JAGE_CHECK(jage::physics::reserve_static_blocks(w, 2, 1, err));

    std::vector<float> heights(81, 0.0f);
    std::vector<jage::physics::StaticRecord> recs;
    jage::physics::StaticRecord box;
    box.stable_id = 0x2002ULL;
    box.shape = jage::physics::ShapeKind::Box;
    box.matrix[9] = 8.0f; box.matrix[10] = 3.0f; box.matrix[11] = 8.0f;
    box.size = {2.0f, 2.0f, 2.0f};
    recs.push_back(box);

    jage::physics::StaticBlockDesc blk;
    blk.chunk = 0;
    blk.records = recs;
    blk.terrain.stable_id = 0x2001ULL;
    blk.terrain.samples = 9;
    blk.terrain.spacing = 2.0f;
    blk.terrain.origin = {0.0f, 0.0f, 0.0f};
    blk.terrain.heights = heights;

    jage::physics::PreparedBlock prep;
    JAGE_CHECK(jage::physics::prepare_static_block(blk, prep, err));
    JAGE_CHECK(jage::physics::commit_static_blocks(w, std::span<jage::physics::PreparedBlock>(&prep, 1), err));

    a::Pick3DContext ctx;
    ctx.world = &w;
    ctx.far_plane = 100.0f;
    ctx.ray.origin = {4.0f, 5.0f, 4.0f};
    ctx.ray.direction = {0.0f, -1.0f, 0.0f};
    a::Pick3D hit;
    JAGE_CHECK(a::pick_3d(ctx, hit));
    JAGE_CHECK(hit.source == "terrain");
    JAGE_CHECK(hit.entity_stable_id == jage::scene::stable_ref_text(0x2001ULL));
    JAGE_CHECK(hit.asset_path.empty() && hit.shader_graph.empty() && hit.shader == "Terrain");

    // Non-terrain stripped static collider must NOT be classified as terrain.
    ctx.ray.origin = {8.0f, 8.0f, 8.0f};
    JAGE_CHECK(a::pick_3d(ctx, hit));
    JAGE_CHECK(hit.source == "physics" && hit.entity_stable_id == jage::scene::stable_ref_text(0x2002ULL));

    // Ray into sky / far-field with no collider and no entity returns false (pick_3d: null).
    ctx.ray.origin = {4.0f, 5.0f, 4.0f};
    ctx.ray.direction = {0.0f, 1.0f, 0.0f};
    JAGE_CHECK(!a::pick_3d(ctx, hit));

    jage::physics::release(w);
}

// 7. Multi-layer streaming world: WorldIndex::unit_* and unit_present fallback + active_chunks serialization.
JAGE_TEST(annotate, pick_3d_and_active_chunks_handle_multi_layer_units_and_unit_present) {
    jage::physics::link_physics_components();
    jage::streaming::link_streaming_components();
    const jage::test::TempDir tmp("annotate-multilayer");
    const std::string proj_dir = tmp.child("proj");
    jage::scene::WorldSpec spec;
    spec.count_x = 2;
    spec.count_z = 2;
    spec.cell = 64;
    spec.entities = jage::scene::Distribution{1, 1, 1, 1, 4};
    spec.colliders = jage::scene::Distribution{1, 1, 1, 1, 4};
    spec.vegetation = 2;
    jage::scene::WorldReport wrep;
    std::string err;
    JAGE_CHECK(jage::scene::generate_synthetic_world(proj_dir, spec, wrep, err));
    // Remove layer 0 of chunk (0,0) so only layer 1 ("000_000@vegetation") is present on chunk 0.
    JAGE_CHECK(p::remove_directory(p::join(proj_dir, "scenes/world/chunks/000_000")));

    jage::scene::Project proj;
    JAGE_CHECK(proj.open(proj_dir, err));
    jage::streaming::BuildResult built;
    JAGE_CHECK(jage::streaming::build_world_index(proj, "world", {}, built, err));
    jage::streaming::WorldIndex index;
    JAGE_CHECK(jage::streaming::WorldIndex::parse(built.bytes, index, err));
    JAGE_CHECK(index.unit_layers() == 2 && index.chunk_count() == 4 && index.unit_count() == 8);
    const std::uint32_t u_veg = index.unit_of(0, 1);
    JAGE_CHECK(!index.unit_present(index.unit_of(0, 0)) && index.unit_present(u_veg));
    JAGE_CHECK(index.unit_name(u_veg) == "000_000@vegetation");

    // Pick a box at (10, 1, 10) inside chunk (0,0) with no SceneOwner -> direct index.locate falls back to layer 1 via unit_present.
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<jage::scene::Transform, jage::physics::Collider>();
    *w.get<jage::scene::Transform>(e) = jage::scene::Transform::from_position({10.0f, 1.0f, 10.0f});
    w.get<jage::physics::Collider>(e)->shape = jage::physics::ShapeKind::Box;
    w.get<jage::physics::Collider>(e)->size = {2.0f, 2.0f, 2.0f};
    jage::physics::step(w, 1.0f / 60.0f);

    a::Pick3DContext ctx;
    ctx.world = &w;
    ctx.stream_index = &index;
    ctx.ray.origin = {10.0f, 5.0f, 10.0f};
    ctx.ray.direction = {0.0f, -1.0f, 0.0f};
    ctx.far_plane = 50.0f;

    a::Pick3D hit;
    JAGE_CHECK(a::pick_3d(ctx, hit));
    JAGE_CHECK(hit.chunk.has_value());
    JAGE_CHECK(hit.chunk->unit == u_veg && hit.chunk->chunk == 0 && hit.chunk->layer == 1);
    JAGE_CHECK(hit.chunk->name == "000_000@vegetation");
    JAGE_CHECK(hit.chunk->cx.has_value() && *hit.chunk->cx == 0 && hit.chunk->cz.has_value() && *hit.chunk->cz == 0);
    jage::physics::release(w);
}

// 8. UI pick: stacked screen documents, ui_document_set_name, explicitly-sized stretched panel, tokens (:root + inherited), and loc attribute.
JAGE_TEST(annotate, pick_ui_resolves_named_docs_stretched_panels_tokens_and_loc) {
    jage::scripting::bindings::reset();
    jage::scripting::bindings::bind_window(0, 800, 600, 1.0f);
    const JageApi& api = jage::scripting::api();

    // Back panel (sorting_order = 1).
    const std::uint64_t doc_back = api.ui_document_create(800.0f, 600.0f);
    const std::string back_name = "ui/back.uxml";
    api.ui_document_set_name(doc_back, back_name.c_str(), static_cast<std::uint32_t>(back_name.size()));
    const std::string back_xml = R"(<VisualElement name="back-root"><Button name="back-btn" text="Back" /></VisualElement>)";
    const std::string back_uss = R"(#back-root { width: 100%; height: 100%; } #back-btn { width: 400px; height: 200px; })";
    JAGE_CHECK(api.ui_document_load(doc_back, back_xml.c_str(), static_cast<std::uint32_t>(back_xml.size())) != 0);
    JAGE_CHECK(api.ui_document_add_style(doc_back, back_uss.c_str(), static_cast<std::uint32_t>(back_uss.size()), "back.uss", 8) != 0);
    (void)api.ui_document_sorting_order(doc_back, 1, 1);

    // Front panel (sorting_order = 10), explicitly sized to 400x300 stretched onto 800x600 (2x scale).
    const std::uint64_t doc_front = api.ui_document_create(400.0f, 300.0f);
    const std::string front_name = "ui/hud.uxml";
    api.ui_document_set_name(doc_front, front_name.c_str(), static_cast<std::uint32_t>(front_name.size()));
    const std::string front_xml = R"(<VisualElement name="hud-root" class="top-bar"><Label name="title" class="hud-text" loc="hud.title" text="Title" /></VisualElement>)";
    const std::string front_uss = R"(:root { --hud-fg: #f2f3f5; --hud-bg: #14171a; } .top-bar { width: 100%; height: 100%; color: var(--hud-fg); } .hud-text { width: 100px; height: 40px; background-color: var(--hud-bg); })";
    JAGE_CHECK(api.ui_document_load(doc_front, front_xml.c_str(), static_cast<std::uint32_t>(front_xml.size())) != 0);
    JAGE_CHECK(api.ui_document_add_style(doc_front, front_uss.c_str(), static_cast<std::uint32_t>(front_uss.size()), "hud.uss", 7) != 0);
    api.ui_document_set_size(doc_front, 400.0f, 300.0f);
    (void)api.ui_document_sorting_order(doc_front, 10, 1);
    (void)api.ui_document_update(doc_back, 0.0f);
    (void)api.ui_document_update(doc_front, 0.0f);

    // Framebuffer pixel (100, 40) maps to (50, 20) in front's 400x300 layout -> hits #title, and bounds_px stretches back to 200x80.
    jage::scripting::bindings::UiPickInfo picked;
    JAGE_CHECK(jage::scripting::bindings::pick_screen_ui(100.0f, 40.0f, picked));
    JAGE_CHECK(picked.document == "ui/hud.uxml");
    JAGE_CHECK(picked.element_name == "title" && picked.element_type == "Label");
    JAGE_CHECK(picked.loc_term == "hud.title");
    JAGE_CHECK(picked.text == "Title");
    JAGE_CHECK(std::fabs(picked.bounds_px[2] - 200.0f) < 1.0f && std::fabs(picked.bounds_px[3] - 80.0f) < 1.0f);

    bool saw_fg = false, saw_bg = false;
    for (const auto& [k, v] : picked.tokens) {
        if (k == "--hud-fg" && v == "#f2f3f5") saw_fg = true;
        if (k == "--hud-bg" && v == "#14171a") saw_bg = true;
    }
    JAGE_CHECK(saw_fg && saw_bg);
    jage::scripting::bindings::reset();
}

// 9. UI pick strictly masks password-protected fields even when reveal="true" or wrapped.
JAGE_TEST(annotate, pick_ui_masks_password_fields_even_when_revealed_or_wrapped) {
    jage::scripting::bindings::reset();
    jage::scripting::bindings::bind_window(0, 640, 360, 1.0f);
    const JageApi& api = jage::scripting::api();

    const std::uint64_t doc = api.ui_document_create(640.0f, 360.0f);
    const std::string xml = R"(<VisualElement name="root"><TextField name="secret" password="true" reveal="true" text="TopSecret123" /></VisualElement>)";
    const std::string uss = R"(#root { width: 100%; height: 100%; } #secret { width: 300px; height: 40px; })";
    JAGE_CHECK(api.ui_document_load(doc, xml.c_str(), static_cast<std::uint32_t>(xml.size())) != 0);
    JAGE_CHECK(api.ui_document_add_style(doc, uss.c_str(), static_cast<std::uint32_t>(uss.size()), "pw.uss", 6) != 0);
    (void)api.ui_document_update(doc, 0.0f);

    jage::scripting::bindings::UiPickInfo picked;
    JAGE_CHECK(jage::scripting::bindings::pick_screen_ui(40.0f, 15.0f, picked));
    JAGE_CHECK(picked.element_name == "secret");
    JAGE_CHECK(picked.text.find("TopSecret123") == std::string::npos);
    JAGE_CHECK(!picked.text.empty());  // masked bullets, never plaintext
    jage::scripting::bindings::reset();
}

// 10. Development Host: F9 freezes sim & recording, drains GPU timestamps without touching gpu_frame_collected/play_gpu_waits, hands off clip, writes latest.json.
JAGE_TEST(annotate, dev_host_freezes_drains_gpu_timestamps_and_hands_off_clip) {
    // Guard for tools.player_without_device (skip GPU-only run when native device is hidden).
    jage::rhi::DeviceDesc dd;
    auto probe = jage::rhi::create_device(dd);
    if (probe == nullptr || probe->capabilities().backend == jage::rhi::Backend::Null) return;
    const bool has_timestamps = probe->capabilities().timestamps || probe->capabilities().frame_gpu_span;
    probe.reset();

    const jage::test::TempDir tmp("annotate-dev-host");
    const std::string ann_dir = tmp.child("ann");
    const std::string rec_file = "annotate-test-rec.mp4";

    std::atomic<int> encoder_frames{0};
    jage::player::capture::set_encoder_factory([&]() -> std::unique_ptr<jage::player::capture::Encoder> {
        return std::make_unique<FakeEncoder>(&encoder_frames);
    });
    a::DiagnosticsRing ring;
    a::set_active_diagnostics_ring(&ring);
    struct Guard {
        ~Guard() {
            a::set_active_diagnostics_ring(nullptr);
            jage::player::capture::set_encoder_factory(nullptr);
            p::reset_injected_input();
        }
    } guard;

    ring.record(jage::core::Severity::Warning, "renderer", "test warning for annotation telemetry");

    jage::player::Options o;
    o.project = JAGE_ANNOTATE_PROJECT;
    o.modules.push_back(JAGE_ANNOTATE_MODULE);
    o.window = false;
    o.width = 160;
    o.height = 90;
    o.fixed_hz = 60;
    o.development = true;
    o.splash = jage::player::SplashMode::Off;
    o.annotate_dir = ann_dir;
    o.record = rec_file;
    o.record_width = 320;
    o.record_height = 180;
    o.record_fps = 30;
    o.audio_device = "null";

    {
        jage::player::Host host(o);
        std::string err;
        JAGE_CHECK(host.start(err));
        // Run startup + 5 active game frames so recording and scene rendering are live.
        while (host.report().frames < 5 && host.frame()) {}
        JAGE_CHECK(host.report().frames >= 5);

        // Inject F9 to open overlay and freeze simulation & recording.
        p::inject_key(0, p::Key::F9, true);
        JAGE_CHECK(host.frame());
        p::inject_key(0, p::Key::F9, false);

        const std::uint64_t frozen_step_start = host.report().steps;
        const int enc_after_open = encoder_frames.load();
        for (int i = 0; i < 10; ++i) JAGE_CHECK(host.frame());
        const std::uint64_t frozen_step_end = host.report().steps;
        const int enc_after_frozen = encoder_frames.load();
        JAGE_CHECK(frozen_step_end == frozen_step_start);
        JAGE_CHECK(enc_after_frozen == enc_after_open);

        // Toggle Include recording clip (Alt+R) and save with Share with Agent (Ctrl+Shift+Enter).
        p::inject_key(0, p::Key::LeftAlt, true);
        p::inject_key(0, p::Key::R, true);
        JAGE_CHECK(host.frame());
        p::inject_key(0, p::Key::R, false);
        p::inject_key(0, p::Key::LeftAlt, false);

        p::inject_key(0, p::Key::LeftControl, true);
        p::inject_key(0, p::Key::LeftShift, true);
        p::inject_key(0, p::Key::Enter, true);
        JAGE_CHECK(host.frame());
        p::inject_key(0, p::Key::Enter, false);
        p::inject_key(0, p::Key::LeftShift, false);
        p::inject_key(0, p::Key::LeftControl, false);

        // Advance 3 frames to verify simulation resumes cleanly after overlay closes.
        for (int i = 0; i < 3; ++i) JAGE_CHECK(host.frame());
        const std::uint64_t resumed_step = host.report().steps;
        JAGE_CHECK(resumed_step > frozen_step_end);
        JAGE_CHECK(!host.report().gpu_frame_collected);
        JAGE_CHECK(host.report().play_gpu_waits == 0);
    }

    std::string err;
    a::Latest latest;
    JAGE_CHECK(a::read_latest(ann_dir, latest, err));
    a::Annotation saved;
    JAGE_CHECK(a::read_annotation(p::join(ann_dir, latest.package_rel), saved, err));
    JAGE_CHECK(saved.files.clip == "clip.mp4");
    JAGE_CHECK(p::exists(p::join(p::join(ann_dir, latest.package_rel), "clip.mp4")));
    JAGE_CHECK(!saved.telemetry.diagnostics.empty());
    if (has_timestamps) {
        JAGE_CHECK(saved.telemetry.gpu_frame_ms > 0.0);
        JAGE_CHECK(!saved.telemetry.pass_times_us.empty());
        bool saw_drain = false;
        for (const a::PassTimeEntry& pt : saved.telemetry.pass_times_us)
            if (pt.name == "annotate-drain") saw_drain = true;
        JAGE_CHECK(!saw_drain);
    }
}

// 11. Release refusal, ABI service refusal in release mode, and CLI `jage annotate list/import`.
JAGE_TEST(annotate, release_gating_abi_service_and_cli_list_import) {
    a::reset_service_state();
    const JageApi& api = jage::scripting::api();
    JAGE_CHECK(api.annotate_available() == 0);
    JAGE_CHECK(api.annotate_open(0) == static_cast<std::int32_t>(JAGE_ANNOTATE_REFUSED));
    const std::string req = R"({"category":"look","summary":"test"})";
    JAGE_CHECK(api.annotate_capture(req.c_str(), static_cast<std::uint32_t>(req.size()), 0) == static_cast<std::int32_t>(JAGE_ANNOTATE_REFUSED));
    std::uint32_t kind = 0;
    char buf[64]{};
    JAGE_CHECK(api.annotate_event(&kind, buf, sizeof(buf)) == 0u);

    // Release player run refuses --annotate-dir with exit code 2.
    const jage::test::TempDir tmp("annotate-cli");
    jage::player::Options rel;
    rel.project = JAGE_ANNOTATE_PROJECT;
    rel.window = false;
    rel.development = false;
    rel.annotate_dir = tmp.child("rel_ann");
    jage::player::Report rep;
    JAGE_CHECK(jage::player::run(rel, &rep) == 2);

    // CLI `jage annotate list` and `jage annotate import`.
    const std::string proj = tmp.child("cli_proj");
    const std::string ext = tmp.child("cli_ext");
    JAGE_CHECK(p::create_directories(proj));
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"), R"({"name":"CliProj"})"));
    a::Annotation ann = make_sample_annotation();
    ann.environment.project_dirty = true;
    ann.id = "ann-112233445566";
    ann.project_id = "cliproj";
    std::string pkg, err;
    JAGE_CHECK(a::write_annotation(ext, ann, make_minimal_png(8, 8), make_minimal_png(8, 8), pkg, err));

    p::ProcessResult r_imp;
    const std::array<std::string_view, 6> imp_args = {"annotate", "import", ext, "--project", proj, "--json"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, imp_args, r_imp));
    JAGE_CHECK(r_imp.exit_code == 0 && r_imp.stdout_text.find("ann-112233445566") != std::string::npos);

    p::ProcessResult r_list;
    const std::array<std::string_view, 7> list_args = {"annotate", "list", "--project", proj, "--origin", "project", "--json"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, list_args, r_list));
    JAGE_CHECK(r_list.stdout_text.find("1234567890ab") != std::string::npos && r_list.stdout_text.find("project_dirty") != std::string::npos);
    JAGE_CHECK(r_list.exit_code == 0 && r_list.stdout_text.find("ann-112233445566") != std::string::npos);
}

namespace {
std::uint32_t check_toolbar(const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h, bool windowed, bool recording) {
    const auto matches = [&](std::size_t pixel, int rgb) {
        return std::abs(rgba[4 * pixel] - (rgb >> 16)) <= 4 &&
               std::abs(rgba[4 * pixel + 1] - ((rgb >> 8) & 255)) <= 4 &&
               std::abs(rgba[4 * pixel + 2] - (rgb & 255)) <= 4;
    };
    // The border spans the panel below the last row, including when the actions move down.
    std::uint32_t edge = 0;
    for (std::uint32_t y = 0; y < h / 6u; ++y) {
        std::uint32_t border = 0;
        for (std::uint32_t x = 0; x < w; ++x)
            if (matches(static_cast<std::size_t>(y) * w + x, 0x3a4048)) ++border;
        if (border > w * 3u / 4u) edge = y + 1;
    }
    JAGE_CHECK(edge > 0);
    if (windowed) return edge;

    JAGE_CHECK(w == 1280 && h == 720);
    // Each connected fill gives one control's bounds without assuming its row or translated width.
    std::vector<int> fill(static_cast<std::size_t>(w) * edge);
    for (std::size_t i = 0; i < fill.size(); ++i)
        for (int color : {0x2f74e0, 0x2f353d, 0x2e7d47, 0xff4d4d, 0xffd24d, 0x4d9fff, 0x5fbf72, 0x2b2b2b})
            if (matches(i, color)) {
                fill[i] = color;
                break;
            }
    std::size_t buttons = 0, summaries = 0, toggles = 0;
    std::vector<std::size_t> pending;
    for (std::size_t seed = 0; seed < fill.size(); ++seed) {
        const int color = fill[seed];
        if (color == 0) continue;
        const auto visit = [&](std::size_t i) {
            if (fill[i] == color) {
                fill[i] = 0;
                pending.push_back(i);
            }
        };
        const std::size_t top = seed / w;
        std::size_t left = seed % w, right = left, bottom = top;
        visit(seed);
        while (!pending.empty()) {
            const std::size_t i = pending.back();
            pending.pop_back();
            const std::size_t x = i % w;
            left = std::min(left, x);
            right = std::max(right, x);
            bottom = std::max(bottom, i / w);
            if (x > 0) visit(i - 1);
            if (x + 1 < w) visit(i + 1);
            if (i >= w) visit(i - w);
            if (i + w < fill.size()) visit(i + w);
        }
        if (right - left < 9 || bottom - top < 9) continue;
        if (color == 0x2b2b2b) {
            if (right - left < 24) {
                ++toggles;
                continue;
            }
            ++summaries;
            JAGE_CHECK(right - left + 1 >= 90);
        } else {
            ++buttons;
            JAGE_CHECK(bottom - top + 1 <= 28);
            JAGE_CHECK(left > 2 && right + 3 < w);
        }
    }
    JAGE_CHECK(buttons == 15);
    JAGE_CHECK(summaries == 1);
    JAGE_CHECK(toggles == (recording ? 1u : 0u));
    return edge;
}
}  // namespace

// 12. Open overlay renders the frozen frame, draft pins, and toolbar/badge text labels in a project with its own font and screen document.
JAGE_TEST(annotate, overlay_shows_frozen_frame_draft_pin_and_button_labels_with_project_ui_and_font) {
    jage::rhi::DeviceDesc dd;
    auto probe = jage::rhi::create_device(dd);
    if (probe == nullptr || probe->capabilities().backend == jage::rhi::Backend::Null) return;
    probe.reset();

    const std::string font_dir = jage::ui::engine_font_directory();
    std::vector<std::uint8_t> project_font_bytes;
    const std::string noto = p::join(font_dir, "NotoSans-Regular.ttf");
    if (!p::read_file(noto, project_font_bytes)) {
        std::vector<p::FileInfo> entries;
        if (p::list_directory(font_dir, entries)) {
            for (const p::FileInfo& e : entries) {
                if (!e.directory && (e.name.ends_with(".ttf") || e.name.ends_with(".otf"))) {
                    if (p::read_file(p::join(font_dir, e.name), project_font_bytes)) break;
                }
            }
        }
    }
    JAGE_CHECK(!project_font_bytes.empty());

    const auto run_mode = [&](bool windowed, bool recording) {
        const jage::test::TempDir tmp(windowed ? "annotate-vis-win" : "annotate-vis-off");
        struct Guard {
            ~Guard() {
                p::reset_injected_input();
                jage::player::capture::set_encoder_factory(nullptr);
            }
        } guard;

        jage::player::Options o;
        o.project = JAGE_ANNOTATE_PROJECT;
        o.modules.push_back(JAGE_ANNOTATE_MODULE);
        o.window = jage::test::windows_allowed();
        if (!windowed) o.window = false;
        o.width = 1280;
        o.height = 720;
        o.fixed_hz = 60;
        o.development = true;
        o.splash = jage::player::SplashMode::Off;
        o.annotate_dir = tmp.child("ann");
        o.audio_device = "null";
        if (recording) {
            jage::player::capture::set_encoder_factory([] { return std::make_unique<FakeEncoder>(nullptr); });
            o.record = tmp.child("toolbar.mp4");
            o.record_width = 320;
            o.record_height = 180;
            o.record_fps = 30;
        }

        jage::player::Host host(o);
        std::string err;
        JAGE_CHECK(host.start(err));
        if (!host.report().failure.empty()) return;

        // Add a project font and a high-sorting-order screen document (1280x720, SortingOrder 400) before opening the overlay.
        const JageApi& api = jage::scripting::api();
        const std::string family = "ProjectTestFont";
        JAGE_CHECK(api.ui_font_add(family.data(), static_cast<std::uint32_t>(family.size()), project_font_bytes.data(),
                                   static_cast<std::uint32_t>(project_font_bytes.size())) != 0);
        const std::uint64_t screen_doc = api.ui_document_create(1280.0f, 720.0f);
        JAGE_CHECK(screen_doc != 0);
        const std::string xml =
            R"(<VisualElement name="hud-root"><VisualElement name="hud-banner"><Label name="hud-title" text="Project HUD" /></VisualElement></VisualElement>)";
        const std::string uss =
            R"(#hud-root { width: 100%; height: 100%; background-color: rgba(0,0,0,0); } )"
            R"(#hud-banner { position: absolute; left: 80px; top: 220px; width: 1120px; height: 420px; background-color: #d89038; padding: 24px; } )"
            R"(#hud-title { font-family: ProjectTestFont; font-size: 32px; color: #16181c; })";
        JAGE_CHECK(api.ui_document_load(screen_doc, xml.data(), static_cast<std::uint32_t>(xml.size())) != 0);
        JAGE_CHECK(api.ui_document_add_style(screen_doc, uss.data(), static_cast<std::uint32_t>(uss.size()), "project-hud.uss", 15) != 0);
        JageUiPanel panel{};
        panel.scale_with_screen = JAGE_UI_SCALE_WITH_SCREEN_SIZE;
        panel.reference_width = 1280.0f;
        panel.reference_height = 720.0f;
        api.ui_document_set_panel(screen_doc, &panel);
        (void)api.ui_document_sorting_order(screen_doc, 400, 1);

        while (host.report().frames < 5 && host.frame()) {}
        JAGE_CHECK(host.report().frames >= 5);

        host.capture_next_frame();
        JAGE_CHECK(host.frame());
        std::vector<std::uint8_t> before_rgba;
        std::uint32_t bw = 0, bh = 0;
        JAGE_CHECK(host.captured(before_rgba, bw, bh));
        JAGE_CHECK(bw > 0 && bh > 0 && before_rgba.size() == static_cast<std::size_t>(bw) * bh * 4u);

        const auto check_overlay_frame = [&](const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h, const char* phase) {
            JAGE_CHECK(w > 0 && h > 0 && rgba.size() == static_cast<std::size_t>(w) * h * 4u);
            const std::uint32_t y_canvas = h / 3u;
            std::size_t non_black = 0, amber_px = 0;
            double diff_sum = 0.0;
            const std::size_t canvas_pixels = static_cast<std::size_t>(w) * (h - y_canvas);
            for (std::uint32_t y = y_canvas; y < h; ++y) {
                for (std::uint32_t x = 0; x < w; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                    const std::uint8_t r = rgba[off + 0], g = rgba[off + 1], b = rgba[off + 2];
                    if (r > 20 || g > 20 || b > 20) ++non_black;
                    if (r > 180 && g > 110 && g < 180 && b < 90) ++amber_px;
                    if (w == bw && h == bh) {
                        diff_sum += std::abs(static_cast<int>(r) - static_cast<int>(before_rgba[off + 0])) +
                                    std::abs(static_cast<int>(g) - static_cast<int>(before_rgba[off + 1])) +
                                    std::abs(static_cast<int>(b) - static_cast<int>(before_rgba[off + 2]));
                    }
                }
            }
            const double mean_diff = (w == bw && h == bh && canvas_pixels > 0) ? diff_sum / (static_cast<double>(canvas_pixels) * 3.0) : 0.0;

            JAGE_CHECK((jage::player::capture::recording_state() == jage::player::capture::State::Paused) == recording);
            const std::uint32_t y_bar_max = check_toolbar(rgba, w, h, windowed, recording);
            std::uint32_t bx0 = w, by0 = y_bar_max, bx1 = 0, by1 = 0;
            std::uint32_t gx0 = w, gy0 = y_bar_max, gx1 = 0, gy1 = 0;
            for (std::uint32_t y = 0; y < y_bar_max; ++y) {
                for (std::uint32_t x = 0; x < w; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                    const int r = rgba[off + 0], g = rgba[off + 1], b = rgba[off + 2];
                    if (b > 180 && b > r + 60 && g > 80 && g < 190 && x < w / 4u && x > 3u && y > 3u) {  // inside the frame
                        bx0 = std::min(bx0, x); by0 = std::min(by0, y);
                        bx1 = std::max(bx1, x); by1 = std::max(by1, y);
                    }
                    if (g > 90 && g > r + 30 && b < 105 && x > w / 2u) {
                        gx0 = std::min(gx0, x); gy0 = std::min(gy0, y);
                        gx1 = std::max(gx1, x); gy1 = std::max(gy1, y);
                    }
                }
            }
            std::size_t pin_label_px = 0;
            if (bx0 < bx1 && by0 < by1) {
                for (std::uint32_t y = by0; y <= by1; ++y)
                    for (std::uint32_t x = bx0; x <= bx1; ++x) {
                        const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                        if (rgba[off + 0] > 175 && rgba[off + 1] > 180 && rgba[off + 2] > 200) ++pin_label_px;
                    }
            }
            std::size_t save_label_px = 0;
            if (gx0 < gx1 && gy0 < gy1) {
                for (std::uint32_t y = gy0; y <= gy1; ++y)
                    for (std::uint32_t x = gx0; x <= gx1; ++x) {
                        const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                        if (rgba[off + 0] > 150 && rgba[off + 1] > 175 && rgba[off + 2] > 150) ++save_label_px;
                    }
            }
            // Pin-bar badge strip right below the toolbar ("Click canvas to place pin 1").
            const std::uint32_t badge_y0 = y_bar_max;
            const std::uint32_t badge_y1 = std::min(h, badge_y0 + std::max(24u, by1 > by0 ? by1 - by0 + 1u : 0u));
            std::size_t badge_label_px = 0;
            for (std::uint32_t y = badge_y0; y < badge_y1; ++y)
                for (std::uint32_t x = 0; x < w / 4u; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4u;
                    if (rgba[off + 0] > 145 && rgba[off + 1] > 150 && rgba[off + 2] > 155) ++badge_label_px;
                }

            std::printf("    annotate %s (%s): %ux%u recording=%d bar=%u non_black=%zu amber=%zu mean_diff=%.2f pin_btn_box=[%u..%u,%u..%u] pin_lbl=%zu save_lbl=%zu badge_lbl=%zu\n",
                        windowed ? "window" : "offscreen", phase, w, h, recording ? 1 : 0, y_bar_max, non_black, amber_px, mean_diff, bx0, bx1, by0, by1,
                        pin_label_px, save_label_px, badge_label_px);
            JAGE_CHECK(non_black > canvas_pixels / 4u);
            JAGE_CHECK(amber_px > canvas_pixels / 5u);
            if (w == bw && h == bh) JAGE_CHECK(mean_diff < 10.0);
            JAGE_CHECK(bx0 < bx1 && by0 < by1);
            JAGE_CHECK(pin_label_px >= 20u);
            JAGE_CHECK(gx0 < gx1 && gy0 < gy1);
            JAGE_CHECK(save_label_px >= 40u);
            JAGE_CHECK(badge_label_px >= 40u);
        };

        // Open with F9 and capture Frame 1 immediately.
        const p::WindowId win = host.window();
        p::inject_key(win, p::Key::F9, true);
        host.capture_next_frame();
        JAGE_CHECK(host.frame());
        p::inject_key(win, p::Key::F9, false);
        JAGE_CHECK(host.annotate_overlay_open());

        std::vector<std::uint8_t> open_f1;
        std::uint32_t ow = 0, oh = 0;
        JAGE_CHECK(host.captured(open_f1, ow, oh));
        check_overlay_frame(open_f1, ow, oh, "f9-frame1");

        // Place draft pin 1 in the canvas and verify the red pin renders over the frozen frame.
        p::inject_mouse_move(win, 640.0f, 400.0f);
        p::inject_mouse_button(win, p::MouseButton::Left, true);
        JAGE_CHECK(host.frame());
        p::inject_mouse_button(win, p::MouseButton::Left, false);
        host.capture_next_frame();
        JAGE_CHECK(host.frame());
        JAGE_CHECK(host.annotate_draft_pins().size() == 1u);

        std::vector<std::uint8_t> open_pin;
        std::uint32_t pw = 0, ph = 0;
        JAGE_CHECK(host.captured(open_pin, pw, ph));
        const float dpi = static_cast<float>(pw) / 1280.0f;
        const std::uint32_t cx = static_cast<std::uint32_t>(640.0f * dpi);
        const std::uint32_t cy = static_cast<std::uint32_t>(400.0f * dpi);
        const std::uint32_t rad = static_cast<std::uint32_t>(std::max(16.0f, 20.0f * dpi));
        std::size_t red_pin_px = 0;
        for (std::uint32_t y = (cy > rad ? cy - rad : 0u); y < std::min(ph, cy + rad); ++y)
            for (std::uint32_t x = (cx > rad ? cx - rad : 0u); x < std::min(pw, cx + rad); ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * pw + x) * 4u;
                if (open_pin[off + 0] > 200 && open_pin[off + 1] < 110 && open_pin[off + 2] < 110) ++red_pin_px;
            }
        std::printf("    annotate %s (pin): red_pin_px=%zu at (%u,%u)\n", windowed ? "window" : "offscreen", red_pin_px, cx, cy);
        JAGE_CHECK(red_pin_px >= 80u);

        auto table = std::make_shared<jage::text::LocalizationSource>();
        table->base_language = "en";
        (void)table->add_language("en");
        (void)table->add_language("de");
        (void)table->define("annotate.tool-pin", jage::text::TermType::Text);
        table->table("de")->entry("annotate.tool-pin").value = "Stecknadel";
        auto& language = jage::scripting::bindings::current_localization();
        language.add_source(table, 100);
        (void)language.set_language("de");

        // Close with Escape and reopen via Jage.Annotations.OpenOverlay() ABI path.
        p::inject_key(win, p::Key::Escape, true);
        JAGE_CHECK(host.frame());
        p::inject_key(win, p::Key::Escape, false);
        JAGE_CHECK(!host.annotate_overlay_open());

        JAGE_CHECK(api.annotate_open(0) == static_cast<std::int32_t>(JAGE_ANNOTATE_OK));
        host.capture_next_frame();
        JAGE_CHECK(host.frame());
        JAGE_CHECK(host.annotate_overlay_open());

        std::vector<std::uint8_t> reopen_rgba;
        std::uint32_t rw = 0, rh = 0;
        JAGE_CHECK(host.captured(reopen_rgba, rw, rh));
        check_overlay_frame(reopen_rgba, rw, rh, "abi-open");
        const auto button_area = [](const std::vector<std::uint8_t>& image, std::uint32_t w, std::uint32_t h) {
            std::size_t area = 0;
            for (std::uint32_t y = 0; y < h / 20; ++y)
                for (std::uint32_t x = 0; x < w / 6; ++x) {
                    const auto i = (static_cast<std::size_t>(y) * w + x) * 4;
                    if (image[i + 2] > 180 && image[i + 2] > image[i] + 60 && image[i + 1] < 190) ++area;
                }
            return area;
        };
        JAGE_CHECK(button_area(reopen_rgba, rw, rh) > button_area(open_f1, ow, oh));
        (void)language.set_language("en");

        api.ui_document_destroy(screen_doc);
    };

    run_mode(false, false);
    run_mode(false, true);
    if (jage::test::windows_allowed()) run_mode(true, false);
}

// The overlay over a running game: a draft over Escape and F9, steps of the marks, the live stroke, notes and what a save tells.
// `file` below JAGE_ANNOTATE_PICTURES, for a person to look at.
void keep_picture(const std::string& file, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height) {
    std::string folder;
    if (!p::get_env("JAGE_ANNOTATE_PICTURES", folder) || folder.empty()) return;
    jage::assets::Image image;
    image.width = width;
    image.height = height;
    image.format = jage::assets::PixelFormat::RGBA8;
    image.pixels = rgba;
    JAGE_CHECK(p::create_directories(folder) && p::write_file(p::join(folder, file), jage::assets::encode_png(image)));
}

JAGE_TEST(annotate, scripts_draw_with_mouse_finger_and_pen) {
    if (!jage::test::require_native_backend("scripted annotation") || !jage::player::annotate_overlay_built()) return;
    const jage::test::TempDir tmp("overlay-strokes");
    struct Guard { ~Guard() { p::reset_injected_input(); } } guard;
    jage::player::Options o;
    o.project = JAGE_ANNOTATE_PROJECT;
    o.modules.push_back(JAGE_ANNOTATE_MODULE);
    o.window = false;
    o.width = 1280;
    o.height = 720;
    o.fixed_hz = 60;
    o.development = true;
    o.splash = jage::player::SplashMode::Off;
    o.annotate_dir = tmp.child("ann");
    o.audio_device = "null";
    o.input = tmp.child("draw.json");
    JAGE_CHECK(p::write_text(o.input, R"([
        {"frame":6,"key":"F9"},
        {"frame":8,"key":"2"},
        {"frame":9,"mouse-press":{"button":"left","position":[160,220]}},
        {"frame":10,"mouse-drag":{"button":"left","from":[160,220],"to":[340,290],"frames":3}},
        {"frame":14,"mouse-release":{"button":"left","position":[340,290]}},
        {"frame":15,"key":"3"},
        {"frame":16,"mouse-press":{"button":"left","position":[495,220]}},
        {"frame":17,"mouse-drag":{"button":"left","from":[495,220],"to":[675,290],"frames":3}},
        {"frame":21,"mouse-release":{"button":"left","position":[675,290]}},
        {"frame":22,"key":"4"},
        {"frame":23,"mouse-press":{"button":"left","position":[830,220]}},
        {"frame":24,"mouse-drag":{"button":"left","from":[830,220],"to":[1010,290],"frames":3}},
        {"frame":28,"mouse-release":{"button":"left","position":[1010,290]}},
        {"frame":29,"key":"2"},
        {"frame":30,"press":{"id":1,"position":[160,365]}},
        {"frame":31,"drag":{"id":1,"from":[160,365],"to":[340,435],"frames":3}},
        {"frame":35,"release":{"id":1,"position":[340,435]}},
        {"frame":36,"key":"3"},
        {"frame":37,"press":{"id":1,"position":[495,365]}},
        {"frame":38,"drag":{"id":1,"from":[495,365],"to":[675,435],"frames":3}},
        {"frame":42,"release":{"id":1,"position":[675,435]}},
        {"frame":43,"key":"4"},
        {"frame":44,"press":{"id":1,"position":[830,365]}},
        {"frame":45,"drag":{"id":1,"from":[830,365],"to":[1010,435],"frames":3}},
        {"frame":49,"release":{"id":1,"position":[1010,435]}},
        {"frame":50,"key":"2"},
        {"frame":51,"press":{"id":2,"pen":true,"position":[160,510]}},
        {"frame":52,"drag":{"id":2,"pen":true,"from":[160,510],"to":[340,580],"frames":3}},
        {"frame":56,"release":{"id":2,"pen":true,"position":[340,580]}},
        {"frame":57,"key":"3"},
        {"frame":58,"press":{"id":2,"pen":true,"position":[495,510]}},
        {"frame":59,"drag":{"id":2,"pen":true,"from":[495,510],"to":[675,580],"frames":3}},
        {"frame":63,"release":{"id":2,"pen":true,"position":[675,580]}},
        {"frame":64,"key":"4"},
        {"frame":65,"press":{"id":2,"pen":true,"position":[830,510]}},
        {"frame":66,"drag":{"id":2,"pen":true,"from":[830,510],"to":[1010,580],"frames":3}},
        {"frame":70,"release":{"id":2,"pen":true,"position":[1010,580]}},
        {"frame":72,"down":"Left Control"},
        {"frame":73,"key":"Enter"},
        {"frame":74,"up":"Left Control"}
    ])"));
    std::string folder, error;
    jage::player::Host host(o);
    JAGE_CHECK(host.start(error));
    if (!host.report().failure.empty()) return;
    host.set_on_annotate_saved([&](const std::string& path) { folder = path; });
    while (host.report().frames < 76 && host.frame()) {}
    a::Annotation saved;
    JAGE_CHECK(!folder.empty() && a::read_annotation(folder, saved, error));
    JAGE_CHECK(saved.strokes.size() == 9);
    const char* kinds[] = {"arrow", "rect", "freehand"};
    for (std::size_t i = 0; i < saved.strokes.size(); ++i) {
        JAGE_CHECK(saved.strokes[i].kind == kinds[i % 3]);
        if (i % 3 == 2) JAGE_CHECK(saved.strokes[i].points.size() >= 3);
    }
}

JAGE_TEST(annotate, closing_an_overlay_returns_only_game_releases) {
    if (!jage::test::require_native_backend("input after annotation") || !jage::player::annotate_overlay_built()) return;
    const jage::test::TempDir tmp("overlay-input");
    struct Guard { ~Guard() { p::reset_injected_input(); } } guard;
    jage::player::Options o;
    o.project = JAGE_ANNOTATE_PROJECT;
    o.modules.push_back(JAGE_ANNOTATE_MODULE);
    o.window = false;
    o.width = 960;
    o.height = 540;
    o.fixed_hz = 60;
    o.development = true;
    o.splash = jage::player::SplashMode::Off;
    o.annotate_dir = tmp.child("ann");
    o.audio_device = "null";
    jage::player::Host host(o);
    std::string error;
    JAGE_CHECK(host.start(error));
    if (!host.report().failure.empty()) return;
    while (host.report().frames < 5 && host.frame()) {}
    const auto win = host.window();
    for (const auto close : {p::Key::Escape, p::Key::F9}) {
        p::inject_key(win, p::Key::W, true);
        p::inject_mouse_move(win, 500, 300);
        for (auto b : {p::MouseButton::Left, p::MouseButton::Middle}) p::inject_mouse_button(win, b, true);
        p::inject_touch(win, p::TouchPhase::Began, 3, 100, 300);
        p::inject_pen(win, {p::TouchPhase::Began, 4, 150, 300, 0.8f});
        JAGE_CHECK(host.frame() && p::key_down(p::Key::W));
        JAGE_CHECK(p::pointer_count(win) >= 2);
        p::inject_key(win, p::Key::F9, true);
        JAGE_CHECK(host.frame() && host.annotate_overlay_open());
        p::inject_key(win, p::Key::F9, false);
        p::inject_key(win, p::Key::W, false);
        for (auto b : {p::MouseButton::Left, p::MouseButton::Middle}) p::inject_mouse_button(win, b, false);
        p::inject_touch(win, p::TouchPhase::Ended, 3, 100, 300);
        p::inject_pen(win, {p::TouchPhase::Ended, 4, 150, 300});
        p::inject_mouse_button(win, p::MouseButton::Right, true);
        p::inject_touch(win, p::TouchPhase::Began, 9, 400, 300);
        JAGE_CHECK(host.frame() && host.annotate_overlay_open());
        p::inject_key(win, close, true);
        JAGE_CHECK(host.frame() && !host.annotate_overlay_open());
        JAGE_CHECK(!p::key_pressed(close) && !p::key_down(close) && !p::key_down(p::Key::W) && p::key_released(p::Key::W));
        JAGE_CHECK(!p::mouse_down(p::MouseButton::Right) && p::touches().empty());
        for (auto b : {p::MouseButton::Left, p::MouseButton::Middle}) {
            int ups = 0;
            for (const auto& event : p::frame_events())
                if (event.type == p::EventType::MouseUp && event.button == b && event.window == win) ++ups;
            JAGE_CHECK(ups == 1 && p::mouse_released(b));
        }
        p::PointerState sample;
        for (auto kind : {p::PointerKind::Touch, p::PointerKind::Pen}) {
            int cancels = 0;
            for (std::uint32_t i = 0; i < p::pointer_count(win); ++i)
                if (p::pointer_at(win, i, 960, 540, 1, sample) && sample.pointer_kind == kind && sample.phase == p::TouchPhase::Cancelled) ++cancels;
            JAGE_CHECK(cancels == 1);
        }
        JAGE_CHECK(p::primary_pointer(win, 960, 540, 1, sample) && sample.phase == p::TouchPhase::Cancelled);
        p::inject_key(win, close, true, true);
        p::inject_touch(win, p::TouchPhase::Moved, 9, 420, 300);
        JAGE_CHECK(host.frame() && !p::key_down(close) && !p::key_released(p::Key::W) && p::touches().empty());
        JAGE_CHECK(!p::mouse_released(p::MouseButton::Left) && p::pointer_count(win) == 0);
        for (const auto& event : p::frame_events()) JAGE_CHECK(event.type != p::EventType::MouseUp && event.type != p::EventType::TouchCancelled);
        p::inject_key(win, close, false);
        p::inject_mouse_button(win, p::MouseButton::Right, false);
        p::inject_touch(win, p::TouchPhase::Ended, 9, 420, 300);
        JAGE_CHECK(host.frame() && !p::key_released(close) && !p::mouse_released(p::MouseButton::Right));
    }
}

JAGE_TEST(annotate, overlay_keeps_its_draft_steps_through_marks_and_tells_a_save) {
    if (!jage::test::require_native_backend("the annotated picture")) return;
    const jage::test::TempDir tmp("annotate-draft");
    struct Guard {
        ~Guard() { p::reset_injected_input(); }
    } guard;
    jage::player::Options o;
    o.project = JAGE_ANNOTATE_PROJECT;
    o.modules.push_back(JAGE_ANNOTATE_MODULE);
    o.window = false;
    o.width = 1280;
    o.height = 720;
    o.fixed_hz = 60;
    o.development = true;
    o.splash = jage::player::SplashMode::Off;
    o.annotate_dir = tmp.child("ann");
    o.audio_device = "null";
    jage::player::Host host(o);
    std::string error;
    JAGE_CHECK(host.start(error));
    if (!host.report().failure.empty()) return;
    std::string folder;
    host.set_on_annotate_saved([&](const std::string& at) { folder = at; });
    while (host.report().frames < 5 && host.frame()) {}

    const p::WindowId win = host.window();
    const auto key = [&](p::Key k, bool accel = false) {
        if (accel) p::inject_key(win, p::Key::LeftControl, true);
        p::inject_key(win, k, true);
        JAGE_CHECK(host.frame());
        p::inject_key(win, k, false);
        if (accel) p::inject_key(win, p::Key::LeftControl, false);
        JAGE_CHECK(host.frame());
    };
    const auto press = [&](float x, float y, bool down) {
        p::inject_mouse_move(win, x, y);
        p::inject_mouse_button(win, p::MouseButton::Left, down);
        JAGE_CHECK(host.frame());
    };
    const auto click = [&](float x, float y) { press(x, y, true); press(x, y, false); };
    int pictures = 0;
    std::vector<std::uint8_t> last;
    std::uint32_t last_w = 0;
    const auto marked = [&](std::uint32_t x0, std::uint32_t x1) {  // accent pixels of the last picture between two columns of the tools
        std::size_t n = 0;
        for (std::uint32_t y = 20; y < 40; ++y)
            for (std::uint32_t x = x0; x < x1; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * last_w + x) * 4u;
                if (i + 2 < last.size() && last[i] < 90 && last[i + 1] > 90 && last[i + 2] > 190) ++n;
            }
        return n;
    };
    const auto red = [&](std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
        std::vector<std::uint8_t> rgba;
        std::uint32_t w = 0, h = 0;
        host.capture_next_frame();
        JAGE_CHECK(host.frame() && host.captured(rgba, w, h));
        last = rgba;
        last_w = w;
        keep_picture("overlay-" + std::to_string(++pictures) + ".png", rgba, w, h);
        std::size_t n = 0;
        for (std::uint32_t y = y0; y < std::min(y1, h); ++y)
            for (std::uint32_t x = x0; x < std::min(x1, w); ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4u;
                if (rgba[i] > 200 && rgba[i + 1] < 110 && rgba[i + 2] < 110) ++n;
            }
        return n;
    };
    key(p::Key::F9);
    JAGE_CHECK(host.annotate_overlay_open());
    click(320.0f, 300.0f);
    p::inject_text(win, "left note");
    JAGE_CHECK(host.frame());
    click(960.0f, 500.0f);
    JAGE_CHECK(host.annotate_draft_pins().size() == 2);
    key(p::Key::Z, true);
    JAGE_CHECK(host.annotate_draft_pins().size() == 1);
    // a stroke shows with the button down
    key(p::Key::Enter);
    click(640.0f, 640.0f);
    key(p::Key::Z, true);
    key(p::Key::D2);
    const std::size_t before = red(560, 380, 900, 470);
    // the bar marks the chosen tool and no other
    JAGE_CHECK(marked(12, 72) == 0 && marked(74, 148) > 400);
    press(600.0f, 400.0f, true);
    p::inject_mouse_move(win, 700.0f, 420.0f);
    JAGE_CHECK(host.frame());
    p::inject_mouse_move(win, 860.0f, 450.0f);
    JAGE_CHECK(host.frame());
    const std::size_t live = red(560, 380, 900, 470);
    press(860.0f, 450.0f, false);
    click(600.0f, 400.0f);
    key(p::Key::D1);
    key(p::Key::Backspace);
    JAGE_CHECK(red(560, 380, 900, 470) < before + 50 && marked(12, 72) > 400);
    key(p::Key::Z, true);
    JAGE_CHECK(red(560, 380, 900, 470) > before + 100);
    click(600.0f, 400.0f);
    click(600.0f, 400.0f);
    p::inject_text(win, "point here");
    JAGE_CHECK(host.frame());
    key(p::Key::Enter);
    std::printf("    %zu red pixels before, %zu with the button down\n", before, live);
    JAGE_CHECK(live > before + 100);
    for (const p::Key way : {p::Key::Escape, p::Key::F9}) {
        key(way);
        JAGE_CHECK(!host.annotate_overlay_open() && host.annotate_draft_pins().size() == 1);
        for (int i = 0; i < 5; ++i) JAGE_CHECK(host.frame());
        key(p::Key::F9);
        JAGE_CHECK(host.annotate_overlay_open() && host.annotate_draft_pins().size() == 1);
    }
    JAGE_CHECK(host.discard_annotate_draft() && host.annotate_draft_pins().empty());
    key(p::Key::F9);
    key(p::Key::F9);
    key(p::Key::Z, true);
    JAGE_CHECK(host.annotate_draft_pins().size() == 1);
    key(p::Key::D1);
    click(200.0f, 350.0f);
    JAGE_CHECK(host.annotate_draft_pins().size() == 2);
    key(p::Key::Enter, true);
    JAGE_CHECK(!host.annotate_overlay_open() && !folder.empty() && host.annotate_draft_pins().empty());
    a::Annotation saved;
    JAGE_CHECK(a::read_annotation(folder, saved, error));
    JAGE_CHECK(saved.pins.size() == 2 && saved.strokes.size() == 1 && !saved.pins.empty() && saved.pins[0].note == "left note");
    JAGE_CHECK(jage::core::json::write(a::to_json(saved)).contains("point here"));
    JAGE_CHECK(saved.files.clip.empty() && !p::exists(p::join(folder, "clip.mp4")));
    // the line over the running game
    std::vector<std::uint8_t> told;
    std::uint32_t w = 0, h = 0;
    host.capture_next_frame();
    JAGE_CHECK(host.frame() && host.captured(told, w, h));
    std::size_t light = 0;
    for (std::uint32_t y = 12; y < std::min(44u, h); ++y) for (std::uint32_t x = 12; x < std::min(400u, w); ++x) { const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4u; if (told[i] > 200 && told[i + 1] > 200 && told[i + 2] > 200) ++light; }
    std::printf("    %zu light pixels of the line that names the saved annotation\n", light);
    JAGE_CHECK(light > 100);
}

JAGE_TEST(annotate, a_draft_waits_on_the_disk_for_the_next_run) {
    if (!jage::test::require_native_backend("the annotated picture") || !jage::player::annotate_overlay_built()) return;
    const jage::test::TempDir tmp("annotate-left");
    struct Guard {
        ~Guard() { p::reset_injected_input(); }
    } guard;
    const auto start = [&](const std::string& dir) {
        jage::player::Options o;
        o.project = JAGE_ANNOTATE_PROJECT;
        o.modules.push_back(JAGE_ANNOTATE_MODULE);
        o.window = false;
        o.width = 1280;
        o.height = 720;
        o.fixed_hz = 60;
        o.development = true;
        o.splash = jage::player::SplashMode::Off;
        o.annotate_dir = dir;
        o.audio_device = "null";
        auto host = std::make_unique<jage::player::Host>(o);
        std::string error;
        JAGE_CHECK(host->start(error));
        while (host->report().frames < 5 && host->frame()) {}
        p::inject_key(host->window(), p::Key::F9, true);
        JAGE_CHECK(host->frame());
        p::inject_key(host->window(), p::Key::F9, false);
        JAGE_CHECK(host->frame() && host->annotate_overlay_open());
        return host;
    };
    // the draft of a run, as text; empty without one
    const auto written = [](const std::string& dir, std::string& folder) {
        std::vector<p::FileInfo> runs;
        std::string text;
        (void)p::list_directory(p::join(dir, "drafts"), runs);
        for (const p::FileInfo& run : runs) {
            folder = p::join(p::join(dir, "drafts"), run.name);
            if (p::read_text(p::join(folder, "draft.json"), text)) return text;
        }
        return std::string();
    };
    const std::string ended = tmp.child("ended"), killed = tmp.child("killed");
    std::string folder;
    {
        const std::unique_ptr<jage::player::Host> host = start(ended);
        p::inject_mouse_move(host->window(), 320.0f, 540.0f);
        for (const bool down : {true, false}) { p::inject_mouse_button(host->window(), p::MouseButton::Left, down); JAGE_CHECK(host->frame()); }
        p::inject_text(host->window(), "left note");
        JAGE_CHECK(host->frame() && host->annotate_draft_pins().size() == 1);
        // what a run that is killed now leaves
        for (const jage::test::HangDeadline wait(20); wait.open() && written(ended, folder).find("left note") == std::string::npos;) JAGE_CHECK(host->frame());
        std::vector<p::FileInfo> files;
        JAGE_CHECK(!folder.empty() && p::list_directory(folder, files));
        for (const p::FileInfo& f : files) {
            std::vector<std::uint8_t> bytes;
            if (f.name != "lock") JAGE_CHECK(p::read_file(p::join(folder, f.name), bytes) && p::create_directories(p::join(killed, "drafts/1-1")) && p::write_file(p::join(killed, "drafts/1-1/" + f.name), bytes));
        }
    }
    for (const std::string& dir : {ended, killed}) {
        const std::unique_ptr<jage::player::Host> host = start(dir);
        std::string at, error;
        host->set_on_annotate_saved([&](const std::string& to) { at = to; });
        for (const jage::test::HangDeadline wait(20); wait.open() && host->annotate_draft_pins().empty();) JAGE_CHECK(host->frame());
        std::vector<std::uint8_t> rgba;
        std::uint32_t w = 0, h = 0;
        host->capture_next_frame();
        JAGE_CHECK(host->frame() && host->captured(rgba, w, h));
        keep_picture(dir == ended ? "overlay-left-ended.png" : "overlay-left-killed.png", rgba, w, h);
        p::inject_key(host->window(), p::Key::LeftControl, true);
        p::inject_key(host->window(), p::Key::Enter, true);
        JAGE_CHECK(host->frame());
        p::inject_key(host->window(), p::Key::Enter, false);
        p::inject_key(host->window(), p::Key::LeftControl, false);
        a::Annotation saved;
        JAGE_CHECK(!at.empty() && a::read_annotation(at, saved, error));
        std::printf("    after a run that was %s: %zu pins, \"%s\"\n", dir == ended ? "ended" : "killed", saved.pins.size(), saved.pins.empty() ? "" : saved.pins[0].note.c_str());
        JAGE_CHECK(saved.pins.size() == 1 && !saved.pins.empty() && saved.pins[0].note == "left note" && std::abs(saved.pins[0].position[0] - 0.25f) < 0.01f);
        for (const jage::test::HangDeadline wait(20); wait.open() && !written(dir, folder).empty();) JAGE_CHECK(host->frame());
        JAGE_CHECK(written(dir, folder).empty());
    }
}

namespace {
// A draft without a window: a small picture with one pin at each `at`.
a::DraftDesk desk_with(std::initializer_list<float> at) {
    a::DraftDesk desk;
    desk.draft.info.project_id = "draft-test";
    desk.draft.info.created_utc = "2026-12-25T12:00:00Z";
    desk.draft.info.image.width = desk.draft.info.image.height = 32;
    desk.draft.picture = std::make_shared<const std::vector<std::uint8_t>>(32u * 32u * 4u, std::uint8_t{90});
    desk.draft.marks.set_picture(32, 32);
    for (const float u : at) { (void)desk.draft.marks.press(u, 0.5f, 1000, 1000, {}); (void)desk.draft.marks.release(u, 0.5f, 1000, 1000, {}); }
    return desk;
}

// The pins of each whole draft below `root`, as an ended program left them.
std::vector<std::size_t> drafts_below(const std::string& root) {
    std::vector<std::size_t> out;
    std::vector<std::unique_ptr<a::DraftCopy>> holders;
    for (;;) {
        holders.push_back(std::make_unique<a::DraftCopy>(root));
        holders.back()->look();
        std::unique_ptr<a::DraftCopy::Left> left;
        for (const jage::test::HangDeadline wait(2); wait.open() && left == nullptr;) { left = holders.back()->take_left(); if (left == nullptr && !jage::jobs::started()) break; p::sleep_ns(1'000'000); }
        if (left == nullptr) return out;
        out.push_back(left->draft.marks.pins().size());
    }
}
}  // namespace

JAGE_TEST(annotate, a_draft_whose_folder_vanished_is_written_again) {
    const jage::test::TempDir tmp("annotate-vanished");
    const std::string root = tmp.child("drafts");
    a::DraftDesk desk = desk_with({0.25f});
    {
        a::DraftCopy copy(root);
        const auto stands = [&] {
            std::vector<p::FileInfo> own;
            return p::list_directory(root, own) && own.size() == 1 && p::exists(p::join(p::join(root, own.front().name), "draft.json"));
        };
        const auto written = [&] {
            for (const jage::test::HangDeadline wait(20); wait.open() && !stands();) { copy.follow(desk); p::sleep_ns(1'000'000); }
            return stands();
        };
        const auto vanish = [&] { (void)p::remove_directory(root); JAGE_CHECK(!stands()); };
        JAGE_CHECK(written());
        // with the next mark, and without one
        vanish();
        (void)desk.draft.marks.press(0.75f, 0.5f, 1000, 1000, {});
        (void)desk.draft.marks.release(0.75f, 0.5f, 1000, 1000, {});
        const bool with_a_mark = written();
        vanish();
        const bool alone = written();
        std::printf("    the folder vanished: %s with the next mark, %s without one\n", with_a_mark ? "written again" : "gone", alone ? "written again" : "gone");
        JAGE_CHECK(with_a_mark && alone);
        // and at the end, right after it vanished
        vanish();
    }
    const std::vector<std::size_t> left = drafts_below(root);
    std::printf("    %zu drafts left, %zu pins\n", left.size(), left.empty() ? 0 : left.front());
    JAGE_CHECK(left == std::vector<std::size_t>{2});
}

// A drive that dropped out leaves its place to the disk below, where nothing of the draft is made.
JAGE_TEST(annotate, a_draft_is_not_written_beside_its_drive_while_that_is_off) {
    const jage::test::TempDir tmp("annotate-drive");
    const std::string drive = tmp.child("drive"), root = p::join(drive, "drafts");
    JAGE_CHECK(p::create_directories(root));
    p::detail::set_volume(root, "a drive of its own");
    {
        a::DraftCopy copy(root);
        copy.follow(desk_with({0.25f}));
        std::uint64_t state = 0;
        const std::function<std::string()> keep = copy.keeper(state);
        JAGE_CHECK(keep().empty());
#if defined(_WIN32)
        p::detail::set_gone_folder(drive);
#else
        JAGE_CHECK(p::rename(drive, tmp.child("off")));
#endif
        const std::string why = keep();
        std::printf("    the drive is off: %s\n", why.empty() ? "written" : why.c_str());
        JAGE_CHECK(why == "the drive with " + root + " is not there" && !p::exists(drive));
#if defined(_WIN32)
        p::detail::set_gone_folder({});
#else
        JAGE_CHECK(p::rename(tmp.child("off"), drive));
#endif
        JAGE_CHECK(keep().empty());
    }
    p::detail::set_volume({}, {});
    JAGE_CHECK(drafts_below(root) == std::vector<std::size_t>{1});
}

// The overlay opens before its drive is there. Off, its place is no folder, or one of the disk below that takes the draft.
JAGE_TEST(annotate, a_draft_of_a_drive_that_comes_later_is_written_on_it) {
    for (const bool takes : {false, true}) {
#if defined(_WIN32)
        if (takes) continue;  // a folder with a held lock keeps its name there
#endif
        const jage::test::TempDir tmp(takes ? "annotate-later-below" : "annotate-later");
        const std::string drive = tmp.child("drive"), off = tmp.child("off"), root = p::join(drive, "drafts");
        JAGE_CHECK(p::create_directories(off) && (takes ? p::create_directories(drive) : p::write_text(drive, "none")));
        {
            a::DraftCopy copy(root);
            copy.follow(desk_with({0.25f}));
            std::uint64_t state = 0;
            const std::function<std::string()> keep = copy.keeper(state);
            JAGE_CHECK(keep().empty() == takes);
            JAGE_CHECK((takes ? p::rename(drive, tmp.child("below")) : p::remove_file(drive)) && p::rename(off, drive));
            p::detail::set_volume(drive, "a drive of its own");
            const std::string why = keep();
            std::printf("    the drive came%s: %s\n", takes ? " over a folder with the draft" : "", why.empty() ? "written" : why.c_str());
            JAGE_CHECK(why.empty());
        }
        p::detail::set_volume({}, {});
        JAGE_CHECK(drafts_below(root) == std::vector<std::size_t>{1});
    }
}

// The folder of the drafts as a person may name it: through a link, or in another letter case where the system takes that for the same.
JAGE_TEST(annotate, a_draft_is_kept_in_a_folder_the_system_spells_another_way) {
    const jage::test::TempDir tmp("annotate-spelling");
    JAGE_CHECK(p::create_directories(tmp.child("real")) && p::create_directory_link(tmp.child("real"), tmp.child("link")));
    for (const char* name : {"link", "REAL"}) {
        const std::string root = p::join(tmp.child(name), std::string("drafts-of-") + name);
        {
            a::DraftCopy copy(root);
            copy.follow(desk_with({0.25f}));
            std::uint64_t state = 0;
            const std::string why = copy.keeper(state)();
            std::printf("    %s: %s\n", name, why.empty() ? "kept" : why.c_str());
            JAGE_CHECK(why.empty());
        }
        JAGE_CHECK(drafts_below(root) == std::vector<std::size_t>{1});
    }
}

JAGE_TEST(annotate, two_drafts_of_the_same_millisecond_keep_two_names) {
    const jage::test::TempDir tmp("annotate-same-ms");
    const auto stopped = +[]() -> std::int64_t { return 7'000'000; };
    // one after the other, and side by side
    for (const bool beside : {false, true}) {
        const std::string root = tmp.child(beside ? "beside" : "after");
        {
            auto one = std::make_unique<a::DraftCopy>(root, stopped);
            one->follow(desk_with({0.25f}));
            if (!beside) one.reset();
            a::DraftCopy two(root, stopped);
            two.follow(desk_with({0.25f, 0.75f}));
        }
        std::vector<p::FileInfo> own;
        JAGE_CHECK(p::list_directory(root, own));
        std::vector<std::size_t> left = drafts_below(root);
        std::sort(left.begin(), left.end());
        std::printf("    %s: %zu folders, %zu drafts\n", beside ? "side by side" : "one after the other", own.size(), left.size());
        JAGE_CHECK(own.size() == 2 && (left == std::vector<std::size_t>{1, 2}));
    }
}

// The first left draft is saved and the mode opened again before the copy's job has looked: a mark set meanwhile takes away the first one's folder alone.
JAGE_TEST(annotate, a_second_left_draft_is_not_taken_away_unread) {
    if (jage::jobs::started()) return;  // the calls below stand where the frames' thread would be
    const jage::test::TempDir tmp("annotate-second-left");
    const std::string root = tmp.child("drafts");
    { a::DraftCopy older(root, +[]() -> std::int64_t { return 7'000'000; }); older.follow(desk_with({0.2f, 0.4f, 0.6f})); }
    { a::DraftCopy newer(root, +[]() -> std::int64_t { return 8'000'000; }); newer.follow(desk_with({0.2f, 0.4f})); }
    struct Frames {
        a::DraftCopy copy;
        std::size_t first = 0;
        bool saved = false, marked = false;
        explicit Frames(const std::string& in) : copy(in) {}
        ~Frames() { p::detail::set_write_pause(nullptr, nullptr); p::detail::set_write_below_pause(nullptr, nullptr); p::detail::set_remove_pause(nullptr, nullptr); }
        void save_and_open() {
            if (std::exchange(saved, true)) return;
            if (const std::unique_ptr<a::DraftCopy::Left> left = copy.take_left()) first = left->draft.marks.pins().size();
            copy.follow(desk_with({}));
            copy.look();
        }
        void mark() { if (saved && !std::exchange(marked, true)) copy.follow(desk_with({0.5f})); }
    };
    std::size_t first = 0;
    {
        Frames f(root);
        f.copy.look();
        p::detail::set_write_pause([](void* user, std::string_view) { static_cast<Frames*>(user)->save_and_open(); }, &f);
        p::detail::set_write_below_pause([](void* user) { static_cast<Frames*>(user)->save_and_open(); }, &f);
        p::detail::set_remove_pause([](void* user, std::string_view) { static_cast<Frames*>(user)->mark(); }, &f);
        f.copy.follow(desk_with({0.9f}));
        first = f.first;
        JAGE_CHECK(f.saved && f.marked);
    }
    std::vector<std::size_t> left = drafts_below(root);
    std::sort(left.begin(), left.end());
    std::printf("    the first left draft had %zu pins; %zu drafts stay\n", first, left.size());
    JAGE_CHECK(first == 2 && (left == std::vector<std::size_t>{1, 3}));
}

#if defined(JAGE_ANNOTATE_ASSEMBLY)
JAGE_TEST(annotate, repeated_pictures_include_the_last_managed_draws_only) {
    if (!jage::test::require_native_backend("managed annotation draws") || !jage::player::annotate_overlay_built()) return;
    const jage::test::TempDir tmp("annotate-draws");
    struct Guard {
        ~Guard() { p::reset_injected_input(); (void)p::unset_env("JAGE_TESTGAME_HOOK"); }
    } guard;
    JAGE_CHECK(p::set_env("JAGE_TESTGAME_HOOK", "draw-annotation"));
    jage::player::Options o;
    o.project = JAGE_ANNOTATE_PROJECT;
    o.assemblies.push_back(JAGE_ANNOTATE_ASSEMBLY);
    o.window = false;
    o.width = 960;
    o.height = 540;
    o.fixed_hz = 60;
    o.development = true;
    o.splash = jage::player::SplashMode::Off;
    o.annotate_dir = tmp.child("ann");
    o.audio_device = "null";
    std::vector<std::string> folders;
    jage::player::Host host(o);
    std::string error;
    JAGE_CHECK(host.start(error));
    if (!host.report().failure.empty()) return;
    host.set_on_annotate_saved([&](const std::string& at) { folders.push_back(at); });
    while (host.report().frames < 80 && !host.annotate_overlay_open() && host.frame()) {}
    JAGE_CHECK(host.annotate_overlay_open() && folders.size() == 1);
    const auto marked = [](const std::vector<std::uint8_t>& pixels) {
        if (pixels.size() != 960 * 540 * 4) return false;
        for (int center : {300, 480, 660}) {
            int count = 0;
            for (int y = 240; y < 300; ++y) for (int x = center - 30; x < center + 30; ++x) {
                const auto i = static_cast<std::size_t>(y * 960 + x) * 4;
                if (pixels[i] > 120 && pixels[i + 1] < 80 && pixels[i + 2] > 120) ++count;
            }
            if (count < 1500) return false;
        }
        return true;
    };
    std::vector<std::uint8_t> pixels;
    std::uint32_t w = 0, h = 0;
    host.capture_next_frame();
    JAGE_CHECK(host.frame() && host.captured(pixels, w, h) && marked(pixels));
    p::inject_key(host.window(), p::Key::LeftControl, true);
    p::inject_key(host.window(), p::Key::Enter, true);
    JAGE_CHECK(host.frame() && !host.annotate_overlay_open() && folders.size() == 2);
    for (const auto& folder : folders) {
        jage::assets::Image image;
        JAGE_CHECK(jage::assets::load_image_rgba8(p::join(folder, "raw.png"), image, "test") && marked(image.pixels));
    }
    host.capture_next_frame();
    JAGE_CHECK(host.frame() && host.captured(pixels, w, h) && !marked(pixels));
}
#endif
