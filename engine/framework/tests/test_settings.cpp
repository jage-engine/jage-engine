#include "jage/framework/settings.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/sim/run.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage;
using namespace jage::framework;
constexpr auto file = R"({"format":"jage-settings","version":1,"settings":[
 {"key":"game.fov","type":"range","min":60,"max":100,"step":5,"default":70,"defaults":{"phone":65}},
 {"key":"game.level","type":"choice","choices":[{"value":"low","term":"level.low"},{"value":"high","term":"level.high"}],"default":"low","affects_simulation":true},
 {"key":"controls.jump","type":"binding","map":"play","action":"Jump","device":"Keyboard","slot":0,"default":"<Keyboard>/space"},
 {"key":"game.hud","type":"bool","default":true}
]})";

struct Profile {
    test::TempDir temp{"settings"};
    std::string app = platform::application_name();
    Profile() {
        platform::set_application_name(platform::file_name(temp.path()));
        platform::delete_preference("");
    }
    ~Profile() {
        platform::delete_preference("");
        const auto dir = platform::persistent_data_path();
        (void)platform::remove_file(platform::join(dir, "preferences.json"));
        (void)platform::remove_directory(dir);
        platform::set_application_name(app);
    }
};

JAGE_TEST(settings, declaration_validation_and_duplicates) {
    Settings s;
    std::string error;
    JAGE_CHECK(s.declare(file, "first", error));
    JAGE_CHECK(!s.declare(file, "second", error) && error.contains("first") && error.contains("second"));
    JAGE_CHECK(!s.set("game.fov", "71", error) && error.contains("step"));
    JAGE_CHECK(!s.set("game.fov", "105", error) && error.contains("range"));
    JAGE_CHECK(!s.set("game.fov", "nan", error));
    JAGE_CHECK(!s.set("game.hud", "1", error));
    JAGE_CHECK(!s.set("game.level", "expert", error));
    JAGE_CHECK(!s.set("controls.jump", "<Keyboard>/unknown", error));
    JAGE_CHECK(!s.set("controls.jump", "<Mouse>/leftButton", error));
    JAGE_CHECK(s.set("game.level", "high", error));
    JAGE_CHECK(std::get<std::int64_t>(*s.get("game.level")) == 1);
    JAGE_CHECK(!s.declare(R"({"format":"jage-settings","version":1,"settings":[
        {"key":"new","type":"bool","default":false},{"key":"bad","type":"range","step":0,"default":0}]})", "broken", error));
    JAGE_CHECK(!s.find("new"));
}

JAGE_TEST(settings, visibility_profile_and_invalid_value_warns_once) {
    Profile profile;
    platform::set_preference("settings/game.fov", "71");
    platform::set_preference("settings/game.raw", "true");
    Settings s("phone");
    std::string error;
    int count = 0;
    SettingDesc d;
    d.key = "game.raw";
    d.profiles = {"desktop"};
    d.on_apply = [&](const SettingValue&) { ++count; };
    JAGE_CHECK(s.add(d, "game", error));
    JAGE_CHECK(s.declare(file, "file", error));
    const auto warnings = core::diagnostic_counts().warning;
    s.load();
    JAGE_CHECK(!s.visible(d.key) && !s.set(d.key, "true", error) && count == 0);
    JAGE_CHECK(std::get<double>(*s.get("game.fov")) == 65 && core::diagnostic_counts().warning == warnings + 1);
    JAGE_CHECK(s.save() && !platform::preference("settings/game.fov"));
    JAGE_CHECK(platform::preference("settings/game.raw") == "true");
}

JAGE_TEST(settings, apply_classes_reset_and_non_default_storage) {
    Profile profile;
    platform::set_preference("settings/future", "kept");
    Settings s;
    std::string error;
    int changes = 0;
    int applied = 0;
    SettingDesc d;
    d.on_apply = [&](const SettingValue& v) { applied += std::get<bool>(v) ? 1 : -1; };
    d.key = "game.live";
    JAGE_CHECK(s.add(d, "game", error));
    d.key = "game.confirm";
    d.apply = Apply::OnConfirm;
    JAGE_CHECK(s.add(d, "game", error));
    d.key = "other.restart";
    d.group = "other";
    d.apply = Apply::AtRestart;
    JAGE_CHECK(s.add(d, "game", error));
    s.load();
    JAGE_CHECK(applied == -3);
    s.on_changed("game", [&](std::string_view) { ++changes; });
    JAGE_CHECK(s.set("game.live", "true", error) && applied == -2);
    JAGE_CHECK(s.set("other.restart", "true", error) && applied == -2);
    JAGE_CHECK(s.set("game.confirm", "true", error) && s.pending() && applied == -2);
    JAGE_CHECK(s.apply("game.live") && s.pending() && !platform::preference("settings/game.confirm"));
    s.revert();
    JAGE_CHECK(!s.pending() && !std::get<bool>(*s.get("game.confirm")) && changes == 3);
    JAGE_CHECK(s.set("game.confirm", "true", error) && s.apply() && applied == -1);
    JAGE_CHECK(platform::preference("settings/game.confirm") == "true");
    s.reset("game");
    JAGE_CHECK(s.apply() && applied == -3 && !platform::preference("settings/game.live"));
    JAGE_CHECK(platform::preference("settings/other.restart") == "true");
    s.reset();
    JAGE_CHECK(s.save() && !platform::preference("settings/other.restart") && platform::preference("settings/future") == "kept");
}

JAGE_TEST(settings, binding_overrides_and_simulation_snapshot) {
    Profile profile;
    std::string error;
    Settings s;
    JAGE_CHECK(s.declare(file, "file", error));
    s.load();
    JAGE_CHECK(s.set("controls.jump", "<Keyboard>/a", error) && s.set("game.level", "high", error) && s.save());
    const auto recorded = s.simulation_values();
    JAGE_CHECK(recorded.size() == 1 && recorded.at("game.level") == "high");
    JAGE_CHECK(platform::preference("settings/controls.bindings").value_or("").contains("input-overrides"));
    JAGE_CHECK(!platform::preference("settings/controls.jump"));
    platform::set_preference("settings/game.level", "low");
    Settings next;
    JAGE_CHECK(next.declare(file, "file", error));
    next.load(&recorded);
    JAGE_CHECK(std::get<std::int64_t>(*next.get("game.level")) == 1);
    JAGE_CHECK(std::get<std::string>(*next.get("controls.jump")) == "<Keyboard>/a");
    next.reset("game");
    JAGE_CHECK(next.save() && !platform::preference("settings/controls.bindings"));
    JAGE_CHECK(platform::preference("settings/game.level") == "low");
}

Settings* running = nullptr;

JAGE_TEST(settings, recording_changes_and_seek_restore_only_the_simulation_inputs) {
    Profile profile;
    Settings s;
    std::string error;
    JAGE_CHECK(s.declare(file, "file", error));
    s.load();
    running = &s;
    set_settings_session([] { return running; });
    ecs::World world;
    sim::Simulation simulation(world, 60);
    auto recorder = sim::Recorder::start(simulation, nullptr, {}, error);
    JAGE_CHECK(recorder != nullptr);
    if (!recorder) { running = nullptr; return; }
    (void)simulation.run(2);
    JAGE_CHECK(s.set("game.level", "high", error));
    (void)simulation.run(2);
    sim::Recording recording;
    JAGE_CHECK(recorder->finish(recording, error));
    const auto json = sim::manifest_json(recording.manifest);
    JAGE_CHECK(json.contains("game.level") && !json.contains("game.fov"));
    JAGE_CHECK(sim::parse_manifest(json, recording.manifest, error));
    JAGE_CHECK(s.set("game.fov", "90", error));
    auto replay = sim::Replay::open(std::move(recording), {}, error);
    JAGE_CHECK(replay && replay->build(error));
    if (replay && replay->world()) {
        JAGE_CHECK(std::get<std::int64_t>(*s.get("game.level")) == 0);
        (void)replay->run_to_end();
        JAGE_CHECK(std::get<std::int64_t>(*s.get("game.level")) == 1);
        JAGE_CHECK(replay->seek(1, error) && std::get<std::int64_t>(*s.get("game.level")) == 0);
        JAGE_CHECK(std::get<double>(*s.get("game.fov")) == 90);
        replay.reset();
        JAGE_CHECK(std::get<std::int64_t>(*s.get("game.level")) == 1);
    }
    running = nullptr;
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
