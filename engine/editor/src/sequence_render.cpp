#include <algorithm>
#include <charconv>
#include <cmath>
#include <optional>
#include <set>

#include "sequence_preview.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/sequencer/render.hpp"

namespace jage::editor {
namespace {
namespace seq = sequencer;
using core::json::Array;
using core::json::Object;
using core::json::Value;
using Text = std::string_view;

constexpr CommandParam params[] = {
    {"path", "string", "The .sequence.json path under assets or its manifest id", true},
    {"director", "string", "Local id of a SequenceDirector in this scene", false},
    {"bindings", "object", "Binding names to scene local ids", false},
    {"at", "array", "One to 4096 times in seconds, in output order", true},
    {"width", "number", "Output width in pixels (1280)", false},
    {"height", "number", "Output height in pixels (720)", false},
    {"profile", "string", "A profile of the open project", false},
    {"out", "string", "Folder for 0.png, 1.png and onward", true}
};

struct CaptureMirror {
    Session& session;
    std::unique_ptr<CommandState> original;

    explicit CaptureMirror(Session& s) : session(s) {
        if (!s.playing() && sequence_preview(s).active) original = std::move(s.command_state("editor.edit_mirror"));
    }
    ~CaptureMirror() {
        if (!original) return;
        session.command_state("editor.edit_mirror") = std::move(original);
        game_view(session).redraw();
    }
};

struct Capture {
    Session& session;
    GameView& view;
    std::string profile;
    seq::Handle play{};
    ~Capture() {
        if (play.valid()) {
            if (auto* stage = seq::Stage::find(play.world)) stage->stop(play);
            if (!session.playing()) release_edit_mirror(session);
        }
        view.set_override(nullptr);
        scripting::bindings::set_ui_unbounded_uploads(false);
        std::string error;
        if (!profile.empty() && !view.configure(Object{{"profile", profile}}, error))
            session.log(core::Severity::Warning, "sequencer", error);
    }
};

CommandResult render(Session& s, const CommandArgs& a) {
    auto* db = s.assets();
    if (!db) return CommandResult::fail("No project assets");
    auto path = a.str("path");
    if (const auto id = assets::AssetId::parse(path); id.value) {
        const auto entry = db->lookup(id);
        if (!entry) return CommandResult::fail("Unknown sequence asset " + path);
        path = entry->path;
    }
    const auto out = a.str("out");
    if (out.empty() || !stays_below(path) || !path.ends_with(".sequence.json"))
        return CommandResult::fail("Expected a sequence under assets and an output folder");
    std::string error, bytes;
    seq::Document doc;
    const auto file = db->checked_file(path);
    auto resolve = [db](std::uint64_t id) {
        const auto entry = db->lookup(assets::AssetId{id});
        return entry ? db->checked_file(entry->path) : std::string();
    };
    if (file.empty() || !seq::read_source(file, bytes, error) || !seq::load_document(bytes, file, doc, error, resolve))
        return CommandResult::fail(error.empty() ? "Invalid sequence path" : error);
    if (!doc.issues.empty()) return CommandResult::fail(doc.issues.front());
    std::uint64_t w = 0, h = 0;
    if (!a.whole("width", 1280, 8, 8192, w, error) || !a.whole("height", 720, 8, 8192, h, error)) return CommandResult::fail(error);
    const auto* at = a.get("at");
    if (!at || at->as_array().empty() || at->as_array().size() > 4096) return CommandResult::fail("Expected 1 to 4096 times in seconds");
    std::vector<std::int64_t> times;
    for (const auto& value : at->as_array()) {
        const auto ns = std::round(value.as_double() * 1e9);
        if (!value.is_number() || !(value.as_double() >= 0 && ns < static_cast<double>(INT64_MAX)) ||
            static_cast<std::int64_t>(ns) > doc.duration_ns()) return CommandResult::fail("Time outside the sequence");
        times.push_back(static_cast<std::int64_t>(ns));
    }
    CaptureMirror mirror(s);
    if (!s.playing() && !edit_mirror(s).sync(error)) return CommandResult::fail(error);
    auto* world = s.playing() ? s.world() : edit_mirror(s).world();
    if (!world) return CommandResult::fail("No scene world");
    const auto entity = [&](Text id) {
        const auto local = scene::LocalId::parse(id);
        return s.playing() ? s.play_entity(local) : edit_mirror(s).entity(local);
    };
    seq::Settings settings;
    settings.load = [db](seq::SequenceRef asset, seq::Document& child, std::string& issue) {
        return seq::load_asset(*db, asset, child, issue);
    };
    if (const auto* overrides = a.get("bindings")) {
        for (const auto& [name, id] : overrides->as_object()) {
            const auto target = entity(id.as_string());
            if (name.empty() || !world->alive(target)) return CommandResult::fail("Invalid binding " + name);
            settings.bindings.push_back({name, target});
        }
    }
    if (a.get("director")) {
        const auto target = entity(a.str("director"));
        const auto* director = world->alive(target) ? world->get_read<seq::SequenceDirector>(target) : nullptr;
        const auto entry = director ? db->lookup(assets::AssetId{director->sequence.id}) : nullptr;
        if (!entry || entry->path != path || director->clock != seq::Clock::Presentation)
            return CommandResult::fail("Director must name the same presentation sequence");
        for (const auto& b : director->bindings)
            settings.bindings.push_back({std::string(schema::intern_text(b.name)), ecs::Entity::from_id(b.entity.id)});
    }
    GamePreset size;
    size.name = "sequence.render";
    size.kind = "resolution";
    size.width = static_cast<std::uint32_t>(w);
    size.height = static_cast<std::uint32_t>(h);
    auto& view = game_view(s);
    Capture capture{s, view, {}};
    if (a.get("profile")) {
        capture.profile = view.status().find("profile")->as_string();
        if (!view.configure(Object{{"profile", a.str("profile")}}, error)) return CommandResult::fail(error);
    }
    view.set_override(&size);
    scripting::bindings::set_ui_unbounded_uploads(true);
    if (!view.render_now(error)) return CommandResult::fail(error);
    if (std::optional<CommandResult> later = picture_later(s, "game", a, &render)) return std::move(*later);
    auto& stage = seq::Stage::of(*world);
    capture.play = stage.prepare(doc, std::move(settings));
    if (!capture.play.valid()) return CommandResult::fail("Cannot prepare the presentation sequence");
    stage.finish_reading(capture.play);
    const auto until = platform::monotonic_ns() + 30'000'000'000LL;
    while (!stage.ready(capture.play)) {
        if (platform::monotonic_ns() >= until) return CommandResult::fail("Sequence assets did not become ready");
        if (!view.render_now(error)) return CommandResult::fail(error);
    }
    Array files;
    for (const auto t : times) {
        if (!stage.sample(capture.play, t)) return CommandResult::fail("Cannot sample sequence");
        assets::Image image;
        if (!view.render_whole(error, image.pixels, image.width, image.height)) return CommandResult::fail(error);
        if (std::optional<CommandResult> later = picture_later(s, "game", a, &render)) return std::move(*later);
        Object still{{"time_ns", t}};
        say_lacks(s, "game", still);
        std::string saved;
        const auto name = platform::join(out, std::to_string(files.size()) + ".png");
        const auto png = assets::encode_png(image);
        if (png.empty() || !write_project_output(s, name, png, saved, error, true)) return CommandResult::fail(error);
        still.emplace(still.begin(), "file", Value(name));
        files.emplace_back(std::move(still));
    }
    return CommandResult::success(Object{{"files", std::move(files)}, {"width", w}, {"height", h}, {"impostors_left", static_cast<std::int64_t>(view.impostors_left())}});
}

int refuse(Text error, int code = 2) {
    core::emit(core::Severity::Error, "sequencer", error);
    return code;
}

bool decimal(Text text, std::uint32_t& number) {
    if (text.empty()) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

int cli(std::span<const Text> args) {
    if (args.empty() || args.size() % 2 == 0 || args[0].starts_with("--")) return refuse("Expected a project and option pairs");
    Value options(Object{});
    std::set<Text> seen;
    std::string scene, error;
    for (std::size_t i = 1; i < args.size(); i += 2) {
        const auto key = args[i], value = args[i + 1];
        if (!seen.insert(key).second || value.empty() || value.starts_with("--")) return refuse("Repeated or empty option " + std::string(key));
        if (key == "--size") {
            const auto x = value.find('x');
            std::uint32_t width = 0, height = 0;
            if (x == Text::npos || !decimal(value.substr(0, x), width) || !decimal(value.substr(x + 1), height))
                return refuse("Expected --size WxH");
            options.set("width", static_cast<std::int64_t>(width));
            options.set("height", static_cast<std::int64_t>(height));
        } else if (key == "--at") {
            core::json::ParseError why;
            Value times;
            if (value.size() > 131072 || !core::json::parse("[" + std::string(value) + "]", times, why))
                return refuse("Expected --at with comma separated seconds");
            options.set("at", std::move(times));
        } else if (key == "--scene") scene = value;
        else if (key == "--sequence") options.set("path", std::string(value));
        else if (key == "--profile" || key == "--director" || key == "--out") options.set(std::string(key.substr(2)), std::string(value));
        else return refuse("Unknown sequence render option " + std::string(key));
    }
    if (!options.find("path") || !options.find("at") || !options.find("out")) return refuse("Expected --sequence, --at and --out");
    Session s;
    s.autosave_enabled = false;
    s.reopen_world = false;
    struct Close { Session& session; ~Close() { session.shutdown(); } } close{s};
    if (!s.open_project(args[0], error)) return refuse(error, 3);
    if (scene.empty())
        for (const auto& entry : s.project()->documents()) if (entry.boot) { scene = entry.name; break; }
    if (scene.empty() || !s.open_scene(scene, error)) return refuse(error.empty() ? "Expected --scene" : error, 3);
    const auto result = s.run("sequence.render", options);
    if (!result.ok) return refuse(result.error, 3);
    core::command_result(core::json::write_line(result.value));
    return 0;
}

const bool registered = [] { seq::set_still_renderer(&cli); return true; }();
JAGE_EDITOR_COMMAND("sequence.render", "Render Sequence Stills", "Sequencer", "", "Capture Game View PNGs at fixed sequence times", params, &render, true, true, false, None);
}  // namespace

void link_sequence_render_commands() noexcept {}
}  // namespace jage::editor
