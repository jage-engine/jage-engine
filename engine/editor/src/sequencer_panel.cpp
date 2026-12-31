#include "key_editor.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <utility>

#include "jage/core/saturate.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/sequencer/registry.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/timeline.hpp"

namespace jage::editor {
namespace {
namespace json = core::json;
using json::Array;
using json::Object;
using json::Value;
using ui::Element;
using Time = std::int64_t;
using Text = std::string_view;
using Edit = ui::TimelineEdit;
using Op = Edit::Op;
constexpr Time second = 1000000000;
constexpr auto none = SIZE_MAX;
constexpr Text channels[] = {"keys","position","rotation","scale","distance","fov","focus_distance","roll"};

const Value& get(const Value& v, Text name) {
    static const Value absent;
    const auto* field = v.find(name);
    return field ? *field : absent;
}
const auto& items(const Value& v, Text name) { return get(v, name).as_array(); }
const auto& text(const Value& v, Text name) { return get(v, name).as_string(); }
auto number(const Value& v, Text name) { return get(v, name).as_int(); }
Text clips_of(const Value& track) { return text(track,"type") == "subtitle" ? "cues" : "clips"; }
std::string seconds(Time at) { return json::shortest_number(static_cast<double>(at) / 1e9); }
Time ns(double seconds) { return core::saturate_cast<Time>(std::round(seconds * 1e9)); }

Element& bar(Element& parent) { return add_child(parent, "VisualElement", "", "jage-seq-bar"); }

template<class Fn>
Element& button(Element& parent, Text name, Text label, Fn fn) {
    auto& e = add_child(parent, "Button", "seq-" + std::string(name), "jage-seq-button", label);
    e.on_click = [fn = std::move(fn)](Element&) { fn(); };
    return e;
}

template<class Fn>
Element& input(Element& parent, Text name, Text value, Fn fn, Text style = "jage-seq-field") {
    auto& e = add_child(parent, "TextField", "seq-" + std::string(name), style, value);
    e.set_attribute("is-delayed", "true");
    e.on_change = [fn = std::move(fn)](Element& field) { fn(field.text()); };
    return e;
}

template<class Fn>
void choice(Element& parent, Text name, const std::vector<std::string>& values, Text current, Fn fn) {
    auto& e = add_child(parent, "Dropdown", "seq-" + std::string(name), "jage-seq-choice");
    std::string options;
    for (const auto& v : values) ui::append_choice(options, v);
    const auto it = std::ranges::find(values, current);
    e.set_attribute("choices", options);
    e.set_selected_index(it == values.end() ? 0 : static_cast<std::size_t>(it - values.begin()));
    e.on_change = [values, fn = std::move(fn)](Element& field) {
        if (field.selected_index() < values.size()) fn(values[field.selected_index()]);
    };
}

struct Lane {
    Time track = 0;
    std::string name;
    std::size_t clip = none;
    bool operator==(const Lane&) const = default;
};
struct Point {
    Lane lane;
    Value key;
};

const Value* find_track(const Value& doc, Time id) {
    const auto& tracks = items(doc, "tracks");
    const auto found = std::ranges::find_if(tracks, [id](const Value& v) { return number(v, "id") == id; });
    return found == tracks.end() ? nullptr : &*found;
}
const Value& owner(const Value& track, const Lane& lane) {
    const auto& clips = items(track, clips_of(track));
    return lane.clip < clips.size() ? clips[lane.clip] : track;
}
const Array& keys(const Value& track, const Lane& lane) { return items(owner(track, lane), lane.name); }

struct View final : CommandState {
    std::string path;
    Time start = 0, span = 0;
    std::uint64_t revision = 0;
};
View& view_of(Session& s) {
    auto& state = s.command_state("jage.sequence.view");
    if (!state) state = std::make_unique<View>();
    return static_cast<View&>(*state);
}
Time stored_span(const ui::Timeline& t) { return t.span() >= t.duration ? 0 : t.span(); }

CommandResult view_command(Session& s, const CommandArgs& a) {
    auto& v = view_of(s);
    const auto path = a.str("path", v.path);
    if (path.empty()) return CommandResult::fail("Open a sequence in the Sequencer panel or name it with path");
    for (Text name : {"start_ns", "span_ns", "zoom", "at_ns", "scroll"})
        if (const auto* given = a.get(name); given && !given->is_number()) return CommandResult::fail(std::string(name) + " must be a number");
    const auto got = s.run("sequence.get", Object{{"path", path}});
    if (!got.ok) return CommandResult::fail(got.error);
    ui::Timeline t;
    t.duration = std::max<Time>(0, number(get(got.value, "document"), "duration_ns"));
    if (path == v.path) t.show(v.start, v.span);
    if (a.flag("fit")) t.show(0, 0);
    if (a.get("start_ns") || a.get("span_ns"))
        t.show(a.get("start_ns") ? a.get("start_ns")->as_int() : t.start(), a.get("span_ns") ? a.get("span_ns")->as_int() : t.span());
    if (a.get("zoom")) {
        const auto factor = a.num("zoom");
        if (!(factor > 0) || !std::isfinite(factor)) return CommandResult::fail("zoom must be a positive factor");
        t.zoom(factor, a.get("at_ns") ? a.get("at_ns")->as_int() : t.start() + t.span() / 2);
    }
    if (a.get("scroll")) {
        const auto views = a.num("scroll");
        if (!std::isfinite(views)) return CommandResult::fail("scroll must be a finite number of views");
        t.scroll(core::saturate_cast<Time>(std::round(views * static_cast<double>(t.span()))));
    }
    if (path != v.path || t.start() != v.start || stored_span(t) != v.span) {
        v.path = path;
        v.start = t.start();
        v.span = stored_span(t);
        ++v.revision;
    }
    return CommandResult::success(Object{{"path", path}, {"duration_ns", t.duration}, {"start_ns", t.start()}, {"span_ns", t.span()}});
}

constexpr CommandParam kView[] = {
    {"path", "string", "Project path below assets ending in .sequence.json, default the one the Sequencer panel shows"},
    {"start_ns", "number", "First visible time in nanoseconds"},
    {"span_ns", "number", "Visible length in nanoseconds, 0 for the whole sequence"},
    {"zoom", "number", "Factor above 1 zooms in, below 1 zooms out"},
    {"at_ns", "number", "Time the zoom keeps in place, default the middle of the view"},
    {"scroll", "number", "Views to move, negative towards the start"},
    {"fit", "bool", "Show the whole sequence"}};
JAGE_EDITOR_COMMAND("sequence.view", "Sequencer View", "Sequencer", "",
                    "Read or set the Sequencer panel's visible time range: zoom, scroll or fit it inside the duration", kView,
                    &view_command, true, false, false, None);

class SequencerPanel final : public Panel {
public:
    Text id() const noexcept override { return "sequencer"; }
    void build(Session& s, Element& root) override;
    void tick(Session& s, Element& root, float) override;
    bool holds_pointer(Session&) override { return timeline.dragging(); }

private:
    ui::Timeline timeline;
    Value doc;
    std::string asset, path, director, binding, marker = "Marker", type = "subtitle", error, source;
    std::string sound_kind = "sound", snapshot_name;
    std::set<std::string> collapsed;
    std::vector<Lane> rows;
    std::vector<Point> clipboard;
    Lane current;
    std::size_t clip = none, key = none, mark = none;
    Time fps = 30;
    std::uint64_t seen = 0;
    double rate = 1;
    bool loop = false, snap = true, playing = false, opened = false;

    void fail(std::string issue) { error = std::move(issue); dirty = true; }
    Time snapped(Time time) const {
        if (!snap) return std::clamp<Time>(time, 0, timeline.duration);
        const auto frame = std::round(static_cast<double>(time) * static_cast<double>(fps) / 1e9);
        return std::clamp<Time>(core::saturate_cast<Time>(std::floor(frame * 1e9 / static_cast<double>(fps))), 0, timeline.duration);
    }
    std::string frame() const {
        return std::to_string(core::saturate_cast<Time>(std::round(static_cast<double>(timeline.playhead) * static_cast<double>(fps) / 1e9)));
    }
    void clear_pick() {
        key = clip = mark = none;
        timeline.selected.clear();
    }
    void close(Session& s) {
        if (opened) (void)s.run("sequence.preview", Object{{"op","stop"}});
        playing = opened = false;
    }
    void select_asset(Session& s, std::string file) {
        close(s);
        path = asset = std::move(file);
        state.set("path", path);
        director.clear();
        binding.clear();
        collapsed.clear();
        error.clear();
        current = {};
        clear_pick();
        timeline.playhead = 0;
        dirty = true;
    }
    // `then` hears the answer of an edit that went, now or once its file is written.
    void edit(Session& s, Text op, Value args = Object{}, std::function<void(const Value&)> then = {}) {
        args.set("path", path);
        dirty = true;
        when_answered(s, s.run("sequence." + std::string(op), args), [this, keep = op == "validate", then = std::move(then)](Session& to, const CommandResult& r) {
            dirty = true;
            if (!r.ok) { fail(r.error); return; }
            error.clear();
            if (!keep) close(to);
            if (then) then(r.value);
        });
    }
    void preview(Session& s, Text op, Time step = 0) {
        if (op == "stop") { close(s); timeline.playhead = 0; dirty = true; return; }
        if (!opened) {
            Value request(Object{{"op","open"},{"time_ns",timeline.playhead}});
            if (!director.empty()) request.set("director", director);
            else request.set("path", path);
            const auto open = s.run("sequence.preview", request);
            if (!open.ok) { fail(open.error); return; }
            if (path != text(open.value,"path")) {
                path = asset = text(open.value,"path");
                state.set("path", path);
                current = {};
                clear_pick();
            }
            opened = true;
        }
        Value args(Object{{"op",op}});
        if (op == "step") args.set("frames", step);
        if (op == "seek") args.set("time_ns", timeline.playhead);
        if (op == "play" || op == "pause") args.set("rate", rate);
        const auto result = s.run("sequence.preview", args);
        if (!result.ok) { fail(result.error); return; }
        playing = text(result.value,"state") == "playing";
        timeline.playhead = number(result.value,"time_ns");
        error.clear();
        dirty = true;
    }
    void seek(Session& s, Time at) {
        timeline.playhead = snapped(at);
        preview(s, "seek");
    }
    void toolbar(Session& s, Element& root);
    void tree(Session& s, Element& parent);
    void gesture(Session& s, const Edit& action);
    void inspector(Session& s, Element& pane);
    void add_clip(Session& s, const Value& track);
    void add_track(Session& s);
    void add_key(Session& s, const Value& track);
    void show_curve(Session& s, Element& pane, const Value& track);
    void patch_lane(Session& s, Lane lane, Array list);
    std::vector<Point> selection() const;
    void transfer(Session& s, const std::vector<Point>& points, Time offset, bool move);
};

void SequencerPanel::tick(Session& s, Element& root, float) {
    if (const auto& v = view_of(s); v.revision != seen && v.path == path && !timeline.dragging()) dirty = true;
    if (!opened || timeline.dragging()) return;
    const auto status = s.run("sequence.status");
    const auto& mode = text(status.value, "state");
    if (mode == "closed" || text(status.value,"path") != path) { playing = opened = false; return; }
    const Time t = number(status.value,"time_ns");
    if (playing && mode != "playing" && loop && timeline.duration > 0 &&
        (t == 0 || t == timeline.duration)) {
        close(s);
        timeline.playhead = rate < 0 ? timeline.duration : 0;
        preview(s, "play");
        return;
    }
    playing = mode == "playing";
    if (timeline.playhead == t) return;
    timeline.playhead = t;
    for (Text name : {"seq-time","seq-frame"}) {
        auto* e = root.find(name);
        if (e && !e->has_pseudo(ui::Pseudo::Focus)) e->set_text(name == "seq-frame" ? frame() : seconds(t));
    }
    root.mark_paint_dirty();
}

void SequencerPanel::toolbar(Session& s, Element& root) {
    auto& file = bar(root);
    input(file, "asset", asset, [this](const std::string& value) { asset = value; }, "jage-grow");
    button(file, "open", "Open", [this,&s] { select_asset(s, asset); });
    button(file, "project", "Project selection", [this,&s] { select_asset(s, s.asset_selection); });
    button(file, "new", "New", [this,&s] {
        when_answered(s, s.run("sequence.new", Object{{"path",asset},{"duration_ns",10 * second}}), [this,made = asset](Session& to, const CommandResult& r) {
            if (r.ok) select_asset(to, made);
            else { fail(r.error); dirty = true; }
        });
    });
    input(file, "director", director, [this,&s](const std::string& value) { close(s); director = value; });
    button(file, "use-director", "Director", [this,&s] {
        close(s);
        if (director.empty() && s.primary().valid()) director = s.primary().str();
        if (director.empty()) { fail("Select a director or enter its scene id"); return; }
        timeline.playhead = 0;
        preview(s, "pause");
    });
    if (doc.is_null()) return;
    auto& play = bar(root);
    button(play, "play", "Play", [this,&s] { preview(s, "play"); });
    button(play, "pause", "Pause", [this,&s] { preview(s, "pause"); });
    button(play, "stop", "Stop", [this,&s] { preview(s, "stop"); });
    button(play, "back", "<", [this,&s] { preview(s, "step", -1); });
    button(play, "forward", ">", [this,&s] { preview(s, "step", 1); });
    button(play, "loop", loop ? "Loop on" : "Loop off", [this] { loop = !loop; dirty = true; });
    button(play, "snap", snap ? "Snap on" : "Snap off", [this] { snap = !snap; dirty = true; });
    add_child(play,"Label","","jage-dim","s");
    input(play, "time", seconds(timeline.playhead), [this,&s](Text value) {
        double v = 0;
        if (json::read_number(value,v) && std::isfinite(v)) seek(s, ns(v));
        else fail("Enter a time in seconds");
    });
    add_child(play,"Label","","jage-dim","Frame");
    input(play, "frame", frame(), [this,&s](Text value) {
        double v = 0;
        if (json::read_number(value,v) && std::isfinite(v) && std::floor(v) == v)
            seek(s, core::saturate_cast<Time>(std::floor(v * 1e9 / static_cast<double>(fps))));
        else fail("Enter a whole frame");
    });
    add_child(play,"Label","","jage-dim","Rate");
    input(play, "rate", json::shortest_number(rate), [this,&s](Text value) {
        double v = 0;
        if (!json::read_number(value,v) || !std::isfinite(v)) { fail("Enter a numeric rate"); return; }
        rate = v;
        if (opened) preview(s, playing ? "play" : "pause");
    });
    button(play, "undo", "Undo", [this,&s] { edit(s,"undo",Object{},[this](const Value&) { clear_pick(); }); });
    button(play, "redo", "Redo", [this,&s] { edit(s,"redo",Object{},[this](const Value&) { clear_pick(); }); });
    auto& author = bar(root);
    input(author, "binding", binding, [this](const std::string& v) { binding = v; });
    button(author, "add-binding", "+ Binding", [this,&s] {
        edit(s,"binding.add",Object{{"value",Object{{"kind","scene"},{"name",binding}}}},[this](const Value&) { current = {}; clear_pick(); });
    });
    std::vector<std::string> types;
    for (const auto& t : sequencer::track_types.all()) types.emplace_back(t.name);
    choice(author,"types",types,type,[this](const std::string& t) { type = t; dirty = true; });
    button(author, "add-track", "+ Track", [this,&s] { add_track(s); });
    input(author, "marker", marker, [this](const std::string& v) { marker = v; });
    button(author, "add-marker", "+ Marker", [this,&s] {
        edit(s,"marker.add", Object{{"value",Object{{"name",marker},{"t",timeline.playhead}}}},[this](const Value&) { clear_pick(); });
    });
    button(author, "copy", "Copy", [this] { clipboard = selection(); dirty = true; });
    button(author, "paste", "Paste", [this,&s] {
        if (clipboard.empty()) { fail("Select and copy keys first"); return; }
        const auto first = std::ranges::min(clipboard, {}, [](const Point& p) { return number(p.key,"t"); });
        transfer(s, clipboard, timeline.playhead - number(first.key,"t"), false);
    });
    button(author, "check", "Validate", [this,&s] { edit(s,"validate"); });
}

void SequencerPanel::tree(Session& s, Element& parent) {
    rows.clear();
    timeline.rows.clear();
    timeline.markers.clear();
    timeline.focus = none;
    const auto& markers = items(doc, "markers");
    for (const auto& m : markers) {
        const auto at = number(m,"t");
        timeline.markers.push_back({at, at, text(m,"name")});
    }
    const auto add = [this](Lane lane, std::string label) -> ui::TimelineRow& {
        if (lane == current) timeline.focus = rows.size();
        rows.push_back(std::move(lane));
        return timeline.rows.emplace_back(ui::TimelineRow{std::move(label),{}});
    };
    const auto& tracks = items(doc,"tracks");
    std::map<std::string,std::vector<const Value*>> groups;
    for (const auto& track : tracks) groups[text(track,"target")].push_back(&track);
    const auto group = [&](const std::string& name) {
        auto& members = groups[name];
        std::stable_sort(members.begin(), members.end(), [](const Value* a, const Value* b) {
            const auto rank = [](const Value& t) { return t.find("order") ? number(t,"order") : INT64_MAX; };
            return rank(*a) < rank(*b);
        });
        for (const auto* track : members) {
            const auto id = number(*track,"id");
            const auto& kind = text(*track,"type");
            const auto label = (name.empty() ? "" : "    ") + kind + " " + std::to_string(id);
            auto& line = add({id,{}},label);
            const auto& clips = items(*track,clips_of(*track));
            for (const auto& entry : clips) {
                const auto at = number(entry,"start_ns");
                const auto end = entry.find("end_ns") ? number(entry,"end_ns") : at;
                std::string title = kind;
                for (Text field : {"term","action","name","camera","clip","sound"})
                    if (entry.find(field)) { title = text(entry,field); break; }
                line.items.push_back({at,end,title});
            }
            const auto append = [&](const Value& entry, std::size_t index) {
                for (Text field : channels) {
                    if (!entry.find(field)) continue;
                    auto& row = add({id,std::string(field),index}, "       " + std::string(field) +
                                    (index == none ? "" : " " + std::to_string(index + 1)));
                    const auto& values = items(entry,field);
                    for (const auto& k : values) {
                        const auto t = number(k,"t");
                        row.items.push_back({t,t,json::write(get(k,"v")),true});
                    }
                }
            };
            append(*track,none);
            for (std::size_t i = 0; i < clips.size(); ++i) append(clips[i],i);
        }
        groups.erase(name);
    };
    const auto& bindings = items(doc,"bindings");
    for (const auto& b : bindings) {
        const auto& name = text(b,"name");
        const bool folded = collapsed.contains(name);
        add({0,name},(folded ? "> " : "v ") + name);
        if (!folded) group(name);
        else groups.erase(name);
    }
    group("");
    while (!groups.empty()) group(std::string(groups.begin()->first));
    if (mark != none && mark < markers.size()) timeline.selected = {{none,mark}};
    else if (timeline.focus != none && (key != none || clip != none))
        timeline.selected = {{timeline.focus,key != none ? key : clip}};
    timeline.changed = [this,&s](const Edit& e) { gesture(s,e); };
    timeline.viewed = [this,&s] {
        auto& v = view_of(s);
        v.start = timeline.start();
        v.span = stored_span(timeline);
        seen = ++v.revision;
    };
    timeline.scrub = [this,&s,&parent](Time at) {
        if (snapped(at) != timeline.playhead) seek(s,at);
        parent.mark_paint_dirty();
    };
    timeline.format = [](Time t) { return seconds(t) + "s"; };
    timeline.build(parent, "seq-timeline");
}

std::vector<Point> SequencerPanel::selection() const {
    std::vector<Point> result;
    for (const auto& [r,i] : timeline.selected) {
        if (r >= rows.size()) continue;
        const auto& lane = rows[r];
        if (lane.name.empty() || !lane.track) continue;
        const auto* track = find_track(doc,lane.track);
        if (track && i < keys(*track,lane).size()) result.push_back({lane,keys(*track,lane)[i]});
    }
    return result;
}

void SequencerPanel::transfer(Session& s, const std::vector<Point>& points, Time offset, bool move) {
    struct Group { Lane lane; std::set<Time> taken; Array keys, remove; };
    std::vector<Group> groups;
    groups.reserve(points.size());
    const auto group = [&](const Lane& lane) -> Group* {
        for (auto& g : groups) if (g.lane == lane) return &g;
        const auto* track = find_track(doc,lane.track);
        if (!track || (lane.clip != none && lane.clip >= items(*track,clips_of(*track)).size())) return nullptr;
        const auto* values = owner(*track,lane).find(lane.name);
        if (!values || values->type() != json::Type::Array) return nullptr;
        auto& g = groups.emplace_back(Group{lane,{},{},{}});
        for (const auto& k : values->as_array()) g.taken.insert(number(k,"t"));
        return &g;
    };
    if (move) for (const auto& point : points) {
        auto* g = group(point.lane);
        const auto at = number(point.key,"t");
        if (!g || !g->taken.erase(at)) { fail("The selected keys changed"); return; }
        g->remove.emplace_back(at);
    }
    for (const auto& point : points) {
        auto* g = group(point.lane);
        if (!g) { fail("The destination track or key lane is missing"); return; }
        auto item = point.key;
        const auto at = number(item,"t");
        if (offset < -at || offset > timeline.duration - at) { fail("Keys must stay inside the sequence"); return; }
        if (!g->taken.insert(at + offset).second) { fail("A key already occupies the destination time"); return; }
        item.set("t",at + offset);
        g->keys.push_back(std::move(item));
    }
    if (groups.empty()) return;
    Value request;
    Array more;
    for (auto& g : groups) {
        Value lane(Object{{"track",g.lane.track},{"lane",g.lane.name},{"keys",std::move(g.keys)}});
        if (g.lane.clip != none) lane.set("clip",static_cast<Time>(g.lane.clip));
        if (!g.remove.empty()) lane.set("remove",std::move(g.remove));
        if (request.is_null()) request = std::move(lane);
        else more.push_back(std::move(lane));
    }
    if (!more.empty()) request.set("lanes",std::move(more));
    edit(s,"keys.set",std::move(request),[this](const Value&) { clear_pick(); });
}

void SequencerPanel::gesture(Session& s, const Edit& action) {
    dirty = true;
    if (action.op == Op::Seek) { seek(s,action.at); return; }
    key = clip = mark = none;
    if (action.op == Op::Box) {
        if (!timeline.selected.empty()) current = rows[timeline.selected.begin()->first];
        return;
    }
    if (action.row == none) {
        auto markers = items(doc,"markers");
        if (action.item >= markers.size()) { current = {}; return; }
        mark = action.item;
        marker = text(markers[mark],"name");
        if (action.op == Op::Move) {
            markers[mark].set("t", snapped(action.at));
            edit(s,"set",Object{{"value",Object{{"markers",std::move(markers)}}}},[this](const Value&) { clear_pick(); });
        }
        return;
    }
    if (action.row >= rows.size()) return;
    current = rows[action.row];
    if (!current.track) {
        binding = current.name;
        if (!collapsed.erase(binding)) collapsed.insert(binding);
        return;
    }
    const auto* track = find_track(doc,current.track);
    if (!track) return;
    binding = text(*track,"target");
    if (action.item == none) return;
    const auto t = snapped(action.at);
    if (!current.name.empty()) {
        if (action.op == Op::Move) {
            const auto& list = keys(*track,current);
            if (action.item < list.size()) transfer(s,selection(),t - number(list[action.item],"t"),true);
        } else if (timeline.selected.size() == 1) key = action.item;
        return;
    }
    const auto& list = items(*track,clips_of(*track));
    if (action.item >= list.size()) return;
    clip = action.item;
    if (action.op == Op::Select) return;
    const auto& c = list[clip];
    const auto start = number(c,"start_ns"), end = number(c,"end_ns");
    Value patch(Object{});
    if (action.op == Op::TrimEnd) patch.set("end_ns", t);
    else {
        patch.set("start_ns", t);
        if (action.op == Op::Move && c.find("end_ns")) {
            if (end - start > timeline.duration - t) { fail("Clip extends past the sequence end"); return; }
            patch.set("end_ns", t + (end - start));
        }
    }
    edit(s,"clip.set",Object{{"track",current.track},{"index",static_cast<Time>(clip)},{"value",patch}},[this](const Value&) { clear_pick(); });
}


void SequencerPanel::add_track(Session& s) {
    Value value(Object{{"type",type}});
    if (type == "transform" || type == "property" || type == "activation" || type == "animation" || type == "ui")
        value.set("target",binding);
    if (type == "property") value.set("path","Transform.position.x");
    if (type == "ui") { value.set("element","panel"); value.set("property","opacity"); }
    edit(s,"track.add",Object{{"value",value}},[this,target = binding](const Value& made) {
        collapsed.erase(target);
        current = {number(made,"track"),{}};
        clear_pick();
    });
}

void SequencerPanel::add_clip(Session& s, const Value& track) {
    const auto& kind = text(track,"type");
    const auto at = timeline.playhead;
    Value item(Object{{"start_ns",at}});
    if (kind != "wait" && kind != "action") item.set("end_ns",at + std::min(second,timeline.duration - at));
    if (kind == "subtitle") item.set("term","subtitle");
    if (kind == "camera") item.set("camera",binding);
    if (kind == "action") {
        item.set("action","signal");
        item.set("args", Object{{"name","signal"}});
    }
    if (kind == "wait") { item.set("condition","custom"); item.set("name","ready"); }
    if (kind == "sequence") item.set("sequence",source);
    if (kind == "animation") item.set("clip",source);
    if (kind == "audio") {
        item.set(sound_kind,source);
        if (sound_kind == "snapshot") item.set("name",snapshot_name);
    }
    if (kind == "activation" && text(track,"mode") == "spawn") item.set("prefab",source);
    const auto& list = items(track,clips_of(track));
    const auto place = static_cast<std::size_t>(std::ranges::count_if(list,[at](const Value& c) { return number(c,"start_ns") <= at; }));
    edit(s,"clip.add",Object{{"track",current.track},{"value",item}},[this,place,id = current.track](const Value&) {
        clear_pick();
        current = {id,{}};
        clip = place;
    });
}

void SequencerPanel::add_key(Session& s, const Value& track) {
    Lane lane = current;
    if (lane.name.empty()) lane.name = "keys";
    Value v(0);
    if (lane.name == "position") v = Array{0,0,0};
    if (lane.name == "scale") v = Array{1,1,1};
    if (lane.name == "rotation") v = Array{0,0,0,1};
    if (lane.name == "fov") v = 60;
    const auto& list = keys(track,lane);
    if (!list.empty()) v = get(list.front(),"v");
    const auto t = timeline.playhead;
    Value request(Object{{"track",lane.track},{"lane",lane.name},{"value",Object{{"t",t},{"v",v}}}});
    if (lane.clip != none) request.set("clip",static_cast<Time>(lane.clip));
    const auto place = static_cast<std::size_t>(std::ranges::count_if(list,[t](const Value& k) { return number(k,"t") < t; }));
    edit(s,"key.set",request,[this,place,lane](const Value&) {
        clear_pick();
        key = place;
        current = lane;
    });
}

void SequencerPanel::patch_lane(Session& s, Lane lane, Array list) {
    Value request(Object{{"track",lane.track},{"value",Object{{lane.name,std::move(list)}}}});
    if (lane.clip != none) request.set("index",static_cast<Time>(lane.clip));
    edit(s,lane.clip == none ? "track.set" : "clip.set",request,[this](const Value&) { clear_pick(); });
}

double component(const Value& value, std::size_t i) {
    return i < value.as_array().size() ? value.as_array()[i].as_double() : value.as_double();
}
void put(Value& key, Text name, std::size_t size, std::size_t index, double value) {
    if (!size) { key.set(name,value); return; }
    auto data = items(key,name);
    data.resize(size,Value(0));
    data[index] = value;
    key.set(name,std::move(data));
}

void SequencerPanel::show_curve(Session& s, Element& pane, const Value& track) {
    const Lane lane = current.name.empty() ? Lane{current.track,"keys"} : current;
    const auto& list = keys(track,lane);
    if (list.empty()) return;
    const auto width = items(list.front(),"v").size();
    const auto unit = std::max(1e-9,static_cast<double>(timeline.duration) / 1e9);
    const auto page = (key == none || key >= list.size() ? 0 : key / vfx::graph::kMaxCurveKeys) * vfx::graph::kMaxCurveKeys;
    const auto count = std::min(list.size() - page, vfx::graph::kMaxCurveKeys);
    for (std::size_t axis = 0; axis < std::max<std::size_t>(1,width); ++axis) {
        vfx::graph::PortValue series;
        series.form = vfx::graph::ValueForm::Curve;
        for (std::size_t i = page; i < page + count; ++i) {
            const auto& item = list[i];
            const auto& v = get(item,"v");
            series.curve.emplace_back(vfx::CurveKey{
                static_cast<float>(static_cast<double>(number(item,"t")) / (unit * 1e9)),
                static_cast<float>(v.type() == json::Type::Bool ? (v.as_bool() ? 1 : 0) : component(v,axis)),
                static_cast<float>(component(get(item,"in_slope"),axis) * unit),
                static_cast<float>(component(get(item,"out_slope"),axis) * unit)});
        }
        const auto id = std::string("seq-curve") + (width ? "-" + std::to_string(axis) : "");
        add_child(pane,"Label","","jage-dim",lane.name + (width ? " " + std::to_string(axis) : "") + " (0 to 1)");
        build_key_editor(pane,id,series,false,[this,&s,lane,axis,width,unit,page,old = series.curve](const vfx::graph::PortValue& updated) {
            const auto* t = find_track(doc,lane.track);
            if (!t) return;
            auto list = keys(*t,lane);
            if (page + old.size() > list.size()) return;
            Array result;
            const auto& curve = updated.curve;
            const bool boolean = get(list.front(),"v").type() == json::Type::Bool;
            std::size_t previous = 0;
            for (std::size_t i = 0; i < curve.size(); ++i) {
                const auto& p = curve[i];
                if (curve.size() < old.size() && previous < old.size() && p.time != old[previous].time) ++previous;
                const bool added = previous >= old.size() || (curve.size() > old.size() && p.time != old[previous].time);
                auto item = list[page + std::min(previous,old.size()-1)];
                const auto& before = old[std::min(previous,old.size()-1)];
                if (added || p.time != before.time) item.set("t",snapped(ns(static_cast<double>(p.time) * unit)));
                if (added || p.value != before.value) {
                    if (boolean) item.set("v",p.value >= 0.5f);
                    else put(item,"v",width,axis,static_cast<double>(p.value));
                }
                if (!boolean && p.in_tangent != before.in_tangent) put(item,"in_slope",width,axis,static_cast<double>(p.in_tangent) / unit);
                if (!boolean && p.out_tangent != before.out_tangent) put(item,"out_slope",width,axis,static_cast<double>(p.out_tangent) / unit);
                if (!added) ++previous;
                result.push_back(std::move(item));
            }
            const auto start = list.begin() + static_cast<std::ptrdiff_t>(page);
            list.erase(start,start + static_cast<std::ptrdiff_t>(old.size()));
            list.insert(list.begin() + static_cast<std::ptrdiff_t>(page),result.begin(),result.end());
            patch_lane(s,lane,std::move(list));
        });
    }
}

using Change = std::function<void(const std::string&, const Value&)>;
void fields(Element& parent, const Value& object, std::initializer_list<Text> names,
            const Change& write, const std::function<void(std::string)>& reject, const std::string& prefix = "field-") {
    for (Text name : names) {
        const auto& value = get(object,name == "camera_settings" ? "camera" : name);
        auto& row = bar(parent);
        add_child(row,"Label","","jage-seq-label",name);
        const auto key = std::string(name);
        const bool raw = value.type() == json::Type::String || (value.is_null() && !name.ends_with("_ns") &&
            name != "t" && name != "v" && name != "frame_rate" && name != "step" && name != "master" &&
            name != "mirror" && name != "volume" && name != "in_slope" && name != "out_slope" && name != "bindings" &&
            name != "args" && name != "camera_settings" && name != "letterbox" && name != "order");
        const auto shown = raw || value.is_null() ? value.as_string() : json::write(value);
        input(row,prefix + key,shown,[key,write,reject,raw](const std::string& next) {
            Value result;
            json::ParseError parse;
            if (raw && !next.empty()) result = next;
            else if (!next.empty() && !json::parse(next,result,parse)) { reject("Invalid value for " + key); return; }
            write(key,result);
        },"jage-grow");
    }
}

void SequencerPanel::inspector(Session& s, Element& pane) {
    const auto reject = [this](const std::string& message) { fail(message); };
    const auto title = [&pane](Text name) { add_child(pane,"Label","","jage-seq-heading",name); };
    const auto& markers = items(doc,"markers");
    const auto* t = find_track(doc,current.track);
    if (mark < markers.size()) {
        title("Marker");
        fields(pane,markers[mark],{"name","t"},[this,&s](const std::string& name, const Value& v) {
            auto values = items(doc,"markers");
            if (mark >= values.size()) return;
            values[mark].set(name,v);
            edit(s,"set",Object{{"value",Object{{"markers",std::move(values)}}}},[this](const Value&) { clear_pick(); });
        },reject);
        button(pane,"delete-marker","Remove marker",[this,&s] {
            edit(s,"marker.remove",Object{{"index",static_cast<Time>(mark)}},[this](const Value&) { clear_pick(); });
        });
    } else if (t) {
        const auto id = current.track;
        const auto& kind = text(*t,"type");
        const auto* descriptor = sequencer::track_types.find(kind);
        title(descriptor ? descriptor->description : kind);
        const auto& list = items(*t,clips_of(*t));
        const auto& points = keys(*t,current);
        const auto change = [this,&s,id](const std::string& field, const Value& v) {
            edit(s,"track.set",Object{{"track",id},{"value",Object{{field,v}}}});
        };
        if (key < points.size()) {
            title("Key");
            fields(pane,points[key],{"t","v","ease","step","in_slope","out_slope"},[this,&s](const std::string& name,const Value& v) {
                const auto* track = find_track(doc,current.track);
                if (!track) return;
                auto values = keys(*track,current);
                if (key >= values.size()) return;
                if (v.is_null()) values[key].erase(name);
                else values[key].set(name,v);
                patch_lane(s,current,std::move(values));
            },reject);
            button(pane,"delete-key","Remove key",[this,&s,time = number(points[key],"t")] {
                Value args(Object{{"track",current.track},{"t",time},{"lane",current.name}});
                if (current.clip != none) args.set("clip",static_cast<Time>(current.clip));
                edit(s,"key.remove",args,[this](const Value&) { clear_pick(); });
            });
        } else if (clip < list.size()) {
            const auto& item = list[clip];
            const auto patch = [this,&s,id,index = clip](const std::string& name,const Value& v) {
                edit(s,"clip.set",Object{{"track",id},{"index",static_cast<Time>(index)},{"value",Object{{name,v}}}});
            };
            auto& actions = bar(pane);
            button(actions,"split","Split at playhead",[this,&s,id] {
                edit(s,"clip.split",Object{{"track",id},{"index",static_cast<Time>(clip)},{"t",timeline.playhead}},[this](const Value&) { clear_pick(); });
            });
            button(actions,"delete-clip","Remove",[this,&s,id] {
                edit(s,"clip.remove",Object{{"track",id},{"index",static_cast<Time>(clip)}},[this](const Value&) { clear_pick(); });
            });
            fields(pane,item,{"start_ns","end_ns","ease"},patch,reject);
            if (kind == "subtitle") fields(pane,item,{"term","speaker"},patch,reject);
            if (kind == "camera") fields(pane,item,{"camera"},patch,reject);
            if (kind == "wait") fields(pane,item,{"condition","name","binding","timeout_ns"},patch,reject);
            if (kind == "activation") fields(pane,item,{"prefab"},patch,reject);
            if (kind == "sequence") fields(pane,item,{"sequence","bindings","offset_ns"},patch,reject);
            if (kind == "animation") fields(pane,item,{"clip","mirror","root_motion"},patch,reject);
            if (kind == "audio") {
                for (Text field : {"sound","group","music","snapshot","clip"})
                    if (item.find(field)) fields(pane,item,{field},patch,reject);
                if (item.find("snapshot")) fields(pane,item,{"name"},patch,reject);
                fields(pane,item,{"offset_ns","fade_ns","volume","master"},patch,reject);
            }
            if (kind == "action") {
                std::vector<std::string> registered;
                for (const auto& a : sequencer::actions()) registered.push_back(a->name);
                choice(pane,"registered",registered,text(item,"action"),[this,&s,id,index = clip](const std::string& name) {
                    const auto decl = sequencer::find_action(name);
                    if (!decl) { fail("Action is no longer registered"); return; }
                    Value args(Object{});
                    for (const auto& p : decl->parameters) if (!p.fallback.is_null()) args.set(p.name,p.fallback);
                    if (name == "signal") args.set("name","signal");
                    edit(s,"clip.set",Object{{"track",id},{"index",static_cast<Time>(index)},
                                              {"value",Object{{"action",name},{"args",args}}}});
                });
                fields(pane,item,{"action","on_seek","on_skip"},patch,reject);
                const auto action = sequencer::find_action(text(item,"action"));
                if (action) {
                    const auto& args = get(item,"args");
                    for (const auto& p : action->parameters) {
                        auto& row = bar(pane);
                        add_child(row,"Label","","jage-seq-label",p.name).set_attribute("tooltip",p.doc);
                        const auto& value = args.find(p.name) ? get(args,p.name) : p.fallback;
                        const bool string = p.kind == schema::Kind::StringId || p.kind == schema::Kind::Enum ||
                                            p.kind == schema::Kind::EntityRef || p.kind == schema::Kind::AssetRef;
                        const auto shown = string || value.is_null() ? value.as_string() : json::write(value);
                        const auto update = [this,patch,name = p.name,string,args,action](const std::string& next) {
                            Value v, bound;
                            json::ParseError parse;
                            if (string) v = next;
                            else if (!json::parse(next,v,parse)) { fail("Invalid argument " + name); return; }
                            auto changed = args;
                            changed.set(name,v);
                            std::string issue;
                            const bool incomplete = std::ranges::any_of(action->parameters, [&](const auto& field) {
                                return field.fallback.is_null() && !changed.find(field.name);
                            });
                            if (!incomplete && !sequencer::bind_arguments(*action,changed,bound,issue)) { fail(issue); return; }
                            patch("args",changed);
                        };
                        if (p.choices.empty()) input(row,"arg-" + p.name,shown,update,"jage-grow");
                        else choice(row,"arg-" + p.name,p.choices,shown,update);
                    }
                }
                fields(pane,item,{"args"},patch,reject);
            }
        } else {
            fields(pane,*t,{"target","after","order"},change,reject);
            if (kind == "transform") fields(pane,*t,{"path","orient"},change,reject);
            if (kind == "property") fields(pane,*t,{"path"},change,reject);
            if (kind == "activation") fields(pane,*t,{"mode"},change,reject);
            if (kind == "audio") fields(pane,*t,{"bus"},change,reject);
            if (kind == "ui") fields(pane,*t,{"element","property"},change,reject);
            button(pane,"delete-track","Remove track",[this,&s,id] {
                edit(s,"track.remove",Object{{"track",id}},[this](const Value&) { clear_pick(); current = {}; });
            });
        }
        if (kind != "transform" && kind != "ui" && kind != "property") {
            if (kind == "audio") {
                auto& picker = bar(pane);
                choice(picker,"audio-source",{"sound","group","music","snapshot"},sound_kind,
                       [this](const std::string& value) { sound_kind = value; dirty = true; });
                if (sound_kind == "snapshot")
                    input(picker,"snapshot-name",snapshot_name,[this](const std::string& v) { snapshot_name = v; });
            }
            if (kind == "sequence" || kind == "audio" || kind == "animation" || (kind == "activation" && text(*t,"mode") == "spawn")) {
                add_child(pane,"Label","","jage-dim","Asset id");
                input(pane,"source",source,[this](const std::string& v) { source = v; },"jage-seq-source");
            }
            auto& row = bar(pane);
            button(row,"add-clip","+ Clip",[this,&s,t] { add_clip(s,*t); });
            if (kind == "camera") button(row,"shot","Shot from view",[this,&s,id] {
                const auto start = timeline.playhead;
                edit(s,"shot.from_view",Object{{"director",director},{"name",binding},{"track",id},{"t",start},
                        {"end_ns",start + std::min(second,timeline.duration - start)}});
            });
        }
        if (kind == "transform" || kind == "property" || kind == "ui" || kind == "audio" ||
            (kind == "camera" && (clip < list.size() || current.clip < list.size()))) {
            auto& row = bar(pane);
            if (kind == "transform" || kind == "camera") {
                const bool lens = kind == "camera";
                const std::vector<std::string> options = lens ? std::vector<std::string>{"fov","focus_distance","roll"} :
                                                               std::vector<std::string>{"position","rotation","scale","distance"};
                const auto index = lens ? (clip != none ? clip : current.clip) : none;
                choice(row,"lane",options,current.name,[this,index](const std::string& v) {
                    clear_pick();
                    current = {current.track,v,index};
                    dirty = true;
                });
            }
            button(row,"add-key","+ Key",[this,&s,t,kind] {
                if (current.name.empty() && kind == "camera") current = {current.track,"fov",clip};
                if (current.name.empty() && kind == "transform") current.name = "position";
                add_key(s,*t);
            });
            if (kind == "property") button(row,"capture","Capture",[this,&s,id] {
                edit(s,"key.capture",Object{{"track",id},{"id",s.primary().str()},{"t",timeline.playhead}});
            });
            button(row,"all-keys","All keys",[this,id] {
                clear_pick();
                if (current.name.empty()) current = {id,"keys"};
                for (std::size_t i = 0; i < rows.size(); ++i)
                    if (rows[i] == current)
                        for (std::size_t j = 0; j < timeline.rows[i].items.size(); ++j) timeline.selected.emplace(i,j);
                dirty = true;
            });
            show_curve(s,pane,*t);
        }
    } else if (!current.name.empty()) {
        const auto& bindings = items(doc,"bindings");
        for (const auto& entry : bindings) {
            if (text(entry,"name") != current.name) continue;
            title("Binding");
            fields(pane,entry,{"kind","prefab"},[this,&s](const std::string& name,const Value& v) {
                edit(s,"binding.set",Object{{"name",current.name},{"value",Object{{name,v}}}});
            },reject);
            button(pane,"bind","Bind selected entity",[this,&s] {
                edit(s,"director.bind",Object{{"name",current.name},{"director",director},{"id",s.primary().str()}});
            });
            button(pane,"delete-binding","Remove binding",[this,&s] {
                edit(s,"binding.remove",Object{{"name",current.name}},[this](const Value&) { current = {}; });
            });
        }
    }
    title("Sequence");
    fields(pane,doc,{"duration_ns","frame_rate","time","clock","hold_frame","letterbox","camera_settings"},
           [this,&s](const std::string& name,const Value& value) {
               edit(s,"set",Object{{"value",Object{{name == "camera_settings" ? "camera" : name,value}}}});
           },reject);
}

void SequencerPanel::build(Session& s, Element& root) {
    if (path.empty() && !text(state,"path").empty()) path = asset = text(state,"path");
    if (path.empty() && asset.empty()) asset = s.asset_selection.ends_with(".sequence.json") ? s.asset_selection : "opening.sequence.json";
    doc = {};
    Array issues;
    if (!path.empty()) {
        auto result = s.run("sequence.get",Object{{"path",path}});
        if (!result.ok) error = result.error;
        else {
            doc = get(result.value,"document");
            issues = items(result.value,"issues");
            fps = std::max<Time>(1,number(doc,"frame_rate"));
            timeline.duration = std::max<Time>(0,number(doc,"duration_ns"));
            timeline.playhead = std::min(timeline.duration,timeline.playhead);
            auto& v = view_of(s);
            if (v.path != path) {
                v.path = path;
                v.start = v.span = 0;
            }
            timeline.show(v.start,v.span);
            v.start = timeline.start();
            v.span = stored_span(timeline);
            seen = v.revision;
        }
    }
    toolbar(s,root);
    if (!error.empty()) add_child(root,"Label","seq-error","jage-seq-error",error);
    if (doc.is_null()) {
        add_child(root,"Label","","jage-seq-heading","Select a sequence in Project or enter a path under assets.");
        return;
    }
    auto& body = add_child(root,"VisualElement","","jage-seq-body");
    auto& left = add_child(body,"VisualElement","","jage-seq-tree");
    tree(s,left);
    auto& pane = add_child(body,"ScrollView","seq-inspector","jage-seq-inspector");
    add_child(pane,"Label","","jage-seq-heading","Issues (" + std::to_string(issues.size()) + ")");
    for (std::size_t i = 0; i < issues.size(); ++i)
        add_child(pane,"Label","seq-issue-" + std::to_string(i),"jage-seq-error",issues[i].as_string());
    inspector(s,pane);
}
}  // namespace

std::unique_ptr<Panel> make_sequencer_panel() { return std::make_unique<SequencerPanel>(); }
}  // namespace jage::editor
