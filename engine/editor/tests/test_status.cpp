// status (manual 14, "Status bar"): long work with its progress and its Cancel, and the last error until somebody read it.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "editor_bench.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/test/rhi.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
using jage::core::Severity;

namespace {
template <typename Until>
bool frames_until(Bench& b, Until until) {
    const jage::test::HangDeadline deadline(60);
    while (!until()) {
        if (!deadline.open() || !b.app->frame(0.016f)) return false;
        p::wait_events(0.005);
    }
    return true;
}
}  // namespace

JAGE_TEST(status, work_of_any_thread_shows_step_and_percent_and_cancel_reaches_it) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    JAGE_CHECK(b.find("status-work") == nullptr);
    {
        jage::core::Work work("Pack harbour", true);
        work.step("bake", 25, 100);
        b.frames();
        JAGE_CHECK(b.text("status-work-text") == "Pack harbour: bake" && b.text("status-work-amount") == "25 %");
        const float quarter = b.find("status-work-fill")->box().world.width;
        work.advance(50);
        b.frames();
        JAGE_CHECK(b.text("status-work-amount") == "50 %" && b.find("status-work-fill")->box().world.width > quarter * 1.9f);
        jage::core::Work second("Read index");
        b.frames();
        JAGE_CHECK(b.text("status-work-text") == "Read index" && b.text("status-work-amount") == "0 s" && b.find("status-work-bar") == nullptr && b.find("status-work-cancel") == nullptr && b.text("status-work-more") == "+1");
        b.click("status-work-more");
        JAGE_CHECK(b.text("status-work-1-text") == "Pack harbour: bake");
        b.click("status-work-1-cancel");
        JAGE_CHECK(work.cancelled() && b.text("status-work-1-cancel") == "Stopping");
        JAGE_CHECK(b.s.run("work.list").value.as_array().size() == 2);
    }
    b.frames();
    JAGE_CHECK(b.find("status-work") == nullptr && b.find("status-work-list") == nullptr);
}

JAGE_TEST(status, an_operation_shows_and_its_cancel_ends_the_child) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    const ed::CommandResult started = ed::start_operation(b.s, p::OperationDesc{"Build harbour", p::ProgramClass::Engine, p::executable_path(), {"operation-hold"}, "build"}, false);
    if (!started.ok) std::printf("    %s\n", started.error.c_str());
    JAGE_CHECK(started.ok && frames_until(b, [&] { return b.text("status-work-text") == "Build harbour: unpack"; }));
    b.click("status-work-cancel");
    JAGE_CHECK(frames_until(b, [&] { return b.find("status-work") == nullptr; }));
    const std::vector<p::OperationState> ended = b.s.operations().list();
    JAGE_CHECK(ended.size() == 1 && ended[0].stage == p::OperationState::Stage::Cancelled);
}

JAGE_TEST(status, imports_show_while_they_run) {
    const jage::jobs::ScopedStart pool;
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    JAGE_CHECK(p::create_directories(p::join(b.dir.path(), "assets/textures")));
    for (int i = 0; i < 24; ++i) {
        jage::assets::Image img;
        img.width = img.height = 256;
        img.pixels.resize(std::size_t{256} * 256 * 4);
        for (std::size_t k = 0; k < img.pixels.size(); ++k) img.pixels[k] = static_cast<std::uint8_t>((k * 31 + static_cast<std::size_t>(i) * 97) ^ (k >> 7));
        JAGE_CHECK(p::write_file(p::join(b.dir.path(), "assets/textures/wall" + std::to_string(i) + ".png"), jage::assets::encode_png(img)));
    }
    // the watcher finds the new files and imports them on the jobs
    std::string seen;
    JAGE_CHECK(frames_until(b, [&] { seen = b.text("status-work-text"); return seen.starts_with("Import assets: "); }));
    std::printf("    %s %s\n", seen.c_str(), b.text("status-work-amount").c_str());
    JAGE_CHECK(seen.starts_with("Import assets: wall") && b.text("status-work-amount").ends_with(" %"));
    JAGE_CHECK(frames_until(b, [&] { return b.find("status-work") == nullptr; }) && b.s.assets()->idle());
}

JAGE_TEST(status, a_picture_becoming_a_sprite_never_reports_the_old_texture_as_an_error) {
    if (!jage::test::require_native_backend("the Sprite field in the editor")) return;
    const jage::jobs::ScopedStart pool;
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    auto& s = b.s;
    s.install_console_sink();
    std::string error;
    JAGE_CHECK(s.active() || s.open_scene("main", error));
    namespace j = jage::core::json;
    namespace a = jage::assets;
    a::Image img;
    img.width = img.height = 32;
    img.pixels.assign(32u * 32u * 4u, 255);
    const auto png = a::encode_png(img);
    for (const char* path : {"assets/Hero.png", "assets/Plain.png"}) JAGE_CHECK(p::write_file(p::join(b.dir.path(), path), png));
    JAGE_CHECK(s.run("asset.scan").ok);
    const auto hero = s.assets()->find_path("Hero.png"), plain = s.assets()->find_path("Plain.png");
    JAGE_CHECK(hero && plain);
    if (!hero || !plain) return;
    const auto make = [&](const char* name, const std::string& sprite) {
        const auto result = s.run("entity.create", j::Value(j::Object{{"name", j::Value(name)}}));
        const auto* created = result.value.find("created");
        JAGE_CHECK(result.ok && created);
        if (!created) return j::Value{};
        const j::Value id(*created);
        JAGE_CHECK(s.run("component.add", j::Value(j::Object{{"id", id}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(s.run("component.add", j::Value(j::Object{{"id", id}, {"type", j::Value("SpriteRenderer")}, {"value", j::Value(j::Object{{"sprite", j::Value(sprite)}})}})).ok);
        return id;
    };
    const auto id = make("Hero", "");
    auto& view = ed::scene_view(s);
    view.set_size(320, 180);
    JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(view.renderer() != nullptr);
    if (!view.renderer()) return;
    s.clear_console();
    s.frame_loop = s.watch_in_background = s.open_world_in_background = true;
    const auto before = view.renderer()->await_counts().awaited;
    {
        const ed::Session::Beside beside(s);
        JAGE_CHECK(s.run("property.assign", j::Value(j::Object{{"id", id}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"assets", j::Value(j::Array{j::Value("Hero.png")})}})).ok);
    }
    // Draw from the previous index before the frame takes the search for other users and orders the import.
    for (const jage::test::HangDeadline limit(30); limit.open(); ) {
        JAGE_CHECK(view.render_now(error, false));
        const auto counts = view.renderer()->await_counts();
        if (counts.awaited > before && counts.pending == 0) break;
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(view.renderer()->await_counts().awaited > before && view.renderer()->await_counts().pending == 0);
    JAGE_CHECK(frames_until(b, [&] { return view.render_now(error, false) && view.renderer() && view.renderer()->sprite_binding(hero->id.value); }));
    b.frames();
    const auto complaint = [&] {
        for (const auto& e : s.console()) if (e.severity == Severity::Error && e.message.find("sprite slot") != std::string::npos) return e.message;
        return std::string();
    };
    std::printf("    after assigning Hero.png: %s\n", b.text("status-text").c_str());
    JAGE_CHECK(complaint().empty() && !s.unread_error() && b.find("status-text") && !b.find("status-text")->has_class("jage-console--error"));
    if (const char* dir = std::getenv("JAGE_EDITOR_EVIDENCE")) {
        img.width = b.app->main_window().width;
        img.height = b.app->main_window().height;
        JAGE_CHECK(b.app->screenshot(img.pixels, error) && p::write_file(p::join(dir, "sprite.png"), a::encode_png(img)));
    }
    // An invalid value from a scene bypasses the field's conversion.
    s.clear_console();
    (void)make("Wrong", plain->id.str());
    JAGE_CHECK(frames_until(b, [&] { return view.render_now(error, false) && !complaint().empty(); }));
    std::printf("    genuine error: %s\n", complaint().c_str());
    JAGE_CHECK(complaint().find("Plain.png") != std::string::npos && complaint().find(plain->id.str()) == std::string::npos);
}

JAGE_TEST(status, a_project_takes_its_message_and_unread_error_out_of_the_bar_when_it_closes) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    b.s.log(Severity::Error, "assets", "old project error");
    b.s.log(Severity::Info, "editor", "old project message");
    b.frames();
    JAGE_CHECK(b.text("status-text") == "old project error");
    b.s.close_project();
    JAGE_CHECK(!b.s.unread_error() && !b.s.last_said());
    const jage::test::TempDir other("another-project", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(other.path(), "Other", error) && b.app->open_project(other.path(), error));
    b.frames();
    JAGE_CHECK(b.text("status-text").find("old project") == std::string::npos);
}

// The last error stands until it was read, a message leaves by itself, and between the two an idle editor paints nothing
JAGE_TEST(status, an_error_stays_until_it_is_read_and_a_message_leaves) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    // Bug: a subsystem's own line, with paths, stood in the bar at the start
    b.s.log(Severity::Info, "ui", "a line for the log", true);
    b.frames();
    JAGE_CHECK(b.text("status-text") == "ready");
    b.s.log(Severity::Info, "editor", "opened project");
    b.frames();
    JAGE_CHECK(b.text("status-text") == "opened project");
    const std::uint64_t painted = b.app->repaints();
    b.frames(60);
    JAGE_CHECK(b.app->repaints() == painted && b.app->idle_wait() <= 6);
    b.frames(400);
    JAGE_CHECK(b.text("status-text") == "ready" && b.app->repaints() == painted + 1);
    b.s.log(Severity::Error, "assets", "import failed: pier.glb");
    const std::uint64_t sequence = b.s.console().back().sequence;
    b.s.log(Severity::Info, "editor", "autosaved");
    b.frames(500);
    JAGE_CHECK(b.text("status-text") == "import failed: pier.glb" && b.find("status-text")->has_class("jage-console--error"));
    b.click("status-text");
    b.frames(4);
    JAGE_CHECK(b.text("console-detail-text") == "import failed: pier.glb" && b.s.console_view.selected == sequence && b.s.unread_error() == nullptr && b.text("status-text") != "import failed: pier.glb");
    b.s.log(Severity::Error, "script", "another");
    b.frames();
    JAGE_CHECK(b.text("status-text") == "another" && b.s.run("console.clear").ok);
    b.frames();
    JAGE_CHECK(b.text("status-text") == "ready");
}

// Bug: after a healthy Play the bar said in yellow "loading held the editor's frame for 6.07 ms", which a person who makes a game can do nothing with
JAGE_TEST(status, a_loading_wait_of_a_frame_stays_in_the_console_and_out_of_the_bar) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    b.s.install_console_sink();
    b.s.log(Severity::Info, "editor", "opened project");
    const std::uint64_t before = jage::core::frame_load_waits().count;
    {
        const jage::core::FrameThread frame("the editor's frame");
        const jage::core::LoadWait wait("a picture of the status test");
    }
    b.frames();
    JAGE_CHECK(jage::core::frame_load_waits().count == before + 1);
    const auto kept = std::any_of(b.s.console().begin(), b.s.console().end(), [](const ed::ConsoleEntry& e) {
        return e.severity == Severity::Warning && e.message.starts_with(jage::core::kLoadWaitPrefix) && e.message.find("a picture of the status test") != std::string::npos;
    });
    std::printf("    the bar: %s\n", b.text("status-text").c_str());
    JAGE_CHECK(kept && b.text("status-text") == "opened project");
    // every other warning of a subsystem still shows
    jage::core::emit(Severity::Warning, "rhi", "the driver is older than the engine knows");
    b.frames();
    JAGE_CHECK(b.text("status-text") == "the driver is older than the engine knows" && b.find("status-text")->has_class("jage-console--warning"));
}

// Clicking an unread status-bar error re-enables a hidden Error filter in the Console; FileTransaction work is not duplicated.
JAGE_TEST(status, clicking_error_enables_filter_and_captures_stills) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    const auto save_still = [&](const char* name) {
        const char* dir = std::getenv("JAGE_EDITOR_STATUS_STILLS");
        if (dir == nullptr || *dir == 0) return;
        (void)p::create_directories(dir);
        b.app->set_dpi(2.0f);
        b.app->set_size(1280, 720);
        b.frames(2);
        std::vector<std::uint8_t> pixels;
        std::string err;
        if (b.app->screenshot(pixels, err)) {
            jage::assets::Image img;
            img.width = b.app->main_window().width;
            img.height = b.app->main_window().height;
            img.pixels = std::move(pixels);
            const std::string out = p::join(dir, std::string(name) + ".png");
            if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
        }
        b.app->set_dpi(1.0f);
        b.app->set_size(1440, 900);
        b.frames(2);
    };

    // Capture progress bar + Cancel, then multi-work popover (+2)
    {
        jage::core::Work w1("Bake far-field proxies of harbour", true);
        w1.step("cells", 52, 100);
        b.frames(2);
        save_still("status_bar_progress_cancel");
        jage::core::Work w2("Import assets", false);
        w2.step("cliff_albedo.png", 7, 24);
        jage::core::Work w3("Checking world harbour", false);
        w3.step("Reading chunk index");
        b.frames(2);
        JAGE_CHECK(b.text("status-work-more") == "+2");
        b.click("status-work-more");
        JAGE_CHECK(b.find("status-work-list") != nullptr && b.find("status-work-1") != nullptr && b.find("status-work-2") != nullptr);
        save_still("status_bar_multi_work_popover");
    }
    b.frames(2);

    // Hide Error filter in Console, log an error followed by info, verify red error stays and click re-enables Error filter
    JAGE_CHECK(b.s.run("console.view", jage::core::json::Value(jage::core::json::Object{{"error", jage::core::json::Value(false)}})).ok);
    b.s.log(Severity::Error, "assets", "mesh decode failed: shipyard_crane.glb");
    const std::uint64_t err_seq = b.s.console().back().sequence;
    b.s.log(Severity::Info, "editor", "saved project");
    b.frames(4);
    JAGE_CHECK(b.text("status-text") == "mesh decode failed: shipyard_crane.glb");
    JAGE_CHECK(b.find("status-text")->has_class("jage-console--error"));
    save_still("status_bar_error_unread");
    b.click("status-text");
    b.frames(4);
    JAGE_CHECK(b.s.console_view.error && b.s.console_view.selected == err_seq && b.s.unread_error() == nullptr);
    JAGE_CHECK(b.text("console-detail-text") == "mesh decode failed: shipyard_crane.glb");
    save_still("status_bar_console_opened");

    // A file transaction registers both core::Work and background "files" with the same title; running_work() lists it once.
    std::atomic<bool> gate{false};
    std::string bg_err;
    {
        jage::core::Work file_work("Move assets", true);
        JAGE_CHECK(b.s.start_background("files", "Move assets", [&] { while (!gate.load(std::memory_order_acquire)) p::sleep_ns(1000000); }, [](ed::Session&) {}, bg_err));
        JAGE_CHECK(b.s.running_work().size() == 1 && b.s.running_work()[0].id.starts_with("work:"));
        gate.store(true, std::memory_order_release);
        b.s.finish_background();
    }
}

// Bug: an attached agent's calls, with address and time, stood in the bar in place of the message for the person
JAGE_TEST(status, an_attached_clients_calls_never_stand_in_the_bar) {
    Bench b;
    JAGE_CHECK(b.ok);
    if (!b.ok) return;
    b.s.install_console_sink();
    const auto call = [](int client, const char* what) { jage::core::emit(Severity::Info, "debug", "127.0.0.1:54524 client " + std::to_string(client) + " " + what); };
    b.s.log(Severity::Info, "editor", "saved harbour");
    b.frames();
    JAGE_CHECK(b.text("status-text") == "saved harbour" && b.find("status-agent") == nullptr);
    const std::size_t entries = b.s.console().size();
    const std::uint64_t painted = b.app->repaints();
    int other = 0, moved = 0;
    std::string before = b.text("status-agent");
    for (int i = 0; i < 1000; ++i) {
        call(1 + i % 7, "tool call \"world.status\"");
        if (i % 10 != 0) continue;
        b.frames(1);
        if (b.text("status-text") != "saved harbour") ++other;
        if (const std::string now = b.text("status-agent"); now != before) { ++moved; before = now; }
    }
    std::printf("    1000 calls: %d texts beside the message, %d changes, %zu new rows, %zu repaints\n", other, moved, b.s.console().size() - entries, static_cast<std::size_t>(b.app->repaints() - painted));
    JAGE_CHECK(other == 0 && moved == 1 && b.text("status-agent") == "Agent is working");
    JAGE_CHECK(b.s.console().size() == entries + 1 && b.s.console().back().count == 1000 && b.s.console().back().message == "tool call \"world.status\"");
    JAGE_CHECK(b.app->repaints() - painted <= 4);  // the row, the bar's word, its count once a second
    // another tool between them is a row of its own, and the first one goes on counting
    call(1, "tool call \"view.hide\"");
    call(1, "tool call \"world.status\"");
    JAGE_CHECK(b.s.console().size() == entries + 2 && b.s.console()[entries].count == 1001);
    // without collapse the counter is one row still
    ed::ConsoleView view = b.s.console_view;
    view.collapse = false;
    JAGE_CHECK(ed::console_rows(b.s.console(), view).rows.size() == entries + 2);
    b.frames(400);
    JAGE_CHECK(b.text("status-text") == "ready" && b.find("status-agent") == nullptr && b.app->idle_wait() > 0);
    // a refusal keeps its address in the Console, a warning of the channel still shows
    call(9, "refused: wrong token");
    JAGE_CHECK(b.s.console().back().message == "127.0.0.1:54524 client 9 refused: wrong token");
    jage::core::emit(Severity::Warning, "debug", "the channel lost its port");
    b.frames();
    JAGE_CHECK(b.text("status-text") == "the channel lost its port");
}
