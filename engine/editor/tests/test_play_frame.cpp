// What each frame of a game has in the player it has in the editor's Play too: its films and the sound of the world it shows (manual 26, "The game's frame").
#include <cmath>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>

#include "jage/video/presentation.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

// The offscreen editor on a new project with the Game tab in front.
struct Editor {
    jage::test::TempDir dir;
    std::string root;
    ed::Session s;
    ed::EditorApp app{s, true};
    bool ok = false;
    explicit Editor(const char* tag) : dir(tag, false), root(p::join(dir.path(), "Films")) {
        std::string error;
        s.autosave_enabled = false;
        ok = ed::new_project(root, "Films", "game", error) && p::remove_directory(p::join(root, "source")) && app.init(error) && app.open_project(root, error) &&
             (s.active() != nullptr || s.open_scene("main", error) != nullptr);
        if (ok) { app.set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value("game")}})).ok && frames(2); }
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
    }
    ~Editor() { s.shutdown(); }
    bool frames(int n, std::int64_t between_ns = 0) {
        for (int i = 0; i < n; ++i) {
            if (!app.frame(0.016f)) return false;
            if (between_ns != 0) p::sleep_ns(between_ns);
        }
        return true;
    }
    bool film(const char* file) {
        const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value(file)}}));
        const j::Value* id = made.ok ? made.value.find("created") : nullptr;
        return id != nullptr && s.run("component.add", obj({{"id", *id}, {"type", j::Value("VideoPlayer")}})).ok &&
               s.run("property.set", obj({{"id", *id}, {"type", j::Value("VideoPlayer")}, {"field", j::Value("file")}, {"value", j::Value(file)}})).ok;
    }
    // The first film of the played world that `is` answers true for.
    const jage::video::VideoPlayer* playing(const std::function<bool(const jage::video::VideoPlayer&)>& is) {
        if (s.world() == nullptr) return nullptr;
        jage::ecs::Query films(*s.world(), jage::ecs::QueryDesc{{jage::ecs::type_id<jage::video::VideoPlayer>()}, {}, {}, {}, false});
        for (jage::ecs::ChunkView& chunk : films.chunks())
            for (const jage::video::VideoPlayer& v : chunk.get_read<jage::video::VideoPlayer>()) if (is(v)) return &v;
        return nullptr;
    }
    bool play() {
        if (!s.run("play.start").ok) return false;
        for (const jage::test::HangDeadline wait(120); wait.open() && s.play_frames() < 3;) if (!frames(1)) return false;
        return s.playing();
    }
};
}  // namespace

// Bug: only the player's loop moved the films, so a VideoPlayer in the editor's Play showed nothing, and a game waiting for its intro stood still.
JAGE_TEST(play_frame, a_film_plays_in_the_editors_play_and_the_editors_pause_holds_it) {
    if (!jage::test::require_native_backend("a film in the Game view")) return;
    Editor e("play-frame-film");
    if (!e.ok) return;
#if defined(__linux__)
    constexpr const char* file = JAGE_VIDEO_TESTS "/linux.mp4";
#else
    constexpr const char* file = JAGE_VIDEO_TESTS "/2.mp4";
#endif
    JAGE_CHECK(p::copy_file(file, p::join(e.root, "intro.mp4")) && e.film("intro.mp4") && e.film("not-there.mp4"));
    JAGE_CHECK(e.play());
    if (!e.s.playing()) return;
    const bool tried = e.playing([](const auto& v) { return v.failed; }) != nullptr;
    JAGE_CHECK(tried);  // the film whose file is not there
    if (!tried) return;
    const auto shown = [](const jage::video::VideoPlayer& v) { return v.texture != 0; };
    const auto at = [&] { const auto* v = e.playing(shown); return v != nullptr ? v->seconds : -1.0f; };
    for (const jage::test::HangDeadline wait(120); wait.open() && at() <= 0;) JAGE_CHECK(e.frames(1, 5'000'000));
    const float first = at();
    JAGE_CHECK(first > 0 && e.playing([](const auto& v) { return v.failed; }) != e.playing(shown));
    JAGE_CHECK(e.s.run("play.pause", obj({{"paused", j::Value(true)}})).ok && e.frames(5, 5'000'000));
    const float held = at();
    JAGE_CHECK(e.frames(10, 20'000'000));
    std::printf("    first picture seen at %.3f s, held at %.3f s, %.3f s after 200 ms of pause\n", static_cast<double>(first), static_cast<double>(held), static_cast<double>(at()));
    JAGE_CHECK(held > 0 && std::fabs(at() - held) < 0.05f);
    JAGE_CHECK(e.s.run("play.pause", obj({{"paused", j::Value(false)}})).ok);
    const auto on = [&] { const auto* v = e.playing(shown); return v != nullptr && (v->finished || v->seconds > held + 0.05f); };
    for (const jage::test::HangDeadline wait(120); wait.open() && !on();) JAGE_CHECK(e.frames(1, 5'000'000));
    JAGE_CHECK(on());
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(3) && e.play() && e.playing([](const auto& v) { return v.failed; }) != nullptr);  // and the next play tries again
    JAGE_CHECK(e.s.run("play.stop").ok);
}

// Bug: the sound stayed at the world the play started in, so a game that hosts and joins in one process was silent in the editor.
JAGE_TEST(play_frame, the_sound_follows_the_shown_world_and_leaves_with_the_play) {
    namespace a = jage::audio;
    jage::test::TempDir dir("play-frame-sound", false);
    const std::string root = p::join(dir.path(), "Heard");
    std::string error;
    a::EngineDesc device;
    device.device = "offline";
    const bool own = !a::engine().running();
    JAGE_CHECK(!own || a::engine().start(device, error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(ed::new_project(root, "Heard", "game", error) && p::remove_directory(p::join(root, "source")));
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.run("play.start").ok);
    if (!s.playing() || s.world() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const auto ticks = [&](int n) { for (int i = 0; i < n; ++i) s.tick(1.0f / 60.0f); };
    ticks(2);
    JAGE_CHECK(a::attached(*s.world()));
    {
        jage::ecs::World client;
        const jage::ecs::Entity ears = client.create<jage::scene::Transform, jage::scene::LocalToWorld, a::AudioListener>();
        client.set<jage::scene::LocalToWorld>(ears, jage::scene::LocalToWorld{jage::scene::Mat4::identity()});
        jage::player::present_world(&client);
        ticks(2);
        std::printf("    with another world shown: heard there %d, at the start's world %d\n", a::attached(client), a::attached(*s.world()));
        JAGE_CHECK(a::attached(client) && !a::attached(*s.world()) && a::listener_world() == &client);
        jage::player::present_world(nullptr);
        ticks(2);
        JAGE_CHECK(!a::attached(client) && a::attached(*s.world()));
        jage::player::present_world(&client);
        ticks(2);
        JAGE_CHECK(a::attached(client));
    }
    ticks(2);  // the client's world ended
    JAGE_CHECK(a::attached(*s.world()));
    JAGE_CHECK(s.run("play.stop").ok && a::listener_world() == nullptr);
    s.shutdown();
    if (own) a::engine().stop();
}
