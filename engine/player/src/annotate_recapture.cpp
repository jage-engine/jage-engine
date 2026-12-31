#include "jage/player/annotate.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "client_streaming.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::player::annotate {
namespace {

struct ScopedDiagnosticsTap {
    DiagnosticsRing ring;
    core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    DiagnosticsRing* prev_active = nullptr;

    static void sink(const core::Diagnostic& d, void* user) {
        auto* self = static_cast<ScopedDiagnosticsTap*>(user);
        self->ring.record(d.severity, d.subsystem, d.message);
        if (self->prev != nullptr) self->prev(d, self->prev_user);
    }

    explicit ScopedDiagnosticsTap(std::string_view project) : ring(project) {
        prev = core::diagnostic_sink(&prev_user);
        prev_active = active_diagnostics_ring();
        set_active_diagnostics_ring(&ring);
        core::set_diagnostic_sink(&ScopedDiagnosticsTap::sink, this);
    }
    ~ScopedDiagnosticsTap() {
        core::set_diagnostic_sink(prev, prev_user);
        set_active_diagnostics_ring(prev_active);
    }
    ScopedDiagnosticsTap(const ScopedDiagnosticsTap&) = delete;
    ScopedDiagnosticsTap& operator=(const ScopedDiagnosticsTap&) = delete;
};

bool pump_until_settled(Host& host, std::uint32_t& settle_frames_out, std::string& error) {
    constexpr std::uint32_t kMaxSettleGameFrames = 240;
    constexpr std::int64_t kMaxStartupNs = 120LL * 1'000'000'000LL;
    const std::int64_t start_ns = platform::monotonic_ns();
    std::uint32_t consecutive = 0;
    std::uint64_t last_game_frame = 0;
    while (true) {
        if (!host.frame()) {
            error = host.report().failure.empty() ? "recapture host stopped before settling" : host.report().failure;
            return false;
        }
        const std::uint64_t f = host.report().frames;
        if (f == 0) {
            if (platform::monotonic_ns() - start_ns > kMaxStartupNs) break;
            platform::sleep_ns(1'000'000);
            continue;
        }
        if (f != last_game_frame) {
            last_game_frame = f;
            if (detail::recapture_settled(host)) {
                ++consecutive;
                if (consecutive >= 2) {
                    settle_frames_out = static_cast<std::uint32_t>(f);
                    return true;
                }
            } else {
                consecutive = 0;
            }
            if (f >= kMaxSettleGameFrames) {
                settle_frames_out = static_cast<std::uint32_t>(f);
                return true;
            }
        }
    }
    error = "recapture host did not finish startup";
    return false;
}

std::string resolve_capture_stream_world(const scene::Project& project, std::string_view req_stream, std::string_view req_scene) {
    if (!req_stream.empty()) return std::string(req_stream);
    if (req_scene.empty()) return streamed_world(project, {});
    for (const scene::DocumentEntry& de : project.documents()) {
        if (de.name == req_scene && de.kind == "world") return std::string(req_scene);
    }
    return {};
}

std::uint64_t count_over_threshold(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, int threshold) {
    const std::size_t n = std::min(a.size(), b.size()) / 4;
    std::uint64_t over = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const int dr = std::abs(static_cast<int>(a[i * 4 + 0]) - static_cast<int>(b[i * 4 + 0]));
        const int dg = std::abs(static_cast<int>(a[i * 4 + 1]) - static_cast<int>(b[i * 4 + 1]));
        const int db = std::abs(static_cast<int>(a[i * 4 + 2]) - static_cast<int>(b[i * 4 + 2]));
        if (std::max({dr, dg, db}) > threshold) ++over;
    }
    return over;
}

}  // namespace

bool render_camera_pose(const CapturePoseRequest& req, CapturePoseResult& out, std::string& error) {
    JAGE_PROFILE_ZONE("annotate.recapture", "annotate");
    out = {};
    if (!valid_category(req.category)) { error = "invalid category: " + req.category; return false; }
    if (!req.explicit_id.empty() && !valid_id(req.explicit_id)) { error = "invalid id: " + req.explicit_id; return false; }

    scene::Project project;
    if (!project.open(req.project_folder, error)) return false;
    const std::string resolved_stream = resolve_capture_stream_world(project, req.stream_world, req.scene);

    Options opts;
    opts.project = platform::normalize(req.project_folder);
    opts.window = false;
    opts.high_dpi = false;
    opts.development = true;
    opts.fixed_hz = 60;
    opts.width = req.width > 0 ? req.width : 1280;
    opts.height = req.height > 0 ? req.height : 720;
    opts.profile = req.profile.empty() ? std::string("desktop") : req.profile;
    opts.tier = req.tier;
    opts.scene = req.scene;
    opts.stream_world = resolved_stream;
    opts.splash = SplashMode::Off;
    opts.recapture_mode = true;
    if (!req.scene.empty()) opts.recapture_scenes.push_back(req.scene);
    opts.recapture_camera = req.camera;
    if (req.floating_origin_ecef.has_value()) {
        opts.recapture_origin_ecef = core::Vec3d{(*req.floating_origin_ecef)[0], (*req.floating_origin_ecef)[1], (*req.floating_origin_ecef)[2]};
    }

    std::unique_ptr<ScopedDiagnosticsTap> tap;
    if (req.with_telemetry) tap = std::make_unique<ScopedDiagnosticsTap>(project.folder());

    const shaders::ProjectRootScope root_scope(req.project_folder);
    Host host(std::move(opts));
    if (!host.start(error)) return false;
    std::uint32_t settle_frames = 0;
    if (!pump_until_settled(host, settle_frames, error)) return false;

    std::vector<std::uint8_t> raw_rgba;
    std::uint32_t w = 0, h = 0;
    Telemetry tel;
    if (!detail::recapture_capture_frame(host, req.with_telemetry, raw_rgba, w, h, tel, error)) return false;
    if (tap) tel.diagnostics = tap->ring.snapshot();

    Annotation a;
    a.id = req.explicit_id;
    a.project_id = project_id_slug(project.name());
    a.source = valid_source(req.source) ? req.source : std::string("cli");
    a.status = "inbox";
    a.category = req.category;
    a.summary = req.summary;
    if (req.with_telemetry) {
        char buf[21];
        platform::format_utc(platform::wall_ns(), buf);
        a.created_utc = buf;
    }
    a.image.width = w;
    a.image.height = h;
    a.image.dpi_scale = 1.0f;
    a.camera = detail::recapture_effective_camera(host);
    a.world = detail::recapture_world_info(host);
    a.environment.engine_version = std::string(core::version_string());
    a.environment.engine_commit = std::string(core::build_commit());
    a.environment.project_commit = read_project_git_commit(req.project_folder);
    a.environment.game_build = core::game_identity().build;
    a.environment.profile = req.profile.empty() ? std::string("desktop") : req.profile;
    a.environment.quality_tier = detail::recapture_quality_tier(host);
    a.environment.backend = detail::recapture_backend_name(host);
    a.environment.frame = host.report().frames;
    a.environment.sim_step = host.report().steps;
    if (req.with_telemetry) a.telemetry = tel;

    a.pins = req.pins;
    for (std::size_t i = 0; i < a.pins.size(); ++i) {
        a.pins[i].number = static_cast<std::uint32_t>(i + 1);
        a.pins[i].pixel = {
            core::saturate_cast<std::int32_t>(a.pins[i].position[0] * static_cast<float>(w)),
            core::saturate_cast<std::int32_t>(a.pins[i].position[1] * static_cast<float>(h)),
        };
        Pick3D hit;
        if (detail::recapture_pick_3d(host, static_cast<float>(a.pins[i].pixel[0]), static_cast<float>(a.pins[i].pixel[1]), hit))
            a.pins[i].pick_3d = std::move(hit);
    }
    a.strokes = req.strokes;
    for (Stroke& s : a.strokes) {
        if (s.kind == "arrow") {
            Pick3D hit;
            if (detail::recapture_pick_3d(host, s.from[0] * static_cast<float>(w), s.from[1] * static_cast<float>(h), hit))
                s.pick_3d = std::move(hit);
        }
    }

    std::vector<std::uint8_t> ann_rgba;
    composite_rgba8(raw_rgba, w, h, 1.0f, a.strokes, a.pins, ann_rgba);
    assets::Image raw_img;
    raw_img.width = w;
    raw_img.height = h;
    raw_img.format = assets::PixelFormat::RGBA8;
    raw_img.pixels = raw_rgba;
    assets::Image ann_img;
    ann_img.width = w;
    ann_img.height = h;
    ann_img.format = assets::PixelFormat::RGBA8;
    ann_img.pixels = ann_rgba;
    const std::vector<std::uint8_t> raw_png = assets::encode_png(raw_img);
    const std::vector<std::uint8_t> ann_png = assets::encode_png(ann_img);

    const std::string root = project_root(req.project_folder);
    if (!platform::confinement_admits_write(platform::join(root, "inbox"), error)) return false;
    if (req.share && !platform::confinement_admits_write(platform::join(root, "latest.json"), error)) return false;
    if (!write_annotation(root, a, raw_png, ann_png, out.package_dir, error)) return false;
    if (req.share) {
        std::string utc;
        if (req.with_telemetry) {
            char buf[21];
            platform::format_utc(platform::wall_ns(), buf);
            utc = buf;
        }
        if (!write_latest(root, a, utc, error)) return false;
        out.shared = true;
    }
    out.annotation = std::move(a);
    return true;
}

bool recapture_annotation(const RecaptureRequest& req, RecaptureResult& out, std::string& error) {
    JAGE_PROFILE_ZONE("annotate.recapture", "annotate");
    out = {};
    if (!valid_id(req.id)) { error = "invalid id: " + req.id; return false; }

    const std::string root = project_root(req.project_folder);
    bool have_item = false;
    Item item;
    std::size_t ev_index = 0;
    bool have_inbox = false;
    InboxEntry inbox;

    std::string item_err;
    if (read_item(root, req.id, item, item_err)) {
        have_item = true;
        if (item.evidence.empty()) { error = "item " + req.id + " has no evidence"; return false; }
        for (std::size_t i = 0; i < item.evidence.size(); ++i) {
            if (item.evidence[i].annotation_id == item.primary_annotation_id) { ev_index = i; break; }
        }
        std::string inbox_err;
        if (find_inbox_package(req.project_folder, item.evidence[ev_index].annotation_id, inbox, inbox_err)) {
            have_inbox = true;
        }
    } else {
        if (!find_inbox_package(req.project_folder, req.id, inbox, error)) return false;
        have_inbox = true;
        if (!inbox.annotation.item_id.empty() && read_item(root, inbox.annotation.item_id, item, item_err)) {
            have_item = true;
            for (std::size_t i = 0; i < item.evidence.size(); ++i) {
                if (item.evidence[i].annotation_id == inbox.annotation.id) { ev_index = i; break; }
            }
        }
    }

    // asked before the render and again before the write, which come seconds apart
    const auto admits_write = [&] {
        return !req.out_path.empty() || ((!have_inbox || platform::confinement_admits_write(inbox.package_dir, error)) && (!have_item || platform::confinement_admits_write(platform::join(root, "items"), error)));
    };
    if (!admits_write()) return false;

    const std::string ann_id = have_inbox ? inbox.annotation.id : item.evidence[ev_index].annotation_id;
    const CameraPose cam = have_inbox ? inbox.annotation.camera : item.evidence[ev_index].camera;
    const WorldInfo world = have_inbox ? inbox.annotation.world : item.evidence[ev_index].world;
    const EnvironmentInfo env = have_inbox ? inbox.annotation.environment : item.evidence[ev_index].environment;
    const ImageInfo img_info = have_inbox ? inbox.annotation.image : item.evidence[ev_index].image;

    Options opts;
    opts.project = platform::normalize(req.project_folder);
    opts.window = false;
    opts.high_dpi = false;
    opts.development = true;
    opts.fixed_hz = 60;
    opts.width = req.width > 0 ? req.width : (img_info.width > 0 ? img_info.width : 1280);
    opts.height = req.height > 0 ? req.height : (img_info.height > 0 ? img_info.height : 720);
    opts.profile = env.profile.empty() ? std::string("desktop") : env.profile;
    opts.tier = env.quality_tier;
    opts.scene = world.scene;
    opts.stream_world = world.streamed_world;
    opts.splash = SplashMode::Off;
    opts.recapture_mode = true;
    opts.recapture_scenes = !world.scenes.empty() ? world.scenes : (!world.scene.empty() ? std::vector<std::string>{world.scene} : std::vector<std::string>{});
    opts.recapture_camera = cam;
    if (world.floating_origin_ecef.has_value()) {
        opts.recapture_origin_ecef = core::Vec3d{(*world.floating_origin_ecef)[0], (*world.floating_origin_ecef)[1], (*world.floating_origin_ecef)[2]};
    }

    const shaders::ProjectRootScope root_scope(req.project_folder);
    Host host(std::move(opts));
    if (!host.start(error)) return false;
    if (!pump_until_settled(host, out.settle_frames, error)) return false;

    std::vector<std::uint8_t> after_rgba;
    std::uint32_t w = 0, h = 0;
    Telemetry tel;
    if (!detail::recapture_capture_frame(host, req.with_telemetry, after_rgba, w, h, tel, error)) return false;

    assets::Image after_img;
    after_img.width = w;
    after_img.height = h;
    after_img.format = assets::PixelFormat::RGBA8;
    after_img.pixels = after_rgba;
    const std::vector<std::uint8_t> after_png = assets::encode_png(after_img);

    std::string primary_out;
    if (!admits_write()) return false;
    if (!req.out_path.empty()) {
        const std::string parent = std::string(platform::parent_path(req.out_path));
        if (!parent.empty()) (void)platform::create_directories(parent);
        if (!platform::write_file(req.out_path, after_png)) { error = "cannot write " + req.out_path; return false; }
        primary_out = req.out_path;
    } else {
        if (have_inbox) {
            const std::string inbox_after = platform::join(inbox.package_dir, "after.png");
            if (!platform::write_file(inbox_after, after_png)) { error = "cannot write " + inbox_after; return false; }
            inbox.annotation.files.after = "after.png";
            if (!rewrite_annotation_json(inbox.package_dir, inbox.annotation, error)) return false;
            primary_out = inbox_after;
        }
        if (have_item && ev_index < item.evidence.size()) {
            const std::string rel = "items/" + item.id + "/" + ann_id + "/after.png";
            const std::string abs = platform::normalize(platform::join(root, rel));
            if (!platform::confinement_admits_write(abs, error)) return false;
            (void)platform::create_directories(std::string(platform::parent_path(abs)));
            if (!platform::write_file(abs, after_png)) { error = "cannot write " + abs; return false; }
            item.evidence[ev_index].after = rel;
            if (!write_item(root, item, error)) return false;
            if (primary_out.empty()) primary_out = abs;
        }
    }

    // Compare against raw.png (from inbox if present, else committed item still).
    std::string raw_path;
    if (have_inbox) {
        const std::string p = platform::join(inbox.package_dir, inbox.annotation.files.raw.empty() ? "raw.png" : inbox.annotation.files.raw);
        if (platform::exists(p)) raw_path = p;
    }
    if (raw_path.empty() && have_item && ev_index < item.evidence.size() && !item.evidence[ev_index].raw.empty()) {
        const std::string p = platform::normalize(platform::join(root, item.evidence[ev_index].raw));
        if (platform::exists(p)) raw_path = p;
    }
    if (!raw_path.empty()) {
        std::vector<std::uint8_t> raw_bytes;
        assets::Image raw_decoded;
        std::string dec_err;
        if (platform::read_file(raw_path, raw_bytes) && assets::decode_image_rgba8(raw_bytes, raw_decoded, dec_err)
            && raw_decoded.width == w && raw_decoded.height == h) {
            const renderer::ImageDifference diff = renderer::image_difference(raw_decoded.pixels, after_rgba, 8);
            out.mean_diff = clean_number(diff.mean);
            out.max_diff = diff.max;
            out.over_8 = count_over_threshold(raw_decoded.pixels, after_rgba, 8);
            out.compared = true;
        }
    }

    out.annotation_id = ann_id;
    out.item_id = have_item ? item.id : std::string{};
    out.out_path = primary_out;
    out.width = w;
    out.height = h;
    return true;
}

}  // namespace jage::player::annotate
