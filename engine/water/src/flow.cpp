// Flow fields and the water clock of lakes and rivers (manual 37, "Flow fields", "The water clock"): runtime data a world keeps beside
// its Water entities, by the world's address as the spline subsystem keeps its curves, released with the world.
#include <algorithm>
#include <atomic>
#include <iterator>
#include <utility>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/origin.hpp"
#include "jage/water/water.hpp"
#include "phase.hpp"
#include "exposure.hpp"
#include "flow_asset.hpp"
#include "bank_asset.hpp"
#include "surf.hpp"

namespace jage::water {
namespace {

// With only worker zero, a background job can run inline on the frame.
class FileReader {
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::function<void()>> queue_;
    platform::ThreadHandle thread_;
    bool stopping_ = false;

    void run() {
        platform::set_current_thread_name("jage-water-io");
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(mutex_);
                changed_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            task();
        }
    }

public:
    ~FileReader() {
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        if (thread_.joinable) platform::join_thread(thread_);
    }
    bool post(std::function<void()> task) {
        const std::lock_guard lock(mutex_);
        if (!thread_.joinable && !platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* p) { static_cast<FileReader*>(p)->run(); }, this, thread_)) return false;
        queue_.push_back(std::move(task));
        changed_.notify_one();
        return true;
    }
};

struct Table {
    detail::BodyCache bodies;
    std::mutex mutex;
    std::unordered_map<std::uint64_t, detail::WaterBinding<StoredFlowField>> fields;
    std::unordered_map<std::uint64_t, std::shared_ptr<detail::BankAsset>> banks;
    bool timed = false;
    double seconds = 0;
    bool evolving = false;  // the ripples' own evolution time is set
    double evolution = 0;
    std::unique_ptr<scene::OriginWatch> phase_watch;
    bool frame_refused = false;  // said once until the world's origin has an authored frame
};
// never destroyed: a World that outlives the statics of this file still calls release from its destructor
struct Tables {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::unique_ptr<Table>> map;
};
Tables& tables() {
    static Tables* t = new Tables;
    return *t;
}
Table* find(const ecs::World& world, bool make) {
    Tables& all = tables();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.map.find(&world);
    if (it != all.map.end()) return it->second.get();
    if (!make) return nullptr;
    return (all.map[&world] = std::make_unique<Table>()).get();
}
std::atomic<std::uint64_t> g_generation{0};
std::atomic<std::uint64_t> g_water_assets{0};

void release(ecs::World& world) {
    release_dry_volumes(world);
    release_surf(world);
    Tables& all = tables();
    std::unique_ptr<Table> gone;
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.map.find(&world);
    if (it == all.map.end()) return;
    gone = std::move(it->second);
    all.map.erase(it);
}

bool refuse(const std::string& why) {
    core::emit(core::Severity::Error, "water", "set_flow_field: " + why);
    return false;
}

}  // namespace

bool surface_phase_frame(ecs::World& world, core::geo::Mat3d& rotation, core::Vec3d& height, core::Vec3d& offset) {
    Table& t = *find(world, true);
    const std::lock_guard<std::mutex> lock(t.mutex);
    if (!t.phase_watch) t.phase_watch = std::make_unique<scene::OriginWatch>(world);
    (void)t.phase_watch->moved();
    rotation = {};
    height = {};
    offset = {};
    // a Flat world samples its sea in world coordinates, which are the authored ones
    if (!t.phase_watch->has_origin() || t.phase_watch->space() == scene::WorldSpace::Flat) return true;
    const core::Vec3d current = t.phase_watch->origin();
    const core::Vec3d anchor = t.phase_watch->frame_origin();
    if (!std::isfinite(anchor.x) || !std::isfinite(anchor.y) || !std::isfinite(anchor.z) || (anchor.x == 0 && anchor.y == 0 && anchor.z == 0)) {
        if (!t.frame_refused)
            core::emit(core::Severity::Error, "water", "the world's SceneOrigin has no authored frame (WorldOrigin frame_ecef): its sea is not sampled and its water not drawn (manual 37, \"The wave phase frame\")");
        t.frame_refused = true;
        return false;
    }
    t.frame_refused = false;
    if (std::memcmp(&current, &anchor, sizeof current) == 0) return true;
    const core::geo::LocalFrame from = core::geo::enu_frame_at(current);
    const core::geo::LocalFrame to = core::geo::enu_frame_at(anchor);
    const core::geo::Mat3d full = core::geo::mul(core::geo::engine_rotation(to), core::geo::transpose(core::geo::engine_rotation(from)));
    const core::Vec3d shift = core::geo::transfer(from, to, {});
    // the anchor's tangent-plane coordinates of the current horizontal plane; the current vertical stays the vertical
    rotation.m[0] = full.m[0]; rotation.m[1] = 0; rotation.m[2] = full.m[2];
    rotation.m[3] = 0; rotation.m[4] = 1; rotation.m[5] = 0;
    rotation.m[6] = full.m[6]; rotation.m[7] = 0; rotation.m[8] = full.m[8];
    height = {full.m[1], 0, full.m[7]};
    offset = {shift.x, 0, shift.z};
    return true;
}

detail::BodyCache& detail::body_cache(ecs::World& world) { return find(world, true)->bodies; }

std::uint64_t water_asset_revision() noexcept { return g_water_assets.load(std::memory_order_acquire); }

void detail::water_assets_changed() {
    g_water_assets.fetch_add(1, std::memory_order_release);
    platform::wake_events();
}

bool detail::queue_water_asset(std::function<void()> load) {
    if (jobs::worker_count() > 1) {
        jobs::run(jobs::JobDesc{"water.asset-load", "water", std::move(load), nullptr, nullptr, true, true});
        return true;
    }
    static FileReader reader;
    return reader.post(std::move(load));
}

std::uint64_t detail::next_flow_generation() { return ++g_generation; }

bool detail::valid_rectangle(const FlowField& f) {
    return f.max.x > f.min.x && f.max.y > f.min.y && std::isfinite(f.max.x - f.min.x) && std::isfinite(f.max.y - f.min.y);
}

static bool valid_stroke(const FlowPaint& p) {
    return std::isfinite(p.centre.x) && std::isfinite(p.centre.y) && std::isfinite(p.radius) &&
           p.radius > 0 && p.radius <= 10000 && p.weight > 0 && p.weight <= 1 &&
           std::isfinite(p.current.vx) && std::isfinite(p.current.vz) && p.current.turbulence >= 0 && p.current.turbulence <= 1;
}

bool paint_flow(FlowField& f, FlowPaint stroke, std::string& error) {
    if (!valid_stroke(stroke) || f.paint.size() >= 4096) { error = "invalid stroke or more than 4096 strokes"; return false; }
    if (!f.width || !f.height || f.width > kMaxFlowFieldCells || f.height > kMaxFlowFieldCells ||
        f.cells.size() != std::size_t{f.width} * f.height) { error = "invalid current to paint"; return false; }
    const float dx = (f.max.x - f.min.x) / static_cast<float>(f.width);
    const float dz = (f.max.y - f.min.y) / static_cast<float>(f.height);
    if (!std::isfinite(dx) || !std::isfinite(dz) || dx <= 0 || dz <= 0) { error = "invalid field rectangle"; return false; }
    const auto from = [&](float p, float size, std::uint32_t count) {
        return static_cast<std::uint32_t>(std::clamp(std::floor(p / size), 0.0f, static_cast<float>(count)));
    };
    const float x = stroke.centre.x - f.min.x, z = stroke.centre.y - f.min.y;
    const auto c0 = from(x - stroke.radius, dx, f.width), r0 = from(z - stroke.radius, dz, f.height);
    for (auto r = r0; r < f.height && static_cast<float>(r) * dz <= z + stroke.radius; ++r) {
        for (auto c = c0; c < f.width && static_cast<float>(c) * dx <= x + stroke.radius; ++c) {
            const float a = (static_cast<float>(c) + 0.5f) * dx - x, b = (static_cast<float>(r) + 0.5f) * dz - z;
            const float u = 1 - std::sqrt(a * a + b * b) / stroke.radius;
            if (u <= 0) continue;
            const float t = u * u * (3 - 2 * u) * stroke.weight;
            auto& cell = f.cells[std::size_t{r} * f.width + c];
            const auto towards = [t](float& value, float to) { value += (to - value) * t; };
            towards(cell.vx, stroke.current.vx);
            towards(cell.vz, stroke.current.vz);
            towards(cell.turbulence, stroke.current.turbulence);
        }
    }
    f.paint.push_back(stroke);
    return true;
}

namespace {
std::string value_of(float value) {
    if (!std::isfinite(value)) return std::isnan(value) ? "NaN" : (value < 0 ? "-infinity" : "infinity");
    char text[48];
    return std::string(text, std::to_chars(text, text + sizeof text, value).ptr);
}
}

bool detail::validate_flow_header(const FlowField& f, std::size_t mask, std::size_t strokes, std::size_t drops, std::size_t bands, std::string& error) {
    const auto fail = [&](const std::string& field, std::size_t offset, std::size_t got, const std::string& range) {
        error = "JAGEFLOW " + field + " at byte " + std::to_string(offset) + " is " + std::to_string(got) + ", expected " + range;
        return false;
    };
    if (!f.width || f.width > kMaxFlowFieldCells) return fail("width", 12, f.width, "1 to " + std::to_string(kMaxFlowFieldCells));
    if (!f.height || f.height > kMaxFlowFieldCells) return fail("height", 16, f.height, "1 to " + std::to_string(kMaxFlowFieldCells));
    if (!valid_rectangle(f)) {
        const bool x = !(f.max.x > f.min.x && std::isfinite(f.max.x - f.min.x));
        error = std::string("JAGEFLOW ") + (x ? "X bounds at bytes 20 and 28" : "Z bounds at bytes 24 and 32") +
                " are " + value_of(x ? f.min.x : f.min.y) + " and " + value_of(x ? f.max.x : f.max.y) + ", expected a finite positive span";
        return false;
    }
    if (mask > 1) return fail("white water flag", 44, mask, "0 or 1");
    if (strokes > 4096) return fail("stroke count", 48, strokes, "0 to 4096");
    if (drops > 65536) return fail("drop count", 52, drops, "0 to 65536");
    if (bands == 1 || bands > 65536) return fail("band count", 56, bands, "0 or 2 to 65536");
    if (f.outlet > RiverOutlet::Sea || (bands == 0 && f.outlet != RiverOutlet::None))
        return fail("outlet", 60, static_cast<std::size_t>(f.outlet), bands ? "0 to 3" : "0 without bands");
    return true;
}

bool detail::validate_flow_grid(const FlowField& field, std::size_t cells, std::size_t white, std::string& error) {
    if (!validate_flow_header(field, white != 0, field.paint.size(), field.drops.size(), field.sheet.size(), error)) return false;
    const auto expected = std::size_t{field.width} * field.height;
    if (cells == expected && (!white || white == expected)) return true;
    error = std::string("JAGEFLOW ") + (cells != expected ? "cell" : "white water") + " count is " +
            std::to_string(cells != expected ? cells : white) + ", expected " + std::to_string(expected);
    return false;
}

bool detail::validate_flow(FlowField& field, std::string& error) {
    if (!validate_flow_grid(field, field.cells.size(), field.white_water.size(), error)) return false;
    const auto bad = [&](const char* record, std::size_t i, const char* lane, float value, const char* allowed) {
        error = std::string("JAGEFLOW ") + record + "[" + std::to_string(i) + "]." + lane + " is " + value_of(value) + ", expected " + allowed;
        return false;
    };
    const auto point = [&](const char* record, std::size_t i, const char* name, Vec3 p) {
        if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) return true;
        error = std::string("JAGEFLOW ") + record + "[" + std::to_string(i) + "]." + name + " is [" +
                value_of(p.x) + "," + value_of(p.y) + "," + value_of(p.z) + "], expected three finite coordinates";
        return false;
    };
    const auto current = [&](const char* record, std::size_t i, const FlowCell& c) {
        if (!std::isfinite(c.vx)) return bad(record, i, "vx", c.vx, "finite m/s");
        if (!std::isfinite(c.vz)) return bad(record, i, "vz", c.vz, "finite m/s");
        if (!std::isfinite(c.turbulence)) return bad(record, i, "turbulence", c.turbulence, "a finite value");
        return true;
    };
    for (std::size_t i = 0; i < field.cells.size(); ++i) {
        FlowCell& c = field.cells[i];
        if (!current("cell", i, c)) return false;
        c.turbulence = std::fmin(1.0f, std::fmax(0.0f, c.turbulence));
    }
    for (std::size_t i = 0; i < field.paint.size(); ++i) {
        const auto& p = field.paint[i];
        if (!std::isfinite(p.centre.x)) return bad("stroke", i, "x", p.centre.x, "finite metres");
        if (!std::isfinite(p.centre.y)) return bad("stroke", i, "z", p.centre.y, "finite metres");
        if (!(p.radius > 0 && p.radius <= 10000)) return bad("stroke", i, "radius", p.radius, "over 0 to 10000 metres");
        if (!current("stroke", i, p.current)) return false;
        if (p.current.turbulence < 0 || p.current.turbulence > 1) return bad("stroke", i, "turbulence", p.current.turbulence, "0 to 1");
        if (!(p.weight > 0 && p.weight <= 1)) return bad("stroke", i, "weight", p.weight, "over 0 to 1");
    }
    for (std::size_t i = 0; i < field.drops.size(); ++i) {
        const auto& d = field.drops[i];
        if (!point("drop", i, "lip", d.lip) || !point("drop", i, "foot", d.foot)) return false;
        if (!(std::isfinite(d.width) && d.width > 0)) return bad("drop", i, "width", d.width, "finite positive metres");
        if (!(std::isfinite(d.height) && d.height > 0)) return bad("drop", i, "height", d.height, "finite positive metres");
        if (!(std::isfinite(d.discharge) && d.discharge >= 0)) return bad("drop", i, "discharge", d.discharge, "finite nonnegative m3/s");
        if (!current("drop", i, {d.velocity.x, d.velocity.y, 0})) return false;
    }
    for (std::size_t i = 0; i < field.sheet.size(); ++i) {
        const auto& b = field.sheet[i];
        if (!point("band", i, "left", b.left) || !point("band", i, "right", b.right)) return false;
        if (!std::isfinite(b.depth) || b.depth < 0) return bad("band", i, "depth", b.depth, "finite nonnegative metres");
        if (!std::isfinite(b.fall) || b.fall < 0) return bad("band", i, "fall", b.fall, "finite nonnegative metres");
    }
    return true;
}

void detail::bind_bank(ecs::World& world, ecs::Entity entity, std::shared_ptr<BankAsset> asset) {
    Table& t = *find(world, true);
    const std::lock_guard lock(t.mutex);
    t.banks[entity.id()] = std::move(asset);
    water_assets_changed();
}
std::shared_ptr<detail::BankAsset> detail::bank_asset(ecs::World& world, ecs::Entity entity) {
    Table* t = find(world, false);
    if (!t) return {};
    const std::lock_guard lock(t->mutex);
    const auto it = t->banks.find(entity.id());
    return it != t->banks.end() ? it->second : nullptr;
}

void detail::bind_flow(ecs::World& world, ecs::Entity entity, std::shared_ptr<Current> asset) {
    Table& t = *find(world, true);
    const std::lock_guard<std::mutex> lock(t.mutex);
    t.fields[entity.id()].bind(std::move(asset));
    ++t.bodies.flows;
}

static void forget_flow(ecs::World& world, ecs::Entity entity) {
    Table* t = find(world, false);
    if (!t) return;
    const std::lock_guard<std::mutex> lock(t->mutex);
    t->fields.erase(entity.id());
    t->banks.erase(entity.id());
}

bool set_flow_field(ecs::World& world, ecs::Entity entity, FlowField field) {
    if (!world.alive(entity) || world.get_read<Water>(entity) == nullptr) return refuse("the entity has no Water");
    std::string error;
    if (!detail::validate_flow(field, error)) return refuse(error);
    auto stored = std::make_shared<StoredFlowField>();
    stored->reaches = detail::sheet_reaches(field.sheet);
    stored->field = std::move(field);
    stored->generation = detail::next_flow_generation();
    Table& t = *find(world, true);
    const std::lock_guard<std::mutex> lock(t.mutex);
    if (!t.phase_watch) t.phase_watch = std::make_unique<scene::OriginWatch>(world);
    (void)t.phase_watch->moved();
    if (t.phase_watch->has_origin()) stored->origin = t.phase_watch->origin();
    t.fields[entity.id()].set(std::move(stored));
    ++t.bodies.flows;
    return true;
}

void clear_flow_field(ecs::World& world, ecs::Entity entity) {
    Table* t = find(world, false);
    if (t == nullptr) return;
    const std::lock_guard<std::mutex> lock(t->mutex);
    if (const auto it = t->fields.find(entity.id()); it != t->fields.end()) { it->second.clear(); ++t->bodies.flows; }
}

std::shared_ptr<const StoredFlowField> flow_field(const ecs::World& world, ecs::Entity entity) {
    Table* t = find(world, false);
    if (!t || !world.alive(entity)) return {};
    const auto* water = world.get_read<Water>(entity);
    if (!water) return {};
    const std::lock_guard<std::mutex> lock(t->mutex);
    const auto it = t->fields.find(entity.id());
    return it != t->fields.end() ? it->second.read(water->flow_field.id) : nullptr;
}

void detail::read_flows(ecs::World& world, std::span<WaterRow> rows) {
    if (rows.empty()) return;
    Table* t = find(world, false);
    if (!t) return;
    core::Vec3d now{}, anchor{};
    scene::WorldSpace space = scene::WorldSpace::Geodetic;
    {
        const std::lock_guard<std::mutex> lock(t->mutex);
        if (t->fields.empty()) return;
        for (auto& row : rows) {
            const auto it = t->fields.find(row.entity.id());
            if (it == t->fields.end()) continue;
            row.flow.data = it->second.read(row.water.flow_field.id);
            if (row.water.kind != WaterKind::River) continue;
            auto source = row.flow.data;
            if (!source || source->field.sheet.empty()) source = it->second.read_asset(row.water.flow_field.id);
            if (source && !source->field.sheet.empty()) row.sheet.data = std::move(source);
        }
        if (!t->phase_watch) t->phase_watch = std::make_unique<scene::OriginWatch>(world);
        (void)t->phase_watch->moved();
        if (!t->phase_watch->has_origin()) return;
        now = t->phase_watch->origin();
        anchor = t->phase_watch->frame_origin();
        space = t->phase_watch->space();
    }
    const auto place = [&](FlowView& view) {
        if (!view.data) return;
        auto at = view.data->origin;
        if (space == scene::WorldSpace::Flat) {
            view.shift = {now.x - at.x, now.y - at.y, now.z - at.z};
            return;
        }
        if (at.x == 0 && at.y == 0 && at.z == 0) at = anchor;
        if ((at.x == 0 && at.y == 0 && at.z == 0) || (at.x == now.x && at.y == now.y && at.z == now.z)) return;
        const auto from = core::geo::enu_frame_at(now), to = core::geo::enu_frame_at(at);
        view.to_field = core::geo::mul(core::geo::engine_rotation(to), core::geo::transpose(core::geo::engine_rotation(from)));
        view.shift = core::geo::transfer(from, to, {});
    };
    for (auto& row : rows) {
        place(row.flow);
        if (row.flow.data == row.sheet.data) row.sheet = row.flow;
        else place(row.sheet);
    }
}

detail::FlowView detail::placed_flow(ecs::World& world, ecs::Entity entity, const Water& water) {
    WaterRow row{entity, water, {}};
    read_flows(world, {&row, 1});
    return row.flow;
}

void set_surface_time(ecs::World& world, double seconds) {
    Table& t = *find(world, true);
    const std::lock_guard<std::mutex> lock(t.mutex);
    t.timed = std::isfinite(seconds);
    t.seconds = t.timed ? seconds : 0.0;
}

void clear_surface_time(ecs::World& world) {
    Table* t = find(world, false);
    if (t == nullptr) return;
    const std::lock_guard<std::mutex> lock(t->mutex);
    t->timed = false;
}

bool surface_time(const ecs::World& world, double& seconds) {
    Table* t = find(world, false);
    if (t == nullptr) return false;
    const std::lock_guard<std::mutex> lock(t->mutex);
    if (t->timed) seconds = t->seconds;
    return t->timed;
}

void set_surface_evolution_time(ecs::World& world, double seconds) {
    Table& t = *find(world, true);
    const std::lock_guard<std::mutex> lock(t.mutex);
    t.evolving = std::isfinite(seconds);
    t.evolution = t.evolving ? seconds : 0.0;
}

void clear_surface_evolution_time(ecs::World& world) {
    Table* t = find(world, false);
    if (t == nullptr) return;
    const std::lock_guard<std::mutex> lock(t->mutex);
    t->evolving = false;
}

bool surface_evolution_time(const ecs::World& world, double& seconds) {
    Table* t = find(world, false);
    if (t == nullptr) return false;
    const std::lock_guard<std::mutex> lock(t->mutex);
    if (t->evolving) seconds = t->evolution;
    return t->evolving;
}

void UniformFlowHistory::observe(double seconds, Vec2 velocity) {
    const double t = std::isfinite(seconds) ? seconds : 0.0;
    const Vec2 v{std::isfinite(velocity.x) ? velocity.x : 0.0f, std::isfinite(velocity.y) ? velocity.y : 0.0f};
    if (!started) {
        started = true;
        initial = v;
        return;
    }
    if (changes.empty()) {
        if (v.x == initial.x && v.y == initial.y) return;
        changes.push_back({t, v});
        return;
    }
    auto pop_if_noop = [&]() {
        if (changes.empty()) return;
        const Vec2 prev = changes.size() >= 2 ? changes[changes.size() - 2].velocity : initial;
        if (changes.back().velocity.x == prev.x && changes.back().velocity.y == prev.y) changes.pop_back();
    };
    if (t >= changes.back().time) {
        if (v.x == changes.back().velocity.x && v.y == changes.back().velocity.y) return;
        if (t == changes.back().time) {
            changes.back().velocity = v;
            pop_if_noop();
        } else {
            changes.push_back({t, v});
        }
    } else {
        const auto it = std::upper_bound(changes.begin(), changes.end(), t, [](double x, const UniformFlowSegment& s) { return x < s.time; });
        changes.erase(it, changes.end());
        const Vec2 cur = changes.empty() ? initial : changes.back().velocity;
        if (v.x == cur.x && v.y == cur.y) return;
        if (!changes.empty() && changes.back().time == t) {
            changes.back().velocity = v;
            pop_if_noop();
        } else {
            changes.push_back({t, v});
        }
    }
    // bound memory in long sessions while retaining at least two flow cycles for cycles up to 60 s (120 s)
    if (changes.size() > 128 && t >= changes.back().time) {
        const double cutoff = t - 120.0;
        std::size_t drop = 0;
        while (drop + 1 < changes.size() && changes[drop + 1].time <= cutoff) ++drop;
        if (drop > 0) {
            initial = changes[drop - 1].velocity;
            changes.erase(changes.begin(), changes.begin() + static_cast<std::ptrdiff_t>(drop));
        }
    }
}

UniformFlowDrift UniformFlowHistory::evaluate(double seconds, float flow_cycle) const noexcept {
    UniformFlowDrift out{};
    if (!started || changes.empty()) return out;
    const double t = std::isfinite(seconds) ? seconds : 0.0;
    const double cyc = std::max(static_cast<double>(std::isfinite(flow_cycle) ? flow_cycle : 4.0f), 0.1);
    const double u = t / cyc;
    const double k0 = std::floor(u);
    const double p0 = u - k0;
    const double r0 = k0 * cyc;
    const double r1 = (std::floor(u + 0.5) - 0.5) * cyc;
    // once every recorded change lies at or before both phase resets, the stateless path matches and uploads can stop
    if (changes.back().time <= std::min(r0, r1)) return out;
    const auto integrate = [&](double a, double b) {
        double dx = 0.0, dz = 0.0;
        double cur = a;
        auto it = std::upper_bound(changes.begin(), changes.end(), a, [](double x, const UniformFlowSegment& s) { return x < s.time; });
        Vec2 v = it == changes.begin() ? initial : std::prev(it)->velocity;
        while (it != changes.end() && it->time < b) {
            const double dt = it->time - cur;
            dx += dt * static_cast<double>(v.x);
            dz += dt * static_cast<double>(v.y);
            cur = it->time;
            v = it->velocity;
            ++it;
        }
        const double dt = b - cur;
        dx += dt * static_cast<double>(v.x);
        dz += dt * static_cast<double>(v.y);
        return std::pair<double, double>{dx, dz};
    };
    const auto [d0x, d0z] = integrate(r0, t);
    const auto [d1x, d1z] = integrate(r1, t);
    out.offset0 = {static_cast<float>(-d0x), static_cast<float>(-d0z)};
    out.offset1 = {static_cast<float>(-d1x) + 0.37f, static_cast<float>(-d1z) + 0.61f};
    out.blend = static_cast<float>(std::fabs(1.0 - 2.0 * p0));
    out.active = true;
    return out;
}

}  // namespace jage::water

static const jage::schema::Registration jage_water_flow_world_hook{[] {
    jage::ecs::on_world_destroy(&jage::water::release);
    jage::ecs::on_entity_destroy(&jage::water::forget_flow);
    jage::water::detail::register_flows();
    jage::water::detail::register_exposures();
    jage::water::detail::register_banks();
}};
