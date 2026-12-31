// The fixed-step scheduler and the time control.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <numeric>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"

namespace jage::sim {

namespace {
struct SimStepGuard {
    explicit SimStepGuard(ecs::World& w) noexcept : world(w), depth(core::thread_step_depth()) {
        core::set_thread_step_depth(depth + 1);
        world.enter_step();
    }
    ~SimStepGuard() noexcept {
        world.leave_step();
        core::set_thread_step_depth(depth);
    }
    SimStepGuard(const SimStepGuard&) = delete;
    SimStepGuard& operator=(const SimStepGuard&) = delete;
    ecs::World& world;
    std::uint32_t depth;
};
}  // namespace

struct Simulation::Record {
    System sys;
    ecs::SystemDesc desc;      // chunk systems: the run_systems declaration, `user` is this record
    std::uint32_t period = 1;  // base steps per run (0 in Presentation)
    std::uint32_t registration = 0;
    std::uint64_t next_due = 1;
    std::uint64_t turn = ~std::uint64_t{0};  // the step_serial_ in which its turn came last
    std::uint64_t runs = 0;
    const Clock* lod_clock = nullptr;
    std::uint64_t selected_rows = 0, skipped_rows = 0;
    bool invalid_lod_reported = false;
    Tick tick;                 // written on the main thread before the phase, read by the chunk calls
    bool removed = false;
    bool pending_remove = false;
    bool world = false;        // a registered world system: scheduled, but not one of the caller's systems
};

namespace {
constexpr std::int64_t kMaxFrameCap = 60 * kNanosecondsPerSecond;  // keeps real_ns * scale_num inside int64
}  // namespace

void Simulation::each_chunk(ecs::World& w, ecs::ChunkView& v, void* record) {
    const Record& r = *static_cast<const Record*>(record);
    if (r.lod_clock == nullptr) {
        r.sys.each(w, v, r.tick, r.sys.user);
        return;
    }
    const auto lod = SimulationLod::unpack(v.shared_value(ecs::type_id<SimulationLod>()));
    const Clock& clock = *r.lod_clock;
    Tick t = r.tick;
    t.period = lod.period;
    t.cycle = (t.step - 1 - lod.phase) / lod.period;
    t.dt = static_cast<double>(lod.period) / static_cast<double>(clock.base_hz);
    const auto offset = (t.step - 1) % clock.base_hz;
    t.dt_ns = clock.elapsed_ns(offset + lod.period) - clock.elapsed_ns(offset);
    r.sys.each(w, v, t, r.sys.user);
}

namespace {
std::vector<WorldSystems>& world_systems() {
    static std::vector<WorldSystems> all;
    return all;
}
std::atomic<std::uint32_t> g_project_base_hz{0};
}  // namespace

std::uint32_t project_base_hz(std::uint32_t otherwise) noexcept { const std::uint32_t hz = g_project_base_hz.load(std::memory_order_relaxed); return hz != 0 ? hz : otherwise; }
void set_project_base_hz(std::uint32_t hz) noexcept { g_project_base_hz.store(hz, std::memory_order_relaxed); }

Simulation::Simulation(ecs::World& world, std::uint32_t base_hz, std::int64_t epoch_ns) : world_(world) {
    if (base_hz == 0 || base_hz > kMaxBaseHz) {
        core::emit(core::Severity::Error, "sim", "base rate " + std::to_string(base_hz) + " Hz is outside 1 to 1000000 Hz: using 30 Hz");
        base_hz = kDefaultBaseHz;
    }
    clock_.base_hz = base_hz;
    clock_.epoch_ns = epoch_ns;
    attaching_ = true;
    for (const WorldSystems attach : world_systems()) attached_.push_back(attach(*this));
    attaching_ = false;
}

namespace {
std::vector<FrameComposer>& frame_composers() {
    static std::vector<FrameComposer> all;
    return all;
}
}  // namespace

void register_frame_composer(FrameComposer compose) {
    std::vector<FrameComposer>& all = frame_composers();
    if (std::find(all.begin(), all.end(), compose) == all.end()) all.push_back(compose);
}

void compose_frame(ecs::World& world) {
    for (const FrameComposer compose : frame_composers()) compose(world);
}

void register_world_systems(WorldSystems attach) {
    std::vector<WorldSystems>& all = world_systems();
    if (std::find(all.begin(), all.end(), attach) == all.end()) all.push_back(attach);
}

Simulation::~Simulation() {
    auto release_record = [](Record& r) {
        if (r.removed) return;
        void (*on_remove)(void*) = r.sys.on_remove;
        void* user = r.sys.user;
        r.removed = true;
        r.pending_remove = false;
        r.sys = System{};
        r.desc = ecs::SystemDesc{};
        if (on_remove != nullptr) on_remove(user);
    };
    for (std::unique_ptr<Record>& r : pending_adds_) release_record(*r);
    pending_adds_.clear();
    pending_removes_.clear();
    for (std::unique_ptr<Record>& r : records_) release_record(*r);
}

System declared(const schema::SystemType& d) {
    System s;
    s.name = d.name;
    s.subsystem = d.subsystem;
    s.group = d.group;
    s.hz = d.hz;
    s.phase = d.phase;
    s.order = d.order;
    s.writes.assign(d.writes.begin(), d.writes.end());
    s.reads.assign(d.reads.begin(), d.reads.end());
    return s;
}

System declared(std::string_view declared_name) { return declared(schema::declared_system(declared_name)); }

void Simulation::commit_add(std::unique_ptr<Record> r) {
    const auto id = static_cast<SystemId>(records_.size());
    const unsigned group = static_cast<unsigned>(r->sys.group);
    if (r->period != 0) {
        const std::uint64_t at = clock_.step % r->period;
        r->next_due = clock_.step + (r->sys.phase + r->period - at) % r->period + 1;
    }
    records_.push_back(std::move(r));
    std::vector<std::uint32_t>& order = order_[group];
    order.push_back(id);
    std::stable_sort(order.begin(), order.end(), [this](std::uint32_t a, std::uint32_t b) {
        return records_[a]->sys.order != records_[b]->sys.order ? records_[a]->sys.order < records_[b]->sys.order : a < b;
    });
    phase_.resize(records_.size());
    phase_records_.resize(records_.size());
}

void Simulation::commit_remove(SystemId id) {
    if (id >= records_.size() || records_[id]->removed) return;
    Record& r = *records_[id];
    std::erase(order_[static_cast<unsigned>(r.sys.group)], id);
    void (*on_remove)(void*) = r.sys.on_remove;
    void* user = r.sys.user;
    r.removed = true;
    r.pending_remove = false;
    r.sys = System{};  // the id stays taken, its declaration is freed
    r.desc = ecs::SystemDesc{};
    if (on_remove != nullptr) on_remove(user);
}

void Simulation::apply_pending() {
    while (!pending_adds_.empty() || !pending_removes_.empty()) {
        std::vector<std::unique_ptr<Record>> adds;
        adds.swap(pending_adds_);
        for (std::unique_ptr<Record>& r : adds) commit_add(std::move(r));
        std::vector<SystemId> removes;
        removes.swap(pending_removes_);
        for (const SystemId id : removes) commit_remove(id);
    }
}

SystemId Simulation::add(System s, std::string* error) {
    std::string why;
    const bool is_main = s.main != nullptr;
    const bool lod = s.query != nullptr && std::ranges::find(s.query->desc().shared_types, ecs::type_id<SimulationLod>()) != s.query->desc().shared_types.end();
    std::uint32_t period = 1;
    if (!can_modify_schedule()) {
        why = "cannot add a system from a parallel chunk system or another thread while the simulation is stepping";
    } else if (s.name.empty()) why = "a system needs a name";
    else if (static_cast<unsigned>(s.group) > static_cast<unsigned>(Group::Predicted)) why = "unknown group";
    else if (is_main && (s.query != nullptr || s.each != nullptr)) why = "a main-thread system has no query and no each function";
    else if (!is_main && (s.query == nullptr || s.each == nullptr)) why = "a chunk system needs a query and an each function (a main-thread system a main function)";
    else if (lod && (s.group == Group::Presentation || s.phase != 0 || (s.hz != 0 && s.hz != clock_.base_hz)))
        why = "SimulationLod requires a fixed-step chunk system at the base rate with phase zero";
    else if (s.group == Group::Presentation) {
        if (s.hz != 0 || s.phase != 0) why = "a Presentation system runs once per frame: no rate and no phase";
        else for (const ecs::TypeId t : s.writes) {
            const schema::Type* type = schema::find_type(t);
            if (type == nullptr || !type->presentation) { why = "a Presentation system only reads the world: it writes presentation components alone"; break; }
        }
        period = 0;
    } else if (s.hz != 0 && (s.hz > clock_.base_hz || clock_.base_hz % s.hz != 0)) {
        why = "the rate " + std::to_string(s.hz) + " Hz does not divide the base rate " + std::to_string(clock_.base_hz) + " Hz";
    } else {
        period = s.hz == 0 ? 1u : clock_.base_hz / s.hz;
        if (s.phase >= period) why = "the phase " + std::to_string(s.phase) + " is outside the period of " + std::to_string(period) + " base steps";
    }
    if (!why.empty()) {
        core::emit(core::Severity::Error, "sim", "system " + std::string(s.name) + ": " + why);
        if (error != nullptr) *error = std::move(why);
        return kNoSystem;
    }
    const auto id = static_cast<SystemId>(records_.size() + pending_adds_.size());
    auto r = std::make_unique<Record>();
    r->sys = std::move(s);
    r->period = period;
    r->registration = id;
    r->world = attaching_;
    if (!is_main) r->desc = ecs::SystemDesc{r->sys.name, r->sys.subsystem, r->sys.query, r->sys.writes, &Simulation::each_chunk, r.get(), r->sys.reads};
    if (lod) {
        r->lod_clock = &clock_;
        r->desc.select_chunk = [](const ecs::ChunkView& v, void* context) {
            auto& record = *static_cast<Record*>(context);
            const auto rate = SimulationLod::unpack(v.shared_value(ecs::type_id<SimulationLod>()));
            if (!rate.valid() && !record.invalid_lod_reported) {
                record.invalid_lod_reported = true;
                core::emit(core::Severity::Error, "sim", "invalid SimulationLod phase in " + std::string(record.sys.name));
            }
            const bool due = rate.due(record.tick.step);
            (due ? record.selected_rows : record.skipped_rows) += v.count;
            return due;
        };
    }
    if (executing_.load(std::memory_order_relaxed) != 0) {
        pending_adds_.push_back(std::move(r));
        return id;
    }
    commit_add(std::move(r));
    return id;
}

bool Simulation::remove(SystemId id) {
    if (!can_modify_schedule()) {
        core::emit(core::Severity::Error, "sim", "cannot remove a system from a parallel chunk system or another thread while the simulation is stepping");
        return false;
    }
    if (executing_.load(std::memory_order_relaxed) != 0) {
        if (id >= records_.size() + pending_adds_.size()) return false;
        Record& r = id < records_.size() ? *records_[id] : *pending_adds_[id - records_.size()];
        if (r.removed || r.pending_remove) return false;
        r.pending_remove = true;
        pending_removes_.push_back(id);
        return true;
    }
    if (id >= records_.size() || records_[id]->removed) return false;
    commit_remove(id);
    return true;
}

bool Simulation::accesses(Group group, ecs::Entity entity, ecs::TypeId component) const noexcept {
    const auto* archetype = world_.archetype_of(entity);
    if (!archetype) return false;
    const auto has = [archetype](ecs::TypeId type) { return archetype->has(type); };
    const auto uses = [=](const std::unique_ptr<Record>& record) {
        const auto& sys = record->sys;
        if (record->removed || sys.group != group) return false;
        if (std::find(sys.reads.begin(), sys.reads.end(), component) == sys.reads.end() &&
            std::find(sys.writes.begin(), sys.writes.end(), component) == sys.writes.end()) return false;
        if (!sys.query) return true;
        const auto& desc = sys.query->desc();
        return std::all_of(desc.all.begin(), desc.all.end(), has) &&
               std::all_of(desc.present.begin(), desc.present.end(), has) &&
               std::all_of(desc.disabled.begin(), desc.disabled.end(), has) &&
               (desc.any.empty() || std::any_of(desc.any.begin(), desc.any.end(), has)) &&
               std::none_of(desc.absent.begin(), desc.absent.end(), has);
    };
    return std::any_of(records_.begin(), records_.end(), uses) || std::any_of(pending_adds_.begin(), pending_adds_.end(), uses);
}

std::vector<SystemInfo> Simulation::systems() const {
    std::vector<SystemInfo> out;
    out.reserve(records_.size() + pending_adds_.size());
    for (std::size_t i = 0; i < records_.size(); ++i) {
        const std::unique_ptr<Record>& r = records_[i];
        if (r->removed || r->pending_remove || r->world) continue;
        out.push_back(SystemInfo{r->sys.name, r->sys.subsystem, r->sys.group, r->sys.hz, r->period, r->sys.phase, r->sys.order, r->sys.main != nullptr,
                                 r->runs, r->lod_clock != nullptr, r->selected_rows, r->skipped_rows});
    }
    for (std::size_t i = 0; i < pending_adds_.size(); ++i) {
        const std::unique_ptr<Record>& r = pending_adds_[i];
        if (r->world || r->pending_remove) continue;
        out.push_back(SystemInfo{r->sys.name, r->sys.subsystem, r->sys.group, r->sys.hz, r->period, r->sys.phase, r->sys.order, r->sys.main != nullptr,
                                 r->runs, r->lod_clock != nullptr, r->selected_rows, r->skipped_rows});
    }
    return out;
}

bool Simulation::set_scale(std::uint32_t num, std::uint32_t den) noexcept {
    if (num == 0 || den == 0 || num > kMaxScale || den > kMaxScale) return false;
    scale_num_ = num;
    scale_den_ = den;
    remainder_ = 0;
    return true;
}

bool Simulation::set_time_scale(double scale) noexcept {
    if (!(scale >= 0.0) || scale > static_cast<double>(kMaxScale)) return false;
    if (scale == 0.0) {
        paused_ = true;
        return true;
    }
    std::uint64_t num = static_cast<std::uint64_t>(jage::core::saturate_cast<long long>(std::round(scale * 1e6))), den = 1'000'000;
    if (num == 0) return false;
    const std::uint64_t common = std::gcd(num, den);
    num /= common;
    den /= common;
    if (num > kMaxScale || den > kMaxScale) return false;
    if (!set_scale(static_cast<std::uint32_t>(num), static_cast<std::uint32_t>(den))) return false;
    paused_ = false;
    return true;
}

// The next due step of every system from the clock: the smallest k > step with (k - 1) mod period == phase.
void Simulation::reschedule() noexcept {
    for (const std::unique_ptr<Record>& r : records_) {
        if (r->period == 0) continue;
        const std::uint64_t at = clock_.step % r->period;
        r->next_due = clock_.step + (r->sys.phase + r->period - at) % r->period + 1;
    }
}

void Simulation::sync_target() noexcept {
    target_ = clock_.elapsed_ns(clock_.step);
    remainder_ = 0;
    stats_.presentation_alpha = 1;
}

void Simulation::follow_step(std::uint64_t k) noexcept {
    k = std::max<std::uint64_t>(k, 1);
    const std::uint64_t was = clock_.step + 1;
    if (k == was) return;
    // the world's own time and the real-time pace go on from here
    own_ns_ += clock_.elapsed_ns(was) - clock_.elapsed_ns(k);
    target_ += clock_.elapsed_ns(k - 1) - clock_.elapsed_ns(was - 1);
    clock_.step = k - 1;
    reschedule();
    // a system whose turn has come in the running step runs in a step after it
    for (const std::unique_ptr<Record>& r : records_)
        if (r->period != 0 && r->turn == step_serial_ && r->next_due == k) r->next_due += r->period;
}

bool Simulation::reached_stop() noexcept {
    if (stop_ == 0 || clock_.step < stop_) return false;
    stop_ = 0;
    paused_ = true;
    return true;
}

void Simulation::flush(std::size_t& phase_count, bool& dirty, bool playback) {
    if (phase_count != 0) {
        in_chunk_phase_.store(true, std::memory_order_release);
        ecs::run_systems(world_, std::span<ecs::SystemDesc>(phase_.data(), phase_count));
        in_chunk_phase_.store(false, std::memory_order_release);
        // the declarations go back to their records: a swap moves three pointers per vector, nothing is copied or allocated
        for (std::size_t i = 0; i < phase_count; ++i) {
            Record& r = *phase_records_[i];
            std::swap(phase_[i], r.desc);
            if (r.lod_clock != nullptr) {
                core::counter("sim.lod.updated", "sim", static_cast<std::int64_t>(r.selected_rows));
                core::counter("sim.lod.skipped", "sim", static_cast<std::int64_t>(r.skipped_rows));
            }
        }
        phase_count = 0;
        dirty = true;
    }
    if (playback && dirty) {
        world_.playback();
        dirty = false;
    }
}

// Consecutive chunk systems form one run_systems phase; a main-thread system plays the phase back first.
void Simulation::run_group(Group g, std::uint64_t k, const Tick* presentation, bool again) {
    const std::vector<std::uint32_t>& order = order_[static_cast<unsigned>(g)];
    if (order.empty()) return;
    const bool fixed = presentation == nullptr;
    std::size_t count = 0;
    bool dirty = false;
    for (const std::uint32_t index : order) {
        Record& r = *records_[index];
        if (r.removed || r.pending_remove) continue;
        if (again) {
            if ((k - 1) % r.period != r.sys.phase) continue;
        } else if (fixed) {
            k = clock_.step + 1;  // a system before this one may have given the step another number
            r.turn = step_serial_;
            if (r.next_due != k) continue;
            r.next_due += r.period;
        }
        if (fixed) {
            Tick& t = r.tick;
            t.step = k;
            t.period = r.period;
            t.cycle = (k - 1 - r.sys.phase) / r.period;
            t.dt = static_cast<double>(r.period) / static_cast<double>(clock_.base_hz);
            t.utc_ns = clock_.utc_ns(k - 1);
            t.dt_ns = clock_.utc_ns(k - 1 + r.period) - t.utc_ns;
            t.alpha = 0;
            // a predicted tick has the server's time in its first run and in every replay
            t.elapsed = static_cast<double>(clock_.elapsed_ns(k) + (g == Group::Predicted ? 0 : own_ns_)) / static_cast<double>(kNanosecondsPerSecond);
        } else {
            r.tick = *presentation;
        }
        if (r.sys.main != nullptr) {
            if (r.sys.should_run != nullptr && !r.sys.should_run(r.sys.user)) continue;
            if (!again) ++r.runs;
            flush(count, dirty, fixed);
            JAGE_PROFILE_ZONE(r.sys.name, r.sys.subsystem);
            r.sys.main(world_, r.tick, r.sys.user);
            dirty = true;
            continue;
        }
        if (!again) ++r.runs;
        if (r.lod_clock != nullptr) r.selected_rows = r.skipped_rows = 0;
        if (r.sys.query->chunks().empty()) continue;
        std::swap(phase_[count], r.desc);  // the record's declaration lends itself to the phase until flush swaps it back
        phase_records_[count++] = &r;
    }
    flush(count, dirty, fixed);
}

void Simulation::predict(std::uint64_t k) {
    JAGE_PROFILE_ZONE("sim-predict", "sim");
    if (k == 0) return;
    schema::record_owner_thread();
    {
        const schema::FrameScope frame_scope;
        const std::uint32_t prev = executing_.load(std::memory_order_relaxed);
        if (prev == 0) executing_thread_.store(std::this_thread::get_id(), std::memory_order_relaxed);
        executing_.store(prev + 1, std::memory_order_release);
        world_.advance_tick();
        if (world_.pending_command_count() != 0 || world_.playback_requested()) world_.playback();
        const bool was_predicting = predicting_.exchange(true, std::memory_order_acq_rel);
        run_group(Group::Predicted, k, nullptr, true);
        predicting_.store(was_predicting, std::memory_order_release);
        const std::uint32_t next = executing_.load(std::memory_order_relaxed) - 1;
        if (next == 0) apply_pending();
        executing_.store(next, std::memory_order_release);
    }
    if (!schema::in_frame() && !schema::is_worker_thread()) (void)schema::apply_pending_registrations();
}

void Simulation::run_step() {
    JAGE_PROFILE_ZONE("sim-step", "sim");
    schema::record_owner_thread();
    {
        const schema::FrameScope frame_scope;
        if (observer_ != nullptr) observer_->before_step(*this, clock_.step + 1);  // the step's external inputs
        const std::uint32_t prev = executing_.load(std::memory_order_relaxed);
        if (prev == 0) executing_thread_.store(std::this_thread::get_id(), std::memory_order_relaxed);
        executing_.store(prev + 1, std::memory_order_release);
        world_.advance_tick();
        // host records made between steps apply here, before the step's first system (header: "Host records")
        if (world_.pending_command_count() != 0 || world_.playback_requested()) world_.playback();
        {
            const SimStepGuard sim_guard(world_);
            ++step_serial_;
            for (const Group g : {Group::Input, Group::Predicted, Group::Simulation, Group::LateSimulation}) run_group(g, clock_.step + 1, nullptr);
            ++step_serial_;
        }
        ++clock_.step;
        ++stats_.steps;
        const std::uint32_t next = executing_.load(std::memory_order_relaxed) - 1;
        if (next == 0) apply_pending();
        executing_.store(next, std::memory_order_release);
        if (observer_ != nullptr) observer_->after_step(*this, clock_.step);
    }
    if (!schema::in_frame() && !schema::is_worker_thread()) (void)schema::apply_pending_registrations();
}

std::uint64_t Simulation::run(std::uint64_t steps) {
    std::uint64_t done = 0;
    while (done < steps && !reached_stop()) {
        run_step();
        ++done;
    }
    (void)reached_stop();
    sync_target();
    return done;
}

std::uint64_t Simulation::run_until(std::uint64_t step) { return step > clock_.step ? run(step - clock_.step) : 0; }

std::uint64_t Simulation::run_until_utc(std::int64_t utc_ns) { return run_until(clock_.step_at_or_after(utc_ns)); }

FrameResult Simulation::frame(std::int64_t real_ns) {
    JAGE_PROFILE_ZONE("sim-frame", "sim");
    schema::record_owner_thread();
    FrameResult out;
    {
        const schema::FrameScope frame_scope;
        ++stats_.frames;
        const std::int64_t start = platform::monotonic_ns();
        const std::int64_t cap = std::clamp<std::int64_t>(pacing.max_frame_ns, 0, kMaxFrameCap);
        if (capture_hz_ != 0) real_ns = nth_frame_ns(++capture_frames_, capture_hz_);
        real_ns = std::max<std::int64_t>(real_ns, 0);
        const bool standing = paused_ || held_;
        if (real_ns > cap) {
            real_ns = cap;
            if (!standing) {  // a long paused frame costs simulated time nothing: no hitch to count
                out.behind = true;
                ++stats_.clamped_frames;
            }
        }
        frame_ns_ = real_ns;
        if (!standing) {
            const bool realtime = pace_ == Pace::RealTime;
            if (realtime) {
                remainder_ += real_ns * static_cast<std::int64_t>(scale_num_);
                target_ += remainder_ / scale_den_;
                remainder_ %= scale_den_;
            }
            // captured frames end on floors of the real nanoseconds: a step due within one real nanosecond after the end is the frame's
            const std::int64_t over = capture_hz_ != 0 ? (remainder_ + static_cast<std::int64_t>(scale_num_)) / scale_den_ : 0, reach = target_ + over;
            // the steps the clock, the cap and a stop point leave for this frame
            std::uint64_t planned = ~std::uint64_t{0};
            if (realtime) planned = clock_.steps_within(reach) > clock_.step ? clock_.steps_within(reach) - clock_.step : 0;
            if (pacing.max_steps_per_frame != 0) planned = std::min<std::uint64_t>(planned, pacing.max_steps_per_frame);
            if (stop_ > clock_.step) planned = std::min(planned, stop_ - clock_.step);
            for (;;) {
                if (reached_stop()) { out.stopped = true; break; }
                if (realtime && clock_.elapsed_ns(clock_.step + 1) > target_ + over) break;
                if (pacing.max_steps_per_frame != 0 && out.steps >= pacing.max_steps_per_frame) break;
                const std::int64_t spent = platform::monotonic_ns() - start;
                if (out.steps != 0 && spent >= pacing.step_budget_ns) break;
                // a step whose projected end passes the budget is the frame's last
                const std::int64_t projected = spent + (out.steps != 0 ? spent / out.steps : 0);
                const std::uint64_t left = planned > out.steps ? planned - out.steps - 1 : 0;
                steps_after_ = projected >= pacing.step_budget_ns ? 0 : static_cast<std::uint32_t>(std::min<std::uint64_t>(left, 0xFFFFFFFFu));
                run_step();
                ++out.steps;
            }
            steps_after_ = 0;
            if (!out.stopped && reached_stop()) out.stopped = true;
            if (realtime && !out.stopped) {
                // the spiral guard: what the cap or the budget left behind is dropped, not carried into the next frame
                const std::uint64_t due = clock_.steps_within(target_);
                if (due > clock_.step) {
                    stats_.dropped_steps += due - clock_.step;
                    out.behind = true;
                    sync_target();
                }
            } else {
                sync_target();
            }
        }
        out.alpha = alpha();
        run_presentation(real_ns, out.alpha);
    }
    if (!schema::in_frame() && !schema::is_worker_thread()) (void)schema::apply_pending_registrations();
    return out;
}

void Simulation::present(std::int64_t real_ns) { present(real_ns, alpha()); }

void Simulation::present(std::int64_t real_ns, double frame_alpha) {
    schema::record_owner_thread();
    {
        const schema::FrameScope frame_scope;
        ++stats_.frames;
        frame_ns_ = std::max<std::int64_t>(real_ns, 0);
        run_presentation(frame_ns_, std::clamp(frame_alpha, 0.0, 1.0));
    }
    if (!schema::in_frame() && !schema::is_worker_thread()) (void)schema::apply_pending_registrations();
}

void Simulation::run_presentation(std::int64_t real_ns, double frame_alpha) {
    stats_.presentation_alpha = frame_alpha;
    if (order_[static_cast<unsigned>(Group::Presentation)].empty()) return;
    Tick t;
    t.step = clock_.step;
    t.cycle = stats_.frames - 1;
    t.period = 0;
    t.dt = held_ ? 0.0 : capture_hz_ != 0 ? 1.0 / static_cast<double>(capture_hz_) : static_cast<double>(real_ns) / static_cast<double>(kNanosecondsPerSecond);
    t.dt_ns = held_ ? 0 : real_ns;
    t.utc_ns = clock_.now_ns();
    t.alpha = frame_alpha;
    const auto at = static_cast<double>(clock_.elapsed_ns(clock_.step) + own_ns_), next = static_cast<double>(clock_.elapsed_ns(clock_.step + 1) + own_ns_);
    t.elapsed = (at + frame_alpha * (next - at)) / static_cast<double>(kNanosecondsPerSecond);
    // host records made before the frame stay pending for the next step; only what Presentation added is an error
    const std::size_t before = world_.pending_command_count();
    const std::uint32_t prev = executing_.load(std::memory_order_relaxed);
    if (prev == 0) executing_thread_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    executing_.store(prev + 1, std::memory_order_release);
    run_group(Group::Presentation, clock_.step, &t);
    const std::uint32_t rem = executing_.load(std::memory_order_relaxed) - 1;
    if (rem == 0) apply_pending();
    executing_.store(rem, std::memory_order_release);
    const std::size_t after = world_.pending_command_count();
    if (after > before)
        core::emit(core::Severity::Error, "sim", "Presentation systems recorded " + std::to_string(after - before) +
                                                     " structural changes: Presentation only reads; they stay pending and apply at the start of the next step, which depends on the frame rate");
}

void Simulation::stop_at_utc(std::int64_t utc_ns) noexcept {
    const std::uint64_t k = clock_.step_at_or_after(utc_ns);
    if (k != 0) {
        stop_ = k;
        return;
    }
    stop_ = 0;  // at or before the epoch: every step is past it, so stop now
    paused_ = true;
}

namespace {
// a fixed reservoir of the lateness samples (Vitter's algorithm R with a counter-based draw, no shared state)
struct LateSamples {
    std::vector<std::int64_t> kept;
    std::uint64_t seen = 0;
    std::int64_t max = 0;
    double sum = 0;
    void add(std::int64_t l) {
        sum += static_cast<double>(l);
        max = seen == 0 ? l : std::max(max, l);
        ++seen;
        if (kept.size() < kPacedSamples) { kept.push_back(l); return; }
        const std::uint64_t j = core::Rng::stream(0, "sim.paced", 0, seen).below(seen);
        if (j < kPacedSamples) kept[static_cast<std::size_t>(j)] = l;
    }
};
}  // namespace

PacedResult Simulation::run_paced(std::uint64_t steps) {
    PacedResult out;
    LateSamples late;
    late.kept.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(steps, kPacedSamples)));
    const std::int64_t cap = std::clamp<std::int64_t>(pacing.max_frame_ns, 0, kMaxFrameCap);
    const double wall_per_sim = static_cast<double>(scale_den_) / static_cast<double>(scale_num_);
    std::int64_t anchor_wall = platform::monotonic_ns();
    const std::int64_t anchor_sim = clock_.elapsed_ns(clock_.step) + own_ns_;
    while (out.steps < steps) {
        if (reached_stop()) { out.stopped = true; break; }
        // the step starts when the wall clock reaches its end time (at the scale)
        const double sim_ahead = static_cast<double>(clock_.elapsed_ns(clock_.step + 1) + own_ns_ - anchor_sim);
        const std::int64_t ideal = anchor_wall + static_cast<std::int64_t>(jage::core::saturate_cast<long long>(std::round(sim_ahead * wall_per_sim)));
        std::int64_t now = platform::monotonic_ns();
        if (now < ideal) {
            platform::sleep_precise_ns(ideal - now);
            now = platform::monotonic_ns();
        }
        const std::int64_t l = now - ideal;
        late.add(l);
        if (l > cap) {  // far behind: move the schedule instead of running a burst of steps to catch up
            anchor_wall += l;
            ++out.slips;
        }
        run_step();
        ++out.steps;
    }
    if (!out.stopped && reached_stop()) out.stopped = true;
    sync_target();
    if (late.seen != 0) {
        out.mean_late_ns = static_cast<std::int64_t>(late.sum / static_cast<double>(late.seen));
        out.max_late_ns = late.max;
        const std::size_t p99 = std::min((late.kept.size() * 99) / 100, late.kept.size() - 1);
        std::nth_element(late.kept.begin(), late.kept.begin() + static_cast<std::ptrdiff_t>(p99), late.kept.end());
        out.p99_late_ns = late.kept[p99];
    }
    return out;
}

double Simulation::alpha() const noexcept {
    const std::int64_t e0 = clock_.elapsed_ns(clock_.step);
    const std::int64_t e1 = clock_.elapsed_ns(clock_.step + 1);
    if (target_ <= e0 || e1 <= e0) return 0;
    const double a = static_cast<double>(target_ - e0) / static_cast<double>(e1 - e0);
    return a < 1.0 ? a : std::nextafter(1.0, 0.0);
}

TimeState Simulation::state() const noexcept {
    TimeState s;
    s.base_hz = clock_.base_hz;
    s.epoch_ns = clock_.epoch_ns;
    s.step = clock_.step;
    s.pace = pace_;
    s.paused = paused_;
    s.scale_num = scale_num_;
    s.scale_den = scale_den_;
    s.stop_at = stop_;
    return s;
}

bool Simulation::restore(const TimeState& s, std::string& error) {
    if (s.base_hz == 0 || s.base_hz > kMaxBaseHz) { error = "base rate " + std::to_string(s.base_hz) + " Hz out of range"; return false; }
    if (s.scale_num == 0 || s.scale_den == 0 || s.scale_num > kMaxScale || s.scale_den > kMaxScale) { error = "scale out of range"; return false; }
    if (static_cast<unsigned>(s.pace) > 1) { error = "unknown pace"; return false; }
    if (!systems().empty() && s.base_hz != clock_.base_hz) {
        error = "the state's base rate " + std::to_string(s.base_hz) + " Hz differs from this simulation's " + std::to_string(clock_.base_hz) + " Hz, which its systems' periods are built on";
        return false;
    }
    clock_.base_hz = s.base_hz;
    clock_.epoch_ns = s.epoch_ns;
    clock_.step = s.step;
    own_ns_ = 0;
    pace_ = s.pace;
    paused_ = s.paused;
    scale_num_ = s.scale_num;
    scale_den_ = s.scale_den;
    stop_ = s.stop_at;
    for (const std::unique_ptr<Record>& r : records_) r->runs = r->selected_rows = r->skipped_rows = 0;
    reschedule();
    sync_target();
    return true;
}

}  // namespace jage::sim
