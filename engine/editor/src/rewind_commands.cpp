// The rewind of the figures of a play: the desk, its commands and what the Scene view draws (manual chapter 32, "Rewind").
#include <algorithm>
#include <cmath>
#include <mutex>
#include <utility>

#include "rewind_desk.hpp"
#include "jage/animation/system.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/player/annotate.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
namespace an = animation;
namespace rw = animation::rewind;

constexpr std::uint64_t kMostFileBytes = std::uint64_t{1} << 30;

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }

// The world draws its past itself; one that is paused without a frame loop of its own is presented once here.
void present_past(Session& s) {
    ecs::World* w = s.world();
    if (w != nullptr && s.net_play() != nullptr && s.paused()) an::present_world(*w, 1, 0);
}
void go_live(Session& s, RewindDesk& d) {
    if (d.in_play && s.world() != nullptr) {
        rw::live(s.world()->id());
        present_past(s);
    }
    d.look.reset();
    d.in_play = false;
    d.file.clear();
    d.frame = -1;
    ++d.revision;
    s.touch("rewind");
}

void tick_rewind(Session& s) {
    ecs::World* w = s.world();
    RewindDesk* d = find_rewind_desk(s);
    if (w == nullptr) return;
    if (d == nullptr) d = &rewind_desk(s);
    // a new play ends the look at the one before it; a file stays open
    if (std::exchange(d->world, w->id()) != w->id() && d->look != nullptr && d->file.empty()) go_live(s, *d);
    if (d->keeps && !rw::recording(w->id())) rw::start(w->id());
    // the play went on: its next tick ended the look back
    if (d->in_play && !rw::shown(w->id())) go_live(s, *d);
}
void close_rewind(Session& s) {
    if (RewindDesk* d = find_rewind_desk(s)) { d->look.reset(); d->file.clear(); d->figure = 0; d->frame = -1; ++d->revision; }
}
JAGE_EDITOR_SESSION_HOOK(.name = "rewind", .tick = &tick_rewind, .project_closing = &close_rewind);

// Everything a snapshot of the desk's figure needs besides the frame it stands at.
bool take_up(Session& s, RewindDesk& d, bool poses) {
    const ecs::Entity figure = rewind_figure(s);
    auto look = std::make_shared<rw::Recording>();
    if (!figure.valid() || !rw::snapshot(s.world()->id(), figure, *look, poses) || look->frames.empty()) return false;
    d.look = std::move(look);
    d.in_play = true;
    d.file.clear();
    return true;
}

// `by` frames on, or to the frame of the next cut that way.
CommandResult step_by(Session& s, int by, bool cuts) {
    std::string error;
    if (!rewind_look(s, error)) return CommandResult::fail(error);
    RewindDesk& d = rewind_desk(s);
    const rw::Recording& r = *d.look;
    std::ptrdiff_t to = d.frame + by;
    if (cuts) {
        const std::ptrdiff_t now = r.tick_of(static_cast<std::size_t>(d.frame));
        std::ptrdiff_t at = now + by;
        while (at >= 0 && at < std::ssize(r.ticks) && !r.ticks[static_cast<std::size_t>(at)].cut) at += by;
        if (at < 0 || at >= std::ssize(r.ticks)) return CommandResult::fail(by < 0 ? "no change of the take before this frame" : "no change of the take after this frame");
        to = r.frame_of(r.ticks[static_cast<std::size_t>(at)].step);
    }
    rewind_seek(s, to);
    return CommandResult::success();
}

Value shown_json(Session& s) {
    RewindDesk& d = rewind_desk(s);
    if (d.look == nullptr || d.frame < 0) return obj({{"shown", Value()}});
    rw::Recording& r = *d.look;
    const std::ptrdiff_t tick = r.tick_of(static_cast<std::size_t>(d.frame));
    Value out(Object{});
    out.set("figure", Value(r.figure));
    if (!d.file.empty()) out.set("file", Value(d.file));
    out.set("frame", Value(static_cast<std::int64_t>(d.frame)));
    out.set("frames", Value(static_cast<std::uint64_t>(r.frames.size())));
    out.set("alpha", Value(static_cast<double>(r.frames[static_cast<std::size_t>(d.frame)].alpha)));
    if (tick >= 0) {
        rank_look(r, tick);
        out.set("shown", rw::tick_json(r, static_cast<std::size_t>(tick)));
    }
    return out;
}
CommandResult answered(Session& s, CommandResult r) { if (r.ok) r.value = shown_json(s); return r; }

CommandResult cmd_back(Session& s, const CommandArgs&) { return answered(s, step_by(s, -1, false)); }
CommandResult cmd_forward(Session& s, const CommandArgs&) { return answered(s, step_by(s, 1, false)); }
CommandResult cmd_cut_back(Session& s, const CommandArgs&) { return answered(s, step_by(s, -1, true)); }
CommandResult cmd_cut_forward(Session& s, const CommandArgs&) { return answered(s, step_by(s, 1, true)); }
CommandResult cmd_show(Session& s, const CommandArgs& a) {
    std::string error;
    std::uint64_t tick = 0;
    if (!a.whole("tick", 0, 0, kMaxWholeArg, tick, error)) return CommandResult::fail(error);
    if (!rewind_look(s, error)) return CommandResult::fail(error);
    const rw::Recording& r = *rewind_desk(s).look;
    if (a.get("tick") != nullptr) {
        if (r.ticks.empty() || tick < r.ticks.front().step || tick > r.ticks.back().step)
            return CommandResult::fail(r.ticks.empty() ? std::string("the recording holds no tick") : "the recording holds the ticks " + std::to_string(r.ticks.front().step) + " to " + std::to_string(r.ticks.back().step));
        rewind_seek(s, r.frame_of(tick));
    }
    return answered(s, CommandResult::success());
}
CommandResult cmd_live(Session& s, const CommandArgs&) {
    go_live(s, rewind_desk(s));
    return CommandResult::success();
}

CommandResult cmd_get(Session& s, const CommandArgs& a) {
    RewindDesk& d = rewind_desk(s);
    Value out(Object{});
    out.set("keeps", Value(d.keeps));
    Array figures;
    ecs::World* w = s.world();
    if (w != nullptr) for (const rw::Figure& f : rw::figures(w->id()))
        figures.emplace_back(obj({{"entity", Value(f.entity.id())}, {"name", Value(f.name)}, {"seconds", Value(static_cast<double>(f.seconds))}, {"ticks", Value(static_cast<std::uint64_t>(f.ticks))},
                                  {"frames", Value(static_cast<std::uint64_t>(f.frames))}, {"bytes", Value(static_cast<std::uint64_t>(f.bytes))}, {"marked", Value(f.marked)}}));
    out.set("figures", Value(std::move(figures)));
    // every change searches its database again to name what it beat: beside the frames, on a copy
    const auto r = std::make_shared<rw::Recording>();
    const ecs::Entity figure = rewind_figure(s);
    if (d.look != nullptr) {
        Value look = shown_json(s);
        for (auto& [key, value] : look.as_object()) out.set(key, std::move(value));
        *r = *d.look;
    } else if (!figure.valid() || !rw::snapshot(w->id(), figure, *r, false)) return CommandResult::success(std::move(out));
    return answer_beside(s, a, "Read the figure's last seconds", [r, out]() mutable {
        rw::rank_cuts(*r);
        out.set("recording", rw::summary_json(*r));
        return CommandResult::success(std::move(out));
    });
}

CommandResult cmd_watch(Session& s, const CommandArgs& a) {
    RewindDesk& d = rewind_desk(s);
    if (const Value* on = a.get("keeps"); on != nullptr) {
        d.keeps = on->as_bool();
        if (!d.keeps && s.world() != nullptr) {
            if (d.in_play) go_live(s, d);
            rw::stop(s.world()->id());
        }
        if (d.keeps && s.world() != nullptr && !rw::recording(s.world()->id())) rw::start(s.world()->id());
        ++d.revision;
        s.touch("rewind");
    }
    if (a.get("entity") != nullptr) {
        ecs::World* w = s.world();
        if (w == nullptr) return CommandResult::fail("not playing: mark the figure in the scene with an AnimationWatch component");
        std::string error;
        std::uint64_t id = 0;
        if (!a.whole("entity", 0, 0, kMaxWholeArg, id, error)) return CommandResult::fail(error);
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (!w->alive(e) || !w->has<an::Animator>(e)) return CommandResult::fail("no animator at that entity");
        const double seconds = a.num("seconds", static_cast<double>(rw::kDefaultSeconds));
        if (!(seconds >= 0) || seconds > static_cast<double>(rw::kMostSeconds)) return CommandResult::fail("seconds: 0 to " + std::to_string(static_cast<int>(rw::kMostSeconds)));
        if (!rw::recording(w->id())) return CommandResult::fail("the recording of the figures is off");
        rw::watch(w->id(), e, static_cast<float>(seconds));
        if (seconds > 0 && d.figure != id) {
            if (d.in_play) go_live(s, d);
            d.figure = id;
            ++d.revision;
            s.touch("rewind");
        }
    }
    return CommandResult::success(obj({{"keeps", Value(d.keeps)}}));
}

std::string file_part(std::string_view name) {
    std::string out;
    for (const char c : name) out += (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ? c : '-';
    return out.empty() ? "figure" : out.substr(0, 64);
}

CommandResult cmd_save(Session& s, const CommandArgs& a) {
    RewindDesk& d = rewind_desk(s);
    auto r = std::make_shared<rw::Recording>();
    if (d.look != nullptr) *r = *d.look;
    else if (const ecs::Entity figure = rewind_figure(s); !figure.valid() || !rw::snapshot(s.world()->id(), figure, *r)) return CommandResult::fail("nothing recorded: play the scene first");
    if (r->ticks.empty()) return CommandResult::fail("nothing recorded: play the scene first");
    std::string path = a.str("path"), error;
    if (path.empty()) {
        if (!s.has_project()) return CommandResult::fail("path: no project is open to put the file into");
        path = "cache/rewind/" + file_part(r->figure) + "-" + std::to_string(r->ticks.front().step) + "-" + std::to_string(r->ticks.back().step) + std::string(rw::kFileEnding);
    }
    auto put = project_output_writer(s, path, error, true);
    if (!put) return CommandResult::fail(error);
    return answer_beside(s, a, "Save the figure's last seconds", [r, put] {
        rw::rank_all(*r);
        const std::vector<std::uint8_t> bytes = rw::write(*r);
        std::string file, why;
        if (!put(bytes, file, why)) return CommandResult::fail(why);
        return CommandResult::success(obj({{"file", Value(file)}, {"bytes", Value(static_cast<std::uint64_t>(bytes.size()))}, {"seconds", Value(static_cast<double>(r->seconds()))}}));
    });
}

CommandResult cmd_open(Session& s, const CommandArgs& a) {
    std::string full, error;
    if (!caller_path(s, "path", a.str("path"), Reach::Read, full, error)) return CommandResult::fail(error);
    // a file as anim.rewind.save names it, from a shell that stands elsewhere
    if (std::string below, refused; s.has_project() && !platform::is_absolute(full) && !platform::exists(full) && project_path(s, "path", full, below, refused)) full = below;
    struct Opened { std::shared_ptr<rw::Recording> look = std::make_shared<rw::Recording>(); std::string error; };
    const auto o = std::make_shared<Opened>();
    return looked_first(s, "anim.rewind.open", a, "Open a figure's recorded seconds", [o, full] {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file_bounded(full, kMostFileBytes, bytes)) o->error = "cannot read " + full;
        else (void)rw::read(bytes, *o->look, o->error);
        if (o->error.empty() && o->look->frames.empty()) o->error = "the recording holds no frame";
    }, [o, full](Session& to) {
        if (!o->error.empty()) return CommandResult::fail(o->error);
        RewindDesk& d = rewind_desk(to);
        if (d.in_play) go_live(to, d);
        d.look = o->look;
        d.in_play = false;
        d.file = full;
        // it opens where something happened last
        std::size_t at = d.look->ticks.size();
        while (at > 0 && !d.look->ticks[at - 1].cut) --at;
        rewind_seek(to, at > 0 ? d.look->frame_of(d.look->ticks[at - 1].step) : 0);
        Value out = rw::summary_json(*d.look);
        out.set("file", Value(full));
        return CommandResult::success(std::move(out));
    });
}

// An annotation of the running play takes the shown figure's last seconds along; it is written on the thread that writes the package.
struct Companion {
    std::uint64_t world = 0;
    ecs::Entity figure;
    std::shared_ptr<const rw::Recording> look;  // of a play that ended or a file, when no play runs
};
std::mutex companion_mutex, rank_mutex;
Companion companion_of;
std::vector<std::uint8_t> figure_bytes() {
    Companion c;
    { const std::lock_guard lock(companion_mutex); c = companion_of; }
    rw::Recording r;
    if (c.look != nullptr) {
        const std::lock_guard lock(rank_mutex);
        r = *c.look;
    } else if (c.world == 0 || !rw::snapshot(c.world, c.figure, r)) return {};
    if (r.ticks.empty()) return {};
    rw::rank_all(r);
    return rw::write(r);
}
void name_companion(Session& s) {
    const ecs::Entity figure = rewind_figure(s);
    player::annotate::set_package_companion(&figure_bytes);
    const std::lock_guard lock(companion_mutex);
    const RewindDesk* d = find_rewind_desk(s);
    companion_of = {figure.valid() ? s.world()->id() : 0, figure, d != nullptr && !s.playing() ? d->look : nullptr};
}
JAGE_EDITOR_SESSION_HOOK(.name = "rewind-annotation", .tick = &name_companion);

schema::Vec3 origin_of(const scene::Mat4& m) { return {m.m[12], m.m[13], m.m[14]}; }
void cross(std::vector<RewindLine>& out, schema::Vec3 at, float size, float width, const ui::Color& c) {
    out.push_back({{at.x - size, at.y, at.z}, {at.x + size, at.y, at.z}, width, c});
    out.push_back({{at.x, at.y, at.z - size}, {at.x, at.y, at.z + size}, width, c});
    out.push_back({{at.x, at.y - size, at.z}, {at.x, at.y + size, at.z}, width, c});
}
void ring(std::vector<RewindLine>& out, schema::Vec3 at, float radius, float width, const ui::Color& c) {
    constexpr int kSides = 16;
    schema::Vec3 last{at.x + radius, at.y, at.z};
    for (int i = 1; i <= kSides; ++i) {
        const float angle = 6.2831853f * static_cast<float>(i) / kSides;
        const schema::Vec3 next{at.x + radius * std::cos(angle), at.y, at.z + radius * std::sin(angle)};
        out.push_back({last, next, width, c});
        last = next;
    }
}

constexpr CommandParam kShow[] = {{"tick", "number", "the tick to show; without it the frame shown now", false}};
constexpr CommandParam kWatch[] = {{"keeps", "bool", "whether a play is recorded at all", false}, {"entity", "number", "runtime id of a figure with an Animator to keep and to show", false},
                                   {"seconds", "number", "how much of it is kept, 1 to 300 (default 30); 0 takes the mark away", false}};
constexpr CommandParam kSave[] = {{"path", "string", "the file, relative to the project or absolute (default: cache/rewind/<figure>-<ticks>.animrewind)", false}};
constexpr CommandParam kOpen[] = {{"path", "string", "an .animrewind file, relative to the shell's folder or to the project, or absolute", true}};
}  // namespace

void rank_look(rw::Recording& r, std::ptrdiff_t tick) {
    const std::lock_guard lock(rank_mutex);
    (void)rw::rank(r, static_cast<std::size_t>(tick));
}

RewindDesk& rewind_desk(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state("editor.rewind");
    if (st == nullptr) st = std::make_unique<RewindDesk>();
    return static_cast<RewindDesk&>(*st);
}
RewindDesk* find_rewind_desk(Session& s) { return static_cast<RewindDesk*>(s.command_state("editor.rewind").get()); }

ecs::Entity rewind_figure(Session& s) {
    const ecs::World* w = s.world();
    if (w == nullptr) return {};
    const std::vector<rw::Figure> kept = rw::figures(w->id());
    const RewindDesk* d = find_rewind_desk(s);
    for (const rw::Figure& f : kept) if (d != nullptr && f.entity.id() == d->figure) return f.entity;
    return kept.empty() ? ecs::Entity{} : kept.front().entity;
}

bool rewind_look(Session& s, std::string& error) {
    RewindDesk& d = rewind_desk(s);
    if (d.look != nullptr) return true;
    if (s.world() == nullptr) { error = "nothing to look back at: play the scene or open an .animrewind file"; return false; }
    if (!rw::recording(s.world()->id())) { error = "the recording of the figures is off"; return false; }
    if (!s.paused()) s.pause(true);
    if (!take_up(s, d, true)) { error = "no figure with an Animator was drawn yet"; return false; }
    rewind_seek(s, std::ssize(d.look->frames) - 1);
    return true;
}

void rewind_seek(Session& s, std::ptrdiff_t frame) {
    RewindDesk& d = rewind_desk(s);
    if (d.look == nullptr || d.look->frames.empty()) return;
    d.frame = std::clamp<std::ptrdiff_t>(frame, 0, std::ssize(d.look->frames) - 1);
    d.note.clear();
    ++d.revision;
    if (d.in_play && s.world() != nullptr) {
        const rw::Frame& f = d.look->frames[static_cast<std::size_t>(d.frame)];
        rw::show(s.world()->id(), f.step, f.alpha);
        present_past(s);
    }
    s.touch("rewind");
}

void keep_rewind(Session& s) {
    RewindDesk* d = find_rewind_desk(s);
    if (d == nullptr || s.world() == nullptr) return;
    if (d->look == nullptr && take_up(s, *d, true)) d->frame = std::ssize(d->look->frames) - 1;
    d->in_play = false;
    ++d->revision;
}

std::vector<RewindLine> rewind_lines(Session& s) {
    std::vector<RewindLine> out;
    const RewindDesk* d = find_rewind_desk(s);
    if (d == nullptr || d->look == nullptr || d->frame < 0) return out;
    const rw::Recording& r = *d->look;
    const rw::Frame& f = r.frames[static_cast<std::size_t>(d->frame)];
    const ui::Color asked = ui::Color::rgba(0.3f, 0.62f, 1, 1), taken = ui::Color::rgba(1, 0.72f, 0.22f, 1), planted = ui::Color::rgba(0.37f, 0.85f, 0.45f, 1), lifted = ui::Color::rgba(0.6f, 0.63f, 0.67f, 0.8f), aimed = ui::Color::rgba(0.88f, 0.48f, 0.95f, 1);
    if (const std::ptrdiff_t at = r.tick_of(static_cast<std::size_t>(d->frame)); at >= 0) {
        const rw::Tick& t = r.ticks[static_cast<std::size_t>(at)];
        const auto way = [&](std::span<const an::TrajectoryPoint> points, const ui::Color& c, float lift) {
            schema::Vec3 last = origin_of(f.root);
            last.y += lift;
            for (const an::TrajectoryPoint& p : points) {
                schema::Vec3 next = f.root.transform_point(an::qrotate(r.to_model, {p.position.x, 0, p.position.y}));
                next.y += lift;
                out.push_back({last, next, 3, c});
                ring(out, next, 0.05f, 2, c);
                last = next;
            }
        };
        if (t.matching) {
            way(std::span(t.asked.data(), t.asked_count), asked, 0.03f);
            way(t.path, taken, 0.02f);
        }
    }
    an::Pose model;
    r.pose(static_cast<std::size_t>(d->frame), model);
    if (model.empty()) return out;
    const auto place = [&](std::int32_t bone) { return f.root.transform_point(model[static_cast<std::size_t>(bone)].t); };
    for (std::size_t i = 0; i < 2; ++i) if (r.feet[i] >= 0) {
        schema::Vec3 ground = rw::under_foot(r, f, model, i);
        ground.y += 0.015f;
        const bool stands = f.contacts[i] > 0.5f;
        ring(out, ground, 0.12f, stands ? 4.0f : 1.0f, stands ? planted : lifted);
        // the one that stands is a target of three rings, so that its colour is not all that tells it
        if (stands) for (const float inner : {0.08f, 0.04f}) ring(out, ground, inner, 4.0f, planted);
    }
    for (std::uint32_t i = 0; i < f.target_count; ++i) {
        const an::SolverTarget& target = r.targets[f.first_target + i];
        cross(out, target.position, 0.06f, 2, aimed);
        if (target.bone >= 0) out.push_back({place(target.bone), target.position, 1, aimed});
    }
    if (!d->in_play) for (std::size_t b = 0; b < model.size(); ++b) if (r.parents[b] >= 0) out.push_back({place(static_cast<std::int32_t>(b)), place(r.parents[b]), 3, ui::Color::rgba(0.85f, 0.9f, 1, 1)});
    return out;
}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("anim.rewind.back", "Animation One Frame Back", "Animation", "F6", "pauses the play and draws its figures as they stood one frame earlier; answers with what was played there and why", {}, &cmd_back, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.forward", "Animation One Frame Forward", "Animation", "F7", "one frame on, up to the one the play stopped at", {}, &cmd_forward, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.cut_back", "Animation Previous Change", "Animation", "Shift+F6", "back to the last change of the figure's take", {}, &cmd_cut_back, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.cut_forward", "Animation Next Change", "Animation", "Shift+F7", "on to the next change of the figure's take", {}, &cmd_cut_forward, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.show", "Show Animation Tick", "Animation", "", "shows a tick of the last seconds: the take and its time, the best rows of its search with their costs, tags, layers, events and the solvers' targets", kShow, &cmd_show, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.live", "Animation Back to the Present", "Animation", "", "draws the play's figures as they stand now and puts an opened recording away; the play stays paused", {}, &cmd_live, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.get", "Animation Rewind", "Animation", "", "the figures whose last seconds are kept, and every change of the shown one's take with its cost, what it beat and why", {}, &cmd_get, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.watch", "Watch Figure", "Animation", "", "switches the recording of plays on or off, or keeps and shows one figure of the running play", kWatch, &cmd_watch, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.save", "Save Animation Recording", "Animation", "", "writes the shown figure's last seconds into an .animrewind file, which another editor and jage anim-rewind open without the project", kSave, &cmd_save, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.rewind.open", "Open Animation Recording", "Animation", "", "opens an .animrewind file in the Animation Rewind window", kOpen, &cmd_open, false, false, false, None);
