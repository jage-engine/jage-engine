// A recording in words and as a file (manual chapter 32, "Rewind").
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage/animation/rewind.hpp"

namespace jage::animation::rewind {

float Recording::seconds() const noexcept { return ticks.empty() ? 0.0f : static_cast<float>(ticks.back().step - ticks.front().step + 1) * tick_seconds; }

double Recording::at(std::uint64_t step, float alpha) const noexcept {
    const std::uint64_t first = !ticks.empty() ? ticks.front().step : !frames.empty() ? frames.front().step : 0;
    const double steps = step >= first ? static_cast<double>(step - first) : -static_cast<double>(first - step);
    // a frame shows the way from the tick before to its own
    return (steps + static_cast<double>(alpha) - 1) * static_cast<double>(tick_seconds);
}

void Recording::pose(std::size_t frame, Pose& model) const {
    model.clear();
    const std::size_t n = bones.size();
    if (frame >= frames.size() || (frame + 1) * n > placed.size()) return;
    const Frame& f = frames[frame];
    model.resize(n);
    for (std::size_t b = 0; b < n; ++b) {
        const Placed& p = placed[frame * n + b];
        model[b] = {p.t, p.r, f.scales && f.first_scale + b < scales.size() ? scales[f.first_scale + b] : f.scale};
    }
}

std::ptrdiff_t Recording::tick_of(std::size_t frame) const noexcept {
    if (frame >= frames.size()) return -1;
    const auto it = std::upper_bound(ticks.begin(), ticks.end(), frames[frame].step, [](std::uint64_t step, const Tick& t) { return step < t.step; });
    return it - ticks.begin() - 1;
}

std::ptrdiff_t Recording::frame_of(std::uint64_t step) const noexcept {
    const auto it = std::upper_bound(frames.begin(), frames.end(), step, [](std::uint64_t s, const Frame& f) { return s < f.step; });
    return it != frames.begin() ? it - frames.begin() - 1 : frames.empty() ? -1 : 0;
}

std::span<const Ranked> Recording::rows_of(const Tick& t) const noexcept {
    return static_cast<std::size_t>(t.first_row) + t.row_count <= rows.size() ? std::span<const Ranked>(rows).subspan(t.first_row, t.row_count) : std::span<const Ranked>{};
}

Vec3 under_foot(const Recording& r, const Frame& f, const Pose& model, std::size_t side) {
    const std::int32_t bone = side < 2 ? r.feet[side] : -1;
    if (bone < 0 || static_cast<std::size_t>(bone) >= model.size()) return f.root.transform_point({});
    const Bone& foot = model[static_cast<std::size_t>(bone)];
    std::array<Vec3, 2> at{};
    for (std::size_t i = 0; i < 2; ++i) {
        const Vec3 v = r.soles[side][i], turned = qrotate(foot.r, {v.x * foot.s.x, v.y * foot.s.y, v.z * foot.s.z});
        at[i] = {foot.t.x + turned.x, foot.t.y + turned.y, foot.t.z + turned.z};
    }
    return f.root.transform_point({(at[0].x + at[1].x) / 2, f.ground[side], (at[0].z + at[1].z) / 2});
}

std::ptrdiff_t Recording::change_of(std::size_t tick) const noexcept {
    auto at = static_cast<std::ptrdiff_t>(std::min(tick + 1, ticks.size())) - 1;
    while (at >= 0 && !ticks[static_cast<std::size_t>(at)].cut) --at;
    return at;
}

namespace {
bool rank_one(Recording& r, std::size_t index) {
    Tick& t = r.ticks[index];
    if (t.ranked) return true;
    if (!t.searched || t.database < 0 || static_cast<std::size_t>(t.database) >= r.databases.size()) return false;
    const PoseDatabase& db = *r.databases[static_cast<std::size_t>(t.database)];
    const std::int32_t first = r.first_take[static_cast<std::size_t>(t.database)];
    std::array<float, kFeatureDim> query{};
    build_pose_query(db, t.from_frame, std::span<const TrajectoryPoint>(t.asked.data(), t.asked_count), query);
    PoseSearchParams sp;
    sp.pose_weight = t.pose_weight;
    sp.trajectory_weight = t.trajectory_weight;
    sp.continuing_bias = t.continuing_bias;
    sp.tag_mask = t.tags;
    sp.playing_tags = t.playing_tags;
    sp.kind_tags = t.kind_tags;
    sp.kinds_only = t.kinds_only;
    sp.from_start = t.from_start;
    sp.asked_turn = t.asked_turn;
    sp.current_clip = t.from_take >= 0 ? t.from_take - first : -1;
    sp.current_frame = t.from_frame;
    sp.run_out = t.run_out;
    const SearchReport report = explain_pose_search(db, query, sp);
    t.by_turn = report.by_turn;
    t.other_kind = report.other_kind;
    t.first_row = static_cast<std::uint32_t>(r.rows.size());
    std::size_t open = 0, left_out = 0;
    for (const RankedRow& row : report.rows) {
        std::size_t& count = row.refused == RowRefusal::None ? open : left_out;
        if (!row.goes_on && count >= (row.refused == RowRefusal::None ? kOpenRows : kLeftOutRows)) continue;
        ++count;
        r.rows.push_back({row.clip + first, db.frames[static_cast<std::size_t>(row.frame)].time, row.cost, row.pose, row.path, row.bias, row.refused, row.goes_on});
    }
    t.row_count = static_cast<std::uint32_t>(r.rows.size()) - t.first_row;
    t.ranked = true;
    return true;
}
}  // namespace

bool rank(Recording& r, std::size_t index) {
    if (index >= r.ticks.size()) return false;
    if (const std::ptrdiff_t change = r.change_of(index); change >= 0) (void)rank_one(r, static_cast<std::size_t>(change));
    return rank_one(r, index);
}
void rank_all(Recording& r) { for (std::size_t i = 0; i < r.ticks.size(); ++i) (void)rank(r, i); }
void rank_cuts(Recording& r) { for (std::size_t i = 0; i < r.ticks.size(); ++i) if (r.ticks[i].cut) (void)rank(r, i); }

namespace {

std::string number(float v) {
    if (std::abs(v) < 0.0005f) return "0";
    char text[32];
    std::snprintf(text, sizeof text, std::abs(v) < 0.0995f ? "%.3f" : "%.2f", static_cast<double>(v));
    return text;
}
std::string degrees(float v) {
    char text[32];
    std::snprintf(text, sizeof text, "%.0f", static_cast<double>(v));
    return std::strcmp(text, "-0") == 0 ? "0" : text;
}
std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
    return out;
}
std::string state_name(const Recording& r, std::size_t layer, std::int32_t state) {
    if (state < 0) return "no state";
    if (layer < r.layers.size() && static_cast<std::size_t>(state) < r.layers[layer].states.size()) return r.layers[layer].states[static_cast<std::size_t>(state)];
    return "state " + std::to_string(state);
}
std::string modifier_name(const Recording& r, const ModifierSeen& s) { return s.name < r.modifiers.size() ? r.modifiers[s.name] : std::string(); }
std::string layer_name(const Recording& r, std::size_t layer) { return layer < r.layers.size() && !r.layers[layer].name.empty() ? r.layers[layer].name : "Layer " + std::to_string(layer); }

const Ranked* row_that_goes_on(const Recording& r, const Tick& t) {
    for (const Ranked& row : r.rows_of(t)) if (row.goes_on) return &row;
    return nullptr;
}
const Ranked* row_chosen(const Recording& r, const Tick& t) {
    for (const Ranked& row : r.rows_of(t)) if (row.refused == RowRefusal::None && row.take == t.take && (t.cut ? !row.goes_on : true)) return &row;
    return nullptr;
}
std::string from_tick(const Tick& t) { return "from tick " + std::to_string(t.step) + " on"; }

std::string own_tags(const Recording& r, std::int32_t take) { return tag_names(r, take, take >= 0 && static_cast<std::size_t>(take) < r.takes.size() ? r.takes[static_cast<std::size_t>(take)].tags : 0); }

std::string what_was_cut(const Recording& r, const Tick& t, bool was_matching) {
    if (!t.matching) return "the graph plays the base layer " + from_tick(t);
    const std::string name = take_name(r, t.take);
    const std::string cost = t.by_turn ? degrees(t.cost) + " degrees off the turn asked for" : "cost " + number(t.cost);
    if (t.from_take < 0 || !was_matching) return name + ", " + cost + ", " + from_tick(t);
    const Ranked* old = row_that_goes_on(r, t);
    const std::string beaten = old != nullptr && !t.by_turn ? ", " + number(old->cost) : "";
    if (t.take == t.from_take) return name + " anew at " + number(t.time) + " s, " + cost + ", instead of going on at " + number(t.from_time) + " s" + beaten + ", " + from_tick(t);
    return name + ", " + cost + ", instead of " + take_name(r, t.from_take) + beaten + ", " + from_tick(t);
}

std::string why_it_was_cut(const Recording& r, const Tick& t, bool was_matching) {
    if (!t.matching) return "The pose search was switched off or gave way to a distance state.";
    std::string why;
    const std::string old_name = take_name(r, t.from_take);
    const Ranked *old = row_that_goes_on(r, t), *now = row_chosen(r, t);
    if (t.from_take < 0 || !was_matching) why = "No take played before.";
    else if (t.run_out) why = old_name + " had come to its end.";
    else if (t.by_turn) why = "It turns nearest to the " + degrees(t.asked_turn) + " degrees asked for.";
    else if (old != nullptr && old->refused == RowRefusal::Tags) why = old_name + " has " + own_tags(r, old->take) + ", asked for was " + tag_names(r, t.take, t.tags) + ".";
    else if (old != nullptr && old->refused != RowRefusal::None) why = old_name + " could not go on: " + refusal_text(r, *old) + ".";
    else if (old != nullptr && now != nullptr) {
        const float path = old->path - now->path, pose = old->pose - now->pose, bias = old->bias - now->bias;
        if (path >= pose && path >= bias) why = "Its path fits better, " + number(now->path) + " against " + number(old->path) + ".";
        else if (pose >= bias) why = "Its pose lies nearer, " + number(now->pose) + " against " + number(old->pose) + ".";
        else why = "Its row's bias prefers it, " + number(now->bias) + " against " + number(old->bias) + ".";
    }
    if (t.other_kind) why += std::string(why.empty() ? "" : " ") + "No row of the kind asked for fitted.";
    if (!t.by_turn) for (const Ranked& row : r.rows_of(t))
        if (row.refused != RowRefusal::None && !row.goes_on && row.cost < t.cost) {
            why += std::string(why.empty() ? "" : " ") + take_name(r, row.take) + " would have cost " + number(row.cost) + " but was left out: " + refusal_text(r, row) + ".";
            break;
        }
    return why;
}

}  // namespace

std::string take_name(const Recording& r, std::int32_t take) {
    if (take < 0) return "no take";
    if (static_cast<std::size_t>(take) < r.takes.size() && !r.takes[static_cast<std::size_t>(take)].name.empty()) return r.takes[static_cast<std::size_t>(take)].name;
    return "take " + std::to_string(take);
}

std::string tag_names(const Recording& r, std::int32_t take, std::uint32_t tags) {
    if (tags == 0) return "no tag";
    if (tags == ~std::uint32_t{0}) return "every tag";
    const std::size_t set = take >= 0 && static_cast<std::size_t>(take) < r.takes.size() ? r.takes[static_cast<std::size_t>(take)].names : r.tag_sets.size();
    std::vector<std::string> names;
    for (std::uint32_t rest = tags; rest != 0; rest &= rest - 1) {
        const auto bit = static_cast<std::size_t>(std::countr_zero(rest));
        const bool named = set < r.tag_sets.size() && bit < r.tag_sets[set].size() && !r.tag_sets[set][bit].empty();
        names.push_back(named ? r.tag_sets[set][bit] : std::to_string(rest & (~rest + 1)));
    }
    return (names.size() == 1 ? "tag " : "tags ") + joined(names);
}

std::string refusal_text(const Recording& r, const Ranked& row) {
    switch (row.refused) {
    case RowRefusal::None: return "";
    case RowRefusal::Tags: return "not allowed: " + own_tags(r, row.take);
    case RowRefusal::Kind: return "not of the kind asked for: " + own_tags(r, row.take);
    case RowRefusal::NotEntered: return "no take is entered at that part of it";
    case RowRefusal::OtherWay: return "it sets out another way";
    case RowRefusal::TooLate: return "it would begin in its middle";
    case RowRefusal::OtherTurn: return "it turns by another angle";
    case RowRefusal::PlaysOn: return "it does not start anew while it plays";
    case RowRefusal::PathTooFar: return "its path is too far off";
    }
    return "";
}

std::string_view solver_text(SolverKind kind) noexcept {
    switch (kind) {
    case SolverKind::FootLock: return "foot lock";
    case SolverKind::IkGoal: return "IK goal";
    case SolverKind::LookAt: return "look-at";
    case SolverKind::FullBody: return "full-body goal";
    case SolverKind::IkChain: return "IK chain";
    case SolverKind::WarpTarget: return "warp target";
    }
    return "";
}

std::vector<Cut> cuts(const Recording& r) {
    std::vector<Cut> out;
    for (std::size_t i = 0; i < r.ticks.size(); ++i) {
        const Tick& t = r.ticks[i];
        const Tick* before = i > 0 ? &r.ticks[i - 1] : nullptr;
        const bool was_matching = before != nullptr && before->matching;
        if (t.cut) out.push_back({i, -1, what_was_cut(r, t, was_matching), why_it_was_cut(r, t, was_matching)});
        // the base layer of a figure that searches its poses goes on unseen
        for (std::size_t l = t.matching ? 1 : 0; before != nullptr && l < t.layer_count && l < before->layer_count; ++l) {
            const LayerSeen &now = t.layers[l], &was = before->layers[l];
            if (now.next >= 0 && was.next != now.next) out.push_back({i, static_cast<std::int32_t>(l), layer_name(r, l) + ": " + state_name(r, l, now.state) + " goes over to " + state_name(r, l, now.next) + ", " + from_tick(t), ""});
            else if (now.state != was.state && was.next != now.state) out.push_back({i, static_cast<std::int32_t>(l), layer_name(r, l) + ": " + state_name(r, l, now.state) + " instead of " + state_name(r, l, was.state) + ", " + from_tick(t), ""});
        }
    }
    return out;
}

std::vector<Fact> describe(const Recording& r, std::size_t index) {
    std::vector<Fact> out;
    if (index >= r.ticks.size()) return out;
    const Tick& t = r.ticks[index];
    if (const std::ptrdiff_t change = r.change_of(index); change >= 0) {
        const Tick& from = r.ticks[static_cast<std::size_t>(change)];
        const bool was_matching = change > 0 && r.ticks[static_cast<std::size_t>(change) - 1].matching;
        out.push_back({"", what_was_cut(r, from, was_matching)});
        if (std::string why = why_it_was_cut(r, from, was_matching); !why.empty()) out.push_back({"Why", std::move(why)});
    } else if (t.matching && t.take >= 0) out.push_back({"", take_name(r, t.take) + ", since before the recording"});
    if (t.matching && t.take >= 0) out.push_back({"Here", take_name(r, t.take) + " at " + number(t.time) + " s, " + (t.cut ? "where it was entered" : t.searched ? "searched, and it plays on" : "no search in this tick")});
    if (t.matching) {
        std::string asked = tag_names(r, t.take, t.tags);
        if (t.playing_tags != 0) asked += ", what plays may go on by " + tag_names(r, t.take, t.playing_tags);
        if ((t.tags & t.kind_tags) != 0) asked += std::string(", ") + (t.kinds_only ? "only" : "also") + " the kind of " + tag_names(r, t.take, t.tags & t.kind_tags);
        if (t.asked_turn != 0) asked += ", a turn of " + degrees(t.asked_turn) + " degrees";
        out.push_back({"Asked for", std::move(asked)});
    }
    for (std::size_t l = t.matching ? 1 : 0; l < t.layer_count; ++l) {
        const LayerSeen& s = t.layers[l];
        std::string line = state_name(r, l, s.state) + " at " + number(s.time) + ", weight " + number(s.weight);
        if (s.next >= 0) line += ", goes over to " + state_name(r, l, s.next) + ", " + degrees(s.progress * 100) + " % done";
        out.push_back({layer_name(r, l), std::move(line)});
    }
    for (std::size_t m = 0; m < t.modifier_count; ++m) {
        const ModifierSeen& s = t.modifiers[m];
        out.push_back({"Modifier", modifier_name(r, s) + ", strength " + number(s.strength) + (s.share < 1 || s.leaving ? std::string(", ") + (s.leaving ? "going out, " : "coming in, ") + degrees(s.share * 100) + " %" : std::string())});
    }
    for (std::size_t e = 0; e < t.event_count; ++e) out.push_back({"Event", (t.events[e].name < r.events.size() ? r.events[t.events[e].name] : std::string()) + " at " + number(t.events[e].time) + " s"});
    return out;
}

std::string row_text(const Recording& r, const Tick& t, const Ranked& row) {
    std::string line = take_name(r, row.take) + (row.goes_on ? ", going on at " : " at ") + number(row.time) + " s: ";
    if (t.by_turn && row.refused == RowRefusal::None) line += degrees(row.cost) + " degrees off";
    else {
        line += "cost " + number(row.cost) + " (pose " + number(row.pose) + ", path " + number(row.path);
        if (row.bias != 0) line += ", bias " + number(row.bias);
        line += ")";
    }
    if (row.refused != RowRefusal::None) line += ", " + refusal_text(r, row);
    return line;
}

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
Value num(double v) { return Value(v); }
Value whole(std::uint64_t v) { return Value(v); }
Value num(float v) { return Value(static_cast<double>(v)); }
template <std::size_t N> Value path_json(const std::array<TrajectoryPoint, N>& points, std::size_t count) {
    Array out;
    for (std::size_t i = 0; i < count; ++i) out.emplace_back(Value(Object{{"time", num(points[i].time)}, {"x", num(points[i].position.x)}, {"z", num(points[i].position.y)}, {"facing", num(points[i].facing_deg)}}));
    return Value(std::move(out));
}
Value vec_json(Vec3 v) { return Value(Array{num(v.x), num(v.y), num(v.z)}); }
}  // namespace

Value tick_json(const Recording& r, std::size_t index) {
    if (index >= r.ticks.size()) return Value(Object{});
    const Tick& t = r.ticks[index];
    Array words, rows, layers, events, targets;
    for (const Fact& f : describe(r, index)) words.emplace_back(f.label.empty() ? f.text : f.label + ": " + f.text);
    Object out{{"tick", whole(t.step)}, {"seconds", num(r.at(t.step, 1))}, {"cut", Value(t.cut)}, {"searched", Value(t.searched)}, {"words", Value(std::move(words))}};
    if (t.matching) {
        for (const Ranked& row : r.rows_of(t)) {
            Object line{{"take", Value(take_name(r, row.take))}, {"time", num(row.time)}, {"cost", num(row.cost)}, {"pose", num(row.pose)}, {"path", num(row.path)}, {"bias", num(row.bias)}, {"goes_on", Value(row.goes_on)}};
            line.emplace_back("tags", Value(own_tags(r, row.take)));
            if (row.take >= 0 && static_cast<std::size_t>(row.take) < r.takes.size()) line.emplace_back("tag_mask", whole(r.takes[static_cast<std::size_t>(row.take)].tags));
            if (row.refused != RowRefusal::None) line.emplace_back("left_out", Value(refusal_text(r, row)));
            rows.emplace_back(Value(std::move(line)));
        }
        out.emplace_back("take", Value(take_name(r, t.take)));
        out.emplace_back("take_time", num(t.time));
        out.emplace_back("cost", num(t.cost));
        out.emplace_back("rows", Value(std::move(rows)));
        out.emplace_back("tags", Value(tag_names(r, t.take, t.tags)));
        out.emplace_back("tag_mask", whole(t.tags));
        out.emplace_back("playing_tags", whole(t.playing_tags));
        out.emplace_back("kind_tags", whole(t.kind_tags));
        out.emplace_back("asked_turn", num(t.asked_turn));
        out.emplace_back("asked_path", path_json(t.asked, t.asked_count));
        out.emplace_back("take_path", path_json(t.path, t.path.size()));
        out.emplace_back("contacts", Value(Array{Value((t.contacts & 1u) != 0), Value((t.contacts & 2u) != 0)}));
    }
    for (std::size_t l = 0; l < t.layer_count; ++l) {
        const LayerSeen& s = t.layers[l];
        Object line{{"name", Value(layer_name(r, l))}, {"state", Value(state_name(r, l, s.state))}, {"time", num(s.time)}, {"weight", num(s.weight)}};
        if (s.next >= 0) { line.emplace_back("next", Value(state_name(r, l, s.next))); line.emplace_back("progress", num(s.progress)); }
        layers.emplace_back(Value(std::move(line)));
    }
    out.emplace_back("layers", Value(std::move(layers)));
    for (std::size_t e = 0; e < t.event_count; ++e) events.emplace_back(Value(Object{{"name", Value(t.events[e].name < r.events.size() ? r.events[t.events[e].name] : std::string())}, {"time", num(t.events[e].time)}}));
    out.emplace_back("events", Value(std::move(events)));
    Array modifiers;
    for (std::size_t m = 0; m < t.modifier_count; ++m) {
        const ModifierSeen& s = t.modifiers[m];
        modifiers.emplace_back(Value(Object{{"name", Value(modifier_name(r, s))}, {"strength", num(s.strength)}, {"share", num(s.share)}, {"leaving", Value(s.leaving)}}));
    }
    if (!modifiers.empty()) out.emplace_back("modifiers", Value(std::move(modifiers)));
    if (const std::ptrdiff_t f = r.frame_of(t.step); f >= 0 && r.frames[static_cast<std::size_t>(f)].step == t.step) {
        const Frame& frame = r.frames[static_cast<std::size_t>(f)];
        out.emplace_back("root", vec_json({frame.root.m[12], frame.root.m[13], frame.root.m[14]}));
        for (std::size_t i = 0; i < frame.target_count && frame.first_target + i < r.targets.size(); ++i) {
            const SolverTarget& s = r.targets[frame.first_target + i];
            targets.emplace_back(Value(Object{{"solver", Value(std::string(solver_text(s.kind)))}, {"bone", Value(s.bone >= 0 && static_cast<std::size_t>(s.bone) < r.bones.size() ? r.bones[static_cast<std::size_t>(s.bone)] : std::string())},
                                              {"weight", num(s.weight)}, {"position", vec_json(s.position)}}));
        }
        out.emplace_back("targets", Value(std::move(targets)));
    }
    return Value(std::move(out));
}

Value summary_json(const Recording& r) {
    Array list;
    for (const Cut& c : cuts(r)) {
        const Tick& t = r.ticks[c.tick];
        Object row{{"tick", whole(t.step)}, {"seconds", num(r.at(t.step, 1))}, {"what", Value(c.what)}, {"why", Value(c.why)}};
        if (c.layer >= 0) row.emplace_back("layer", Value(static_cast<int>(c.layer)));
        list.emplace_back(Value(std::move(row)));
    }
    return Value(Object{{"figure", Value(r.figure)}, {"engine", Value(r.engine)}, {"seconds", num(r.seconds())}, {"tick_seconds", num(r.tick_seconds)}, {"ticks", whole(r.ticks.size())},
                        {"frames", whole(r.frames.size())}, {"bones", whole(r.bones.size())}, {"first_tick", whole(r.ticks.empty() ? 0 : r.ticks.front().step)},
                        {"last_tick", whole(r.ticks.empty() ? 0 : r.ticks.back().step)}, {"cuts", Value(std::move(list))}});
}

namespace {

constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'R', 'W', 'N', 'D'};
constexpr std::size_t kMostBones = 4096, kMostText = 4096;

struct Out {
    std::vector<std::uint8_t> bytes;
    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u16(std::uint16_t v) { u8(static_cast<std::uint8_t>(v & 0xFFu)); u8(static_cast<std::uint8_t>(v >> 8)); }
    void u32(std::uint32_t v) { for (int i = 0; i < 4; ++i) u8(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu)); }
    void u64(std::uint64_t v) { for (int i = 0; i < 8; ++i) u8(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu)); }
    void i32(std::int32_t v) { u32(static_cast<std::uint32_t>(v)); }
    void f32(float v) { u32(std::bit_cast<std::uint32_t>(v)); }
    void vec(Vec3 v) { f32(v.x); f32(v.y); f32(v.z); }
    void quat(Quat q) { f32(q.x); f32(q.y); f32(q.z); f32(q.w); }
    void text(std::string_view s) { s = s.substr(0, kMostText); u32(static_cast<std::uint32_t>(s.size())); bytes.insert(bytes.end(), s.begin(), s.end()); }
    void count(std::size_t n) { u32(static_cast<std::uint32_t>(n)); }
    void point(const TrajectoryPoint& p) { f32(p.time); f32(p.position.x); f32(p.position.y); f32(p.facing_deg); }
};

// Every read checks what is left; after the first failure all of them give zeros.
struct In {
    std::span<const std::uint8_t> bytes;
    std::size_t at = 0;
    bool ok = true;
    bool need(std::size_t n) { ok = ok && n <= bytes.size() - at; return ok; }
    std::uint8_t u8() { return need(1) ? bytes[at++] : std::uint8_t{0}; }
    std::uint64_t wide(int n) {
        std::uint64_t v = 0;
        if (!need(static_cast<std::size_t>(n))) return 0;
        for (int i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(bytes[at++]) << (8 * i);
        return v;
    }
    std::uint16_t u16() { return static_cast<std::uint16_t>(wide(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(wide(4)); }
    std::uint64_t u64() { return wide(8); }
    std::int32_t i32() { return static_cast<std::int32_t>(u32()); }
    float f32() {
        const float v = std::bit_cast<float>(u32());
        if (!std::isfinite(v)) ok = false;
        return ok ? v : 0.0f;
    }
    // What was seen of a figure, not a number too: that is a fault worth handing over.
    float seen() { return std::bit_cast<float>(u32()); }
    Vec3 vec() { Vec3 v; v.x = seen(); v.y = seen(); v.z = seen(); return v; }
    Quat quat() { Quat q; q.x = seen(); q.y = seen(); q.z = seen(); q.w = seen(); return q; }
    bool flag() { const std::uint8_t v = u8(); ok = ok && v <= 1; return v == 1; }
    std::string text() {
        const std::uint32_t n = u32();
        if (n > kMostText || !need(n)) { ok = false; return {}; }
        std::string s(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
        return s;
    }
    // A number of rows that each take at least `size` bytes.
    std::size_t count(std::size_t size, std::size_t most) {
        const std::uint32_t n = u32();
        if (!ok || n > most || n > (bytes.size() - at) / size) { ok = false; return 0; }
        return n;
    }
    // A place in a list of `n`, or -1.
    std::int32_t place(std::size_t n) { const std::int32_t v = i32(); ok = ok && v >= -1 && v < static_cast<std::int64_t>(n); return ok ? v : -1; }
    TrajectoryPoint point() { TrajectoryPoint p; p.time = seen(); p.position.x = seen(); p.position.y = seen(); p.facing_deg = seen(); return p; }
};

constexpr std::size_t kMostRows = 1u << 22, kMostTags = 32, kMostTagSets = 65536;
constexpr std::size_t kTickBytes = 53, kFrameBytes = 106, kRowBytes = 26;  // the least each takes

void write_tick(Out& o, const Tick& t, std::uint32_t& next_row, const std::vector<std::int32_t>& kept) {
    const auto take = [&](std::int32_t i) { return i >= 0 && static_cast<std::size_t>(i) < kept.size() ? kept[static_cast<std::size_t>(i)] : -1; };
    o.u64(t.step);
    o.i32(take(t.take));
    o.i32(take(t.from_take));
    o.f32(t.time);
    o.f32(t.from_time);
    o.f32(t.cost);
    const bool bits[] = {t.matching, t.searched, t.cut, t.run_out, t.by_turn, t.other_kind, t.ranked, t.kinds_only, t.from_start, (t.contacts & 1u) != 0, (t.contacts & 2u) != 0};
    std::uint16_t packed = 0;
    for (std::size_t i = 0; i < std::size(bits); ++i) if (bits[i]) packed = static_cast<std::uint16_t>(packed | (1u << i));
    o.u16(packed);
    o.u32(t.tags);
    o.u32(t.playing_tags);
    o.u32(t.kind_tags);
    o.f32(t.asked_turn);
    o.u8(t.asked_count);
    o.u8(t.layer_count);
    o.u8(t.event_count);
    o.u8(t.modifier_count);
    for (std::size_t i = 0; i < t.asked_count; ++i) o.point(t.asked[i]);
    if (t.matching) for (const TrajectoryPoint& p : t.path) o.point(p);
    for (std::size_t i = 0; i < t.layer_count; ++i) {
        const LayerSeen& l = t.layers[i];
        o.u16(static_cast<std::uint16_t>(l.state));
        o.u16(static_cast<std::uint16_t>(l.next));
        o.f32(l.progress);
        o.f32(l.time);
        o.f32(l.weight);
    }
    for (std::size_t i = 0; i < t.event_count; ++i) { o.u32(t.events[i].name); o.f32(t.events[i].time); }
    for (std::size_t i = 0; i < t.modifier_count; ++i) {
        const ModifierSeen& s = t.modifiers[i];
        o.u32(s.name);
        o.f32(s.strength);
        o.f32(s.share);
        o.u8(s.leaving ? 1 : 0);
    }
    o.count(t.ranked ? t.row_count : 0);
    next_row += t.ranked ? t.row_count : 0;
}

bool read_tick(In& in, const Recording& r, std::uint32_t version, Tick& t) {
    t.step = in.u64();
    t.take = in.place(r.takes.size());
    t.from_take = in.place(r.takes.size());
    t.time = in.seen();
    t.from_time = in.seen();
    t.cost = in.seen();
    const std::uint16_t packed = in.u16();
    if (packed >= (1u << 11)) return false;
    bool* const bits[] = {&t.matching, &t.searched, &t.cut, &t.run_out, &t.by_turn, &t.other_kind, &t.ranked, &t.kinds_only, &t.from_start};
    for (std::size_t i = 0; i < std::size(bits); ++i) *bits[i] = ((packed >> i) & 1u) != 0;
    t.contacts = static_cast<std::uint8_t>((packed >> 9) & 3u);
    t.tags = in.u32();
    t.playing_tags = in.u32();
    t.kind_tags = in.u32();
    t.asked_turn = in.seen();
    t.asked_count = in.u8();
    t.layer_count = in.u8();
    t.event_count = in.u8();
    if (version > 1) t.modifier_count = in.u8();
    if (!in.ok || t.asked_count > t.asked.size() || t.layer_count > kLayers || t.event_count > kEvents || t.modifier_count > kModifiers) return false;
    for (std::size_t i = 0; i < t.asked_count; ++i) t.asked[i] = in.point();
    if (t.matching) for (TrajectoryPoint& p : t.path) p = in.point();
    for (std::size_t i = 0; i < t.layer_count; ++i) {
        LayerSeen& l = t.layers[i];
        l.state = static_cast<std::int16_t>(in.u16());
        l.next = static_cast<std::int16_t>(in.u16());
        l.progress = in.seen();
        l.time = in.seen();
        l.weight = in.seen();
        if (l.state < -1 || l.next < -1) return false;
    }
    for (std::size_t i = 0; i < t.event_count; ++i) {
        t.events[i].name = in.u32();
        t.events[i].time = in.seen();
        if (t.events[i].name >= r.events.size()) return false;
    }
    for (std::size_t i = 0; i < t.modifier_count; ++i) {
        ModifierSeen& s = t.modifiers[i];
        s.name = in.u32();
        s.strength = in.seen();
        s.share = in.seen();
        s.leaving = in.u8() != 0;
        if (s.name >= r.modifiers.size()) return false;
    }
    t.row_count = in.u32();
    return in.ok && t.row_count <= 2 * (kOpenRows + kLeftOutRows);
}

}  // namespace

std::vector<std::uint8_t> write(const Recording& r) {
    // the takes in use, in their order
    std::vector<std::int32_t> kept(r.takes.size(), -1);
    const auto use = [&](std::int32_t take) { if (take >= 0 && static_cast<std::size_t>(take) < kept.size()) kept[static_cast<std::size_t>(take)] = 0; };
    std::size_t rows = 0;
    for (const Tick& t : r.ticks) {
        use(t.take);
        use(t.from_take);
        if (!t.ranked) continue;
        rows += r.rows_of(t).size();
        for (const Ranked& row : r.rows_of(t)) use(row.take);
    }
    std::vector<const Take*> takes;
    for (std::size_t i = 0; i < kept.size(); ++i) if (kept[i] == 0) kept[i] = static_cast<std::int32_t>(takes.size()), takes.push_back(&r.takes[i]);

    Out o;
    o.bytes.reserve(4096 + r.placed.size() * 28 + r.ticks.size() * 200 + rows * kRowBytes);
    o.bytes.insert(o.bytes.end(), kMagic, kMagic + sizeof kMagic);
    o.u32(kFileVersion);
    o.text(r.engine);
    o.text(r.figure);
    o.f32(r.tick_seconds);
    o.quat(r.to_model);
    o.count(r.bones.size());
    for (std::size_t b = 0; b < r.bones.size(); ++b) { o.i32(b < r.parents.size() ? r.parents[b] : -1); o.text(r.bones[b]); }
    for (const std::int32_t f : r.feet) o.i32(f);
    for (const auto& sole : r.soles) for (const Vec3 v : sole) o.vec(v);
    o.count(takes.size());
    for (const Take* t : takes) { o.f32(t->duration); o.u8(t->loop ? 1 : 0); o.u32(t->tags); o.u32(t->names); o.text(t->name); }
    o.count(r.tag_sets.size());
    for (const std::vector<std::string>& set : r.tag_sets) {
        const std::size_t named = std::min(set.size(), kMostTags);
        o.count(named);
        for (std::size_t i = 0; i < named; ++i) o.text(set[i]);
    }
    o.count(r.layers.size());
    for (const LayerNames& l : r.layers) {
        o.text(l.name);
        o.count(l.states.size());
        for (const std::string& s : l.states) o.text(s);
    }
    o.count(r.events.size());
    for (const std::string& e : r.events) o.text(e);
    o.count(r.modifiers.size());
    for (const std::string& m : r.modifiers) o.text(m);
    o.count(r.ticks.size());
    std::uint32_t next_row = 0;
    for (const Tick& t : r.ticks) write_tick(o, t, next_row, kept);
    o.count(rows);
    for (const Tick& t : r.ticks) {
        if (!t.ranked) continue;
        for (const Ranked& row : r.rows_of(t)) {
            o.i32(row.take >= 0 && static_cast<std::size_t>(row.take) < kept.size() ? kept[static_cast<std::size_t>(row.take)] : -1);
            for (const float v : {row.time, row.cost, row.pose, row.path, row.bias}) o.f32(v);
            o.u8(static_cast<std::uint8_t>(row.refused));
            o.u8(row.goes_on ? 1 : 0);
        }
    }
    const std::size_t bones = r.bones.size();
    std::size_t frames = 0;
    for (std::size_t i = 0; i < r.frames.size(); ++i) if ((i + 1) * bones <= r.placed.size()) frames = i + 1;
    o.count(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        const Frame& f = r.frames[i];
        o.u64(f.step);
        o.f32(f.alpha);
        for (const float v : f.root.m) o.f32(v);
        for (const float c : f.contacts) o.f32(c);
        for (const float g : f.ground) o.f32(g);
        const bool scales = f.scales && f.first_scale + bones <= r.scales.size();
        o.u8(scales ? 1 : 0);
        if (scales) for (std::size_t b = 0; b < bones; ++b) o.vec(r.scales[f.first_scale + b]);
        else o.vec(f.scale);
        for (std::size_t b = 0; b < bones; ++b) { o.vec(r.placed[i * bones + b].t); o.quat(r.placed[i * bones + b].r); }
        const std::size_t targets = static_cast<std::size_t>(f.first_target) + f.target_count <= r.targets.size() ? std::min<std::size_t>(f.target_count, 255) : 0;
        o.u8(static_cast<std::uint8_t>(targets));
        for (std::size_t t = 0; t < targets; ++t) {
            const SolverTarget& s = r.targets[f.first_target + t];
            o.u8(static_cast<std::uint8_t>(s.kind));
            o.u16(static_cast<std::uint16_t>(s.bone));
            o.f32(s.weight);
            o.vec(s.position);
        }
    }
    return std::move(o.bytes);
}

bool read(std::span<const std::uint8_t> bytes, Recording& out, std::string& error) {
    out = Recording{};
    const auto damaged = [&](const char* where) {
        out = Recording{};
        error = std::string("the recording is damaged: ") + where;
        return false;
    };
    if (bytes.size() < sizeof kMagic || std::memcmp(bytes.data(), kMagic, sizeof kMagic) != 0) { error = "this is no recording of a figure"; return false; }
    In in{bytes, sizeof kMagic};
    const std::uint32_t version = in.u32();
    if (in.ok && (version == 0 || version > kFileVersion)) {
        error = version > kFileVersion ? "a newer engine wrote the recording (version " + std::to_string(version) + ", this one reads " + std::to_string(kFileVersion) + ")" : "version " + std::to_string(version) + " of a recording is unknown";
        return false;
    }
    out.engine = in.text();
    out.figure = in.text();
    out.tick_seconds = in.f32();
    out.to_model = in.quat();
    if (!in.ok || !(out.tick_seconds > 0) || out.tick_seconds > 1) return damaged("its head");
    const std::size_t bones = in.count(8, kMostBones);
    for (std::size_t b = 0; b < bones; ++b) {
        const std::int32_t parent = in.i32();
        if (parent < -1 || parent >= static_cast<std::int32_t>(b)) return damaged("a bone before its parent");
        out.parents.push_back(parent);
        out.bones.push_back(in.text());
    }
    for (std::int32_t& f : out.feet) f = in.place(bones);
    for (auto& sole : out.soles) for (Vec3& v : sole) v = in.vec();
    if (!in.ok) return damaged("its bones");
    const std::size_t takes = in.count(17, kPoseDbMaxClips);
    for (std::size_t i = 0; i < takes; ++i) {
        Take& t = out.takes.emplace_back();
        t.duration = in.f32();
        t.loop = in.flag();
        t.tags = in.u32();
        t.names = in.u32();
        t.name = in.text();
    }
    const std::size_t sets = in.count(4, kMostTagSets);
    for (std::size_t i = 0; i < sets && in.ok; ++i) {
        const std::size_t named = in.count(4, kMostTags);
        std::vector<std::string>& set = out.tag_sets.emplace_back();
        for (std::size_t n = 0; n < named && in.ok; ++n) set.push_back(in.text());
    }
    const std::size_t layers = in.count(8, 256);
    for (std::size_t i = 0; i < layers && in.ok; ++i) {
        LayerNames& l = out.layers.emplace_back();
        l.name = in.text();
        const std::size_t states = in.count(4, 32767);
        for (std::size_t s = 0; s < states && in.ok; ++s) l.states.push_back(in.text());
    }
    const std::size_t events = in.count(4, 65535);
    for (std::size_t i = 0; i < events && in.ok; ++i) out.events.push_back(in.text());
    const std::size_t modifiers = version > 1 ? in.count(4, 65535) : 0;
    for (std::size_t i = 0; i < modifiers && in.ok; ++i) out.modifiers.push_back(in.text());
    if (!in.ok) return damaged("its names");
    const std::size_t ticks = in.count(kTickBytes, kMostRows);
    out.ticks.reserve(ticks);
    std::size_t rows = 0;
    for (std::size_t i = 0; i < ticks && in.ok; ++i) {
        Tick t;
        if (!read_tick(in, out, version, t) || (i > 0 && t.step <= out.ticks.back().step)) return damaged("a tick");
        t.first_row = static_cast<std::uint32_t>(rows);
        rows += t.row_count;
        out.ticks.push_back(t);
    }
    if (in.count(kRowBytes, kMostRows) != rows || !in.ok) return damaged("the rows of its searches");
    out.rows.reserve(rows);
    for (std::size_t i = 0; i < rows; ++i) {
        Ranked row;
        row.take = in.place(takes);
        for (float* v : {&row.time, &row.cost, &row.pose, &row.path, &row.bias}) *v = in.seen();
        const std::uint8_t why = in.u8();
        row.goes_on = in.flag();
        if (!in.ok || why > static_cast<std::uint8_t>(RowRefusal::PathTooFar)) return damaged("the rows of its searches");
        row.refused = static_cast<RowRefusal>(why);
        out.rows.push_back(row);
    }
    const std::size_t frames = in.count(kFrameBytes + bones * 28, kMostRows);
    out.frames.reserve(frames);
    out.placed.reserve(frames * bones);
    for (std::size_t i = 0; i < frames; ++i) {
        Frame f;
        f.step = in.u64();
        f.alpha = in.f32();
        for (float& v : f.root.m) v = in.seen();
        for (float& c : f.contacts) c = in.seen();
        for (float& g : f.ground) g = in.seen();
        f.scales = in.flag();
        f.first_scale = static_cast<std::uint32_t>(out.scales.size());
        if (f.scales) for (std::size_t b = 0; b < bones && in.ok; ++b) out.scales.push_back(in.vec());
        else f.scale = in.vec();
        for (std::size_t b = 0; b < bones && in.ok; ++b) { Placed& p = out.placed.emplace_back(); p.t = in.vec(); p.r = in.quat(); }
        f.first_target = static_cast<std::uint32_t>(out.targets.size());
        f.target_count = in.u8();
        for (std::size_t t = 0; t < f.target_count && in.ok; ++t) {
            SolverTarget s;
            const std::uint8_t kind = in.u8();
            s.bone = static_cast<std::int16_t>(in.u16());
            s.weight = in.seen();
            s.position = in.vec();
            if (kind > static_cast<std::uint8_t>(SolverKind::WarpTarget) || s.bone < -1 || s.bone >= static_cast<std::int32_t>(bones)) return damaged("a solver's target");
            s.kind = static_cast<SolverKind>(kind);
            out.targets.push_back(s);
        }
        if (!in.ok || (i > 0 && f.step < out.frames.back().step)) return damaged("a frame");
        out.frames.push_back(f);
    }
    if (!in.ok) return damaged("its frames");
    if (in.at != bytes.size()) return damaged("bytes behind its end");
    return true;
}

}  // namespace jage::animation::rewind
