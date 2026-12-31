// The statistics of --frame-summary (manual 26, "Frame summary").
#include "frame_summary.hpp"

#include <algorithm>
#include <cstdio>

namespace jage::player::detail {

template <typename T> std::vector<T> FrameTimeRing::ordered(const std::vector<T>& v) const {
    std::vector<T> out;
    const std::size_t n = held();
    out.reserve(n);
    const std::size_t first = total_ < ns_.size() ? 0 : static_cast<std::size_t>(total_ % ns_.size());
    for (std::size_t i = 0; i < n; ++i) out.push_back(v[(first + i) % v.size()]);
    return out;
}

std::vector<std::int64_t> FrameTimeRing::in_order() const { return ordered(ns_); }
std::vector<std::uint32_t> FrameTimeRing::steps_in_order() const { return ordered(steps_); }
std::vector<std::uint64_t> FrameTimeRing::frames_in_order() const { return ordered(frame_); }
std::vector<std::uint64_t> FrameTimeRing::at_steps_in_order() const { return ordered(at_step_); }
std::vector<std::uint8_t> FrameTimeRing::inactive_in_order() const { return ordered(inactive_); }

namespace {
// The frames after the warm-up the statistics take: the active ones, oldest first; `s` gets the inactive ones' count, runs and first frame.
struct Counted { std::vector<std::int64_t> ns; std::vector<std::uint32_t> steps; std::vector<std::uint64_t> frames, at_steps; };
Counted counted_frames(const FrameTimeRing& ring, std::size_t warmup, FrameStats* s) {
    const std::vector<std::int64_t> ns = ring.in_order();
    const std::vector<std::uint32_t> steps = ring.steps_in_order();
    const std::vector<std::uint64_t> frames = ring.frames_in_order(), at_steps = ring.at_steps_in_order();
    const std::vector<std::uint8_t> inactive = ring.inactive_in_order();
    std::size_t skip = 0;
    if (ring.total() > warmup) {
        // the ring may have dropped the warm-up already, or part of it
        const std::uint64_t dropped = ring.total() - ns.size();
        skip = static_cast<std::size_t>(dropped >= warmup ? 0 : warmup - dropped);
    }
    Counted c;
    bool in_stretch = false;
    for (std::size_t i = skip; i < ns.size(); ++i) {
        if (inactive[i] != 0) {
            if (s != nullptr) {
                if (s->inactive == 0) s->inactive_first = frames[i];
                ++s->inactive;
                if (!in_stretch) ++s->inactive_stretches;
            }
            in_stretch = true;
            continue;
        }
        in_stretch = false;
        c.ns.push_back(ns[i]);
        c.steps.push_back(steps[i]);
        c.frames.push_back(frames[i]);
        c.at_steps.push_back(at_steps[i]);
    }
    return c;
}
}  // namespace

FrameStats frame_stats(const FrameTimeRing& ring, std::size_t warmup) {
    FrameStats s;
    s.total = ring.total();
    s.all = s.total <= warmup;
    if (!s.all) s.warmup = warmup;
    Counted c = counted_frames(ring, warmup, &s);
    std::vector<std::int64_t>& ns = c.ns;
    const std::vector<std::uint64_t>& frames = c.frames;
    const std::vector<std::uint64_t>& at_steps = c.at_steps;
    for (const std::uint32_t n : c.steps) ++s.steps[std::min<std::uint32_t>(n, 3)];
    s.counted = ns.size();
    if (ns.empty()) return s;
    const std::size_t longest = static_cast<std::size_t>(std::max_element(ns.begin(), ns.end()) - ns.begin());
    s.largest_frame = frames[longest];
    s.largest_step = at_steps[longest];
    std::vector<std::size_t> order(ns.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    const std::size_t worst = std::min(kWorstFrames, order.size());
    std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(worst), order.end(), [&ns](std::size_t a, std::size_t b) { return ns[a] != ns[b] ? ns[a] > ns[b] : a < b; });
    for (std::size_t i = 0; i < worst; ++i) s.worst.push_back(FrameStats::Worst{static_cast<double>(ns[order[i]]) / 1e6, frames[order[i]], at_steps[order[i]]});
    double sum = 0;
    for (const std::int64_t v : ns) {
        const double ms = static_cast<double>(v) / 1e6;
        sum += ms;
        if (ms > 16.7) ++s.over_16_7;
        if (ms > 33.3) ++s.over_33_3;
    }
    std::sort(ns.begin(), ns.end());
    const std::size_t n = ns.size();
    s.mean_ms = sum / static_cast<double>(n);
    s.median_ms = n % 2 == 1 ? static_cast<double>(ns[n / 2]) / 1e6 : (static_cast<double>(ns[n / 2 - 1]) + static_cast<double>(ns[n / 2])) / 2e6;
    const std::size_t rank = (n * 95 + 99) / 100;
    s.p95_ms = static_cast<double>(ns[rank - 1]) / 1e6;
    s.largest_ms = static_cast<double>(ns.back()) / 1e6;
    return s;
}

std::string frame_summary_line(const FrameStats& s, std::uint32_t width, std::uint32_t height, float scale) {
    char buf[384];
    std::string head;
    if (s.all) head = std::to_string(s.counted) + " frames, all of them: the run had no more than the warm-up of " + std::to_string(kFrameSummaryWarmup);
    else head = std::to_string(s.counted) + " frames after " + std::to_string(s.warmup);
    if (s.total > s.counted + s.inactive + s.warmup && !s.all) head += " (the last " + std::to_string(s.counted + s.inactive) + " of " + std::to_string(s.total) + ")";
    char inactive[160];
    std::snprintf(inactive, sizeof inactive, "\ninactive: %llu frames in %llu %s, first at frame %llu", static_cast<unsigned long long>(s.inactive),
                  static_cast<unsigned long long>(s.inactive_stretches), s.inactive_stretches == 1 ? "stretch" : "stretches", static_cast<unsigned long long>(s.inactive_first));
    if (s.all_inactive()) return std::string("all counted frames were inactive: no timings") + inactive;
    if (s.counted == 0) {
        std::snprintf(buf, sizeof buf, "frame times: no frames");
    } else {
        std::snprintf(buf, sizeof buf, "frame times: %s, mean %.2f ms, median %.2f, p95 %.2f, largest %.2f at frame %llu (step %llu), over 16.7 ms: %llu, over 33.3 ms: %llu", head.c_str(), s.mean_ms, s.median_ms,
                      s.p95_ms, s.largest_ms, static_cast<unsigned long long>(s.largest_frame), static_cast<unsigned long long>(s.largest_step), static_cast<unsigned long long>(s.over_16_7), static_cast<unsigned long long>(s.over_33_3));
    }
    std::string line = buf;
    if (width != 0 && height != 0) {
        std::snprintf(buf, sizeof buf, "; drawable %ux%u at scale %.2f", width, height, static_cast<double>(scale));
        line += buf;
    } else {
        line += "; no drawable";
    }
    std::snprintf(buf, sizeof buf, "\nsteps per frame: 0: %llu, 1: %llu, 2: %llu, 3 or more: %llu", static_cast<unsigned long long>(s.steps[0]), static_cast<unsigned long long>(s.steps[1]),
                  static_cast<unsigned long long>(s.steps[2]), static_cast<unsigned long long>(s.steps[3]));
    line += buf;
    line += "\nworst frames (ms at frame/step):";
    if (s.worst.empty()) line += " none";
    for (std::size_t i = 0; i < s.worst.size(); ++i) {
        std::snprintf(buf, sizeof buf, "%s %.1f at %llu/%llu", i == 0 ? "" : ",", s.worst[i].ms, static_cast<unsigned long long>(s.worst[i].frame), static_cast<unsigned long long>(s.worst[i].step));
        line += buf;
    }
    if (s.inactive > 0) line += inactive;
    return line;
}

core::json::Value frame_summary_json(const FrameStats& s, std::uint32_t width, std::uint32_t height, float scale) {
    using core::json::Value;
    core::json::Object o{{"frames", Value(static_cast<std::int64_t>(s.counted))}, {"timed", Value(static_cast<std::int64_t>(s.total))}, {"warmup", Value(static_cast<std::int64_t>(s.warmup))},
                         {"all", Value(s.all)}, {"mean_ms", Value(s.mean_ms)}, {"median_ms", Value(s.median_ms)}, {"p95_ms", Value(s.p95_ms)}, {"largest_ms", Value(s.largest_ms)},
                         {"largest_frame", Value(static_cast<std::int64_t>(s.largest_frame))}, {"largest_step", Value(static_cast<std::int64_t>(s.largest_step))},
                         {"over_16_7_ms", Value(static_cast<std::int64_t>(s.over_16_7))}, {"over_33_3_ms", Value(static_cast<std::int64_t>(s.over_33_3))},
                         {"steps_per_frame", Value(core::json::Array{Value(static_cast<std::int64_t>(s.steps[0])), Value(static_cast<std::int64_t>(s.steps[1])),
                                                                     Value(static_cast<std::int64_t>(s.steps[2])), Value(static_cast<std::int64_t>(s.steps[3]))})}};
    o.emplace_back("inactive_frames", Value(static_cast<std::int64_t>(s.inactive)));
    o.emplace_back("inactive_stretches", Value(static_cast<std::int64_t>(s.inactive_stretches)));
    o.emplace_back("inactive_first_frame", Value(static_cast<std::int64_t>(s.inactive_first)));
    o.emplace_back("all_inactive", Value(s.all_inactive()));
    core::json::Array worst;
    for (const FrameStats::Worst& w : s.worst) worst.push_back(Value(core::json::Array{Value(w.ms), Value(static_cast<std::int64_t>(w.frame)), Value(static_cast<std::int64_t>(w.step))}));
    o.emplace_back("worst_frames", Value(std::move(worst)));
    if (width != 0 && height != 0)
        o.emplace_back("drawable", Value(core::json::Object{{"width", Value(static_cast<std::int64_t>(width))}, {"height", Value(static_cast<std::int64_t>(height))}, {"scale", Value(static_cast<double>(scale))}}));
    return Value(std::move(o));
}

std::vector<SecondStats> per_second(const FrameTimeRing& ring, std::int64_t period_ns, std::size_t warmup) {
    const std::vector<std::int64_t> ns = counted_frames(ring, warmup, nullptr).ns;
    const std::int64_t late_ns = period_ns > 0 ? period_ns + period_ns / 4 : 20'000'000;
    std::vector<SecondStats> out;
    for (std::size_t i = 0; i < ns.size(); i += kPerSecondFrames) {
        SecondStats st;
        for (std::size_t k = i; k < std::min(ns.size(), i + kPerSecondFrames); ++k) {
            if (ns[k] > late_ns) ++st.late;
            st.worst_ms = std::max(st.worst_ms, static_cast<double>(ns[k]) / 1e6);
        }
        out.push_back(st);
    }
    if (out.size() > kPerSecondEntries) out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(kPerSecondEntries));
    return out;
}

std::string frame_summary_more(const FrameTimeRing& ring, const SummaryMore& m, std::size_t warmup) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "\npipelines made after the first frame: %llu, %.2f ms", static_cast<unsigned long long>(m.pipelines), static_cast<double>(m.pipeline_ns) / 1e6);
    std::string out = buf;
    std::snprintf(buf, sizeof buf, "\npipelines kept ahead at the end: %llu", static_cast<unsigned long long>(m.kept_ahead));
    out += buf;
    out += "\nper second (late/worst ms):";
    const std::vector<SecondStats> seconds = per_second(ring, m.period_ns, warmup);
    if (seconds.empty()) out += " none";
    for (const SecondStats& st : seconds) {
        std::snprintf(buf, sizeof buf, " %u/%.1f", st.late, st.worst_ms);
        out += buf;
    }
    if (m.sky.sky) {
        char line[192];
        std::snprintf(line, sizeof line, "\nsky tables: %u built, %u waited for, worst wait %.2f ms, %u late by at most %u frames, %u yields, %u shown again", m.sky.built, m.sky.waited,
                      m.sky.worst_wait_ms, m.sky.late, m.sky.late_frames, m.sky.yields, m.sky.shown_again);
        out += line;
    }
    return out;
}

void frame_summary_more_json(core::json::Value& summary, const FrameTimeRing& ring, const SummaryMore& m, std::size_t warmup) {
    using core::json::Value;
    if (summary.type() != core::json::Type::Object) return;
    core::json::Array seconds;
    for (const SecondStats& st : per_second(ring, m.period_ns, warmup)) seconds.push_back(Value(core::json::Array{Value(static_cast<std::int64_t>(st.late)), Value(st.worst_ms)}));
    summary.set("pipelines_after_first_frame", Value(static_cast<std::int64_t>(m.pipelines)));
    summary.set("pipeline_ms_after_first_frame", Value(static_cast<double>(m.pipeline_ns) / 1e6));
    summary.set("pipelines_kept_ahead", Value(static_cast<std::int64_t>(m.kept_ahead)));
    summary.set("per_second", Value(std::move(seconds)));
    if (!m.sky.sky) return;
    Value sky{core::json::Object{}};
    sky.set("built", Value(static_cast<std::int64_t>(m.sky.built)));
    sky.set("waited", Value(static_cast<std::int64_t>(m.sky.waited)));
    sky.set("worst_wait_ms", Value(m.sky.worst_wait_ms));
    sky.set("late", Value(static_cast<std::int64_t>(m.sky.late)));
    sky.set("worst_late_frames", Value(static_cast<std::int64_t>(m.sky.late_frames)));
    sky.set("yields", Value(static_cast<std::int64_t>(m.sky.yields)));
    sky.set("shown_again", Value(static_cast<std::int64_t>(m.sky.shown_again)));
    summary.set("sky_tables", std::move(sky));
}

void ClientClockSummary::add(const void* client, std::string_view name, const ClientClockSample& s) {
    auto it = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.client == client; });
    if (it == entries_.end()) {
        Entry e;
        e.client = client;
        e.name = std::string(name);
        it = entries_.insert(entries_.end(), std::move(e));
    }
    it->last = s;
    if (!s.synchronised) return;
    ++it->synced;
    if (it->first_command == 0 && s.input_groups > 0) it->first_command = it->synced;
    if (it->first_lock == 0 && s.locked) it->first_lock = it->synced;
    else if (it->first_lock != 0 && !s.locked) ++it->unlocked_after_lock;
    if (it->synced <= kFrameSummaryWarmup) {
        it->base = s;
        return;
    }
    ++it->counted;
    if (!s.locked) ++it->unlocked;
    it->least_margin = std::min(it->least_margin, s.margin_ticks);
}

std::string ClientClockSummary::lines() const {
    std::string out;
    char buf[512];
    for (const Entry& e : entries_) {
        const ClientClockSample& l = e.last;
        char order[160];
        const std::string command = e.first_command == 0 ? std::string("no command") : "first command in synchronised frame " + std::to_string(e.first_command);
        if (e.first_lock == 0)
            std::snprintf(order, sizeof order, "%s, never locked", command.c_str());
        else
            std::snprintf(order, sizeof order, "%s, first lock in synchronised frame %llu, not locked after it %llu", command.c_str(), static_cast<unsigned long long>(e.first_lock),
                          static_cast<unsigned long long>(e.unlocked_after_lock));
        if (e.counted == 0) {
            std::snprintf(buf, sizeof buf, "\nclock of %s: no frame after its first %zu synchronised ones (%llu synchronised), %llu step pairs in all; %s", e.name.c_str(),
                          kFrameSummaryWarmup, static_cast<unsigned long long>(e.synced), static_cast<unsigned long long>(l.step_pairs), order);
        } else {
            std::snprintf(buf, sizeof buf,
                          "\nclock of %s: %llu frames after its first %zu synchronised ones: step pairs %llu (%llu in all), not locked %llu, placements %llu (%llu in all), "
                          "least margin %.3f ticks; %s; at the end %s, lead %.3f ticks, command slack %.3f, ticks skipped %llu",
                          e.name.c_str(), static_cast<unsigned long long>(e.counted), kFrameSummaryWarmup, static_cast<unsigned long long>(l.step_pairs - e.base.step_pairs),
                          static_cast<unsigned long long>(l.step_pairs), static_cast<unsigned long long>(e.unlocked), static_cast<unsigned long long>(l.placements - e.base.placements),
                          static_cast<unsigned long long>(l.placements), e.least_margin, order, l.locked ? "locked" : "not locked", l.lead_ticks, l.command_slack,
                          static_cast<unsigned long long>(l.skipped_ticks));
        }
        out += buf;
    }
    return out;
}

void ClientClockSummary::json(core::json::Value& summary) const {
    using core::json::Value;
    if (summary.type() != core::json::Type::Object || entries_.empty()) return;
    core::json::Array clients;
    for (const Entry& e : entries_) {
        const ClientClockSample& l = e.last;
        core::json::Object o;
        o.emplace_back("name", Value(e.name));
        o.emplace_back("synchronised_frames", Value(static_cast<std::int64_t>(e.synced)));
        o.emplace_back("frames", Value(static_cast<std::int64_t>(e.counted)));
        o.emplace_back("step_pairs_counted", Value(static_cast<std::int64_t>(e.counted == 0 ? 0 : l.step_pairs - e.base.step_pairs)));
        o.emplace_back("step_pairs", Value(static_cast<std::int64_t>(l.step_pairs)));
        o.emplace_back("clock_unlocked_frames_counted", Value(static_cast<std::int64_t>(e.unlocked)));
        o.emplace_back("clock_unlocked_frames", Value(static_cast<std::int64_t>(l.unlocked_frames)));
        o.emplace_back("clock_placements_counted", Value(static_cast<std::int64_t>(e.counted == 0 ? 0 : l.placements - e.base.placements)));
        o.emplace_back("clock_placements", Value(static_cast<std::int64_t>(l.placements)));
        o.emplace_back("clock_margin_least", Value(e.counted == 0 ? 0.0 : e.least_margin));
        o.emplace_back("clock_locked", Value(l.locked));
        o.emplace_back("clock_first_lock_frame", Value(static_cast<std::int64_t>(e.first_lock)));
        o.emplace_back("clock_unlocked_after_lock", Value(static_cast<std::int64_t>(e.unlocked_after_lock)));
        o.emplace_back("first_command_frame", Value(static_cast<std::int64_t>(e.first_command)));
        o.emplace_back("lead_ticks", Value(l.lead_ticks));
        o.emplace_back("command_slack", Value(l.command_slack));
        o.emplace_back("skipped_ticks", Value(static_cast<std::int64_t>(l.skipped_ticks)));
        clients.push_back(Value(std::move(o)));
    }
    summary.set("clients", Value(std::move(clients)));
}

void PassTimeSummary::add_pass(std::string_view name, std::uint64_t gpu_ns, std::uint64_t beside_ns) {
    auto it = gpu_frame_.passes.find(name);
    if (it == gpu_frame_.passes.end()) it = gpu_frame_.passes.emplace(std::string(name), Gpu::Pass{}).first;
    it->second.ns += gpu_ns;
    it->second.beside_ns += beside_ns;
}

void PassTimeSummary::add_frame_gpu(std::uint64_t gpu_ns) {
    gpu_frame_.frame_ns = gpu_ns;
    gpu_frame_.timed = gpu_ns != 0 ? 1 : 0;
}

void PassTimeSummary::end_gpu_frame(std::int64_t render_ns, bool inactive) {
    if (inactive) {
        ++inactive_;
        for (auto& [name, pass] : gpu_frame_.passes) pass = {};
        gpu_frame_.frame_ns = gpu_frame_.timed = 0;
        ++gpu_frames_;
        return;
    }
    for (Gpu* g : {&gpu_all_, gpu_frames_ >= kFrameSummaryWarmup ? &gpu_after_ : nullptr}) {
        if (g == nullptr) continue;
        ++g->frames;
        g->render_ns += render_ns;
        g->frame_ns += gpu_frame_.frame_ns;
        g->timed += gpu_frame_.timed;
        for (const auto& [name, pass] : gpu_frame_.passes) {
            Gpu::Pass& sum = g->passes[name];
            sum.ns += pass.ns;
            sum.beside_ns += pass.beside_ns;
        }
    }
    for (auto& [name, pass] : gpu_frame_.passes) pass = {};
    gpu_frame_.frame_ns = gpu_frame_.timed = 0;
    ++gpu_frames_;
}

void PassTimeSummary::add_cpu_frame(const Cpu& c, bool inactive) {
    if (inactive) {
        ++cpu_frames_;
        return;
    }
    for (Side* side : {&cpu_all_, cpu_frames_ >= kFrameSummaryWarmup ? &cpu_after_ : nullptr}) {
        if (side == nullptr) continue;
        ++side->frames;
        side->sum.frame_ns += c.frame_ns;
        side->sum.drawable_ns += c.drawable_ns;
        side->sum.gate_ns += c.gate_ns;
        side->sum.draws += c.draws;
        side->sum.triangles += c.triangles;
        side->sum.shadow_atlas = std::max(side->sum.shadow_atlas, c.shadow_atlas);
    }
    ++cpu_frames_;
}

std::string PassTimeSummary::lines() const {
    const bool after = gpu_after_.frames != 0;
    const Gpu& g = after ? gpu_after_ : gpu_all_;
    if (g.frames == 0) return inactive_ > 0 ? std::string("pass times: all counted frames were inactive: no timings\n") : std::string();
    const double n = static_cast<double>(g.frames);
    struct Line { double ms, beside_ms; std::string_view name; };
    std::vector<Line> passes;
    for (const auto& [name, pass] : g.passes) passes.push_back(Line{static_cast<double>(pass.ns) / 1e6 / n, static_cast<double>(pass.beside_ns) / 1e6 / n, name});
    const double frame_ms = g.timed != 0 ? static_cast<double>(g.frame_ns) / 1e6 / static_cast<double>(g.timed) : 0.0;
    std::sort(passes.begin(), passes.end(), [](const Line& a, const Line& b) { return a.ms != b.ms ? a.ms > b.ms : a.name < b.name; });
    char buf[320];
    std::string out;
    if (g.timed == 0) std::snprintf(buf, sizeof buf, "pass times: %llu frames, GPU time unavailable: no frame's timestamps were read (a GL driver that marks every frame disjoint)\n", static_cast<unsigned long long>(g.frames));
    else if (after) std::snprintf(buf, sizeof buf, "pass times: %llu frames after %zu, frame GPU mean %.3f ms\n", static_cast<unsigned long long>(g.frames), kFrameSummaryWarmup, frame_ms);
    else std::snprintf(buf, sizeof buf, "pass times: %llu frames, all of them: the run had no more than the warm-up of %zu, frame GPU mean %.3f ms\n", static_cast<unsigned long long>(g.frames), kFrameSummaryWarmup, frame_ms);
    out += buf;
    for (const Line& l : passes) {
        std::snprintf(buf, sizeof buf, "  %.*s %.3f ms", static_cast<int>(l.name.size()), l.name.data(), l.ms);
        out += buf;
        // less than half a microsecond of the mean says nothing
        if (l.beside_ms >= 0.0005) { std::snprintf(buf, sizeof buf, ", %.3f of it beside an earlier frame", l.beside_ms); out += buf; }
        out += '\n';
    }
    const Side& c = cpu_after_.frames != 0 ? cpu_after_ : cpu_all_;
    const double m = static_cast<double>(c.frames);
    if (c.frames != 0) {
        std::snprintf(buf, sizeof buf, "cpu: frame thread mean %.3f ms, render thread mean %.3f ms, drawable wait mean %.3f ms, render wait mean %.3f ms\n", static_cast<double>(c.sum.frame_ns) / 1e6 / m,
                      static_cast<double>(g.render_ns) / 1e6 / n, static_cast<double>(c.sum.drawable_ns) / 1e6 / m, static_cast<double>(c.sum.gate_ns) / 1e6 / m);
        out += buf;
        std::snprintf(buf, sizeof buf, "draws: mean %.1f draw calls, %.0f triangles per frame\n", static_cast<double>(c.sum.draws) / m, static_cast<double>(c.sum.triangles) / m);
        out += buf;
        if (c.sum.shadow_atlas != 0) std::snprintf(buf, sizeof buf, "targets: shadow atlas %ux%u\n", c.sum.shadow_atlas, c.sum.shadow_atlas);
        else std::snprintf(buf, sizeof buf, "targets: no shadow atlas\n");
        out += buf;
    }
    return out;
}

}  // namespace jage::player::detail
