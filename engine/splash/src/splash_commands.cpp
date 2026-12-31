// CLI twin of the splash: `jage splash preview|render|play`, the `cli.splash` MCP tool, the test-scene probes.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/splash/boot.hpp"
#include "jage/splash/presenter.hpp"
#include "jage/splash/splash.hpp"

namespace jage::splash {
namespace {
using core::json::Value;

struct Common {
    std::string project, profile, out;
    std::uint32_t width = 1280, height = 720;
    std::vector<double> times;
    double scene_ready = -1;
    double progress = -1;  // the loading screen's bar; below 0: how far the wait for --scene-ready is
    std::string status;    // the loading screen's status line
    bool compare = false;
    bool in_play = false;  // the loading screen of a scene load in play instead of the start
};

std::vector<double> parse_times(std::string_view s) {
    std::vector<double> out;
    std::size_t start = 0;
    while (start < s.size()) {
        std::size_t comma = s.find(',', start);
        if (comma == std::string_view::npos) comma = s.size();
        out.push_back(std::strtod(std::string(s.substr(start, comma - start)).c_str(), nullptr));
        start = comma + 1;
    }
    return out;
}
bool parse_size(std::string_view s, std::uint32_t& w, std::uint32_t& h) {
    const std::size_t x = s.find('x');
    if (x == std::string_view::npos) return false;
    w = static_cast<std::uint32_t>(std::strtoul(std::string(s.substr(0, x)).c_str(), nullptr, 10));
    h = static_cast<std::uint32_t>(std::strtoul(std::string(s.substr(x + 1)).c_str(), nullptr, 10));
    return w > 0 && h > 0 && w <= 8192 && h <= 8192;
}
Common parse_common(std::span<const std::string_view> args, std::size_t first) {
    Common c;
    for (std::size_t i = first; i < args.size(); ++i) {
        if (args[i] == "--profile" && i + 1 < args.size()) c.profile = std::string(args[++i]);
        else if (args[i] == "--out" && i + 1 < args.size()) c.out = std::string(args[++i]);
        else if (args[i] == "--size" && i + 1 < args.size()) (void)parse_size(args[++i], c.width, c.height);
        else if (args[i] == "--times" && i + 1 < args.size()) c.times = parse_times(args[++i]);
        else if (args[i] == "--scene-ready" && i + 1 < args.size()) c.scene_ready = std::strtod(std::string(args[++i]).c_str(), nullptr);
        else if (args[i] == "--progress" && i + 1 < args.size()) c.progress = std::strtod(std::string(args[++i]).c_str(), nullptr);
        else if (args[i] == "--status" && i + 1 < args.size()) c.status = std::string(args[++i]);
        else if (args[i] == "--compare") c.compare = true;
        else if (args[i] == "--in-play") c.in_play = true;
        else if (c.project.empty() && !args[i].starts_with("--")) c.project = std::string(args[i]);
    }
    return c;
}
std::string time_name(double t) { char buf[48]; std::snprintf(buf, sizeof buf, "splash-%07.3f.png", t); return buf; }

// The project's splash setting (profile merged); "test" is the built-in test configuration.
bool load_project_settings(const Common& c, SplashSettings& s, std::string& folder, std::string& error) {
    if (c.project == "test") { SplashImages unused; test_configuration(s, unused); folder.clear(); return true; }
    scene::Project project;
    if (!project.open(c.project, error)) return false;
    folder = std::string(project.folder());
    const Value* profile_settings = nullptr;
    for (const scene::Profile& p : project.profiles()) if (p.name == c.profile) profile_settings = &p.settings;
    std::vector<std::string> issues;
    const bool ok = settings_from_json(project_splash_json(project.settings(), profile_settings), s, issues);
    for (const std::string& i : issues) std::printf("%s\n", i.c_str());
    if (!ok) { error = "the project's splash settings have errors"; return false; }
    return true;
}
// The images for a target whose smaller side is `min_pixels` (framebuffer pixels): the engine logo resolution follows it.
SplashImages load_project_images(const Common& c, const SplashSettings& s, const std::string& folder, std::uint32_t min_pixels) {
    SplashImages images;
    std::vector<std::string> issues;
    if (c.project == "test") {
        SplashSettings unused;
        test_configuration(unused, images);
        std::string error;
        if (!engine_logo_for(s, min_pixels, images.engine, error, &images.strip)) issues.push_back("splash: engine logo: " + error);
    } else {
        images = load_images(s, folder, min_pixels, issues);
    }
    for (const std::string& i : issues) std::printf("%s\n", i.c_str());
    return images;
}
bool load_project_splash(const Common& c, SplashSettings& s, SplashImages& images, std::string& error) {
    std::string folder;
    if (!load_project_settings(c, s, folder, error)) return false;
    images = load_project_images(c, s, folder, std::min(c.width, c.height));  // preview and render: --size is in pixels
    std::string status_error;
    if (!draw_status(s, folder, c.status, c.width, c.height, images, status_error, !c.in_play)) std::printf("splash: no status line: %s\n", status_error.c_str());
    return true;
}
// The frame at `t` with the loading screen as the options ask: the bar at --progress, else at the share of the wait that is over.
FrameParams preview_frame(const Common& c, const Timeline& tl, const SplashSettings& s, const SplashImages& images, double t, double ready) {
    FrameParams f = c.in_play ? play_loading_frame(tl, s, t, c.width, c.height) : evaluate(tl, s, images.sizes(), t, ready, c.width, c.height);
    if (c.in_play) f.loading.progress = c.progress;
    else f.loading.progress = c.progress >= 0 ? c.progress : ready > tl.total ? std::clamp((t - tl.total) / (ready - tl.total), 0.0, 1.0) : -1.0;
    f.loading.text_width = images.status.width;
    f.loading.text_height = images.status.height;
    return f;
}

bool write_png(const std::string& path, std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgba) {
    assets::Image img;
    img.width = w;
    img.height = h;
    img.pixels = rgba;
    return platform::write_file(path, assets::encode_png(img));
}

int cmd_preview(std::span<const std::string_view> args) {
    const Common c = parse_common(args, 1);
    if (c.project.empty()) { std::printf("usage: jage splash preview <project|test> [--profile <name>] [--size WxH] [--times t,...] [--scene-ready <s>] [--progress <0..1>] [--status <text>] [--in-play] [--out <dir>]\n"); return 2; }
    SplashSettings s;
    SplashImages images;
    std::string error;
    if (!load_project_splash(c, s, images, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const std::vector<bool> present = images.present();
    const Timeline tl = build_timeline(s, &present);
    core::json::Object o;
    o.emplace_back("settings", settings_to_json(s));
    o.emplace_back("timeline", timeline_to_json(tl));
    core::json::Array frames;
    std::vector<double> times = c.times;
    if (times.empty()) for (double t = 0; t <= tl.total + kFinalFadeSeconds + 1e-9; t += 0.5) times.push_back(t);
    const double ready = c.scene_ready >= 0 ? c.scene_ready : 0.0;
    ReferenceCompositor ref(s, images);
    if (!c.out.empty()) (void)platform::create_directories(c.out);
    for (const double t : times) {
        const FrameParams f = preview_frame(c, tl, s, images, t, ready);
        frames.emplace_back(frame_to_json(f));
        if (!c.out.empty()) {
            std::vector<std::uint8_t> px;
            ref.render(f, px);
            if (!write_png(platform::join(c.out, time_name(t)), c.width, c.height, px)) { std::printf("cannot write %s\n", c.out.c_str()); return 1; }
        }
    }
    o.emplace_back("frames", Value(std::move(frames)));
    std::fputs(core::json::write(Value(std::move(o))).c_str(), stdout);
    return 0;
}

int cmd_render(std::span<const std::string_view> args) {
    const Common c = parse_common(args, 1);
    if (c.project.empty() || c.out.empty()) { std::printf("usage: jage splash render <project|test> --out <dir> [--profile <name>] [--size WxH] [--times t,...] [--scene-ready <s>] [--progress <0..1>] [--status <text>] [--in-play] [--compare]\n"); return 2; }
    SplashSettings s;
    SplashImages images;
    std::string error;
    if (!load_project_splash(c, s, images, error)) { std::printf("%s\n", error.c_str()); return 1; }
    rhi::DeviceDesc dd;
    dd.name = "jage-splash";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("no native backend\n"); return 1; }
    Presenter presenter(*dev);
    if (!presenter.init(s, images, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const std::vector<bool> present = images.present();
    const Timeline tl = build_timeline(s, &present);
    std::vector<double> times = c.times;
    if (times.empty()) times = {0.0, 0.4, 1.0, 1.8, 2.4, tl.total, tl.total + 0.25};
    const double ready = c.scene_ready >= 0 ? c.scene_ready : 0.0;
    (void)platform::create_directories(c.out);
    ReferenceCompositor ref(s, images);
    int worst = 0;
    for (const double t : times) {
        const FrameParams f = preview_frame(c, tl, s, images, t, ready);
        std::vector<std::uint8_t> px;
        if (!presenter.render_to_image(f, px, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::string path = platform::join(c.out, time_name(t));
        if (!write_png(path, c.width, c.height, px)) { std::printf("cannot write %s\n", path.c_str()); return 1; }
        if (c.compare) {
            std::vector<std::uint8_t> cpu;
            ref.render(f, cpu);
            int diff = 0;
            for (std::size_t i = 0; i < px.size(); ++i) diff = std::max(diff, std::abs(static_cast<int>(px[i]) - static_cast<int>(cpu[i])));
            worst = std::max(worst, diff);
            std::printf("%s (%s, max difference to the reference %d)\n", path.c_str(), rhi::backend_name(dev->capabilities().backend).data(), diff);
        } else {
            std::printf("%s\n", path.c_str());
        }
    }
    return c.compare && worst > 2 ? 1 : 0;
}

// The game boot on a project: the splash from the first frame, the boot scene loaded behind it.
int cmd_play(std::span<const std::string_view> args) {
    Common c = parse_common(args, 1);
    std::string scene_name;
    bool headless = false;
    double hold = 2.0, load_delay = 0.0;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--scene" && i + 1 < args.size()) scene_name = std::string(args[++i]);
        else if (args[i] == "--headless") headless = true;
        else if (args[i] == "--hold" && i + 1 < args.size()) hold = std::strtod(std::string(args[++i]).c_str(), nullptr);
        else if (args[i] == "--load-delay" && i + 1 < args.size()) load_delay = std::strtod(std::string(args[++i]).c_str(), nullptr);
    }
    if (c.project.empty()) { std::printf("usage: jage splash play <project> [--scene <name>] [--profile <name>] [--size WxH] [--headless --out <dir> --times t,...] [--load-delay <s>] [--hold <s>]\n"); return 2; }
    std::string error;
    // 1. platform and window: the window's fill is the splash background before the first present
    SplashSettings settings;
    std::string splash_folder;
    if (!load_project_settings(c, settings, splash_folder, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const bool windowed = !headless && platform::init();
    platform::WindowId window = 0;
    if (windowed) {
        platform::WindowDesc wd;
        wd.title = "JAGE";
        wd.width = c.width;
        wd.height = c.height;
        wd.visible = false;
        const auto colour = background_rgb(settings);
        for (std::size_t i = 0; i < colour.size(); ++i) wd.background[i] = static_cast<float>(colour[i]);
        window = platform::create_window(wd);
        if (window == 0) { std::printf("cannot create a window\n"); return 1; }
    }
    // 2. device and swapchain
    rhi::DeviceDesc dd;
    dd.name = "jage-game";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("no native backend\n"); return 1; }
    std::uint32_t fw = c.width, fh = c.height;
    rhi::SwapchainHandle sc;
    if (windowed) {
        platform::framebuffer_size(window, fw, fh);
        rhi::SwapchainDesc sd;
        sd.surface = platform::native_surface(window);
        sd.width = fw;
        sd.height = fh;
        sc = dev->create_swapchain(sd);
        if (!sc.valid()) { std::printf("cannot create a swapchain\n"); return 1; }
    }
    // the images by the framebuffer in pixels (a Retina window has twice its size in points)
    SplashImages images = load_project_images(c, settings, splash_folder, std::min(fw, fh));
    const shaders::ProjectRootScope root_scope;
    if (!splash_folder.empty()) shaders::set_project_root(splash_folder);
    // 3. what loads behind the splash
    struct Game {
        scene::Project project;
        scene::Document doc, expanded;
        scene::PrefabCache prefabs;
        ecs::World world;
        std::unique_ptr<renderer::Renderer> renderer;
        renderer::RenderSettings settings;
    };
    auto game = std::make_shared<Game>();
    rhi::Device& device = *dev;
    const std::string project_dir = c.project, profile = c.profile;
    BootDesc bd;
    bd.settings = settings;
    bd.images = std::move(images);
    // headless runs on a simulated 60 Hz clock; the load then counts as finished at the first frame at or after --load-delay
    auto fake_time = std::make_shared<std::atomic<double>>(0.0);
    if (headless) bd.clock = [fake_time] { return static_cast<std::int64_t>(jage::core::saturate_cast<long long>(std::round(fake_time->load() * 1e9))); };
    bd.load = [game, project_dir, scene_name, load_delay, headless, fake_time](std::string& e, const std::atomic<bool>& cancel) {
        if (headless) { while (fake_time->load() < load_delay) { if (cancel.load()) return false; platform::sleep_ns(1000000); } }
        else { const std::int64_t until = platform::monotonic_ns() + static_cast<std::int64_t>(load_delay * 1e9); while (platform::monotonic_ns() < until) { if (cancel.load()) return false; platform::sleep_ns(1000000); } }
        if (!game->project.open(project_dir, e)) return false;
        std::string name = scene_name;
        if (name.empty()) for (const scene::DocumentEntry& d : game->project.documents()) if (d.boot && d.kind == "scene") { name = d.name; break; }
        if (name.empty()) { e = "the project has no boot scene"; return false; }
        std::vector<scene::Issue> issues;
        if (!game->project.load_document(name, game->doc, issues, e)) { e = "cannot load scene " + name + ": " + e; return false; }
        const scene::PrefabLoader loader = scene::project_prefab_loader(game->project, game->prefabs);
        (void)scene::expand_prefabs(game->doc, loader, game->expanded, issues, game->prefabs);
        (void)scene::instantiate(game->expanded, game->world);
        return true;
    };
    bd.prepare = [game, &device, profile](std::string& e) {
        if (!jobs::started()) jobs::start();
        game->renderer = std::make_unique<renderer::Renderer>(device);
        if (!game->renderer->init(e)) return false;
        const Value* profile_settings = nullptr;
        for (const scene::Profile& p : game->project.profiles()) if (p.name == profile) profile_settings = &p.settings;
        std::vector<std::string> issues;
        (void)renderer::apply_renderer_json(*game->renderer, renderer::project_renderer_json(game->project.settings(), profile_settings, profile), game->project.folder(), game->settings, issues);
        for (const std::string& i : issues) core::emit(core::Severity::Warning, "splash", i);
        return renderer::bind_project_assets(*game->renderer, game->project, game->expanded, e);
    };
    bd.render_scene = [game](rendergraph::Graph& g, rendergraph::TextureId target, std::uint32_t w, std::uint32_t h) {
        game->settings.width = w;
        game->settings.height = h;
        game->renderer->render(game->world, g, target, game->settings);
    };
    bd.scene_format = rhi::Format::RGBA16Float;
    bd.scene_linear = true;
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Boot boot(*dev, std::move(bd));
    // 4. the first frame, then the window appears with it
    const bool started = windowed ? boot.start_swapchain(sc, fw, fh, rhi::Format::BGRA8Unorm, error) : boot.start_offscreen(fw, fh, error);
    if (!started) { std::printf("%s\n", error.c_str()); return 1; }
    if (windowed) platform::show_window(window, true);
    std::vector<double> captures = c.times;
    std::sort(captures.begin(), captures.end());
    std::size_t next_capture = 0;
    if (!c.out.empty()) (void)platform::create_directories(c.out);
    double done_at = -1;
    std::vector<platform::Event> events;
    for (;;) {
        if (windowed) {
            platform::poll_events(events);
            bool quit = false;
            for (const platform::Event& e : events) {
                if (e.type == platform::EventType::WindowClose || e.type == platform::EventType::Quit) quit = true;
                if (e.type == platform::EventType::WindowResize) boot.resize(e.width, e.height);
            }
            if (quit) break;
        } else {
            fake_time->store(fake_time->load() + 1.0 / 60.0);
            if (fake_time->load() >= load_delay) { while (!boot.loaded()) platform::sleep_ns(1000000); }
        }
        if (!boot.frame(error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!windowed && next_capture < captures.size() && boot.last_frame().time + 1e-9 >= captures[next_capture]) {
            const std::string path = platform::join(c.out, time_name(captures[next_capture]));
            if (!c.out.empty()) (void)write_png(path, fw, fh, boot.pixels());
            ++next_capture;
        }
        if (boot.finished() && done_at < 0) done_at = boot.last_frame().time;
        if (done_at >= 0 && boot.last_frame().time >= done_at + hold) break;
    }
    std::fputs(core::json::write(boot.report().to_json()).c_str(), stdout);
    if (windowed) { dev->wait_idle(); dev->destroy_swapchain(sc); platform::destroy_window(window); }
    return 0;
}

// The shader target of the stages this platform's player layout ships; false where the layout ships none.
bool precompile_target(shaders::Target& out) {
    namespace d = core::platform_descriptor;
    if constexpr (d::kGraphics == "metal" || d::kGraphics == "d3d12" || d::kName == "linux") return shaders::parse_target(d::kShaderTarget, out);
    else return false;
}

// The splash's shader stages for this platform's shader target into a player layout's shader library.
int cmd_precompile(std::span<const std::string_view> args) {
    const Common c = parse_common(args, 1);
    if (c.out.empty()) { std::printf("usage: jage splash precompile --out <dir>\n"); return 2; }
    shaders::Target target = shaders::Target::Spirv;
    if (!precompile_target(target)) { std::printf("no native backend on this platform: nothing to precompile\n"); return 0; }
    std::string error;
    if (!precompile_stages(target, c.out, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("splash stages for %s in %s\n", std::string(core::platform_descriptor::kGraphics).c_str(), c.out.c_str());
    return 0;
}

int cmd_splash(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("splash")).c_str(), stdout); return 2; }
    if (args[0] == "preview") return cmd_preview(args);
    if (args[0] == "render") return cmd_render(args);
    if (args[0] == "play") return cmd_play(args);
    if (args[0] == "precompile") return cmd_precompile(args);
    std::printf("unknown splash subcommand\n");
    return 2;
}

// Test-scene probe: formulas, GPU frames against the reference compositor (twice), a headless boot run.
bool probe_splash() {
    SplashSettings s;
    SplashImages images;
    test_configuration(s, images);
    const std::vector<bool> present = images.present();
    const Timeline tl = build_timeline(s, &present);
    if (std::fabs(tl.total - 6.0) > 1e-9 || !tl.engine_below || tl.entries.size() != 3) return false;
    const FrameParams f = evaluate(tl, s, images.sizes(), 0.25, -1, 1280, 720);
    const double progress = 2 * (0.25 / 2) * (0.25 / 2);
    const double height = (6 * 720.0 / 16) * (1 - (1 - progress) / 16);
    if (std::fabs(f.logo.alpha - 0.5) > 1e-9 || std::fabs(f.logo.rect.height() - height) > 1e-6) return false;
    rhi::DeviceDesc dd;
    dd.validation = true;
    dd.name = "splash-probe";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return false;
    if (dev->capabilities().backend == rhi::Backend::Null) return true;
    std::string error;
    Presenter presenter(*dev);
    if (!presenter.init(s, images, error)) { core::emit(core::Severity::Error, "splash", error); return false; }
    ReferenceCompositor ref(s, images);
    for (const double t : {0.4, 1.0, 2.5, 6.25}) {
        const FrameParams fp = evaluate(tl, s, images.sizes(), t, 0.0, 320, 180);
        std::vector<std::uint8_t> a, b, cpu;
        if (!presenter.render_to_image(fp, a, error) || !presenter.render_to_image(fp, b, error)) return false;
        ref.render(fp, cpu);
        if (a != b || a.size() != cpu.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) if (std::abs(static_cast<int>(a[i]) - static_cast<int>(cpu[i])) > 2) return false;
    }
    // the loading screen: the wait past the logos with the bar at 0.4
    FrameParams waiting = evaluate(tl, s, images.sizes(), 6.75, 9.0, 320, 180);
    waiting.loading.progress = 0.4;
    std::vector<std::uint8_t> shown, expected;
    if (waiting.loading.alpha <= 0 || !presenter.render_to_image(waiting, shown, error) || presenter.stats().loading_passes == 0) return false;
    ref.render(waiting, expected);
    for (std::size_t i = 0; i < shown.size(); ++i) if (std::abs(static_cast<int>(shown[i]) - static_cast<int>(expected[i])) > 2) return false;
    BootDesc bd;
    bd.settings = s;
    bd.images = images;
    double now = 0;
    bd.clock = [&now] { return static_cast<std::int64_t>(jage::core::saturate_cast<long long>(std::round(now * 1e9))); };
    std::atomic<bool> loaded{false};
    bd.load = [&loaded](std::string&, const std::atomic<bool>&) { loaded.store(true); return true; };
    Boot boot(*dev, std::move(bd));
    if (!boot.start_offscreen(160, 90, error)) return false;
    // the first frame went out before the loader started
    if (boot.report().first_present_ns < 0 || boot.report().load_started_ns < boot.report().first_present_ns || boot.report().frames != 1) return false;
    const std::vector<std::uint8_t> first = boot.pixels();
    if (first.empty() || (first[0] == 0 && first[1] == 0 && first[2] == 0)) return false;  // the splash background, never black
    while (!boot.finished() && now < 20) {
        now += 1.0 / 30.0;
        while (!boot.loaded()) platform::sleep_ns(1000000);
        if (!boot.frame(error)) return false;
    }
    return boot.finished() && loaded.load() && std::fabs(boot.last_frame().fade_start - 6.0) < 1e-6 && std::fabs(boot.last_frame().scene_weight - 1.0) < 1e-12;
}

}  // namespace
}  // namespace jage::splash

JAGE_COMMAND("splash", "splash", "preview, render and play the project's splash screen", "preview <project|test> [--profile <name>] [--size WxH] [--times t,...] [--scene-ready s] [--progress p] [--status <text>] [--in-play] [--out <dir>] | render <project|test> --out <dir> [--profile "
             "<name>] [--times t,...] [--size WxH] [--scene-ready s] [--progress p] [--status <text>] [--in-play] [--compare] | play <project> [--scene <name>] [--profile <name>] [--size WxH] [--headless --out <dir> --times t,...] [--load-delay "
             "s] [--hold s] | precompile --out <dir>", &jage::splash::cmd_splash, None,
             {.values = "profile size times scene-ready progress status scene load-delay hold", .paths = "out", .flags = "in-play compare headless"});
JAGE_TEST_SCENE_PROBE("splash", "splash", &jage::splash::probe_splash);
