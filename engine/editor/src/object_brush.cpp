// The object brush: strokes, the works that turn them into objects, the preview and the one undo step a stroke ends in.
#include "object_brush.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <set>

#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/pen_width.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"

#include "object_brush_state.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using scene::Mat4;
using schema::Vec3;

constexpr std::uint64_t kHeld = core::fnv1a64("editor.object_brush");
constexpr float kReach = 100000;
constexpr std::int64_t kLandNs = 3'000'000;           // of a landing a tick, about
constexpr std::int64_t kReadNs = 2'000'000;           // of all scenes' objects a tick
constexpr std::int64_t kFindNs = 1'000'000;           // of the world's entities a frame
constexpr std::int64_t kRaysNs = 1'000'000;           // of the pointer's looks that waited, a tick
constexpr std::int64_t kLingerNs = 10'000'000'000;    // a preview stays at most so long after its landing
constexpr std::int64_t kSetsNs = 1'000'000'000;       // the set files are looked at again
constexpr std::size_t kMostDabs = 4096;
constexpr std::string_view kFixed = " is hidden or locked, so it stays as it is";
constexpr double wide(float v) noexcept { return static_cast<double>(v); }

Value whole_number(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
Value float_value(float v) {
    double d = wide(v);
    (void)core::json::read_number(core::json::shortest_number(v), d);
    return Value(d);
}
// The longest of what it is put around, in milliseconds.
struct Longest {
    double& most;
    std::int64_t began = platform::monotonic_ns(), others = 0;  // others: of a frame drawn meanwhile
    ~Longest() { most = std::max(most, static_cast<double>(platform::monotonic_ns() - began - others) / 1e6); }
};
}  // namespace

ObjectBrush::~ObjectBrush() {
    for (const std::unique_ptr<Work>& w : works_) {
        if (w->search != nullptr) { w->search->cancel = true; jobs::wait(w->search->done); }
        for (Part& p : w->parts) if (p.run != nullptr && p.run->busy) jobs::wait(p.run->done);
    }
}

// ---- the sets ------------------------------------------------------------------------------------------------------------------

struct ObjectBrush::SetsRead {
    jobs::Counter done;
    std::string folder;
    brush::SetFiles files;
};

const std::vector<std::string>& ObjectBrush::sets() {
    if (sets_reading_ != nullptr && sets_reading_->done.done()) { take_sets(std::move(sets_reading_->files)); sets_reading_ = nullptr; }
    if (sets_read_ns_ != 0 && platform::monotonic_ns() - sets_read_ns_ <= kSetsNs) return sets_;
    if (sets_read_ns_ == 0 || !s_.in_window() || !jobs::started()) { take_sets(brush::read_sets(brush::sets_folder(s_))); return sets_; }
    if (sets_reading_ == nullptr) {
        auto r = std::make_shared<SetsRead>();
        r->folder = brush::sets_folder(s_);
        sets_reading_ = r;
        jobs::run(jobs::JobDesc{.name = "editor.paint-sets", .subsystem = "editor", .fn = [r] { r->files = brush::read_sets(r->folder); }, .signal = &r->done, .top_level = true, .background = true});
    }
    return sets_;
}

// A set that says the same keeps its place in memory, so nothing is worked out anew.
void ObjectBrush::take_sets(brush::SetFiles&& read) {
    sets_read_ns_ = platform::monotonic_ns();
    bool same = read.names == sets_ && read.refused == refused_;
    std::map<std::string, std::shared_ptr<const brush::PaintSet>> now;
    for (auto& [name, set] : read.sets) {
        const auto it = loaded_.find(name);
        if (it != loaded_.end() && it->second->entries == set.entries) { now.emplace(name, it->second); continue; }
        now.emplace(name, std::make_shared<const brush::PaintSet>(std::move(set)));
        same = false;
    }
    sets_ = std::move(read.names);
    loaded_ = std::move(now);
    refused_ = std::move(read.refused);
    if (!same) ++revision_;
}

std::shared_ptr<const brush::PaintSet> ObjectBrush::set(const std::string& name, std::string& error) {
    (void)sets();
    if (const auto it = loaded_.find(name); it != loaded_.end()) return it->second;
    const auto it = refused_.find(name);
    error = it != refused_.end() ? it->second : "no paint set " + name + " at " + brush::set_path(name);
    return nullptr;
}

std::shared_ptr<const brush::PaintSet> ObjectBrush::set() {
    if (s_.project() == nullptr) return nullptr;
    if (settings.set.empty()) { const std::vector<std::string>& all = sets(); if (all.empty()) return nullptr; settings.set = all.front(); }
    std::string error;
    return set(settings.set, error);
}

void ObjectBrush::sets_changed() {
    sets_read_ns_ = 0;
    sets_reading_ = nullptr;
}

// Of whose prefabs the instances placed by hand matter now: the set of the work at the front, else the one in use.
std::shared_ptr<const brush::PaintSet> ObjectBrush::set_at_work() {
    for (const std::unique_ptr<Work>& w : works_) {
        if (w->stage != Stage::Works && w->stage != Stage::Lands) continue;
        if (!w->again) return w->set;
        if (w->at < w->parts.size()) return w->parts[w->at].run->mind.set;
        break;
    }
    return set();
}

// ---- works ---------------------------------------------------------------------------------------------------------------------

ObjectBrush::Work* ObjectBrush::numbered(std::uint64_t number) {
    const auto it = std::find_if(works_.begin(), works_.end(), [&](const std::unique_ptr<Work>& w) { return w->number == number; });
    return number != 0 && it != works_.end() && (*it)->stage != Stage::Over ? it->get() : nullptr;
}

ObjectBrush::Work& ObjectBrush::begin(std::shared_ptr<const brush::PaintSet> with, const brush::Op& op) {
    Wish wish;
    wish.set = std::move(with);
    wish.op = op;
    wish.with = settings;
    const StreamedWorld* sw = scene_view(s_).streamed();
    wish.world = sw != nullptr && s_.active() != nullptr && s_.in_edited_world(s_.active()->name);
    wish.document = wish.world ? sw->name : s_.active()->name;
    wish.side = s_.side();
    wish.stable = scene::random_stable_id();
    taken_.clear();
    return begin(std::move(wish));
}

ObjectBrush::Work& ObjectBrush::begin(Wish&& wish) {
    auto w = std::make_unique<Work>();
    static_cast<Wish&>(*w) = std::move(wish);
    w->number = ++numbers_;
    w->since = scene::UndoStack::last_step_id();
    w->newer = landing();
    w->began_ns = platform::monotonic_ns();
    if (w->set != nullptr) {
        w->parts.emplace_back();
        w->parts.front().run = std::make_shared<Run>();
        prepare(*w, w->parts.front().run->mind);
    }
    works_.push_back(std::move(w));
    ++revision_;
    return *works_.back();
}

// Nothing of it stays: what its landing made so far goes back as well.
void ObjectBrush::drop(Work& w, const std::string& why) {
    if (std::exchange(w.landing, false)) { s_.drop_open_edit(); for (const std::unique_ptr<Work>& o : works_) o->newer = false; for (Taken& t : taken_) t.stays = false; }
    if (w.search != nullptr) w.search->cancel = true;
    if (w.answer != nullptr && !w.answer->over) { w.answer->over = true; w.answer->result = CommandResult::fail(why.empty() ? "the stroke was given up" : why); }
    else if (w.answer == nullptr && !why.empty()) { s_.log(core::Severity::Warning, "editor", "Paint Objects: " + why); said_ = why; }
    if (pressed_ == w.number) pressed_ = 0;
    w.stage = Stage::Over;
    ++revision_;
}

void ObjectBrush::sweep() {
    const auto ended = [&](const std::unique_ptr<Work>& w) {
        // a job still reads what is its own
        return w->stage == Stage::Over && (w->search == nullptr || w->search->done.done()) && std::none_of(w->parts.begin(), w->parts.end(), [](const Part& p) { return p.run != nullptr && p.run->busy && !p.run->done.done(); });
    };
    if (std::erase_if(works_, ended) != 0) ++revision_;
    if (looks_ != 0 && std::none_of(works_.begin(), works_.end(), [](const std::unique_ptr<Work>& w) { return w->bring && w->stage == Stage::Works; })) { looks_ = 0; scene_view(s_).bring_in({}); }
}

bool ObjectBrush::here(const Work& w) const {
    const StreamedWorld* sw = scene_view(s_).streamed();
    if (w.world) return sw != nullptr && sw->name == w.document && !sw->opening();
    return s_.active() != nullptr && s_.active()->name == w.document && (sw == nullptr || !s_.in_edited_world(w.document));
}

bool ObjectBrush::stroking() const noexcept { return pressed_ != 0; }
bool ObjectBrush::goes_on() const { return std::any_of(works_.begin(), works_.end(), [](const std::unique_ptr<Work>& w) { return w->released && (w->stage == Stage::Works || w->stage == Stage::Lands); }); }

std::vector<std::string> ObjectBrush::unfinished(const Documents& of) const {
    std::vector<std::string> out;
    for (const std::unique_ptr<Work>& w : works_)
        if (w->released && (w->stage == Stage::Works || w->stage == Stage::Lands) && of(w->document)) { out.push_back(w->again ? "a set that is painted again" : "a stroke of Paint Objects that is not in the scene yet"); break; }
    return out;
}

bool ObjectBrush::lands_soon(const Documents& of) const {
    return std::any_of(works_.begin(), works_.end(), [&](const std::unique_ptr<Work>& w) { return w->released && of(w->document) && (w->landing || (!w->again && (w->stage == Stage::Works || w->stage == Stage::Lands) && here(*w))); });
}

void ObjectBrush::settle(const Documents& of, double seconds, bool closes) {
    if (Work* w = numbered(pressed_); closes && w != nullptr && of(w->document)) release();
    const std::int64_t until = platform::monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9);
    std::string error;
    for (std::size_t i = 0; i < works_.size(); ++i) {
        Work& w = *works_[i];
        // what goes in already goes in whole, a set painted again and one the view shows no more as well
        while (w.released && (w.landing || ((closes || !w.again) && here(w))) && (w.stage == Stage::Works || w.stage == Stage::Lands) && of(w.document) && platform::monotonic_ns() < until)
            if (!advance(w, true) && !scene_view(s_).render_now(error, false)) break;
    }
    sweep();
}

// ---- undo before it is in a scene ----------------------------------------------------------------------------------------------

bool ObjectBrush::next_of(const std::string& document, bool world) const {
    if (s_.playing() || s_.active() == nullptr) return false;
    return world ? s_.in_edited_world(s_.active()->name) : s_.active()->name == document;
}

ObjectBrush::Work* ObjectBrush::newest_released(bool any) const {
    for (auto it = works_.rbegin(); it != works_.rend(); ++it) {
        Work& w = **it;
        if (!w.released || w.landing || (w.stage != Stage::Works && w.stage != Stage::Lands) || (!any && w.side != s_.side()) || !next_of(w.document, w.world)) continue;
        return s_.steps_after(w.since, any) != 0 ? nullptr : &w;
    }
    return nullptr;
}

bool ObjectBrush::undoes_released(bool any) const { return newest_released(any) != nullptr; }
bool ObjectBrush::redoes_released(bool any) const {
    return !taken_.empty() && (any || taken_.back().wish.side == s_.side()) && next_of(taken_.back().wish.document, taken_.back().wish.world) && s_.steps_after(taken_.back().since, true) == 0 && s_.undo_mark() == taken_.back().steps;
}

bool ObjectBrush::undo_released(bool any) {
    if (Work* const newest = newest_released(any)) {
        Work& w = *newest;
        const bool answers = w.answer != nullptr;
        if (!answers) taken_.push_back({static_cast<const Wish&>(w), w.again ? std::vector<brush::Dab>{} : w.parts.front().dabs, w.rays, scene::UndoStack::last_step_id(), s_.undo_mark(), false});
        drop(w, answers ? "taken back by an undo before it was in the scene" : "");
        if (!answers) said_ = "Taken back before it was in the scene";
        sweep();
        return true;
    }
    return false;
}

bool ObjectBrush::redo_released(bool any) {
    if (taken_.empty() || (!any && taken_.back().wish.side != s_.side()) || !next_of(taken_.back().wish.document, taken_.back().wish.world)) return false;
    if (s_.steps_after(taken_.back().since, true) != 0) { taken_.clear(); return false; }
    // the steps undone after it come back before it
    if (s_.undo_mark() != taken_.back().steps) return false;
    Taken t = std::move(taken_.back());
    taken_.pop_back();
    said_.clear();
    Work& w = begin(std::move(t.wish));
    w.released = true;
    w.rays = std::move(t.rays);
    if (w.again && s_.in_window()) w.row = std::make_unique<core::Work>("Paint Objects", true);
    for (const brush::Dab& d : t.dabs) add_dab(w, d, false);
    return true;
}

void ObjectBrush::give_up(const Documents& of) {
    for (const std::unique_ptr<Work>& w : works_) if (w->stage != Stage::Over && w->stage != Stage::Lingers && of(w->document)) drop(*w);
    sweep();
}

void ObjectBrush::document_renamed(const std::string& from, const std::string& to) {
    for (const std::unique_ptr<Work>& w : works_) {
        if (w->document == from) w->document = to;
        for (Part& p : w->parts) for (Area& a : p.areas) if (a.document == from) a.document = to;
        if (auto stays = w->stays.extract(from); !stays.empty()) { stays.key() = to; w->stays.insert(std::move(stays)); }
    }
    held_.erase(from);
}

void ObjectBrush::project_leaves() {
    for (const std::unique_ptr<Work>& w : works_) {
        if (std::exchange(w->landing, false)) s_.end_open_edit();  // its scenes close with it
        if (w->stage != Stage::Over) drop(*w);
    }
    taken_.clear();
    for (const std::unique_ptr<Work>& w : works_) {
        if (w->search != nullptr) jobs::wait(w->search->done);
        for (Part& p : w->parts) if (p.run != nullptr && p.run->busy) jobs::wait(p.run->done);
    }
    works_.clear();
    held_.clear();
    known_.clear();
    shapes_.clear();
    if (reading_ != nullptr) jobs::wait(reading_done());
    reading_ = nullptr;
    sets_changed();
    sets_.clear();
    loaded_.clear();
    refused_.clear();
    settings.set.clear();
    settings.only.clear();
    hovers_ = false;
    pressed_ = 0;
    tally_ = {};
    said_.clear();
}

Value ObjectBrush::kept() const {
    return Value(Object{{"set", Value(settings.set)}, {"radius", float_value(settings.radius)}, {"soft", float_value(settings.soft)}, {"density", float_value(settings.density)}, {"keep", float_value(settings.keep)},
                        {"seed", whole_number(settings.seed)}, {"terrain", Value(settings.terrain)}, {"objects", Value(settings.objects)}, {"layers", whole_number(settings.layers)}});
}
void ObjectBrush::keep(const Value& state) {
    ObjectBrushSettings now;
    const auto number = [&](const char* key, double low, double high, double fallback) {
        const Value* v = state.find(key);
        return v != nullptr && v->is_number() && v->as_double() >= low && v->as_double() <= high ? v->as_double() : fallback;
    };
    const auto flag = [&](const char* key) { const Value* v = state.find(key); return v == nullptr || v->type() != core::json::Type::Bool || v->as_bool(); };
    if (const Value* v = state.find("set"); v != nullptr && v->type() == core::json::Type::String) now.set = v->as_string();
    now.radius = static_cast<float>(number("radius", 0.1, 200, wide(now.radius)));
    now.soft = static_cast<float>(number("soft", 0, 1, wide(now.soft)));
    now.density = static_cast<float>(number("density", 0, 1, wide(now.density)));
    now.keep = static_cast<float>(number("keep", 0, 1, wide(now.keep)));
    now.seed = static_cast<std::uint32_t>(number("seed", 0, 4294967295.0, 1));
    now.terrain = flag("terrain");
    now.objects = flag("objects") || !now.terrain;
    now.layers = static_cast<std::uint32_t>(number("layers", 0, 4294967295.0, 4294967295.0));
    settings = std::move(now);
}

// The groups a set is painted again in, each a part of its own.
bool ObjectBrush::find_groups(Work& w, bool whole) {
    const StreamedWorld* sw = w.world ? scene_view(s_).streamed() : nullptr;
    const auto met = [&](std::uint32_t chunk) {
        if (!w.area || sw->index.is_graph(chunk)) return true;
        const streaming::GridLookup& g = sw->index.grid();
        const double x = g.origin_x + static_cast<double>(chunk % static_cast<std::uint32_t>(g.nx)) * g.cell, z = g.origin_z + static_cast<double>(chunk / static_cast<std::uint32_t>(g.nx)) * g.cell;
        return w.area->x1 >= x && w.area->x0 < x + g.cell && w.area->z1 >= z && w.area->z0 < z + g.cell;
    };
    if (w.search == nullptr) {
        auto search = std::make_shared<Search>();
        search->set = w.named;
        if (!w.ids.empty()) search->found.push_back(w.world ? std::string(s_.active()->name) : w.document);
        else {
            search->found.push_back(w.document);
            search->project = s_.project_folder();
            if (sw != nullptr) for (std::uint32_t chunk = 0; chunk < sw->index.chunk_count(); ++chunk) {
                if (sw->index.name(chunk).empty() || !met(chunk)) continue;
                std::string document = sw->unit_document(chunk);
                (s_.document(document) != nullptr ? search->found : search->closed).push_back(std::move(document));
            }
        }
        w.search = search;
        if (whole || !jobs::started()) search->run();
        else if (!search->closed.empty()) {
            search->over.store(false, std::memory_order_relaxed);
            jobs::run(jobs::JobDesc{.name = "editor.paint-search", .subsystem = "editor", .fn = [search] { search->run(); }, .signal = &search->done, .top_level = true, .background = true, .ahead = true});
        }
    }
    if (!w.search->over.load(std::memory_order_acquire)) { if (w.row != nullptr) w.row->step("Looking through the chunks", w.search->looked.load(), w.search->closed.size()); return false; }
    bool all = true;
    for (const std::string& document : w.search->found) {
        const Held* h = hold(document, whole);
        if (h == nullptr) { all = false; continue; }
        if (!h->failed.empty()) { drop(w, h->failed); return true; }
    }
    if (!all) return false;
    const schema::StringId named = w.named.empty() ? schema::StringId{} : schema::intern(w.named);
    std::vector<Part> parts;
    for (const std::string& document : w.search->found) {
        if (const auto stays = w.stays.find(document); stays != w.stays.end()) { say_left(w, document + ": " + stays->second); continue; }
        const std::vector<brush::Group>& groups = held_[document].groups;
        std::vector<schema::StringId> sets;
        for (const brush::Group& g : groups) {
            if (!w.ids.empty() ? std::find(w.ids.begin(), w.ids.end(), g.id) == w.ids.end() : !named.empty() && !(g.set == named)) continue;
            if (g.moved) say_left(w, document + ": its " + std::string(schema::intern_text(g.set)) + " was moved, so its strokes lie elsewhere");
            else if (std::find(sets.begin(), sets.end(), g.set) == sets.end()) sets.push_back(g.set);
        }
        for (const schema::StringId set_id : sets) {
            const std::string name(schema::intern_text(set_id));
            std::string error;
            const std::shared_ptr<const brush::PaintSet> of = set(name, error);
            const std::vector<std::uint32_t> own = brush::of_set(groups, set_id);
            if (of == nullptr) say_left(w, document + ": " + error);
            else if (std::any_of(own.begin(), own.end(), [&](std::uint32_t k) { return groups[k].fixed; })) say_left(w, document + ": its " + name + std::string(kFixed));
            else parts.push_back(part_of(w, document, set_id, of));
        }
    }
    if (parts.empty()) { drop(w, !w.left_out.empty() ? w.left_out.front() : "nothing painted" + (w.named.empty() ? std::string() : " with " + w.named) + " is there"); return true; }
    w.parts = std::move(parts);
    return true;
}

// All that one set painted in one scene.
ObjectBrush::Part ObjectBrush::part_of(const Work& w, const std::string& document, schema::StringId painted, std::shared_ptr<const brush::PaintSet> with) {
    const Held& h = held_[document];
    const std::vector<std::uint32_t> own = brush::of_set(h.groups, painted);
    Part p;
    p.run = std::make_shared<Run>();
    p.again = painted;
    for (const std::uint32_t k : own) p.groups.push_back(h.groups[k].id);
    brush::Mind& m = p.run->mind;
    m.set = std::move(with);
    m.set_id = painted;
    m.again = true;
    m.seed = w.seed;
    m.density = w.density;
    m.stables = w.stable;
    know_ground(w, m);
    const StreamedWorld* sw = w.world ? scene_view(s_).streamed() : nullptr;
    Area& area = p.areas.emplace_back();
    area.document = document;
    area.revision = h.revision;
    if (sw != nullptr) { const std::uint32_t unit = sw->document_unit(document); area.cell = unit == streaming::kNoChunk ? ~0u : sw->index.unit_chunk(unit); }
    // the neighbours whose objects keep their distance
    float apart = 0;
    for (const brush::Entry& e : m.set->entries) apart = std::max({apart, e.spacing, e.room * 2});
    brush::Box box{1, 1, 0, 0};
    for (const brush::Step& s : brush::steps_of(h.groups, own)) {
        const brush::Box b = brush::around(s.dabs);
        box = box.x0 > box.x1 ? b : brush::Box{std::min(box.x0, b.x0), std::min(box.z0, b.z0), std::max(box.x1, b.x1), std::max(box.z1, b.z1)};
    }
    if (area.cell != ~0u) {
        const brush::Box cell = region_of(w, area).cells.front();
        box = {std::max(box.x0, cell.x0), std::max(box.z0, cell.z0), std::min(box.x1, cell.x1), std::min(box.z1, cell.z1)};
    }
    if (box.x0 > box.x1 || box.z0 > box.z1) return p;
    const double d = wide(apart);
    p.box = {box.x0 - d, box.z0 - d, box.x1 + d, box.z1 + d};
    meet(w, p, p.box, false);
    return p;
}

// The ground of a scene cannot be read: what is painted there stays, and the parts beside it work with it as it is.
void ObjectBrush::leave(Work& w, const std::string& document, const std::string& why) {
    w.stays.emplace(document, why);
    say_left(w, document + ": " + why);
    for (Part& p : w.parts) {
        const std::shared_ptr<const brush::PaintSet> with = p.run->mind.set;
        if (p.areas.front().document == document) {
            p.run = std::make_shared<Run>();
            p.run->mind.set = with;
            p.stays = p.solved = true;
            p.lacks.clear();
            p.asks.clear();
            p.shores.clear();
        } else if (!p.stays && std::any_of(p.areas.begin(), p.areas.end(), [&](const Area& a) { return a.ready && a.document == document; })) {
            p = part_of(w, std::string(p.areas.front().document), p.again, with);
        }
    }
    w.at = 0;
}

// What the parts that are worked out have beside another one.
void ObjectBrush::read_beside(const Work& w, std::size_t at) {
    const Part& p = w.parts[at];
    brush::Mind& m = p.run->mind;
    m.beside.clear();
    m.fields_changed = true;
    for (std::size_t i = 0; i < w.parts.size(); ++i) {
        const Part& o = w.parts[i];
        if (i == at || !o.solved || std::none_of(p.areas.begin(), p.areas.end(), [&](const Area& a) { return a.document == o.areas.front().document; })) continue;
        for (brush::Standing s : o.run->mind.stands) {
            if (s.x < p.box.x0 || s.x > p.box.x1 || s.z < p.box.z0 || s.z > p.box.z1) continue;
            if (!(o.again == p.again)) { s.of_set = false; s.entry = -1; }
            s.owner = static_cast<std::uint32_t>(i);
            m.beside.push_back(s);
        }
    }
}

bool ObjectBrush::give_way(Work& w) {
    bool any = false;
    for (const Part& p : w.parts) for (const auto& [owner, place] : p.run->mind.yields) {
        Part& o = w.parts[owner];
        if (o.stays || !o.run->mind.yielded.insert(place).second) continue;
        o.solved = o.final = false;
        o.news = any = true;
    }
    if (!any) return false;
    w.at = 0;
    for (std::size_t i = 0; i < w.parts.size(); ++i) if (!w.parts[i].solved) read_beside(w, i);
    return true;
}

bool ObjectBrush::open_areas(Work& w, Part& p, bool whole) {
    bool all = true;
    brush::Mind& m = p.run->mind;
    for (std::size_t i = 0; i < p.areas.size(); ++i) {
        Area& a = p.areas[i];
        if (a.ready) continue;
        const Held* h = hold(a.document, whole);
        if (h == nullptr) { all = false; continue; }
        if (!h->failed.empty()) { drop(w, h->failed); return false; }
        if (w.again && i == 0 && h->revision != a.revision) { again_from(w); return false; }
        if (a.field == ~0u) { a.field = static_cast<std::uint32_t>(m.fields.size()); m.fields.emplace_back(); m.fields.back().region = region_of(w, a); }
        brush::Mind::Field& f = m.fields[a.field];
        f.paints = a.paints;
        f.things = h->things;
        f.groups = h->groups;
        f.own = brush::of_set(f.groups, m.set_id);
        f.seed = f.own.empty() ? w.with.seed : f.groups[f.own.back()].seed;
        f.replayed.clear();
        if (!w.again && std::any_of(f.own.begin(), f.own.end(), [&](std::uint32_t k) { return f.groups[k].fixed; })) {
            f.paints = false;
            if (a.paints) say_left(w, a.document + ": its " + w.set->name + std::string(kFixed));
        }
        if (w.again) for (const Part& o : w.parts) if (!o.stays && o.areas.front().document == a.document) f.replayed.insert(f.replayed.end(), o.groups.begin(), o.groups.end());
        if (w.again && i == 0) {
            m.steps = brush::steps_of(f.groups, f.own);
            for (brush::Step& s : m.steps) { s.seed = w.seed.value_or(s.seed); s.times = w.density.value_or(s.times); }
        }
        a.revision = s_.document(a.document)->revision;
        a.marks = s_.edit_marks.revision;
        a.ready = true;
        m.fields_changed = true;
        p.news = true;
    }
    return all;
}

void ObjectBrush::start_round(Work& w, Part& p, bool final, bool whole) {
    brush::Mind& m = p.run->mind;
    if (!w.again) {
        if (m.steps.empty()) m.steps.push_back({w.op, {}});
        m.steps.front().dabs = p.dabs;
        for (Area& a : p.areas) {
            if (!a.ready || !a.paints) continue;
            for (std::size_t i = a.listed; i < p.dabs.size(); ++i) m.looks.push_back({a.field, 0, i});
            a.listed = p.dabs.size();
        }
        m.loose = w.with.loose;
    } else if (!p.listed) {
        p.listed = true;
        for (std::uint32_t k = 0; k < m.steps.size(); ++k) for (std::size_t i = 0; i < m.steps[k].dabs.size(); ++i) m.looks.push_back({p.areas.front().field, k, i});
        read_beside(w, w.at);
    }
    m.answers = std::exchange(p.answers, {});
    m.final = final;
    m.roots.assign(m.set->entries.size(), scene::Transform{});
    for (std::size_t i = 0; i < m.roots.size(); ++i) if (const auto it = shapes_.find(m.set->entries[i].prefab); it != shapes_.end()) m.roots[i] = it->second->root;
    p.news = false;
    p.final = final;
    p.run->busy = true;
    if (whole || !jobs::started()) { m.round(); return; }
    p.run->over.store(false, std::memory_order_relaxed);
    jobs::run(jobs::JobDesc{.name = "editor.paint-round", .subsystem = "editor", .fn = [r = p.run] { r->round(); }, .signal = &p.run->done, .top_level = true, .background = true, .ahead = true});
}

void ObjectBrush::take_round(Work& w, Part& p) {
    brush::Mind& m = p.run->mind;
    p.run->busy = false;
    p.asks.insert(p.asks.end(), m.asks.begin(), m.asks.end());
    p.solved = p.final && !p.news && p.asks.empty() && w.rays.empty();
    if (!p.solved) p.final = false;
    if (w.again && m.unread) { p.lacks = "a tile of its terrain cannot be read, so it stays as it is"; p.solved = false; }
    if (w.again) return;
    w.shows = std::move(m.preview);
    w.hides.clear();
    for (const auto& [field, thing] : m.gone) w.hides.push_back((*m.fields[field].things)[thing].stable);
    Tally t;
    for (const std::vector<Mat4>& entry : w.shows) t.made += static_cast<std::uint32_t>(entry.size());
    t.gone = static_cast<std::uint32_t>(m.gone.size());
    t.refused = m.refused;
    t.refused[static_cast<std::size_t>(brush::Refusal::NoGround)] += w.tally.refused[static_cast<std::size_t>(brush::Refusal::NoGround)];
    t.preview = true;
    if (w.person) tally_ = t;
    ++revision_;
}

bool ObjectBrush::advance(Work& w, bool whole) {
    if (w.stage == Stage::Lands) { land(w, whole); return w.stage != Stage::Lands || w.landing; }
    if (w.stage != Stage::Works) return true;
    if (w.row != nullptr && w.row->cancelled()) { drop(w, "cancelled"); return true; }
    if (w.again && w.parts.empty()) return find_groups(w, whole);
    while (w.at < w.parts.size() && w.parts[w.at].solved) ++w.at;
    if (w.at >= w.parts.size()) {
        if (w.again && give_way(w)) return true;
        for (const Part& p : w.parts) if (const std::uint32_t n = p.run->mind.beyond; n != 0)
            say_left(w, p.areas.front().document + ": " + std::to_string(n) + " of its " + p.run->mind.set->name + (n == 1 ? " stands outside its chunk and stays as it is" : " stand outside their chunk and stay as they are"));
        w.stage = Stage::Lands;
        return true;
    }
    if (w.row != nullptr) w.row->step("Painting the chunks again", w.at, w.parts.size());
    Part& p = w.parts[w.at];
    if (p.run->busy) {
        if (whole) jobs::wait(p.run->done);
        if (!p.run->over.load(std::memory_order_acquire)) {
            if (std::all_of(p.areas.begin(), p.areas.end(), [](const Area& a) { return a.ready; })) (void)ask_ground(w, p, false);
            return false;
        }
        take_round(w, p);
        if (p.solved) return true;
    }
    if (!p.lacks.empty()) { leave(w, std::string(p.areas.front().document), std::string(p.lacks)); return true; }
    if (!shapes_ready(*p.run->mind.set, whole)) return false;
    for (const brush::Entry& e : p.run->mind.set->entries)
        if (const auto it = shapes_.find(e.prefab); it != shapes_.end() && !it->second->failed.empty() && e.share > 0 && (w.op.only.empty() || w.op.only == e.name) && w.op.mode != brush::Mode::Erase && w.op.mode != brush::Mode::Thin) { drop(w, it->second->failed); return true; }
    follow_rays(w, whole);
    if (!lift_points(w, p, whole)) return false;
    if (!w.again && p.dabs.empty()) { if (w.released && w.rays.empty()) drop(w, w.person ? std::string() : std::string("no point of the stroke met any ground")); return w.stage == Stage::Over; }
    const bool open = open_areas(w, p, whole);
    if (w.stage != Stage::Works || w.parts.empty()) return true;  // given up, or begun again
    if (w.again && !open) return false;
    if (w.again && !ground_stands(w, p, whole)) return !p.lacks.empty();
    // what stands there is known first: a painted tree is no ground
    const bool asked = open && ask_ground(w, p, whole);
    if (!p.lacks.empty()) return true;
    const bool unlisted = w.again ? !p.listed : std::any_of(p.areas.begin(), p.areas.end(), [&](const Area& a) { return a.ready && a.paints && a.listed < p.dabs.size(); });
    const bool ends = w.released && open && asked && w.rays.empty();
    // a stroke under the pointer shows what it knows; anything else waits for all of its ground
    if ((p.news && (unlisted || asked || w.pressed)) || (ends && !p.final)) { start_round(w, p, ends, whole); if (whole) take_round(w, p); return true; }
    return false;
}

bool ObjectBrush::stands(const Work& w) const {
    for (const Part& p : w.parts) for (const Area& a : p.areas) {
        const OpenDocument* d = s_.document(a.document);
        if (!p.stays && (d == nullptr || d->revision != a.revision || a.marks != s_.edit_marks.revision)) return false;
    }
    return true;
}

void ObjectBrush::again_from(Work& w) {
    w.stage = Stage::Works;
    w.at = 0;
    w.left_out.clear();
    if (w.again) { w.parts.clear(); w.search = nullptr; return; }
    Part from = std::move(w.parts.front());
    w.parts.clear();
    Part& p = w.parts.emplace_back();
    p.run = std::make_shared<Run>();
    p.dabs = std::move(from.dabs);
    p.cells = std::move(from.cells);
    prepare(w, p.run->mind);
    for (Area& a : from.areas) {
        Area& next = p.areas.emplace_back();
        next.document = std::move(a.document);
        next.cell = a.cell;
        next.paints = a.paints;
    }
}

// Its objects go into their scenes a part at a time, between frames; whatever edits meanwhile has the rest made first.
void ObjectBrush::land(Work& w, bool whole) {
    if (!w.landing) {
        if (!stands(w)) { again_from(w); return; }
        if (std::none_of(w.parts.begin(), w.parts.end(), [](const Part& p) { return !p.run->mind.edits.empty(); })) { landed(w); return; }
        if (!s_.files_running().empty()) return;
        std::string error;
        const bool open = s_.begin_open_edit(w.document, w.side, [this, number = w.number] { if (Work* o = numbered(number)) land(*o, true); }, error);
        if (!open) { drop(w, error); return; }
        if (!stands(w)) { s_.end_open_edit(); again_from(w); return; }
        w.landing = true;
        for (Taken& t : taken_) t.stays = t.steps == s_.undo_mark() && s_.steps_after(t.since, true) == 0;
        // a stroke let go meanwhile stays newer than the step this one becomes
        for (const std::unique_ptr<Work>& o : works_) o->newer = o.get() != &w && o->released && o->stage != Stage::Over && s_.steps_after(o->since, true) == 0;
    }
    JAGE_PROFILE_ZONE("editor.paint.land", "editor");
    const std::int64_t began = platform::monotonic_ns();
    for (; w.land_part < w.parts.size(); ++w.land_part, w.land_edit = w.land_at = 0) {
        Part& p = w.parts[w.land_part];
        std::vector<brush::Mind::Edit>& edits = p.run->mind.edits;
        for (; w.land_edit < edits.size(); ++w.land_edit, w.land_at = 0) {
            brush::Mind::Edit& e = edits[w.land_edit];
            const auto area = std::find_if(p.areas.begin(), p.areas.end(), [&](const Area& a) { return a.field == e.field; });
            OpenDocument* d = area != p.areas.end() ? s_.document(area->document) : nullptr;
            if (d == nullptr) { drop(w, "a scene it paints in was closed"); return; }
            // of one that goes, what lies in it goes first
            const std::size_t total = 1 + e.gone.size() + e.objects.size(), group_at = e.removed ? e.gone.size() : 0;
            while (w.land_at < total) {
                if (!whole && platform::monotonic_ns() - began > kLandNs) return;
                const std::int64_t from = platform::monotonic_ns();
                std::vector<scene::Command> batch;
                scene::LocalId last;
                const auto next = [&] { last = last.valid() ? d->doc->free_id(last) : d->doc->next_id(); return last; };
                for (const std::size_t most = whole ? total : lands_a_tick_; w.land_at < total && batch.size() < most; ++w.land_at) {
                    const std::size_t k = w.land_at;
                    if (k == group_at) {
                        if (e.removed) batch.push_back(scene::cmd_destroy(e.group.id));
                        else if (!e.group.id.valid() && e.changed) {
                            e.group.id = next();
                            scene::Transform t;
                            t.position = e.group.origin;
                            const std::string name = std::string(schema::intern_text(e.group.set)) + (e.number > 1 ? " " + std::to_string(e.number) : std::string());
                            Object components{{"PaintedObjects", std::move(e.component)}, {"Transform", schema::to_json(*schema::find_type("Transform"), &t, scene::scene_ref_codec())}};
                            char stable[17];
                            std::snprintf(stable, sizeof stable, "%016llx", static_cast<unsigned long long>(std::max(brush::mix(brush::mix(w.stable, core::fnv1a64(area->document)), w.land_edit), scene::kFirstStableRef)));
                            scene::Command c;
                            c.type = scene::CommandType::CreateEntity;
                            c.index = 0xFFFFFFFFu;
                            c.payload = Value(Object{{"id", Value(e.group.id.str())}, {"stable", Value(std::string(stable))}, {"name", Value(name)}, {"components", Value(std::move(components))}, {"children", Value(Array{})}});
                            batch.push_back(std::move(c));
                        } else if (e.changed) {
                            scene::Command c = scene::cmd_set_component(e.group.id, "PaintedObjects", std::move(e.component));
                            c.as_is = true;
                            batch.push_back(std::move(c));
                        }
                    } else if (k - (e.removed ? 0 : 1) < e.gone.size()) batch.push_back(scene::cmd_destroy(e.gone[k - (e.removed ? 0 : 1)]));
                    else {
                        const std::size_t n = k - 1 - e.gone.size();
                        const scene::LocalId id = next();
                        e.things[n].id = id;
                        e.things[n].group = e.group.id;
                        scene::Command c;
                        c.type = scene::CommandType::CreateEntity;
                        c.parent = e.group.id;
                        c.index = 0xFFFFFFFFu;
                        c.payload = std::move(e.objects[n]);
                        c.payload.as_object().front().second = Value(id.str());
                        batch.push_back(std::move(c));
                    }
                }
                if (batch.empty()) continue;
                const std::size_t count = batch.size();
                if (const scene::Result r = s_.apply_open(*d, scene::cmd_batch(std::move(batch))); !r.ok) { drop(w, area->document + ": " + r.reason); return; }
                w.landed[area->document] = d->revision;
                if (whole) continue;
                const std::int64_t took = platform::monotonic_ns() - from;
                if (took > kLandNs / 2) lands_a_tick_ = std::max<std::uint32_t>(lands_a_tick_ / 2, 8);
                else if (took < kLandNs / 6 && count == lands_a_tick_) lands_a_tick_ = std::min<std::uint32_t>(lands_a_tick_ * 2, 1024);
            }
            w.tally.made += static_cast<std::uint32_t>(e.things.size());
            w.tally.gone += static_cast<std::uint32_t>(e.gone.size());
        }
    }
    w.landing = false;
    s_.end_open_edit();
    landed(w);
}

bool ObjectBrush::landing() const { return std::any_of(works_.begin(), works_.end(), [](const std::unique_ptr<Work>& w) { return w->landing; }); }

void ObjectBrush::landed(Work& w) {
    std::map<std::string, std::vector<brush::Mind::Edit*>> of;
    std::map<std::string, std::uint64_t> before;
    for (Part& p : w.parts) {
        for (Area& a : p.areas) before.emplace(a.document, a.revision);
        for (brush::Mind::Edit& e : p.run->mind.edits) for (const Area& a : p.areas) if (a.field == e.field) of[a.document].push_back(&e);
        for (std::size_t i = 0; i < brush::kRefusals; ++i) w.tally.refused[i] += p.run->mind.refused[i];
    }
    for (auto& [document, edits] : of) patch(document, edits, before[document]);
    w.tally.chunks = static_cast<std::uint32_t>(of.size());
    if (w.person) { tally_ = w.tally; said_ = of.empty() && !w.left_out.empty() ? w.left_out.front() : std::string(); }
    for (Taken& t : taken_) if (std::exchange(t.stays, false)) { t.since = scene::UndoStack::last_step_id(); t.steps = s_.undo_mark(); }
    for (const std::unique_ptr<Work>& o : works_) if (std::exchange(o->newer, false)) o->since = scene::UndoStack::last_step_id();
    for (const std::string& line : w.left_out) s_.log(core::Severity::Warning, "editor", "Paint Objects: " + line);
    if (w.row != nullptr) w.row.reset();
    w.resolved = replay_of(w);
    if (w.logs && !of.empty()) s_.record_command(w.command, w.resolved);
    if (w.answer != nullptr) {
        w.answer->over = true;
        w.answer->result = CommandResult::success(result_of(w));
        w.answer->result.resolved = w.resolved;
    }
    const bool shows = std::any_of(w.shows.begin(), w.shows.end(), [](const auto& e) { return !e.empty(); }) || !w.hides.empty();
    w.stage = shows && !of.empty() ? Stage::Lingers : Stage::Over;
    w.lingers_ns = platform::monotonic_ns();
    w.lingers = 3;
    w.parts.clear();
    s_.touch("tool");
    ++revision_;
}

Value ObjectBrush::result_of(const Work& w) const {
    Object refused;
    for (std::size_t i = 1; i < brush::kRefusals; ++i) if (w.tally.refused[i] != 0) refused.emplace_back(std::string(brush::refusal_text(static_cast<brush::Refusal>(i))), whole_number(w.tally.refused[i]));
    Array scenes, left;
    for (const auto& [document, revision] : w.landed) scenes.emplace_back(document);
    for (const std::string& line : w.left_out) left.emplace_back(line);
    return Value(Object{{"made", whole_number(w.tally.made)}, {"removed", whole_number(w.tally.gone)}, {"refused", Value(std::move(refused))}, {"scenes", Value(std::move(scenes))}, {"left_out", Value(std::move(left))}});
}

// The call that does the same to the same scenes.
Value ObjectBrush::replay_of(const Work& w) const {
    Object o;
    char stable[17];
    std::snprintf(stable, sizeof stable, "%016llx", static_cast<unsigned long long>(w.stable));
    if (w.again) {
        if (!w.named.empty()) o.emplace_back("set", Value(w.named));
        Array ids;
        for (const scene::LocalId id : w.ids) ids.emplace_back(id.str());
        if (!ids.empty()) o.emplace_back("ids", Value(std::move(ids)));
        if (w.area) o.emplace_back("area", Value(Array{Value(w.area->x0), Value(w.area->z0), Value(w.area->x1), Value(w.area->z1)}));
        if (w.seed) o.emplace_back("seed", whole_number(*w.seed));
        if (w.density) o.emplace_back("density", float_value(*w.density));
        o.emplace_back("stable", Value(std::string(stable)));
        return Value(std::move(o));
    }
    o.emplace_back("set", Value(w.set->name));
    o.emplace_back("mode", Value(brush::mode_name(w.op.mode)));
    Array points;
    if (!w.parts.empty()) for (const brush::Dab& d : w.parts.front().dabs)
        points.push_back(Value(Object{{"at", Value(Array{Value(d.x), Value(d.y), Value(d.z)})}, {"normal", Value(Array{float_value(d.nx), float_value(d.ny), float_value(d.nz)})}, {"radius", float_value(d.radius)}, {"joined", Value(d.joined)}}));
    o.emplace_back("points", Value(std::move(points)));
    o.emplace_back("density", float_value(w.op.density));
    o.emplace_back("soft", float_value(w.op.soft));
    if (!w.op.only.empty()) o.emplace_back("only", Value(w.op.only));
    o.emplace_back("seed", whole_number(w.with.seed));
    o.emplace_back("terrain", Value(w.with.terrain));
    o.emplace_back("objects", Value(w.with.objects));
    if (w.with.layers != ~0u) o.emplace_back("layers", whole_number(w.with.layers));
    if (w.with.loose) o.emplace_back("loose", Value(true));
    o.emplace_back("stable", Value(std::string(stable)));
    // Erase, Thin Out and Replace take fewer
    const EditorCommand* command = find_editor_command(w.command);
    if (command != nullptr) std::erase_if(o, [&](const auto& f) { return std::none_of(command->params.begin(), command->params.end(), [&](const CommandParam& p) { return p.name == f.first; }); });
    return Value(std::move(o));
}

// ---- between frames ------------------------------------------------------------------------------------------------------------

void ObjectBrush::tick() {
    ++ticks_;
    if (s_.project() == nullptr || (works_.empty() && !active())) return;
    if (s_.playing()) { release(); return; }  // the strokes go on after Stop
    Longest cost{costs_.tick_ms};
    reads_until_ = platform::monotonic_ns() + kReadNs;
    std::erase_if(held_, [&](const auto& h) { return h.second.begun && s_.document(h.first) == nullptr; });
    if (const Work* w = numbered(pressed_); w != nullptr && !here(*w)) release();
    SceneView& view = scene_view(s_);
    const std::int64_t now = platform::monotonic_ns();
    for (std::size_t i = 0; i < works_.size(); ++i) {
        Work& w = *works_[i];
        if (w.stage != Stage::Lingers) continue;
        const StreamedWorld* sw = view.streamed();
        const bool shown = w.world ? sw != nullptr && !sw->edits_waiting() && std::all_of(w.landed.begin(), w.landed.end(), [&](const auto& d) { const auto it = sw->shown.find(d.first); return it == sw->shown.end() || it->second >= d.second; })
                                   : view.edits_drawn();
        if (shown && view.edits_drawn()) { --w.lingers; ++revision_; }
        if (w.lingers <= 0 || now - w.lingers_ns > kLingerNs || !here(w)) { w.stage = Stage::Over; ++revision_; }
    }
    // one after another: a stroke works with what the one before it left
    for (std::size_t i = 0; i < works_.size(); ++i) {
        Work& w = *works_[i];
        if (w.stage == Stage::Over || w.stage == Stage::Lingers) continue;
        // one that is going into the scenes goes in whole, whatever ends it
        if (w.landing && ((w.limit_ns != 0 && now - w.began_ns > w.limit_ns) || !here(w))) { land(w, true); continue; }
        if (w.limit_ns != 0 && now - w.began_ns > w.limit_ns) { drop(w, late(w)); continue; }
        if (!here(w)) { if (w.answer != nullptr) drop(w, "the Scene view shows another scene: a stroke works on what it draws"); else if (s_.document(w.document) == nullptr) drop(w, w.document + " was closed before the stroke ended"); break; }
        if (view.renderer() == nullptr) break;
        const std::int64_t until = now + 2'000'000;
        while (w.stage == Stage::Works || w.stage == Stage::Lands) {
            const Stage at = w.stage;
            if (!advance(w, false) || at == Stage::Lands || platform::monotonic_ns() > until) break;
        }
        // nobody draws the view: its chunks and meshes come with frames of its own
        if (std::string error; w.stage == Stage::Works && w.released && !view.wanted() && view.shaders_ready() && view.stale()) {
            const std::int64_t before = platform::monotonic_ns();
            (void)view.render_now(error, false);
            cost.others += platform::monotonic_ns() - before;
        }
        break;
    }
    sweep();
    if (active()) read_ahead();
}

void ObjectBrush::read_ahead() {
    const std::shared_ptr<const brush::PaintSet> now = set();
    if (now != nullptr) (void)shapes_ready(*now, false);
    if (s_.active() == nullptr || s_.active()->doc->is_prefab()) return;
    const StreamedWorld* sw = scene_view(s_).streamed();
    if (sw == nullptr || !s_.in_edited_world(s_.active()->name)) { (void)hold(s_.active()->name, false); return; }
    if (!hovers_ || sw->index.grid().nx <= 0) return;
    const streaming::GridLookup& g = sw->index.grid();
    const std::uint32_t chunk = g.cell_of(wide(hover_.point.x), wide(hover_.point.z));
    (void)hold(chunk != streaming::kNoChunk && !sw->index.name(chunk).empty() ? sw->unit_document(chunk) : sw->name, false);
}

bool ObjectBrush::waiting() const {
    if (s_.playing()) return false;
    return std::any_of(works_.begin(), works_.end(), [&](const std::unique_ptr<Work>& w) {
        if (w->stage == Stage::Over || !here(*w)) return false;
        if (w->stage != Stage::Works) return true;
        // the end of a round and of the search wake the editor themselves
        if (w->search != nullptr && !w->search->over.load(std::memory_order_acquire)) return false;
        if (w->at >= w->parts.size()) return true;
        const Part& p = w->parts[w->at];
        return !p.run->busy || p.run->over.load(std::memory_order_acquire) || !p.asks.empty() || !p.shores.empty();
    });
}

std::string ObjectBrush::status() const {
    for (const std::unique_ptr<Work>& w : works_) {
        if (w->stage == Stage::Over || w->stage == Stage::Lingers || w->pressed) continue;
        if (w->at < w->parts.size()) for (const Area& a : w->parts[w->at].areas) if (!a.ready) return "Reads " + a.document;
        return w->again ? "Paints again" : "Painting";
    }
    if (!said_.empty()) return said_;
    std::uint32_t refused = 0;
    std::string why;
    for (std::size_t i = 1; i < brush::kRefusals; ++i) if (tally_.refused[i] != 0) { refused += tally_.refused[i]; why += (why.empty() ? "" : ", ") + std::string(brush::refusal_text(static_cast<brush::Refusal>(i))) + " " + std::to_string(tally_.refused[i]); }
    std::string line;
    if (tally_.made != 0) line = std::to_string(tally_.made) + (tally_.made == 1 ? " object" : " objects");
    if (tally_.gone != 0) line += (line.empty() ? "" : ", ") + std::to_string(tally_.gone) + " taken away";
    if (refused != 0) line += (line.empty() ? "" : "; ") + std::to_string(refused) + " places left out: " + why;
    return line;
}

// ---- the preview ---------------------------------------------------------------------------------------------------------------

void ObjectBrush::renderer_leaves() { hidden_.clear(); hidden_of_ = 0; }

bool ObjectBrush::find_entities(ecs::World& world, std::uint64_t of, const std::set<std::uint64_t>& stables, std::vector<ecs::Entity>& out) {
    if (found_.world != world.id()) { found_ = {}; found_.world = world.id(); }
    const auto take = [&] {
        out.clear();
        bool all = true;
        for (const std::uint64_t stable : stables) {
            const auto it = found_.entities.find(stable);
            const ecs::Entity e = it != found_.entities.end() ? ecs::Entity::from_id(it->second) : ecs::Entity{};
            const ecs::StableId* bears = e.valid() && world.alive(e) ? world.get_read<ecs::StableId>(e) : nullptr;
            if (bears != nullptr && bears->value == stable) out.push_back(e); else all = false;
        }
        return all;
    };
    if (take() || (found_.all && found_.of == of)) return true;
    if (found_.all) { found_.all = false; found_.of = of; found_.chunk = 0; }  // a look that goes on ends first, whatever changed meanwhile
    const std::int64_t until = platform::monotonic_ns() + kFindNs;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, false});
    std::size_t at = 0;
    for (ecs::ChunkView& v : q.chunks()) {
        if (at++ < found_.chunk) continue;
        if (platform::monotonic_ns() > until) { (void)take(); return false; }
        ++found_.chunk;
        const auto ids = v.get_read<ecs::StableId>();
        for (std::uint32_t row = 0; row < v.count; ++row) found_.entities[ids[row].value] = v.entities()[row].id();
    }
    found_.all = true;
    return take() || found_.of == of;
}

void ObjectBrush::frame(renderer::Renderer& renderer) {
    if (works_.empty() && hidden_.empty()) return;
    JAGE_PROFILE_ZONE("editor.paint.preview", "editor");
    SceneView& view = scene_view(s_);
    ecs::World* world = view.shown_world();
    if (world == nullptr) return;
    const Longest cost{costs_.frame_ms};
    std::set<std::uint64_t> stables;
    for (const std::unique_ptr<Work>& w : works_) if (w->stage != Stage::Over && here(*w)) stables.insert(w->hides.begin(), w->hides.end());
    const std::uint64_t content = brush::mix(world->id(), view.streamed() != nullptr ? view.streamed()->revision : edit_mirror(s_).structure());
    std::uint64_t of = content;
    for (const std::uint64_t stable : stables) of = brush::mix(of, stable);
    if (stables.empty()) { if (!hidden_.empty()) renderer.release_entity_group(kHeld); hidden_.clear(); hidden_of_ = 0; }
    else if (of != hidden_of_) {
        std::vector<ecs::Entity> walk;
        const bool all = find_entities(*world, content, stables, walk);
        if (all) hidden_of_ = of; else ++revision_;  // the rest is found in the next frames
        renderer.release_entity_group(kHeld);
        hidden_.clear();
        while (!walk.empty()) {
            const ecs::Entity e = walk.back();
            walk.pop_back();
            if (!world->alive(e)) continue;
            hidden_.push_back(e.id());
            renderer.hold_entity_group(world->id(), e.id(), kHeld);
            for (const schema::EntityRef c : ecs::children_of(*world, e)) walk.push_back(ecs::Entity::from_id(c.id));
        }
    }
    const Camera& cam = s_.camera;
    const float tan_half = std::max(std::tan(cam.fov * 0.5f * 0.0174532925f), 1e-3f);
    std::vector<Mat4> worlds;
    for (const std::unique_ptr<Work>& w : works_) {
        if (w->stage == Stage::Over || !here(*w) || w->set == nullptr) continue;
        for (std::size_t i = 0; i < std::min(w->shows.size(), w->set->entries.size()); ++i) {
            const std::vector<Mat4>& at = w->shows[i];
            const auto known = shapes_.find(w->set->entries[i].prefab);
            if (at.empty() || known == shapes_.end() || known->second == nullptr) continue;
            const Shape& shape = *known->second;
            // each instance at the level the frame would draw it in
            std::vector<std::vector<std::uint32_t>> levels(shape.lods.size());
            for (std::size_t l = 0; l < shape.lods.size(); ++l) {
                const Shape::Lod& lod = shape.lods[l];
                levels[l].reserve(at.size());
                for (const Mat4& m : at) {
                    const Vec3 c = m.transform_point(lod.point);
                    const float scale = std::sqrt(m.m[0] * m.m[0] + m.m[1] * m.m[1] + m.m[2] * m.m[2]);
                    const float away = std::max(std::sqrt((c.x - cam.x) * (c.x - cam.x) + (c.y - cam.y) * (c.y - cam.y) + (c.z - cam.z) * (c.z - cam.z)), 0.001f);
                    const float high = cam.orthographic ? lod.size * scale / (2 * cam.ortho_size) : lod.size * scale / (2 * away * tan_half);
                    std::uint32_t level = 0;
                    while (level < lod.heights.size() && high < lod.heights[level]) ++level;
                    levels[l].push_back(level);
                }
            }
            for (const Shape::Part& part : shape.parts) {
                if (!renderer.assets_visual_ready(part.mesh, part.materials)) { ++revision_; continue; }
                worlds.clear();
                for (std::size_t k = 0; k < at.size(); ++k) if (part.lod < 0 || levels[static_cast<std::size_t>(part.lod)][k] == part.level) worlds.push_back(at[k] * part.local);
                for (std::size_t slot = 0; slot < part.materials.size(); ++slot) {
                    renderer::DrawParams d;
                    d.mesh = part.mesh;
                    d.submesh = static_cast<std::uint32_t>(slot);
                    d.material = part.materials[slot];
                    d.layers = part.layers;
                    d.shadow_casting_mode = static_cast<renderer::ShadowCastingMode>(part.shadows);
                    renderer.draw_mesh_instanced(d, worlds);
                }
            }
        }
    }
}

// ---- the pointer ---------------------------------------------------------------------------------------------------------------

ObjectBrush::Ray ObjectBrush::ray_at(float x, float y, float width, float height, float share) const {
    float eye[3], dir[3];
    view_ray(s_.camera, width, height, x, y, eye, dir);
    return {{eye[0], eye[1], eye[2]}, {dir[0], dir[1], dir[2]}, settings.radius * share};
}

bool ObjectBrush::surface_on(const ObjectBrushSettings& with, const Ray& ray, SurfaceHit& hit, bool wait) {
    ecs::World* world = scene_view(s_).shown_world();
    const LeftOut leave = [&](std::uint64_t e) {
        if (!with.objects || ignored(e, nullptr)) return true;
        const auto* mesh = with.layers != ~0u && world != nullptr ? world->get_read<renderer::MeshRenderer>(ecs::Entity::from_id(e)) : nullptr;
        return mesh != nullptr && (mesh->layers & with.layers) == 0;
    };
    return surface_ray(s_, ray.eye, ray.direction, kReach, {}, hit, wait, false, &leave) && (with.terrain || hit.entity != 0);
}

void ObjectBrush::add_dab(Work& w, const brush::Dab& with, bool replaces) {
    Part& p = w.parts.front();
    if (replaces && !p.dabs.empty()) {
        const bool joined = p.dabs.back().joined;
        p.dabs.back() = with;
        p.dabs.back().joined = joined;
        for (Area& a : p.areas) a.listed = std::min(a.listed, p.dabs.size() - 1);
    } else {
        if (p.dabs.size() >= kMostDabs) return;
        p.dabs.push_back(with);
    }
    p.news = true;
    const brush::Box box = brush::around(p.dabs.size() > 1 ? &p.dabs[p.dabs.size() - 2] : nullptr, p.dabs.back());
    meet(w, p, box, true);
    float apart = 0;
    for (const brush::Entry& e : w.set->entries) apart = std::max({apart, e.spacing, e.room * 2});
    const double d = wide(apart);
    meet(w, p, {box.x0 - d, box.z0 - d, box.x1 + d, box.z1 + d}, false);
}

void ObjectBrush::dab(Work& w, const SurfaceHit& hit, float radius) {
    const StrokeRun::Step step = w.run.next(hit.point, hit.normal, radius);
    if (step == StrokeRun::Step::None) return;
    const bool joined = step != StrokeRun::Step::Starts && !w.parts.front().dabs.empty();
    add_dab(w, dab_at(hit.point, hit.normal, radius, joined, false), step == StrokeRun::Step::Replaces);
}

void ObjectBrush::look_along(Work& w, const Ray& ray, const SurfaceHit* hit) {
    // one after another: the ones before it may still meet something
    if (!w.rays.empty() || (hit != nullptr && hit->pending)) w.rays.push_back(ray);
    else if (hit != nullptr) dab(w, *hit, ray.radius);
}

void ObjectBrush::follow_rays(Work& w, bool whole) {
    const std::int64_t began = platform::monotonic_ns();
    while (!w.rays.empty()) {
        const Ray ray = w.rays.front();
        SurfaceHit hit;
        const bool hits = surface_on(w.with, ray, hit, whole);
        if (hits && hit.pending) {
            if (w.rays_ns == 0) w.rays_ns = began;
            if (began - w.rays_ns < waits.mesh_ns) return;
            ++w.tally.refused[static_cast<std::size_t>(brush::Refusal::Loading)];
        } else {
            w.rays_ns = 0;
            if (hits) dab(w, hit, ray.radius);
        }
        w.rays.pop_front();
        w.parts.front().news = true;
        if (!whole && platform::monotonic_ns() - began > kRaysNs) return;
    }
}

void ObjectBrush::stroke_to(Work& w, float x, float y, float width, float height, float share) {
    const float dx = x - at_x_, dy = y - at_y_;
    const int steps = stroke_steps(s_.camera, hovers_ ? &hover_ : nullptr, settings.radius * std::min(share_, share), width, height, dx, dy);
    for (int i = 1; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        const Ray ray = ray_at(at_x_ + dx * t, at_y_ + dy * t, width, height, share_ + (share - share_) * t);
        SurfaceHit hit;
        hovers_ = surface_on(w.with, ray, hit);
        if (hovers_) hover_ = hit;
        look_along(w, ray, hovers_ ? &hit : nullptr);
    }
    at_x_ = x;
    at_y_ = y;
    share_ = share;
}

void ObjectBrush::release() {
    if (Work* w = numbered(std::exchange(pressed_, 0))) {
        w->pressed = false;
        w->released = true;
        w->since = scene::UndoStack::last_step_id();
        w->newer = landing();
        if (w->parts.front().dabs.empty() && w->rays.empty()) drop(*w); else w->parts.front().news = true;
        ++revision_;
    }
}

bool ObjectBrush::pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height) {
    if (!active() || s_.playing() || s_.active() == nullptr) { release(); return false; }
    Work* w = numbered(pressed_);
    if (ev.kind == "leave") { hovers_ = false; return false; }
    if (ev.kind == "cancel") { release(); return w != nullptr; }  // a lost release ends the stroke with what it painted
    const auto hover = [&] {
        SurfaceHit hit;
        const bool hits = surface_on(settings, ray_at(x, y, width, height), hit), was = std::exchange(hovers_, hits);
        if (hits) hover_ = hit;
        return hits || was;
    };
    if (ev.kind == "down") {
        if (ev.button != 1 || ev.alt) return false;
        if (s_.active()->doc->is_prefab()) { said_ = "The brush paints in scenes, not in a prefab"; ++revision_; return true; }
        std::shared_ptr<const brush::PaintSet> with = set();
        if (with == nullptr || with->entries.empty()) { said_ = with == nullptr ? "Make a paint set first: New Set in the Paint Objects panel" : "Drag prefabs into the set in the Paint Objects panel"; ++revision_; return true; }
        (void)hover();
        said_.clear();
        brush::Op op;
        op.mode = ev.shift || ev.eraser ? brush::Mode::Erase : settings.mode;
        op.density = op.mode == brush::Mode::Thin ? settings.keep : settings.density;
        op.soft = settings.soft;
        op.only = with->find(settings.only) >= 0 ? settings.only : std::string();
        if (op.mode == brush::Mode::Paint) { op.terrain = settings.terrain; op.objects = settings.objects; op.layers = settings.layers; }
        erases_ = op.mode == brush::Mode::Erase;
        Work& next = begin(std::move(with), op);
        next.pressed = true;
        pressed_ = next.number;
        at_x_ = x;
        at_y_ = y;
        share_ = pen_width(ev);
        look_along(next, ray_at(x, y, width, height, share_), hovers_ ? &hover_ : nullptr);
        return true;
    }
    if (w == nullptr) {
        if (std::exchange(pressed_, 0) != 0) return ev.kind == "up";  // Escape ended it before the release
        erases_ = ev.shift || ev.eraser;
        return ev.kind == "move" && hover();
    }
    if (ev.kind != "move" && ev.kind != "up") return true;
    ++revision_;
    stroke_to(*w, x, y, width, height, ev.kind == "up" ? share_ : pen_width(ev));  // a pen that lifts presses no more
    if (ev.kind == "up") release();
    return true;
}

// What its job needs besides the places.
void ObjectBrush::prepare(const Work& w, brush::Mind& m) {
    m.set = w.set;
    m.set_id = schema::intern(w.set->name);
    m.stables = w.stable;
    know_ground(w, m);
}

// The names of the ground's layers and where they are read.
void ObjectBrush::know_ground(const Work& w, brush::Mind& m) {
    const StreamedWorld* sw = w.world ? scene_view(s_).streamed() : nullptr;
    if (sw == nullptr || !sw->terrain_block.set) return;
    m.layers = sw->terrain_block.layers;
    if (std::none_of(m.set->entries.begin(), m.set->entries.end(), [](const brush::Entry& e) { return !e.layers.empty(); })) return;
    std::string folder, error;
    if (!s_.project()->scene_path(sw->name, "", folder, error)) return;
    m.terrain = std::make_shared<const brush::Mind::TerrainFiles>(brush::Mind::TerrainFiles{folder, sw->terrain_block, sw->grid, s_.project()->resolved_root()});
}

bool ObjectBrush::key(platform::Key k, bool shift) {
    if (!active() || s_.playing()) return false;
    if (k == platform::Key::LeftBracket || k == platform::Key::RightBracket) {
        const bool more = k == platform::Key::RightBracket;
        float& share = settings.mode == brush::Mode::Thin ? settings.keep : settings.density;
        if (shift) share = std::clamp(share + (more ? 0.05f : -0.05f), 0.0f, 1.0f);
        else settings.radius = std::clamp(more ? settings.radius * 1.1f : settings.radius / 1.1f, 0.25f, 100.0f);
        s_.touch("tool");
        return true;
    }
    if (k != platform::Key::Escape) return false;
    if (Work* w = numbered(pressed_)) { drop(*w); pressed_ = 0; return true; }
    for (auto it = works_.rbegin(); it != works_.rend(); ++it) if ((*it)->person && !(*it)->landing && ((*it)->stage == Stage::Works || (*it)->stage == Stage::Lands)) { drop(**it); return true; }
    s_.tool = "select";
    s_.touch("tool");
    return true;
}

void ObjectBrush::paint(ui::DrawList& out, const ui::Rect& r) {
    if (!active() || !hovers_ || s_.active() == nullptr) return;
    const brush::Mode mode = erases_ ? brush::Mode::Erase : settings.mode;
    const ui::Color colour = mode == brush::Mode::Erase ? ui::Color::rgba(0.95f, 0.4f, 0.35f, 1) : mode == brush::Mode::Thin ? ui::Color::rgba(1, 0.75f, 0.2f, 1)
                             : mode == brush::Mode::Replace ? ui::Color::rgba(0.4f, 0.7f, 1, 1) : ui::Color::rgba(0.45f, 0.9f, 0.5f, 1);
    ui::Color inner = colour;
    inner.a = 0.45f;
    paint_brush_ring(s_, out, r, hover_.point, hover_.normal, settings.radius, colour);
    if (const float hard = settings.radius * (1 - settings.soft); settings.soft > 0.02f && hard > 0.02f) paint_brush_ring(s_, out, r, hover_.point, hover_.normal, hard, inner);
}

// ---- calls ---------------------------------------------------------------------------------------------------------------------

std::string ObjectBrush::late(const Work& w) const {
    char seconds[32];
    std::snprintf(seconds, sizeof seconds, "%g s", static_cast<double>(w.limit_ns) / 1e9);
    std::string why = "it did not end within " + std::string(seconds);
    if (w.at >= w.parts.size()) return why;
    const Part& p = w.parts[w.at];
    for (const Area& a : p.areas) if (!a.ready) return why + ": " + a.document + " is still loading";
    for (const auto& [cell, ground] : p.cells) if (!ground.here && !ground.late) return why + ": the ground of " + ground_of(cell) + " is still loading";
    return why;
}

CommandResult ObjectBrush::run_whole(Work& w) {
    SceneView& view = scene_view(s_);
    std::string error;
    const std::uint64_t number = w.number;
    const std::shared_ptr<Answer> answer = w.answer;
    for (int i = 0; i < 240 && (view.stale() || view.assets_loading() != 0); ++i) if (!view.render_now(error)) { drop(w, error); break; }
    while (Work* now = numbered(number)) {
        if (now->stage != Stage::Works && now->stage != Stage::Lands) break;
        if (platform::monotonic_ns() - now->began_ns > now->limit_ns) { drop(*now, late(*now)); break; }
        if (!here(*now)) { drop(*now, "the Scene view shows another scene: a stroke works on what it draws"); break; }
        if (!advance(*now, true) && !view.render_now(error)) { drop(*now, error); break; }
    }
    if (Work* now = numbered(number); now != nullptr && now->stage == Stage::Lingers) now->stage = Stage::Over;
    sweep();
    return answer->result;
}

CommandResult ObjectBrush::answer_later(Work& w) {
    if (!(s_.frame_loop && !s_.replaying() && (!s_.unattended() || s_.client_beside()))) { w.logs = false; return run_whole(w); }
    CommandResult r = CommandResult::success(Value(Object{{"painting", Value(true)}}));
    r.later = [answer = w.answer, number = w.number](Session& to, CommandResult& out) {
        if (!answer->over && object_brush(to).numbered(number) == nullptr) { out = CommandResult::fail("the stroke was given up: its project was closed"); return true; }
        if (answer->over) out = answer->result;
        return answer->over;
    };
    return r;
}

CommandResult ObjectBrush::stroke(const Request& q) {
    if (!scene_view(s_).available()) return CommandResult::fail("a stroke needs a graphics device");
    if (s_.active()->doc->is_prefab()) return CommandResult::fail("the brush paints in scenes, not in a prefab");
    std::string error;
    std::shared_ptr<const brush::PaintSet> with = set(q.set, error);
    if (with == nullptr) return CommandResult::fail(error);
    if (with->entries.empty() && q.mode != brush::Mode::Erase && q.mode != brush::Mode::Thin) return CommandResult::fail("the paint set " + q.set + " holds no prefab");
    if (!q.only.empty() && with->find(q.only) < 0) return CommandResult::fail("the paint set " + q.set + " has no " + q.only);
    if (q.points.empty()) return CommandResult::fail("a stroke needs points");
    if (q.points.size() > kMostDabs) return CommandResult::fail("a stroke holds " + std::to_string(kMostDabs) + " points at most: make several");
    brush::Op op;
    op.mode = q.mode;
    op.density = q.density;
    op.soft = q.soft;
    op.only = q.only;
    if (q.mode == brush::Mode::Paint) { op.terrain = q.terrain; op.objects = q.objects; op.layers = q.layers; }
    Work& w = begin(std::move(with), op);
    w.with.seed = q.seed;
    w.with.terrain = q.terrain;
    w.with.objects = q.objects;
    w.with.layers = q.layers;
    w.with.loose = q.loose;
    w.person = false;
    w.bring = w.released = true;
    if (q.stable != 0) w.stable = w.parts.front().run->mind.stables = q.stable;
    w.limit_ns = static_cast<std::int64_t>(q.limit_seconds * 1e9);
    w.command = q.command;
    w.answer = std::make_shared<Answer>();
    w.parts.front().raw = q.points;
    return answer_later(w);
}

CommandResult ObjectBrush::again(const Again& q, bool person) {
    if (!scene_view(s_).available()) return CommandResult::fail("painting needs a graphics device");
    if (s_.active() == nullptr || s_.active()->doc->is_prefab()) return CommandResult::fail("the brush paints in scenes, not in a prefab");
    std::string error;
    if (!q.set.empty() && set(q.set, error) == nullptr) return CommandResult::fail(error);
    for (const scene::LocalId id : q.ids) {
        const scene::Entity* e = s_.active()->doc->find(id);
        if (e == nullptr || !e->components.contains("PaintedObjects")) return CommandResult::fail(id.str() + " is no object the brush made for a set");
    }
    Work& w = begin(nullptr, {});
    w.again = true;
    w.command = "paint.again";
    w.named = q.set;
    w.ids = q.ids;
    w.area = q.area;
    w.seed = q.seed;
    w.density = q.density;
    w.person = person;
    w.bring = w.released = true;
    if (q.stable != 0) w.stable = q.stable;
    w.limit_ns = static_cast<std::int64_t>(q.limit_seconds * 1e9);
    if (s_.in_window()) w.row = std::make_unique<core::Work>("Paint Objects", true);
    if (person && s_.in_window()) return CommandResult::success();
    w.answer = std::make_shared<Answer>();
    return answer_later(w);
}

// ---- taken away by hand --------------------------------------------------------------------------------------------------------

namespace {
void taken_painted(const scene::Document& doc, const scene::Command& c, std::map<scene::LocalId, std::vector<scene::LocalId>>& out, std::set<scene::LocalId>& groups) {
    if (c.type == scene::CommandType::Batch) { for (const scene::Command& x : c.batch) taken_painted(doc, x, out, groups); return; }
    if (c.type != scene::CommandType::DestroyEntity && c.type != scene::CommandType::Reparent) return;
    const scene::Entity* e = doc.find(c.target);
    if (e == nullptr || (c.type == scene::CommandType::Reparent && c.parent == e->parent)) return;
    if (c.type == scene::CommandType::DestroyEntity && e->components.contains("PaintedObjects")) groups.insert(e->id);
    const scene::Entity* group = e->parent.valid() && e->components.contains("PaintedBy") ? doc.find(e->parent) : nullptr;
    if (group != nullptr && group->components.contains("PaintedObjects")) out[group->id].push_back(e->id);
}
}  // namespace

bool ObjectBrush::keep_free(Session& s, const scene::Document& doc, const scene::Command& command, scene::Command& out) {
    std::map<scene::LocalId, std::vector<scene::LocalId>> taken;
    std::set<scene::LocalId> groups;
    taken_painted(doc, command, taken, groups);
    for (const scene::LocalId g : groups) taken.erase(g);
    if (taken.empty()) return false;
    std::vector<scene::Command> steps;
    const schema::Type* by_type = schema::find_type("PaintedBy");
    const schema::Type* transform = schema::find_type("Transform");
    for (const auto& [group, ids] : taken) {
        brush::Group g;
        if (!brush::read_group(doc.find(group)->components.at("PaintedObjects"), g)) continue;
        auto after = std::make_shared<brush::Painted>(*g.painted);
        std::string error;
        const std::shared_ptr<const brush::PaintSet> painted = object_brush(s).set(std::string(schema::intern_text(g.set)), error);
        for (const scene::LocalId id : ids) {
            const scene::Entity& e = *doc.find(id);
            const auto place = e.components.find("Transform");
            if (place == e.components.end()) continue;
            scene::PaintedBy by;
            scene::Transform t;
            std::vector<schema::Issue> issues;
            (void)schema::from_json(*by_type, e.components.at("PaintedBy"), &by, issues, scene::scene_ref_codec());
            (void)schema::from_json(*transform, place->second, &t, issues, scene::scene_ref_codec());
            const brush::Kind kind = static_cast<brush::Kind>(by.place >> 48 & 3);
            float spacing = by.spacing > 0 ? by.spacing : painted != nullptr ? brush::spacing_of(*painted, kind) : 0;
            if (!(spacing > 0)) spacing = brush::entry_of({}, kind).spacing;
            const float x = g.origin.x + t.position.x, z = g.origin.z + t.position.z;
            after->kept_free.push_back({x, z, spacing * 0.5f, static_cast<std::uint32_t>(kind)});
            // one that was moved leaves two places
            double from_x = 0, from_z = 0;
            if (brush::Pattern(by.seed, kind, spacing).at(by.place, from_x, from_z) && std::hypot(from_x - wide(x), from_z - wide(z)) > 0.1) after->kept_free.push_back({static_cast<float>(from_x), static_cast<float>(from_z), spacing * 0.5f, static_cast<std::uint32_t>(kind)});
        }
        g.painted = std::move(after);
        steps.push_back(scene::cmd_set_component(group, "PaintedObjects", brush::group_json(g)));
        steps.back().as_is = true;
    }
    if (steps.empty()) return false;
    if (command.type == scene::CommandType::Batch) { out = command; out.batch.insert(out.batch.begin(), steps.begin(), steps.end()); }
    else { steps.push_back(command); out = scene::cmd_batch(std::move(steps)); }
    return true;
}

// ---- the session ---------------------------------------------------------------------------------------------------------------

ObjectBrush& object_brush(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state("editor.object_brush");
    if (st == nullptr) st = std::make_unique<ObjectBrush>(s);
    return static_cast<ObjectBrush&>(*st);
}
ObjectBrush* find_object_brush(Session& s) { return static_cast<ObjectBrush*>(s.command_state("editor.object_brush").get()); }

namespace {
void tick_object_brush(Session& s) { if (ObjectBrush* b = find_object_brush(s); b != nullptr || s.tool == kPaintTool) (b != nullptr ? *b : object_brush(s)).tick(); }
void close_object_brush(Session& s) { if (ObjectBrush* b = find_object_brush(s)) b->project_leaves(); }
JAGE_EDITOR_SESSION_HOOK(.name = "object brush", .tick = &tick_object_brush, .project_closing = &close_object_brush);
}  // namespace

}  // namespace jage::editor
