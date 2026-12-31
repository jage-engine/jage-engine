#include "sequence_preview.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/sim/sim.hpp"

namespace jage::editor {
namespace {
namespace seq = sequencer;
using core::json::Array;
using core::json::Object;
using core::json::Value;
using Time = std::int64_t;
constexpr Time second = 1000000000;

struct Preview final : CommandState {
    seq::Handle handle;
    std::uint64_t revision = 0, mirror_revision = 0;
    bool edit = false, sound = false;
    std::optional<seq::State> live;
    std::optional<Time> later;  // not begun, what the sequence names is not there: the time asked for last
    Time start = 0;             // where it begins; -1: a director's own
    double live_rate = 1;
    Time fps = 1;
    Value details;

    seq::Stage* stage(Session& s) const {
        if (!handle.valid() || s.playing() == edit) return nullptr;
        auto* world = edit ? edit_mirror(s).world() : s.world();
        return world && world->id() == handle.world ? seq::Stage::find(*world) : nullptr;
    }
    Time time(const seq::Stage& stage) const { return later ? *later : stage.time(handle); }
    // Begins the sequence once all it names is there and goes to the time asked for last; false until then.
    bool begin(seq::Stage& stage) {
        if (!later || !stage.ready(handle)) return false;
        const bool runs = stage.state(handle) == seq::State::Playing;
        stage.pause(handle, false);
        if (!runs) stage.pause(handle, true);
        if (*later != start) stage.seek(handle, *later);
        later.reset();
        return true;
    }
    bool seek(seq::Stage& stage, Time at) {
        if (!later) return stage.seek(handle, at);
        later = std::clamp<Time>(at, 0, stage.duration(handle));
        (void)begin(stage);
        return true;
    }
    void redraw(Session& s) {
        ++revision;
        if (edit) scene_view(s).redraw();
        else if (s.playing()) scripting::bindings::layout_screen_documents();  // the next picture may come before the next tick
    }
};

Preview& preview(Session& s) {
    auto& state = s.command_state("jage.sequence.preview");
    if (!state) state = std::make_unique<Preview>();
    return static_cast<Preview&>(*state);
}

CommandResult status(Session& s, const CommandArgs&) {
    const auto& p = preview(s);
    const auto* stage = p.stage(s);
    const auto state = stage ? stage->state(p.handle) : seq::State::Invalid;
    if (state == seq::State::Invalid) return CommandResult::success(Object{{"state", "closed"}});
    Value result = p.details;
    result.set("handle", p.handle.serial);
    result.set("mode", p.edit ? "edit" : "play");
    result.set("ready", !p.later && stage->ready(p.handle));
    result.set("time_ns", p.time(*stage));
    result.set("duration_ns", stage->duration(p.handle));
    result.set("frame_rate", p.fps);
    result.set("state", state == seq::State::Playing ? "playing" : state == seq::State::Paused ? "paused" :
                        state == seq::State::Held ? "held" : "finished");
    return CommandResult::success(std::move(result));
}

Time step(Time t, Time fps, Time frames) {
    const auto hz = static_cast<std::uint64_t>(fps);
    const auto frame = static_cast<Time>(sim::steps_within(t, hz));
    if (frames > 0 && frame > INT64_MAX - frames) return INT64_MAX;
    const auto target = std::max<Time>(0, frame + frames);
    const auto fraction = target % fps * second / fps;
    if (target / fps > (INT64_MAX - fraction) / second) return INT64_MAX;
    const sim::Clock clock{static_cast<std::uint32_t>(fps)};
    return clock.elapsed_ns(static_cast<std::uint64_t>(target));
}

ecs::Entity entity(Session& s, std::string_view id) {
    const auto local = scene::LocalId::parse(id);
    return s.playing() ? s.play_entity(local) : edit_mirror(s).entity(local);
}

bool has_track(const seq::Document& doc, std::string_view type) {
    const auto* tracks = doc.root.find("tracks");
    return tracks != nullptr && std::ranges::any_of(tracks->as_array(), [type](const Value& track) {
        const auto* kind = track.find("type");
        return kind && kind->as_string() == type;
    });
}

CommandResult open(Session& s, const CommandArgs& a, Time at) {
    auto* db = s.assets();
    if (!db) return CommandResult::fail("A sequence needs an open asset database");
    std::string error;
    if (!s.playing() && !edit_mirror(s).sync(error)) return CommandResult::fail(error);
    auto* world = s.playing() ? s.world() : edit_mirror(s).world();
    if (!world) return CommandResult::fail("No scene world");
    const auto director = entity(s, a.str("director"));
    const auto* component = director.valid() ? world->get_read<seq::SequenceDirector>(director) : nullptr;
    if (a.get("director") && (!component || component->clock != seq::Clock::Presentation))
        return CommandResult::fail("Expected a presentation SequenceDirector in the current scene");
    auto path = a.str("path");
    if (component) {
        const auto record = db->lookup(assets::AssetId{component->sequence.id});
        if (!record || (!path.empty() && path != record->path)) return CommandResult::fail("Director sequence mismatch");
        path = record->path;
    }
    if (!stays_below(path) || !path.ends_with(".sequence.json")) return CommandResult::fail("Expected a .sequence.json path under assets");
    const auto file = db->checked_file(path);
    seq::Document doc;
    std::string bytes;
    const auto resolve = [db](std::uint64_t id) {
        const auto record = db->lookup(assets::AssetId{id});
        return record ? db->checked_file(record->path) : std::string{};
    };
    if (file.empty() || !seq::read_source(file, bytes, error) || !seq::load_document(bytes, file, doc, error, resolve))
        return CommandResult::fail(error.empty() ? "Invalid sequence path" : error);
    if (const auto* clock = doc.root.find("clock"); clock && clock->as_string() == "simulation")
        return CommandResult::fail("Preview requires a presentation sequence");
    const auto* bindings = a.get("bindings");
    if (bindings) {
        for (const auto& [name, id] : bindings->as_object())
            if (name.empty() || !entity(s, id.as_string()).valid()) return CommandResult::fail("Invalid preview binding " + name);
    }
    close_sequence_preview(s);
    seq::Settings settings;
    settings.preview = !s.playing();
    if (settings.preview) {
        auto& view = game_view(s);
        view.bind_services();
        const bool nested = has_track(doc, "sequence");
        if (s.in_window()) {
            settings.renderer_ready = [&view] { return view.preview_renderer_ready(); };
            if ((nested || has_track(doc, "audio")) && !audio::run_without_audio()) {
                settings.preview_audio = audio::ensure_started_beside(error);
                if (!settings.preview_audio) s.log(core::Severity::Warning, "sequencer", error);
            }
        } else if (nested || has_track(doc, "ui") || has_track(doc, "subtitle") || has_track(doc, "animation")) {
            if (!view.render_now(error, nullptr, nullptr, nullptr, false)) s.log(core::Severity::Warning, "sequencer", "the preview has no screen documents: " + error);
        }
    }
    world = s.playing() ? s.world() : edit_mirror(s).world();
    if (!world) return CommandResult::fail("Cannot rebuild the edit mirror");
    auto& stage = seq::Stage::of(*world);
    settings.start_ns = at;
    settings.load = [db](seq::SequenceRef asset, seq::Document& out, std::string& issue) {
        return seq::load_asset(*db, asset, out, issue);
    };
    if (bindings) {
        for (const auto& [name, id] : bindings->as_object()) settings.bindings.push_back({name, entity(s, id.as_string())});
    }
    Array issues;
    for (const auto& issue : doc.issues) issues.emplace_back(issue);
    seq::Handle h;
    if (director.valid()) {
        settings.director = entity(s, a.str("director"));
        const auto* live = world->get_read<seq::SequenceDirector>(settings.director);
        if (!live) return CommandResult::fail("Director no longer exists");
        for (const auto& binding : live->bindings)
            settings.bindings.push_back({std::string(schema::intern_text(binding.name)), ecs::Entity::from_id(binding.entity.id)});
        settings.rate = live->rate;
        settings.wrap = live->wrap;
        if (s.playing()) h = stage.playing_director(settings.director);
    }
    auto& p = preview(s);
    p.sound = settings.preview_audio;
    p.live.reset();
    p.later.reset();
    if (!h.valid()) h = stage.prepare(doc, std::move(settings));
    else {
        p.live = stage.state(h);
        p.live_rate = stage.rate(h);
    }
    if (!h.valid()) return CommandResult::fail("Cannot prepare the presentation sequence");
    stage.pause(h, true);
    p.handle = h;
    if (!s.in_window()) stage.finish_reading(h);  // no frame after this one shows it
    if (p.live && stage.ready(h)) {
        if (a.get("time_ns")) stage.seek(h, at);
    } else if (!p.live || a.get("time_ns")) {
        p.later = std::clamp<Time>(at, 0, stage.duration(h));
        p.start = p.live ? -1 : *p.later;
        (void)p.begin(stage);
    }
    p.edit = !s.playing();
    p.mirror_revision = p.edit ? edit_mirror(s).revision() : 0;
    p.fps = doc.root.find("frame_rate")->as_int();
    const auto* markers = doc.root.find("markers");
    p.details = Object{{"path", path}, {"actions", stage.actions(h)}, {"markers", markers ? *markers : Value(Array{})},
                       {"issues", std::move(issues)}};
    p.redraw(s);
    return status(s, a);
}

CommandResult control(Session& s, const CommandArgs& a) {
    const auto op = a.str("op");
    std::string error;
    std::uint64_t at = 0;
    if (!a.whole("time_ns", 0, 0, kMaxWholeArg, at, error)) return CommandResult::fail(error);
    if (op == "open") return open(s, a, static_cast<Time>(at));
    auto& p = preview(s);
    auto* stage = p.stage(s);
    if (!stage) return CommandResult::fail("Open a sequence preview first");
    if (op == "stop") {
        close_sequence_preview(s);
        return status(s, a);
    }
    const auto h = p.handle;
    if (p.begin(*stage)) p.redraw(s);
    if (op == "skip") {
        if (!stage->skip(h)) return CommandResult::fail("Cannot skip a finished sequence");
        p.later.reset();
        p.redraw(s);
    } else if (op == "seek" || op == "step") {
        const auto count = a.num("frames", 1);
        if (!std::isfinite(count) || std::abs(count) > 1e9 || std::floor(count) != count)
            return CommandResult::fail("Expected a signed whole frame count up to one billion");
        if (op == "seek" && !a.get("time_ns")) return CommandResult::fail("Seek requires time_ns");
        const auto current = p.time(*stage);
        const auto target = op == "seek" ? static_cast<Time>(at) : step(current, p.fps, core::saturate_cast<Time>(count));
        if (!p.seek(*stage, target)) return CommandResult::fail("Cannot seek a finished sequence");
        if (op == "step") stage->pause(h, true);
        if (p.time(*stage) != current) p.redraw(s);
    } else if (op == "play" || op == "pause") {
        if (a.get("rate") && !stage->rate(h, a.num("rate"))) return CommandResult::fail("Invalid playback rate");
        if (!stage->pause(h, op == "pause")) return CommandResult::fail("Cannot change a finished sequence");
    } else if (op == "release") {
        if (a.str("name").empty()) return CommandResult::fail("Release requires the name of a custom wait");
        if (!stage->release(h, a.str("name"))) return CommandResult::fail("No custom wait of that name holds the sequence");
    } else return CommandResult::fail("Expected open, seek, step, play, pause, skip, release or stop");
    return status(s, a);
}

constexpr CommandParam params[] = {
    {"op", "string", "open, seek, step, play, pause, skip, release or stop", true},
    {"path", "string", "Sequence relative to assets, or supply director"},
    {"director", "string", "Scene local id of the director"},
    {"bindings", "object", "Binding names to scene local ids"},
    {"time_ns", "number", "Absolute time for open or seek"},
    {"frames", "number", "Signed frame step, default one"},
    {"rate", "number", "Signed playback rate for play or pause"},
    {"name", "string", "Custom wait to release"}};
JAGE_EDITOR_COMMAND("sequence.preview", "Preview Sequence", "Sequencer", "", "Scrub the mirror or drive the playing stage",
                    params, &control, true, true, false, None);
JAGE_EDITOR_COMMAND("sequence.status", "Sequence Status", "Sequencer", "", "List the playhead, actions, markers and issues",
                    {}, &status, true, false, false, None);
}  // namespace

PreviewStamp sequence_preview(Session& s) {
    const auto& p = preview(s);
    const auto* stage = p.stage(s);
    if (!stage || !p.edit) return {p.revision};
    return {p.revision, static_cast<std::uint64_t>(p.time(*stage)), true, !p.later && stage->state(p.handle) == seq::State::Playing, p.later.has_value()};
}

void tick_sequence_preview(Session& s, float dt) {
    auto& p = preview(s);
    if (!p.handle.valid()) return;
    if (p.edit) {
        std::string error;
        if (!edit_mirror(s).sync(error) || edit_mirror(s).revision() != p.mirror_revision) {
            close_sequence_preview(s);
            return;
        }
    }
    auto* stage = p.stage(s);
    if (!stage) { close_sequence_preview(s); return; }
    if (p.later) {
        if (!p.begin(*stage)) return;
        p.redraw(s);
    }
    if (!p.edit || !(dt > 0) || stage->state(p.handle) != seq::State::Playing) return;
    const auto ns = core::saturate_cast<Time>(std::round(static_cast<double>(dt) * 1e9));
    const auto before = stage->time(p.handle);
    stage->advance(ns, ns);
    if (p.sound && !audition_running(s)) audio::host_frame(static_cast<double>(dt));
    if (stage->time(p.handle) != before) p.redraw(s);
}

void close_sequence_preview(Session& s) {
    auto& p = preview(s);
    if (!p.handle.valid()) return;
    auto* stage = p.stage(s);
    const auto h = p.handle;
    const auto live = std::exchange(p.live, std::nullopt);
    p.handle = {};
    p.later.reset();
    p.details = {};
    if (stage && live) {
        (void)stage->rate(h, p.live_rate);
        (void)stage->pause(h, *live == seq::State::Paused);
    } else if (stage) stage->stop(h);
    if (p.edit && !s.playing()) {
        release_edit_mirror(s);
        std::string error;
        if (!edit_mirror(s).sync(error)) s.log(core::Severity::Error, "sequencer", error);
    }
    p.redraw(s);
}
}  // namespace jage::editor
