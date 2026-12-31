// Mirrors tests/testgame/csharp step for step (manual chapter 22, "Test games").
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scripting/gameplay.hpp"

namespace tg {

using jage::gameplay::process_env;
using jage::gameplay::Chunk;
using jage::gameplay::Context;
using jage::gameplay::Entity;
using jage::gameplay::SystemBuilder;
using jage::gameplay::World;
using jage::schema::Vec3;

enum class Team : std::uint8_t { Red = 0, Blue = 1 };
struct Position { Vec3 value; };
struct Velocity { Vec3 value; };
struct Health {
    float hp = 0;
    float decay = 0;
#if TG_V2
    float armor = 1;
#endif
};
struct Tag {
    Team team = Team::Red;
    std::uint8_t flags = 0;
    std::uint16_t wave = 0;
};
struct Trail { jage::gameplay::Buffer<Vec3> points; };
struct Spawner {
    std::uint32_t seed = 0;
    std::uint32_t spawned = 0;
    std::uint32_t waves = 0;
    std::uint32_t reserved = 0;
    jage::schema::EntityRef red;
    jage::schema::EntityRef blue;
};
struct Fleet { Team team = Team::Red; };

constexpr float kBox = 50.0f;
constexpr std::uint32_t kPerWave = 8;
constexpr std::uint32_t kTrail = 8;

std::uint32_t next(std::uint32_t& s) {
    s = s * 1664525u + 1013904223u;
    return s >> 8;
}

struct Spawn {
    static void declare(SystemBuilder& b) { b.name("tg-spawn").order(0); }
    void run(Context& ctx) {
        if (ctx.tick.step % 10 != 1) return;
        World w = ctx.world;
        const Entity spawner = w.singleton<Spawner>();
        for (std::uint32_t i = 0; i < kPerWave; ++i) {
            const Entity e = w.create<Position, Velocity, Health, Tag, Trail>();
            Spawner& s = *w.get<Spawner>(spawner);
            const std::uint32_t a = next(s.seed), b = next(s.seed), c = next(s.seed), d = next(s.seed);
            w.get<Position>(e)->value = Vec3{static_cast<float>(a % 2000) * 0.05f - kBox, static_cast<float>(b % 2000) * 0.05f - kBox, static_cast<float>(c % 2000) * 0.05f - kBox};
            w.get<Velocity>(e)->value = Vec3{static_cast<float>(b % 400) * 0.05f - 10.0f, static_cast<float>(c % 400) * 0.05f - 10.0f, static_cast<float>(d % 400) * 0.05f - 10.0f};
            Health& h = *w.get<Health>(e);
            h.hp = 5.0f + static_cast<float>(d % 100) * 0.1f;
            h.decay = 1.0f + static_cast<float>(a % 7) * 0.5f;
            Tag& t = *w.get<Tag>(e);
            t.team = (a & 1u) != 0 ? Team::Blue : Team::Red;
            t.wave = static_cast<std::uint16_t>(s.waves);
            ++s.spawned;
            const Entity fleet{t.team == Team::Red ? s.red.id : s.blue.id};
            (void)w.set_parent(e, fleet);
        }
        ++w.get<Spawner>(spawner)->waves;
    }
};

struct Move {
    static void declare(SystemBuilder& b) { b.name("tg-move").order(1).write<Position>().read<Velocity>().doc("integrates the velocity into the position"); }
    void each(Context& ctx, Chunk& c) {
        const float dt = ctx.dt();
        const auto p = c.get<Position>();
        const auto v = c.read<Velocity>();
        for (std::size_t i = 0; i < c.count(); ++i) {
            if (!c.enabled(static_cast<std::uint32_t>(i))) continue;
            p[i].value.x += v[i].value.x * dt;
            p[i].value.y += v[i].value.y * dt;
            p[i].value.z += v[i].value.z * dt;
        }
    }
};

void bounce(float& p, float& v) {
    if (p > kBox) { p = kBox; v = -v; }
    else if (p < -kBox) { p = -kBox; v = -v; }
}

struct Bounce {
    static void declare(SystemBuilder& b) { b.name("tg-bounce").order(2).write<Position>().write<Velocity>(); }
    void each(Context&, Chunk& c) {
        const auto p = c.get<Position>();
        const auto v = c.get<Velocity>();
        for (std::size_t i = 0; i < c.count(); ++i) {
            if (!c.enabled(static_cast<std::uint32_t>(i))) continue;
            bounce(p[i].value.x, v[i].value.x);
            bounce(p[i].value.y, v[i].value.y);
            bounce(p[i].value.z, v[i].value.z);
        }
    }
};

struct Decay {
    static void declare(SystemBuilder& b) { b.name("tg-decay").order(3).write<Health>(); }
    void each(Context& ctx, Chunk& c) {
        const float dt = ctx.dt();
        const auto h = c.get<Health>();
        const auto e = c.entities();
        auto cmd = ctx.commands();
        for (std::size_t i = 0; i < c.count(); ++i) {
            if (!c.enabled(static_cast<std::uint32_t>(i))) continue;
            h[i].hp -= h[i].decay * dt;
            if (h[i].hp <= 0.0f) cmd.destroy(e[i]);
        }
    }
};

struct TrailSystem {
    static void declare(SystemBuilder& b) { b.name("tg-trail").order(4).hz(10); }
    std::optional<jage::gameplay::Query> query;
    void run(Context& ctx) {
        if (!query) query.emplace(ctx.world.query<Trail, Position>());
        query->each_chunk([](Chunk& c) {
            const auto t = c.get<Trail>();
            const auto p = c.read<Position>();
            for (std::size_t i = 0; i < c.count(); ++i) {
                if (!c.enabled(static_cast<std::uint32_t>(i))) continue;
                t[i].points.push_back(p[i].value);
                if (t[i].points.size() > kTrail) t[i].points.erase_front(t[i].points.size() - kTrail);
            }
        });
    }
};

// The command line's arguments (app_arguments: each ended by a NUL).
std::vector<std::string> arguments() {
    std::vector<std::string> out;
    const JageApi& a = jage::gameplay::api();
    const std::uint32_t length = a.app_arguments(nullptr, 0);
    if (length == 0 || length == 0xFFFFFFFFu) return out;
    std::string text(length, '\0');
    text.resize(a.app_arguments(text.data(), static_cast<std::uint32_t>(text.size())));
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\0', at);
        out.emplace_back(text.substr(at, end == std::string::npos ? std::string::npos : end - at));
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return out;
}

// The file `--input-trace touches <file>` names, as the C# test game's InputScriptTrace reads it; empty without one.
std::string touch_trace_path() {
    const std::vector<std::string> args = arguments();
    for (std::size_t i = 0; i + 2 < args.size(); ++i)
        if (args[i] == "--input-trace" && args[i + 1] == "touches") return args[i + 2];
    return {};
}

std::string number(float v) {
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
}

// The C# test game's HUD bar and its touch trace (InputScriptTrace "touches"): every frame's contacts as `id phase x,y` in pixels, ` ui` for one a
// screen panel holds; the run ends with 7 at frame 600.
struct TouchTrace {
    static void declare(SystemBuilder& b) { b.name("tg-input-script-trace").group(JAGE_GROUP_PRESENTATION).doc("records scripted touches over the HUD bar"); }
    std::string path = touch_trace_path();
    std::string trace;
    std::uint64_t hud = 0;
    int frame = 0;
    void make_hud() {
        const JageApi& a = jage::gameplay::api();
        hud = a.ui_document_create(0, 0);
        JageUiPanel panel{};
        panel.scale_with_screen = JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE;
        panel.reference_width = 1920;
        panel.reference_height = 1080;
        panel.scale = 1;
        a.ui_document_set_panel(hud, &panel);
        constexpr std::string_view markup =
            R"x(<UI><VisualElement name="hud" style="position: absolute; left: 12px; top: 12px; padding-left: 10px; padding-right: 10px; padding-top: 6px; padding-bottom: 6px; background-color: rgba(13, 15, 20, 0.75)">)x"
            R"(<Label text="JAGE test game" style="color: white; font-size: 18px"/><Label text="Marker width"/>)"
            R"(<NumberField name="marker-width" low="1" high="1000" decimal-places="1" unit="mm" value="100" style="width: 180px"/></VisualElement></UI>)";
        if (a.ui_document_load(hud, markup.data(), static_cast<std::uint32_t>(markup.size())) == 0) jage::gameplay::log(JAGE_SEVERITY_ERROR, "testgame: the HUD's markup did not load");
    }
    void run(Context&) {
        if (path.empty()) return;
        const JageApi& a = jage::gameplay::api();
        if (hud == 0) make_hud();
        static constexpr const char* kPhases[] = {"Began", "Moved", "Ended", "Cancelled", "Stationary"};
        trace += std::to_string(++frame) + "|";
        const std::uint32_t count = a.input_touch_count();
        for (std::uint32_t i = 0; i < count; ++i) {
            JageTouchState t{};
            if (a.input_touch_at(i, &t) == 0) continue;
            trace += std::to_string(t.id) + " " + (t.phase < 5 ? kPhases[t.phase] : "Unknown") + " " + number(t.x) + "," + number(t.y) + ((t.flags & JAGE_TOUCH_HELD_BY_UI) != 0 ? " ui;" : ";");
        }
        trace += "\n";
        if (frame != 600) return;
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(trace.data(), 1, trace.size(), f);
            std::fclose(f);
        }
        a.app_quit(7);
    }
};

// The hook "time-scale": sets JAGE_TESTGAME_TIME_SCALE once per change, as an Update sets Time.timeScale, and logs moved steps.
JageSim* g_time_scale_sim = nullptr;

struct TimeScaleProbe {
    static void declare(SystemBuilder& b) { b.name("tg-time-scale").group(JAGE_GROUP_PRESENTATION).doc("sets the time scale a test names"); }
    std::string applied;
    std::uint64_t logged = ~std::uint64_t{0};
    void run(Context& ctx) {
        const JageApi& a = jage::gameplay::api();
        const std::optional<std::string> wanted = process_env("JAGE_TESTGAME_TIME_SCALE");
        bool changed = false;
        if (wanted && applied != *wanted) {
            applied = *wanted;
            changed = a.sim_set_time_scale(g_time_scale_sim, std::strtod(wanted->c_str(), nullptr)) != 0;
        }
        if (!changed && ctx.tick.step == logged) return;
        logged = ctx.tick.step;
        jage::gameplay::log(JAGE_SEVERITY_INFO, "time-scale " + applied + " step " + std::to_string(ctx.tick.step));
    }
};

struct Relay {
    std::uint64_t world = 0, serial = 0;
    bool positioned = false;
    static void declare(SystemBuilder& b) {
        b.name("tg-relay").group(JAGE_GROUP_PRESENTATION).order(400).doc("drives the relay cutscene");
    }
    static void receive(std::uint64_t, std::uint64_t, std::uint64_t, std::uint32_t kind, const char* name, std::uint32_t n,
                        const char* payload, std::uint32_t size) {
        if (kind == 0 && std::string_view(name, n) == "relay.received" && std::string_view(payload, size) == "07")
            jage::gameplay::log(JAGE_SEVERITY_INFO, "relay.received 07");
        if (kind == 1) jage::gameplay::log(JAGE_SEVERITY_INFO, "relay finished");
        if (kind == 2) jage::gameplay::log(JAGE_SEVERITY_INFO, "relay skipped");
    }
    void run(Context& ctx) {
        if (positioned) return;
        const auto& api = jage::gameplay::api();
        if (!serial) {
            jage::gameplay::Query directors(ctx.world.handle(), {jage::core::fnv1a64("SequenceDirector")}, {}, {});
            Entity director;
            directors.each_chunk([&](Chunk& chunk) { if (chunk.count()) director = chunk.entities().front(); });
            if (!director.valid()) return;
            serial = api.sequence_play(ctx.world.handle(), 0, director.id, 1, 0, 0, "{}", 2, 1, &receive, &world);
        }
        if (!serial || !api.sequence_ready(world, serial)) return;
        const auto mark = process_env("JAGE_RELAY_MARK").value_or("play");
        if (mark == "skip") positioned = api.sequence_control(world, serial, 3, 0, 0) != 0;
        else if (mark == "play") positioned = true;
        else {
            std::int64_t ns = 0;
            const auto result = std::from_chars(mark.data(), mark.data() + mark.size(), ns);
            if (result.ec == std::errc{} && result.ptr == mark.data() + mark.size())
                positioned = api.sequence_control(world, serial, 0, 0, 0) && api.sequence_control(world, serial, 2, 0, ns);
        }
    }
    ~Relay() { if (serial) jage::gameplay::api().sequence_control(world, serial, 4, 0, 0); }
};

void start(World w) {
    const Entity red = w.create<Fleet>();
    w.get<Fleet>(red)->team = Team::Red;
    const Entity blue = w.create<Fleet>();
    w.get<Fleet>(blue)->team = Team::Blue;
    const Entity spawner = w.create<Spawner>();
    Spawner& s = *w.get<Spawner>(spawner);
    s.seed = 12345;
    s.red = red;
    s.blue = blue;
}

// The test game's own native library by name, once per process (manual 28, "Native libraries"); the C# game asks it the same.
void ask_plugin() {
    std::uint8_t bytes[256];
    std::uint32_t want = 2166136261u;
    for (std::uint32_t i = 0; i < 256; ++i) {
        bytes[i] = static_cast<std::uint8_t>(i);
        want = (want ^ i) * 16777619u;
    }
    char line[256];
    const jage::gameplay::NativeLibrary plugin("jage_testplugin");
    using Checksum = std::uint32_t (*)(const std::uint8_t*, std::uint32_t);
    if (const auto checksum = plugin.symbol<Checksum>("jage_testplugin_checksum"); checksum != nullptr) {
        const std::uint32_t got = checksum(bytes, 256);
        std::snprintf(line, sizeof line, "test plugin from C++: jage_testplugin_checksum of bytes 0..255 is 0x%08x, expected 0x%08x: %s", got, want, got == want ? "match" : "mismatch");
        jage::gameplay::log(got == want ? JAGE_SEVERITY_INFO : JAGE_SEVERITY_ERROR, line);
        return;
    }
    jage::gameplay::log(JAGE_SEVERITY_INFO, "test plugin from C++: not loaded (" + (plugin.loaded() ? std::string("no jage_testplugin_checksum") : plugin.error()) + ")");
}

// The game's project packages as the host gives them, once per process (manual 45, "The closure at run time").
void tell_closure() {
    char text[1024];
    const std::uint32_t n = jage::gameplay::api().packages_closure(text, sizeof text);
    std::string line(text, n <= sizeof text ? n : 0);
    for (char& c : line) if (c == '\n') c = ';';
#if TG_PATCH_LINE
    jage::gameplay::log(JAGE_SEVERITY_INFO, "packages closure (r2): " + (line.empty() ? std::string("none") : line));
#else
    jage::gameplay::log(JAGE_SEVERITY_INFO, "packages closure: " + (line.empty() ? std::string("none") : line));
#endif
}

}  // namespace tg

JAGE_GAMEPLAY_ENUM(tg::Team, "TgTeam", {"Red", 0}, {"Blue", 1});
JAGE_GAMEPLAY_COMPONENT(tg::Position, "TgPosition", 1) { JAGE_FIELD(value); }
JAGE_GAMEPLAY_COMPONENT(tg::Velocity, "TgVelocity", 1) { JAGE_FIELD(value); }
#if TG_V2
JAGE_GAMEPLAY_COMPONENT(tg::Health, "TgHealth", 2) { JAGE_FIELD(hp); JAGE_FIELD(decay); JAGE_FIELD(armor); }
#else
JAGE_GAMEPLAY_COMPONENT(tg::Health, "TgHealth", 1) { JAGE_FIELD(hp); JAGE_FIELD(decay); }
#endif
#if TG_V2
JAGE_GAMEPLAY_COMPONENT(tg::Tag, "TgTag", 1) { JAGE_FIELD(team); JAGE_FIELD(flags); JAGE_FIELD(wave).range(0, 1000); }
#else
JAGE_GAMEPLAY_COMPONENT(tg::Tag, "TgTag", 1) { JAGE_FIELD(team); JAGE_FIELD(flags); JAGE_FIELD(wave); }
#endif
JAGE_GAMEPLAY_COMPONENT(tg::Trail, "TgTrail", 1) { JAGE_FIELD(points); }
JAGE_GAMEPLAY_COMPONENT(tg::Spawner, "TgSpawner", 1) { JAGE_FIELD(seed); JAGE_FIELD(spawned); JAGE_FIELD(waves); JAGE_FIELD(reserved); JAGE_FIELD(red); JAGE_FIELD(blue); }
JAGE_GAMEPLAY_COMPONENT(tg::Fleet, "TgFleet", 1) { JAGE_FIELD(team); }

JAGE_GAMEPLAY_MODULE(testgame) {
    if (tg::process_env("JAGE_TESTGAME_HOOK") == std::optional<std::string>("sequence")) {
        game.system<tg::Relay>();
        return;
    }
    game.system<tg::Spawn>();
    game.system<tg::Move>();
    game.system<tg::Bounce>();
    game.system<tg::Decay>();
    game.system<tg::TrailSystem>();
    if (jage::gameplay::api().service_available(JAGE_SERVICE_UI) != 0 && jage::gameplay::api().service_available(JAGE_SERVICE_INPUT) != 0 && !tg::touch_trace_path().empty()) game.system<tg::TouchTrace>();
    if (tg::process_env("JAGE_TESTGAME_HOOK") == std::optional<std::string>("time-scale")) {
        tg::g_time_scale_sim = game.sim();
        game.system<tg::TimeScaleProbe>();
    }
    if (!game.reload()) {
        tg::start(game.world());
        tg::ask_plugin();
        tg::tell_closure();
    }
}
