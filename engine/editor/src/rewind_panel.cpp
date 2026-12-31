// The Animation Rewind window: a figure's last seconds, what was played in them and why (manual chapter 32, "Rewind").
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "pose_views.hpp"
#include "rewind_desk.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/timeline.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;
namespace an = animation;
namespace rw = animation::rewind;
using Time = ui::Timeline::Time;

constexpr float kRefresh = 0.25f;  // seconds between two pictures of a running play
constexpr std::size_t kMostTakeRows = 64;
constexpr float kWide = 860;

std::string number(double v, int decimals) {
    if (std::fabs(v) < 0.5 * std::pow(10.0, -decimals)) v = 0;  // no "-0.00"
    char out[48];
    std::snprintf(out, sizeof out, "%.*f", decimals, v);
    return out;
}

class RewindPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "animrewind"; }
    bool holds_pointer(Session&) override { return timeline_.dragging(); }
    void tick(Session& s, ui::Element&, float dt) override {
        const RewindDesk& d = rewind_desk(s);
        if (d.revision != seen_) dirty = true;
        if (d.look != nullptr || !s.playing() || s.paused()) return;
        if ((waited_ += dt) < kRefresh) return;
        waited_ = 0;
        dirty = true;
    }
    void build(Session& s, ui::Element& root) override {
        RewindDesk& d = rewind_desk(s);
        seen_ = d.revision;
        build_bar(s, d, root);
        rw::Recording* r = d.look.get();
        if (r == nullptr) {
            const ecs::Entity figure = rewind_figure(s);
            if (figure.valid() && rw::snapshot(s.world()->id(), figure, now_, false) && !now_.ticks.empty()) r = &now_;
        }
        if (r == nullptr) {
            add_child(root, "Label", "animrewind-empty", "jage-hint",
                      !s.playing() ? "Play the scene: the last seconds of its figures are kept. F6 stops the play and goes one frame back, F7 goes one forward."
                      : d.keeps ? "No figure with an Animator has moved yet." : "The recording is off: switch Record on.");
            return;
        }
        build_timeline(s, *r, root);
        ui::Element& detail = wide_ ? add_child(root, "VisualElement", "animrewind-detail", "jage-rewind-detail jage-rewind-detail--wide") : add_child(root, "ScrollView", "animrewind-detail", "jage-rewind-detail");
        fill(s, *r, detail);
    }

private:
    static double place(const rw::Recording& r, std::uint64_t step, float alpha) { return r.at(step, alpha) + static_cast<double>(r.tick_seconds); }
    static Time time_of(double seconds) { return jage::core::saturate_cast<Time>(std::round(std::max(0.0, seconds) * 1e9)); }

    void build_bar(Session& s, RewindDesk& d, ui::Element& root) {
        ui::Element& bar = add_child(root, "VisualElement", "animrewind-bar", "jage-panelbar jage-rewind-bar");
        if (d.look != nullptr && !d.in_play) add_child(bar, "Label", "animrewind-figure", "jage-meta", d.look->figure + (d.file.empty() ? " (the play that ended)" : " (file)"));
        else if (s.world() != nullptr) {
            const std::vector<rw::Figure> figures = rw::figures(s.world()->id());
            const ecs::Entity shown = rewind_figure(s);
            ui::Element& pick = add_child(bar, "Dropdown", "animrewind-figure", "");
            std::string choices;
            std::size_t selected = 0;
            std::vector<std::uint64_t> ids;
            for (const rw::Figure& f : figures) {
                if (f.entity == shown) selected = ids.size();
                ids.push_back(f.entity.id());
                ui::append_choice(choices, f.name);
            }
            pick.set_attribute("choices", choices);
            pick.set_selected_index(selected);
            pick.on_change = [&s, ids](ui::Element& e) {
                if (e.selected_index() >= ids.size()) return;
                RewindDesk& desk = rewind_desk(s);
                const bool back = desk.look != nullptr;
                if (back) (void)s.run("anim.rewind.live");
                desk.figure = ids[e.selected_index()];
                ++desk.revision;
                std::string error;
                if (back) (void)rewind_look(s, error);
                s.touch("rewind");
            };
        }
        ui::Element& steps = add_child(bar, "VisualElement", "animrewind-steps", "jage-segment");
        const auto step = [&](const char* name, const char* command, Icon icon) {
            ui::Element& b = add_icon_button(steps, name, icon, command_tooltip(command), "jage-icon-btn--lg jage-seg");
            b.on_click = [this, &s, command](ui::Element&) { say(s, s.run(command)); };
        };
        step("animrewind-cut-back", "anim.rewind.cut_back", Icon::ChangeBack);
        step("animrewind-back", "anim.rewind.back", Icon::StepBack);
        step("animrewind-forward", "anim.rewind.forward", Icon::Step);
        step("animrewind-cut-forward", "anim.rewind.cut_forward", Icon::ChangeForward);
        segment_ends(steps);
        if (d.look != nullptr) {
            ui::Element& live = add_child(bar, "Button", "animrewind-live", "jage-row__button", d.in_play ? "Back to Now" : "Close");
            live.set_attribute("tooltip", command_tooltip("anim.rewind.live"));
            live.on_click = [this, &s](ui::Element&) { say(s, s.run("anim.rewind.live")); };
        }
        add_child(bar, "VisualElement", "", "jage-grow");
        ui::Element& keeps = add_child(bar, "Toggle", "animrewind-keeps", "", "Record");
        keeps.set_attribute("tooltip", "Keeps the last seconds of a play's figures. Off, nothing is kept and nothing is spent on it");
        keeps.set_checked(d.keeps);
        keeps.on_change = [this, &s](ui::Element& e) { say(s, s.run("anim.rewind.watch", Value(Object{{"keeps", Value(e.checked())}}))); };
        ui::Element& open = add_child(bar, "Button", "animrewind-open", "", "Open");
        open.set_attribute("tooltip", command_tooltip("anim.rewind.open"));
        open.on_click = [this, &s](ui::Element&) {
            static constexpr platform::FileFilter filters[] = {{"Animation recording", "animrewind"}};
            platform::FileDialogDesc ask{};
            ask.title = "Open Animation Recording";
            ask.filters = filters;
            ask_files(s, platform::FileDialogKind::Open, ask, [this](Session& to, const std::vector<std::string>& paths) { say(to, to.run("anim.rewind.open", Value(Object{{"path", Value(paths.front())}}))); });
        };
        ui::Element& save = add_child(bar, "Button", "animrewind-save", "", "Save");
        save.set_attribute("tooltip", command_tooltip("anim.rewind.save"));
        save.on_click = [this, &s](ui::Element&) { say(s, s.run("anim.rewind.save")); };
        if (!d.note.empty()) add_child(root, "Label", "animrewind-note", "jage-selectable jage-rewind-note", d.note);
    }
    // What a button did when it is not to be seen by itself: a refusal, or the file it wrote.
    void say(Session& s, const CommandResult& r) {
        when_answered(s, r, [this](Session& to, const CommandResult& answer) {
            RewindDesk& d = rewind_desk(to);
            const Value* file = answer.ok ? answer.value.find("file") : nullptr;
            d.note = !answer.ok ? answer.error : file != nullptr && answer.value.find("bytes") != nullptr ? "Saved " + file->as_string() : std::string();
            ++d.revision;
            dirty = true;
        });
    }

    void build_timeline(Session& s, const rw::Recording& r, ui::Element& root) {
        timeline_.duration = time_of(static_cast<double>(r.seconds()));
        timeline_.rows.clear();
        timeline_.markers.clear();
        timeline_.read_only = true;
        const Time end = timeline_.duration;
        // a row for every take in the order they came, then the graph's layers and the events
        std::vector<std::int32_t> takes;
        const auto row_of = [&](std::int32_t take) {
            const auto it = std::ranges::find(takes, take);
            if (it != takes.end()) return static_cast<std::size_t>(it - takes.begin());
            if (takes.size() == kMostTakeRows) return kMostTakeRows - 1;
            takes.push_back(take);
            timeline_.rows.push_back({rw::take_name(r, take), {}});
            return takes.size() - 1;
        };
        for (std::size_t i = 0; i < r.ticks.size();) {
            const rw::Tick& t = r.ticks[i];
            std::size_t next = i + 1;
            while (next < r.ticks.size() && !r.ticks[next].cut && r.ticks[next].take == t.take && r.ticks[next].matching == t.matching) ++next;
            const Time from = time_of(place(r, t.step, 0)), to = next < r.ticks.size() ? time_of(place(r, r.ticks[next].step, 0)) : end;
            if (t.matching && t.take >= 0) timeline_.rows[row_of(t.take)].items.push_back({from, to, rw::take_name(r, t.take), false});
            if (t.cut) timeline_.markers.push_back({from, from, t.matching ? rw::take_name(r, t.take) : std::string("the graph"), false});
            i = next;
        }
        for (std::size_t l = 0; l < std::min(r.layers.size(), rw::kLayers); ++l) {
            ui::TimelineRow row{r.layers[l].name, {}};
            for (std::size_t i = 0; i < r.ticks.size();) {
                const rw::Tick& t = r.ticks[i];
                std::size_t next = i + 1;
                const bool there = l < t.layer_count && !(l == 0 && t.matching);
                const std::int32_t plays = there ? t.layers[l].state : -1;
                while (next < r.ticks.size() && (l < r.ticks[next].layer_count && !(l == 0 && r.ticks[next].matching) ? r.ticks[next].layers[l].state : -1) == plays) ++next;
                if (plays >= 0 && static_cast<std::size_t>(plays) < r.layers[l].states.size())
                    row.items.push_back({time_of(place(r, t.step, 0)), next < r.ticks.size() ? time_of(place(r, r.ticks[next].step, 0)) : end, r.layers[l].states[static_cast<std::size_t>(plays)], false});
                i = next;
            }
            if (!row.items.empty()) timeline_.rows.push_back(std::move(row));
        }
        ui::TimelineRow events{"Events", {}};
        for (const rw::Tick& t : r.ticks) for (std::size_t e = 0; e < t.event_count; ++e) {
            const Time at = time_of(place(r, t.step, 1));
            events.items.push_back({at, at, t.events[e].name < r.events.size() ? r.events[t.events[e].name] : std::string(), false});
        }
        if (!events.items.empty()) timeline_.rows.push_back(std::move(events));
        const RewindDesk& d = rewind_desk(s);
        timeline_.playhead = d.look != nullptr && d.frame >= 0 ? playhead(r, d.frame) : end;
        const std::ptrdiff_t shown_tick = d.look != nullptr && d.frame >= 0 ? r.tick_of(static_cast<std::size_t>(d.frame)) : std::ssize(r.ticks) - 1;
        const auto playing = shown_tick >= 0 && r.ticks[static_cast<std::size_t>(shown_tick)].matching ? std::ranges::find(takes, r.ticks[static_cast<std::size_t>(shown_tick)].take) : takes.end();
        timeline_.focus = playing != takes.end() ? static_cast<std::size_t>(playing - takes.begin()) : SIZE_MAX;
        timeline_.format = [](Time t) { return number(static_cast<double>(t) / 1e9, 2) + " s"; };
        timeline_.scrub = [this, &s, &root](Time at) { seek(s, at, root); };
        timeline_.changed = [this, &s, &root](const ui::TimelineEdit& e) { if (e.op == ui::TimelineEdit::Op::Seek) { seek(s, e.at, root); dirty = true; } };
        ui::Element& box = add_child(root, "VisualElement", "animrewind-timeline", "");
        const int shown = static_cast<int>(std::clamp<std::size_t>(timeline_.rows.size(), 2, 7));
        box.set_inline_style("flex-direction: column; flex-shrink: 0; height: " + std::to_string(24 * (shown + 1)) + "px;");
        // beside each other where there is room, under each other in a narrow window
        box.on_geometry_changed = [this](ui::Element&, const ui::Rect&, const ui::Rect& now) {
            if (now.width <= 0 || (now.width >= kWide) == wide_) return;
            wide_ = !wide_;
            dirty = true;
        };
        timeline_.build(box, "animrewind-time");
    }
    static Time playhead(const rw::Recording& r, std::ptrdiff_t frame) {
        const rw::Frame& f = r.frames[static_cast<std::size_t>(frame)];
        return time_of(place(r, f.step, f.alpha));
    }
    // The frame nearest to a place of the time line; the first press stops a running play.
    void seek(Session& s, Time at, ui::Element& root) {
        std::string error;
        if (!rewind_look(s, error)) return;
        RewindDesk& d = rewind_desk(s);
        const rw::Recording& r = *d.look;
        const auto it = std::ranges::partition_point(r.frames, [&](const rw::Frame& f) { return time_of(place(r, f.step, f.alpha)) < at; });
        std::ptrdiff_t frame = it - r.frames.begin();
        if (frame > 0 && (it == r.frames.end() || playhead(r, frame) - at > at - playhead(r, frame - 1))) --frame;
        rewind_seek(s, frame);
        timeline_.playhead = playhead(r, d.frame);
        // the words follow the drag, the rest of the window waits for its end
        if (ui::Element* detail = root.find("animrewind-detail")) {
            detail->clear_children();
            fill(s, *d.look, *detail);
        }
    }

    void fill(Session& s, rw::Recording& r, ui::Element& root) {
        const RewindDesk& d = rewind_desk(s);
        const std::ptrdiff_t at = d.look != nullptr ? r.tick_of(static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, d.frame))) : std::ssize(r.ticks) - 1;
        if (at < 0) return;
        const std::size_t tick = static_cast<std::size_t>(at);
        rank_look(r, at);
        const rw::Tick& t = r.ticks[tick];
        if (picked_tick_ != t.step) picked_ = 0, picked_tick_ = t.step;

        ui::Element& words = add_child(root, wide_ ? "ScrollView" : "VisualElement", "animrewind-words", "jage-rewind-words");
        const std::vector<rw::Fact> facts = rw::describe(r, tick);
        const bool said = !facts.empty() && facts.front().label.empty();
        add_child(words, "Label", "animrewind-now", "jage-title jage-rewind-now", said ? facts.front().text : std::string("Nothing is played"));
        const auto fact = [&](const std::string& name, std::string_view label, std::string_view text) {
            ui::Element& row = add_child(words, "VisualElement", "", "jage-field jage-rewind-fact");
            add_child(row, "Label", "", "jage-field__label", label).set_attribute("tooltip", label);
            add_child(row, "Label", name, "jage-selectable jage-rewind-text", text);
        };
        for (std::size_t i = said ? 1 : 0; i < facts.size(); ++i) fact("animrewind-word-" + std::to_string(i), facts[i].label, facts[i].text);
        std::string where = "tick " + std::to_string(t.step);
        if (d.look == nullptr) where += ", now";
        else where += ", " + number(static_cast<double>(timeline_.duration - timeline_.playhead) / 1e9, 2) + " s before the end, frame " + std::to_string(d.frame + 1) + " of " + std::to_string(r.frames.size());
        fact("animrewind-where", "Shown", where);
        targets(r, d, fact);

        // a take is searched for every few ticks: between two searches the last one stands
        std::ptrdiff_t searched = at;
        while (searched > 0 && !r.ticks[static_cast<std::size_t>(searched)].searched && !r.ticks[static_cast<std::size_t>(searched)].cut) --searched;
        rank_look(r, searched);
        rows(r, r.ticks[static_cast<std::size_t>(searched)], add_child(root, "VisualElement", "", "jage-rewind-compared"));
        views(r, d, root);
    }
    void views(const rw::Recording& r, const RewindDesk& d, ui::Element& root) {
        bones_.clear();
        if (d.look != nullptr && d.frame >= 0) take_pose(r, static_cast<std::size_t>(d.frame), bones_);
        if (bones_.empty()) return;
        if (reach_of_ != d.look.get()) {
            // one size for all frames, so that the figure and not the scale moves
            reach_of_ = d.look.get();
            reach_ = pose_view_reach({});
            std::vector<PoseViewBone> one;
            for (std::size_t f = 0; f < r.frames.size(); ++f) { one.clear(); take_pose(r, f, one); reach_ = pose_view_reach(one, reach_); }
        }
        const rw::Frame& f = r.frames[static_cast<std::size_t>(d.frame)];
        ui::Element& view = add_child(root, "VisualElement", "animrewind-view", "jage-graph-canvas jage-rewind-view");
        view.set_attribute("tooltip", "The pose from its side and from the front. Green: the foot stands on the ground");
        view.on_paint = [this, feet = r.feet, planted = f.contacts](ui::Element& e, ui::DrawList& out, const ui::Rect&) {
            const ui::Rect box = e.box().world;
            out.push_clip(box);
            paint_pose_views(out, box, bones_, reach_, feet, planted);
            out.pop_clip();
        };
        for (const char* side : {"Side", "Front"}) {
            ui::Element& half = add_child(view, "VisualElement", "", "jage-rewind-side");
            add_child(half, "Label", "", "jage-meta", side);
        }
    }
    static void take_pose(const rw::Recording& r, std::size_t frame, std::vector<PoseViewBone>& out) {
        an::Pose model;
        r.pose(frame, model);
        for (std::size_t b = 0; b < model.size(); ++b) out.push_back({r.parents[b], model[b].t.x, model[b].t.y, model[b].t.z});
    }
    // The takes the search compared, a line each under fixed columns, and the chosen line in a sentence below.
    void rows(const rw::Recording& r, const rw::Tick& t, ui::Element& root) {
        const std::span<const rw::Ranked> ranked = r.rows_of(t);
        if (ranked.empty()) {
            if (t.matching) add_child(root, "Label", "animrewind-none", "jage-hint", "No search is kept for this moment.");
            return;
        }
        add_child(root, "Label", "animrewind-searched", "jage-meta jage-rewind-searched", "Compared in tick " + std::to_string(t.step));
        ui::Element& table = add_child(add_child(root, "ScrollView", "animrewind-rows", "jage-rewind-rows"), "VisualElement", "", "jage-rewind-table");
        float most = 0;
        for (const rw::Ranked& row : ranked) most = std::max({most, std::fabs(row.cost), std::fabs(row.pose), std::fabs(row.path), std::fabs(row.bias)});
        const int decimals = most >= 1000 ? 0 : most >= 100 ? 1 : most >= 10 ? 2 : 3;
        // what it came to stands before the parts of the cost, so that a narrow window still shows it
        const auto line = [&](std::string_view name, const std::string& style, std::string_view take, const std::string& at, const std::string& cost, const std::string& why, std::initializer_list<std::string> parts) -> ui::Element& {
            ui::Element& row = add_child(table, "VisualElement", name, "jage-row jage-rewind-row" + style);
            add_child(row, "Label", "", "jage-rewind-take", take).set_attribute("tooltip", take);
            add_child(row, "Label", "", "jage-rewind-figure", at);
            add_child(row, "Label", "", "jage-rewind-figure", cost);
            add_child(row, "Label", "", "jage-rewind-why", why).set_attribute("tooltip", why);
            for (const std::string& part : parts) add_child(row, "Label", "", "jage-rewind-figure", part);
            return row;
        };
        line("animrewind-head", " jage-rewind-head", "Take", "At", t.by_turn ? "Degrees" : "Cost", "Outcome", {"Pose", "Path", "Bias"});
        picked_ = std::min(picked_, ranked.size() - 1);
        for (std::size_t i = 0; i < ranked.size(); ++i) {
            const rw::Ranked& row = ranked[i];
            const bool open = row.refused == an::RowRefusal::None, chosen = open && i == 0;
            const auto figure = [&](float v) { return number(static_cast<double>(v), decimals); };
            ui::Element& shown = line("animrewind-row-" + std::to_string(i), std::string(i == picked_ ? " jage-row--selected" : "") + (chosen ? " jage-row--primary" : open ? "" : " jage-dim"), rw::take_name(r, row.take),
                                      number(static_cast<double>(row.time), 2) + " s", figure(row.cost), !open ? rw::refusal_text(r, row) : chosen ? (row.goes_on ? "plays on" : "chosen") : figure(row.cost - ranked[0].cost) + (t.by_turn ? " degrees farther off" : row.goes_on ? " more to go on" : " more"),
                                      {figure(row.pose), figure(row.path), figure(row.bias)});
            shown.on_click = [this, i](ui::Element&) { picked_ = i; dirty = true; };
        }
        add_child(root, "Label", "animrewind-picked", "jage-selectable jage-rewind-picked", rw::row_text(r, t, ranked[picked_]));
    }
    template <typename Fact> static void targets(const rw::Recording& r, const RewindDesk& d, const Fact& fact) {
        if (d.look == nullptr || d.frame < 0) return;
        const rw::Frame& f = r.frames[static_cast<std::size_t>(d.frame)];
        for (std::uint32_t i = 0; i < f.target_count; ++i) {
            const an::SolverTarget& target = r.targets[f.first_target + i];
            char text[200];
            std::snprintf(text, sizeof text, "%s%s%.2f %.2f %.2f, weight %.2f", target.bone >= 0 && static_cast<std::size_t>(target.bone) < r.bones.size() ? r.bones[static_cast<std::size_t>(target.bone)].c_str() : "",
                          target.bone >= 0 ? " to " : "", static_cast<double>(target.position.x), static_cast<double>(target.position.y), static_cast<double>(target.position.z), static_cast<double>(target.weight));
            fact("animrewind-target-" + std::to_string(i), rw::solver_text(target.kind), text);
        }
    }

    ui::Timeline timeline_;
    rw::Recording now_;
    std::vector<PoseViewBone> bones_;
    PoseViewReach reach_;
    const rw::Recording* reach_of_ = nullptr;
    std::size_t picked_ = 0;               // the row of the table that is told in full
    std::uint64_t picked_tick_ = 0;
    bool wide_ = false;
    std::uint64_t seen_ = 0;
    float waited_ = 0;
};

std::unique_ptr<Panel> make_rewind_panel() { return std::make_unique<RewindPanel>(); }
JAGE_EDITOR_PANEL(.id = "animrewind", .title = "Animation Rewind", .make = &make_rewind_panel, .menu_beside = "animtimeline", .chapter = 32);
}  // namespace
}  // namespace jage::editor
