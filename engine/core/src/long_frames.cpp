#include "jage/core/long_frames.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <span>
#include <utility>

#include "jage/core/hash.hpp"

namespace jage::core {
namespace {

using json::Value;
using json::Object;
using json::Array;

constinit thread_local FrameWork* active_work = nullptr;
std::atomic<unsigned> recordings{0};
constexpr std::size_t kKeep = 20;
constexpr std::size_t kNamed = 6;

struct Time {
    std::size_t id = 0;
    Nanoseconds ns = 0;
};
struct Sample {
    std::uint64_t frame = 0;
    Nanoseconds wall = 0;
    std::size_t first = 0, length = 0;
    Nanoseconds gpu = 0, present = 0;
};
struct Name {
    std::string name;
    bool game;
    Nanoseconds total = 0;
};
struct Detail {
    std::size_t index;
    FrameWork work;
};
Value count(std::uint64_t n) { return Value(static_cast<std::int64_t>(n)); }
double ms(Nanoseconds n) { return static_cast<double>(n) / 1e6; }
std::string millis(Nanoseconds n) {
    const std::string text = std::to_string(ms(n));
    return text.substr(0, text.find('.') + 4);
}

}  // namespace

struct LongFrames::Impl {
    std::vector<Sample> samples;
    std::vector<Time> costs;
    std::span<const Time> costs_of(const Sample& sample) const {
        return std::span<const Time>(costs).subspan(sample.first, sample.length);
    }
    std::vector<Detail> top;
    std::vector<Zone> zones;
    std::vector<Nanoseconds> nested;
    std::array<std::map<std::string, std::size_t, std::less<>>, 2> ids;
    std::vector<Name> names;
    std::vector<std::size_t> used;
    FrameWork work;
    std::uint64_t cursor = 0, frame = 0;

    // Zones close inside out. Charge the parent only its own time and combine calls of the same name.
    void collect(Sample& sample) {
        thread_zones(cursor, zones);
        nested.clear();
        used.clear();
        for (const Zone& z : zones) {
            const std::size_t depth = z.depth;
            if (nested.size() <= depth + 1) nested.resize(depth + 2);
            const auto time = z.end - z.start;
            const auto own = time - std::exchange(nested[depth + 1], 0);
            nested[depth] += time;
            if (own <= 0 || z.name.empty() || z.name == "bench.step" || z.name == "player.frame" || z.name == "player.simulate") continue;
            const bool game = z.subsystem == "script" || z.subsystem == "game";
            auto& lookup = ids[game ? 1u : 0u];
            auto it = lookup.find(z.name);
            if (it == lookup.end()) {
                it = lookup.emplace(std::string(z.name), names.size()).first;
                names.push_back({it->first, game});
            }
            auto& row = names[it->second];
            if (row.total == 0) used.push_back(it->second);
            row.total += own;
        }
        sample.first = costs.size();
        Time system;
        Nanoseconds game_total = 0;
        for (const auto i : used) {
            const Time next{i, std::exchange(names[i].total, 0)};
            if (!names[i].game) { costs.push_back(next); continue; }
            game_total += next.ns;
            if (next.ns > system.ns || (next.ns == system.ns && names[i].name < names[system.id].name)) system = next;
        }
        if (game_total) costs.push_back({system.id, game_total});
        sample.length = costs.size() - sample.first;
    }
};

LongFrames::LongFrames() : impl_(std::make_unique<Impl>()) {
    impl_->costs.reserve(4096);
    impl_->top.reserve(kKeep + 1);
    profiler_attach();
    recordings.fetch_add(1, std::memory_order_relaxed);
}
LongFrames::~LongFrames() {
    if (active_work == &impl_->work) active_work = nullptr;
    recordings.fetch_sub(1, std::memory_order_relaxed);
    profiler_detach();
}

FrameWork* LongFrames::current() noexcept { return active_work; }
bool LongFrames::recording() noexcept { return recordings.load(std::memory_order_relaxed) != 0; }
std::shared_ptr<FrameRequest> LongFrames::request(std::string_view scene) {
    if (!active_work) return {};
    ++active_work->loads;
    auto r = std::make_shared<FrameRequest>();
    r->scene = scene;
    active_work->requests.push_back(r);
    return r;
}

void LongFrames::begin(std::uint64_t frame) {
    auto& m = *impl_;
    m.frame = frame;
    m.work = {};
    active_work = &m.work;
    m.cursor = thread_zone_cursor();
}

void LongFrames::end(Nanoseconds wall) {
    auto& m = *impl_;
    active_work = nullptr;
    Sample s;
    s.frame = m.frame;
    s.wall = std::max<Nanoseconds>(wall, 0);
    s.gpu = m.work.gpu;
    s.present = m.work.present;
    m.collect(s);
    const auto at = std::find_if(m.top.begin(), m.top.end(), [&](const Detail& d) { return m.samples[d.index].wall < s.wall; });
    if (at != m.top.end() || m.top.size() < kKeep) {
        m.top.insert(at, Detail{m.samples.size(), std::move(m.work)});
        if (m.top.size() > kKeep) m.top.pop_back();
    }
    m.samples.push_back(s);
}

json::Value LongFrames::report() const {
    const auto& m = *impl_;
    const auto n = m.samples.size();
    if (n == 0) return {};
    std::vector<Nanoseconds> sorted;
    sorted.reserve(n);
    for (const auto& s : m.samples) sorted.push_back(s.wall);
    std::sort(sorted.begin(), sorted.end());
    const auto median = sorted[(n - 1) / 2];
    const auto p99 = sorted[n - n / 100 - 1];
    // Subtract the ordinary cost of each zone on frames at or below the median.
    std::vector<Nanoseconds> base(m.names.size());
    Nanoseconds gpu = 0, present = 0, game_total = 0, ordinary = 0;
    for (const auto& s : m.samples) if (s.wall <= median) {
        ++ordinary;
        gpu += s.gpu;
        present += s.present;
        for (const auto t : m.costs_of(s)) {
            if (m.names[t.id].game) game_total += t.ns;
            else base[t.id] += t.ns;
        }
    }
    std::map<std::string, std::uint64_t, std::less<>> causes;
    std::string order;
    std::uint64_t over = 0, twice = 0;
    std::map<std::size_t, Object> kept;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& s = m.samples[i];
        const auto excess = s.wall - median;
        if (excess <= median / 2) continue;
        ++over;
        if (excess > median) ++twice;
        std::string cause = "unnamed", system;
        Nanoseconds best = 0, named = 0;
        const auto consider = [&](std::string_view name, Nanoseconds extra, std::string_view game = {}) {
            if (extra <= 0) return;
            named += extra;
            if (extra > best || (extra == best && name < cause)) {
                cause = name;
                best = extra;
                system = game;
            }
        };
        consider("gpu", s.gpu - gpu / ordinary);
        consider("present", s.present - present / ordinary);
        for (const auto t : m.costs_of(s)) {
            const auto& z = m.names[t.id];
            const auto extra = t.ns - (z.game ? game_total : base[t.id]) / ordinary;
            if (z.game) consider("game code", extra, z.name);
            else consider(z.name, extra);
        }
        const auto uncovered = std::max<Nanoseconds>(0, excess - named);
        if (uncovered > named) { cause = "unnamed"; system.clear(); }
        ++causes[cause];
        order += std::to_string(cause.size()) + ":" + cause + std::to_string(system.size()) + ":" + system;
        const auto at = std::find_if(m.top.begin(), m.top.end(), [i](const Detail& d) { return d.index == i; });
        if (at == m.top.end()) continue;
        const auto& w = at->work;
        const auto& draw = w.draw ? *w.draw : w.inline_draw;
        Array zones, requests;
        std::array<Time, kNamed> longest{};
        for (auto next : m.costs_of(s))
            for (auto& t : longest)
                if (next.ns > t.ns || (next.ns == t.ns && m.names[next.id].name < m.names[t.id].name)) std::swap(t, next);
        for (const auto t : longest) if (t.ns) {
            const auto& z = m.names[t.id];
            Object zone{{"name", Value(z.game ? "game code" : z.name)}, {"ms", Value(ms(t.ns))}};
            if (z.game) zone.emplace_back("system", Value(z.name));
            zones.emplace_back(std::move(zone));
        }
        for (const auto& r : w.requests) {
            const bool known = r->known.load(std::memory_order_acquire);
            requests.emplace_back(Object{{"scene", Value(r->scene)}, {"meshes", known ? count(r->meshes) : Value{}},
                                         {"materials", known ? count(r->materials) : Value{}}, {"textures", known ? count(r->textures) : Value{}}});
        }
        Object row{{"frame", count(s.frame)}, {"wall_ms", Value(ms(s.wall))}, {"cause", Value(cause)}, {"uncovered_ms", Value(ms(uncovered))},
                   {"before_ms", i ? Value(ms(m.samples[i - 1].wall)) : Value{}}, {"after_ms", i + 1 < n ? Value(ms(m.samples[i + 1].wall)) : Value{}},
                   {"gpu_wait_ms", Value(ms(s.gpu))}, {"present_wait_ms", Value(ms(s.present))}, {"zones", Value(std::move(zones))},
                   {"loads", count(w.loads)}, {"binds", count(w.binds + draw.binds)}, {"uploads", count(draw.uploads)}, {"cull", count(draw.cull)},
                   {"pipelines", count(w.pipelines)}, {"requests", Value(std::move(requests))}};
        if (!system.empty()) row.emplace_back("system", Value(system));
        kept.emplace(i, std::move(row));
    }
    Array frames;
    for (const auto& d : m.top) if (auto it = kept.find(d.index); it != kept.end()) frames.emplace_back(std::move(it->second));
    std::uint64_t most = 0;
    std::string cause = "none";
    for (const auto& [name, total] : causes) if (total > most) { most = total; cause = name; }
    const std::string verdict = "median " + millis(median) + " ms, p99 " + millis(p99) + " ms, longest " + millis(sorted.back()) +
        " ms, over 1.5x " + std::to_string(over) + ", over 2x " + std::to_string(twice) + ", cause " + cause;
    return Value(Object{{"first_ms", Value(ms(m.samples.front().wall))}, {"median_ms", Value(ms(median))}, {"p99_ms", Value(ms(p99))}, {"longest_ms", Value(ms(sorted.back()))},
                        {"cause_order", Value(std::to_string(fnv1a64(order)))}, {"over_1_5", count(over)}, {"over_2", count(twice)}, {"cause", Value(cause)}, {"frames", Value(std::move(frames))}, {"verdict", Value(verdict)}});
}

}  // namespace jage::core
