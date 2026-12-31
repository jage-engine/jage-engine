// The replication bench: the sea with many thin clients against one server, the server timed on one core.
#include "jage/replication/bench.hpp"
#include "jage/replication/authority.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <memory>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/ground.hpp"
#include "jage/replication/sea.hpp"
#include "jage/sim/sim.hpp"
#include "jage/scene/components.hpp"
#include "jage/streaming/index.hpp"

namespace jage::replication {

namespace {

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    const auto i = static_cast<std::size_t>(std::min<double>(static_cast<double>(v.size() - 1), std::floor(p * static_cast<double>(v.size() - 1))));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
    return v[i];
}

std::string fmt(double v, int digits = 3) {
    char b[48];
    std::snprintf(b, sizeof b, "%.*f", digits, v);
    return b;
}

// Two panels over the seconds of every repeat: the server's cost per tick against the budget, and the kbit/s per client.
std::string svg(const BenchReport& r) {
    const double w = 960, h = 540, left = 70, right = 20, top = 30, gap = 60, panel = (h - top - gap - 40) / 2;
    double max_ms = r.budget_ms, max_kbps = 1, seconds = 1;
    for (const BenchSecond& s : r.series) {
        max_ms = std::max(max_ms, s.server_ms_max);
        max_kbps = std::max(max_kbps, s.kbps_per_client);
        seconds = std::max(seconds, static_cast<double>(s.second + 1));
    }
    max_ms *= 1.1;
    max_kbps *= 1.1;
    auto x = [&](double s) { return left + (w - left - right) * s / seconds; };
    std::string o = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"960\" height=\"540\" viewBox=\"0 0 960 540\" font-family=\"sans-serif\" font-size=\"12\">\n";
    o += "<rect width=\"960\" height=\"540\" fill=\"#ffffff\"/>\n";
    o += "<text x=\"" + fmt(left, 0) + "\" y=\"18\" fill=\"#111\">replication bench: " + std::to_string(r.options.clients) + " clients, " + std::to_string(r.options.npcs) +
         " NPCs, " + std::to_string(r.options.hz) + " Hz, profile " + r.options.profile + "</text>\n";
    const char* colours[] = {"#1f6feb", "#d1242f", "#1a7f37", "#8250df", "#bc4c00"};
    for (int p = 0; p < 2; ++p) {
        const double y0 = top + p * (panel + gap), y1 = y0 + panel;
        const double max = p == 0 ? max_ms : max_kbps;
        o += "<rect x=\"" + fmt(left, 0) + "\" y=\"" + fmt(y0, 1) + "\" width=\"" + fmt(w - left - right, 1) + "\" height=\"" + fmt(panel, 1) + "\" fill=\"none\" stroke=\"#999\"/>\n";
        o += "<text x=\"6\" y=\"" + fmt(y0 + 12, 1) + "\" fill=\"#111\">" + std::string(p == 0 ? "ms per tick" : "kbit/s per client") + "</text>\n";
        o += "<text x=\"6\" y=\"" + fmt(y0 + 28, 1) + "\" fill=\"#555\">" + fmt(max, 1) + "</text>\n";
        o += "<text x=\"6\" y=\"" + fmt(y1, 1) + "\" fill=\"#555\">0</text>\n";
        if (p == 0) {
            const double by = y1 - panel * r.budget_ms / max;
            o += "<line x1=\"" + fmt(left, 0) + "\" x2=\"" + fmt(w - right, 0) + "\" y1=\"" + fmt(by, 1) + "\" y2=\"" + fmt(by, 1) + "\" stroke=\"#999\" stroke-dasharray=\"6 4\"/>\n";
            o += "<text x=\"" + fmt(w - right - 150, 0) + "\" y=\"" + fmt(by - 4, 1) + "\" fill=\"#555\">budget " + fmt(r.budget_ms, 2) + " ms</text>\n";
        }
        for (std::uint32_t rep = 0; rep < r.repeats.size(); ++rep) {
            std::string pts;
            for (const BenchSecond& s : r.series) {
                if (s.repeat != rep) continue;
                const double v = p == 0 ? s.server_ms : s.kbps_per_client;
                pts += fmt(x(s.second + 0.5), 1) + "," + fmt(y1 - panel * v / max, 1) + " ";
            }
            o += "<polyline fill=\"none\" stroke=\"" + std::string(colours[rep % 5]) + "\" stroke-width=\"1.5\" points=\"" + pts + "\"/>\n";
        }
    }
    o += "<text x=\"" + fmt(left, 0) + "\" y=\"" + fmt(h - 10, 0) + "\" fill=\"#555\">simulated seconds; one line per repeat</text>\n</svg>\n";
    return o;
}

}  // namespace

BenchReport run_bench(const BenchOptions& o) {
    BenchReport report;
    report.options = o;
    report.budget_ms = 1000.0 / std::max<std::uint32_t>(1, o.hz);
    if (o.authority != "off" && o.authority != "on" && o.authority != "cheat") {
        report.error = "--authority takes off, on or cheat";
        return report;
    }
    if (o.clients == 0 || o.hz == 0 || o.seconds <= 0 || o.repeats == 0) {
        report.error = "the bench needs clients, a rate, seconds and repeats";
        return report;
    }
    // a process that runs its own pool keeps it: no restart under the editor or jage mcp
    if (o.workers != 0 && jobs::started() && jobs::worker_count() != o.workers) {
        report.error = "--workers " + std::to_string(o.workers) + " starts a pool for the run, and this process runs one of " + std::to_string(jobs::worker_count()) +
                       " threads (the editor, jage mcp): run the bench in a jage process of its own or without --workers";
        return report;
    }
    streaming::WorldIndex world;
    if (!o.world.empty() && !streaming::WorldIndex::read(o.world, world, report.error)) {
        report.error = "the world index: " + report.error;
        return report;
    }
    const bool ground = o.scene == "ground";
    if (!ground && o.scene != "sea") {
        report.error = "the scene is sea or ground";
        return report;
    }
    if (ground && !o.predict) {
        report.error = "the ground scene's characters are predicted: --predict";
        return report;
    }
    if (ground && !o.world.empty()) {
        report.error = "the ground scene streams its own world: no --world";
        return report;
    }
    GroundScene ground_scene;
    const std::string ground_folder = o.out.empty() ? platform::join(platform::process_temp_directory(), "bench-ground")
                                                    : platform::join(o.out, "ground-world");
    if (ground && !ground_scene.make(ground_folder, o.area, o.seed, report.error)) {
        report.error = "the ground world: " + report.error;
        return report;
    }
    // the generated world goes with the bench unless --out keeps it
    struct Cleanup {
        const std::string& folder;
        bool on;
        ~Cleanup() { if (on) (void)platform::remove_directory(folder); }
    } cleanup{ground_folder, ground && o.out.empty()};
    // a pool of the asked size for the run, stopped after it
    std::optional<jobs::ScopedStart> pool;
    if (o.workers != 0) pool.emplace(o.workers);
    double worst = 0, per_client_ns = 0, fixed_ns = 0;
    std::vector<std::int32_t> ids;
    for (std::uint32_t rep = 0; rep < o.repeats; ++rep) {
        std::int64_t now = 0;
        SeaRules rules;
        rules.npcs = o.npcs;
        rules.area = o.area;
        rules.push_every = o.push_every;
        rules.seed = o.seed + rep;
        rules.has_origin = o.has_origin;
        rules.origin = {o.origin[0], o.origin[1], o.origin[2]};
        LocalHostOptions ho;
        ho.clients = o.clients;
        ho.hz = o.hz;
        ho.profile = o.profile;
        ho.seed = o.seed + rep;
        ho.thin = !o.predict;
        ho.bandwidth_kbps = o.budget_kbps;
        ho.clock = [&now] { return now; };
        ho.server.enter_radius = o.radius;
        ho.server.leave_radius = o.radius * 1.2f;
        ho.server.cell_size = o.radius;
        ho.server.snapshot_bytes = o.snapshot_bytes;
        ho.server.world = ground ? &ground_scene.server : o.world.empty() ? nullptr : &world;
        if (o.has_origin) ho.server.world_space = scene::WorldSpace::Flat;
        GroundBenchRules ground_rules;
        ground_rules.npcs = o.npcs;
        ground_rules.area = o.area;
        ground_rules.push_every = o.push_every;
        ground_rules.seed = o.seed + rep;
        std::string setup_error;
        ho.setup = [&](Session& s) {
            if (ground) {
                if (!install_ground_bench(s, ground_scene, ground_rules, setup_error)) return;
            } else {
                install_sea(s, rules);
            }
            s.world().set_phase_execution(ecs::PhaseExecution::Inline);
        };
        const std::int64_t wall0 = platform::monotonic_ns();
        LocalHost host(ho);
        if (!setup_error.empty()) {
            report.error = "the ground scene: " + setup_error;
            return report;
        }
        Session& server = host.server();
        auto& authority = server.server()->authority();
        if (o.authority != "off" && !authority.set_policy(R"({"classes":{"default":{"max_speed":50,"max_step":8,"window_ticks":15}},"checks":{"movement.speed":{"respond":"correct"},"teleport":{"respond":"correct"}}})", report.error)) return report;
        ecs::Query driven(server.world(), ecs::QueryDesc{{ecs::type_id<NetOwner>(), ecs::type_id<AuthorityTrack>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        if (o.wire_hash) server.server()->record_wire_digest(true);
        double replication_sum = 0, receive_sum = 0, capture_sum = 0, interest_sum = 0, encode_sum = 0, queue_sum = 0, transport_sum = 0, simulation_sum = 0;
        double parse_sum = 0, sets_sum = 0, encode_cpu_sum = 0;
        std::uint32_t workers_seen = 1;
        std::uint64_t visits0 = 0, snapshots0 = 0, snapshots_before = 0;
        // the warm-up: 3 s, on the ground until every client is in game and every walker and NPC stands, at most 60 s
        std::uint64_t warm = static_cast<std::uint64_t>(3 * o.hz);
        const auto warm_limit = static_cast<std::uint64_t>(60 * o.hz);
        const auto ticks = static_cast<std::uint64_t>(o.seconds * o.hz);
        std::vector<double> samples, authority_times;
        authority_times.reserve(static_cast<std::size_t>(ticks));
        samples.reserve(static_cast<std::size_t>(ticks));
        double sec_sum = 0, sec_max = 0, sec_interest = 0;
        std::uint64_t sec_ticks = 0, sec_bytes0 = 0;
        BenchRepeat br;
        core::Sha256Stream interest_hash;
        double kbps_sum = 0;
        std::uint32_t kbps_n = 0;
        std::uint64_t shared0 = 0, encoded0 = 0;
        std::vector<std::uint64_t> corrections0(host.client_count(), 0), resimulated0(host.client_count(), 0);
        std::unique_ptr<WorldHasher> hasher = o.world_hash ? std::make_unique<WorldHasher>(host) : nullptr;
        core::Sha256Stream world_stream;
        std::uint64_t sec_corrections0 = 0;
        const auto corrections_now = [&host] {
            std::uint64_t n = 0;
            for (std::size_t i = 0; i < host.client_count(); ++i)
                if (const ClientReplication* c = host.client(i).client(); c != nullptr) n += c->stats().corrections;
            return n;
        };
        ViewTick view;
        view.repeat = rep;
        view.hz = o.hz;
        bool stop = false;
        for (std::uint64_t t = 0; t < warm + ticks && !stop; ++t) {
            now += sim::nth_frame_ns(t + 1, o.hz);
            // the clients in order on this thread: the server hears them in one order on every machine and worker count
            for (std::size_t i = 0; i < host.client_count(); ++i) host.client(i).update(now);
            if (t >= warm && o.authority == "cheat") {
                std::uint32_t agent = 0;
                driven.each_chunk([&](ecs::ChunkView& v) {
                    for (std::uint32_t i = 0; i < v.count; ++i)
                        if (v.enabled(i) && agent++ % 50 == 0) v.get<scene::Transform>()[i].position.x += 50;
                });
            }
            const std::int64_t s0 = platform::monotonic_ns();
            server.update(now);
            const double ms = static_cast<double>(platform::monotonic_ns() - s0) / 1e6;
            const ServerStats& st = server.server()->stats();
            // capture, interest and snapshots are of the last send: a tick without one adds none of them
            const bool sent = st.snapshots != snapshots_before;
            snapshots_before = st.snapshots;
            if (hasher) {
                const std::uint64_t wh = hasher->hash();
                br.world_hashes.push_back(wh);
                world_stream.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&wh), sizeof wh));
            }
            view.tick = st.ticks;
            view.server_ms = ms;
            view.measured = t >= warm;
            if (o.interest_hash)
                for (const ecs::Entity c : server.server()->connections()) {
                    ids = server.server()->interest(c);
                    std::sort(ids.begin(), ids.end());
                    const NetConnectionId* cid = server.world().get_read<NetConnectionId>(c);
                    const std::int64_t head[3] = {static_cast<std::int64_t>(t), cid != nullptr ? cid->value : 0, static_cast<std::int64_t>(ids.size())};
                    interest_hash.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(head), sizeof head));
                    interest_hash.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ids.data()), ids.size() * sizeof(std::int32_t)));
                }
            if (ground && t + 1 == warm && (st.in_game < o.clients || st.ghosts < static_cast<std::uint64_t>(o.clients) + o.npcs)) {
                if (warm >= warm_limit) {
                    report.error = "the ground zone was not full after 60 s: " + std::to_string(st.in_game) + " in game, " + std::to_string(st.ghosts) + " ghosts";
                    return report;
                }
                ++warm;
            }
            if (t < warm) {
                sec_bytes0 = st.snapshot_bytes;
                shared0 = st.shared_bodies;
                encoded0 = st.encoded_bodies;
                visits0 = st.slot_visits;
                snapshots0 = st.snapshots;
                for (std::size_t i = 0; i < host.client_count(); ++i) {
                    corrections0[i] = host.client(i).client()->stats().corrections;
                    resimulated0[i] = host.client(i).client()->stats().resimulated_ticks;
                }
                sec_corrections0 = corrections_now();
                if (o.viewer != nullptr && !o.viewer->tick(host, view)) stop = true;
                continue;
            }
            br.violations += authority.this_tick().size();
            const auto timing = authority.track_ns() / 1e6;
            authority_times.push_back(timing);
            br.authority_ms += timing;
            br.authority_max = std::max(br.authority_max, timing);
            samples.push_back(ms);
            replication_sum += (st.receive_ns + st.send_ns) / 1e6;
            receive_sum += st.receive_ns / 1e6;
            const double capture_ns = sent ? st.capture_ns : 0, snapshot_ns = sent ? st.snapshot_ns : 0;
            // the snapshots' wall time split between sets and encoding as their time summed over the threads splits
            const double build_ns = sent ? st.build_ns : 0, cpu = sent ? st.sets_ns + st.encode_ns : 0;
            const double sets_wall = cpu > 0 ? build_ns * st.sets_ns / cpu : 0;
            capture_sum += capture_ns / 1e6;
            interest_sum += ((sent ? st.index_ns : 0) + sets_wall) / 1e6;
            encode_sum += (build_ns - sets_wall) / 1e6;
            queue_sum += (sent ? st.queue_ns : 0) / 1e6;
            transport_sum += (st.send_ns - capture_ns - snapshot_ns) / 1e6;
            parse_sum += st.parse_ns / 1e6;
            if (sent) {
                sets_sum += st.sets_ns / 1e6;
                encode_cpu_sum += st.encode_ns / 1e6;
                workers_seen = std::max(workers_seen, st.workers);
            }
            simulation_sum += ms - (st.receive_ns + st.send_ns) / 1e6;
            sec_sum += ms;
            sec_max = std::max(sec_max, ms);
            sec_interest += st.interest_mean;
            per_client_ns += (st.snapshot_ns + st.receive_ns) / std::max<double>(1.0, static_cast<double>(st.in_game));
            fixed_ns += st.capture_ns + (st.send_ns - st.capture_ns - st.snapshot_ns);
            ++sec_ticks;
            if (sec_ticks == o.hz) {
                BenchSecond s;
                s.repeat = rep;
                s.second = static_cast<std::uint32_t>((t - warm) / o.hz);
                s.server_ms = sec_sum / static_cast<double>(sec_ticks);
                s.server_ms_max = sec_max;
                s.connected = static_cast<std::uint32_t>(st.in_game);
                s.kbps_per_client = st.in_game == 0 ? 0 : static_cast<double>(st.snapshot_bytes - sec_bytes0) * 8 / 1000 / static_cast<double>(st.in_game);
                s.interest = sec_interest / static_cast<double>(sec_ticks);
                const std::uint64_t corrections = corrections_now();
                s.corrections_per_client = host.client_count() == 0 ? 0 : static_cast<double>(corrections - sec_corrections0) / static_cast<double>(host.client_count());
                sec_corrections0 = corrections;
                report.series.push_back(s);
                view.second = s.second;
                view.second_server_ms = s.server_ms;
                view.kbps_per_client = s.kbps_per_client;
                view.corrections_per_client = s.corrections_per_client;
                view.interest = s.interest;
                view.connected = s.connected;
                kbps_sum += s.kbps_per_client;
                ++kbps_n;
                br.kbps_per_client_max = std::max(br.kbps_per_client_max, s.kbps_per_client);
                br.interest_mean += s.interest;
                sec_sum = sec_max = sec_interest = 0;
                sec_ticks = 0;
                sec_bytes0 = st.snapshot_bytes;
            }
            if (o.viewer != nullptr && !o.viewer->tick(host, view)) stop = true;
        }
        if (stop) report.stopped = true;
        const ServerStats& st = server.server()->stats();
        double sum = 0;
        for (const double v : samples) sum += v;
        br.ticks = samples.size();
        if (br.ticks) br.authority_ms /= static_cast<double>(br.ticks);
        br.authority_p50 = percentile(authority_times, 0.5);
        br.authority_p99 = percentile(authority_times, 0.99);
        br.server_ms_mean = samples.empty() ? 0 : sum / static_cast<double>(samples.size());
        br.server_ms_p50 = percentile(samples, 0.5);
        br.server_ms_p99 = percentile(samples, 0.99);
        br.server_ms_max = samples.empty() ? 0 : *std::max_element(samples.begin(), samples.end());
        br.kbps_per_client_mean = kbps_n == 0 ? 0 : kbps_sum / kbps_n;
        br.interest_mean = kbps_n == 0 ? 0 : br.interest_mean / kbps_n;
        const std::uint64_t encoded = st.encoded_bodies - encoded0;
        br.shared_ratio = encoded == 0 ? 0 : static_cast<double>(st.shared_bodies - shared0) / static_cast<double>(encoded);
        br.connected = static_cast<std::uint32_t>(st.in_game);
        br.ghosts = st.ghosts;
        if (o.predict && host.client_count() != 0) {
            double sum_c = 0;
            for (std::size_t i = 0; i < host.client_count(); ++i) {
                const ClientStats& cs = host.client(i).client()->stats();
                const auto c = static_cast<double>(cs.corrections - corrections0[i]) / o.seconds;
                sum_c += c;
                br.corrections_max_client_s = std::max(br.corrections_max_client_s, c);
                br.resimulated_ticks += cs.resimulated_ticks - resimulated0[i];
            }
            br.corrections_per_client_s = sum_c / static_cast<double>(host.client_count());
        }
        br.wall_seconds = static_cast<double>(platform::monotonic_ns() - wall0) / 1e9;
        const double n_samples = samples.empty() ? 1.0 : static_cast<double>(samples.size());
        br.replication_ms = samples.empty() ? 0 : replication_sum / n_samples;
        br.receive_ms = receive_sum / n_samples;
        br.capture_ms = capture_sum / n_samples;
        br.interest_ms = interest_sum / n_samples;
        br.encode_ms = encode_sum / n_samples;
        br.queue_ms = queue_sum / n_samples;
        br.transport_ms = transport_sum / n_samples;
        br.parse_ms = parse_sum / n_samples;
        br.sets_cpu_ms = sets_sum / n_samples;
        br.encode_cpu_ms = encode_cpu_sum / n_samples;
        br.workers = workers_seen;
        br.simulation_ms = simulation_sum / n_samples;
        br.slot_visits_per_snapshot = st.snapshots == snapshots0 ? 0 : static_cast<double>(st.slot_visits - visits0) / static_cast<double>(st.snapshots - snapshots0);
        br.interest = server.server()->interest_kind() == Interest::Kind::Streaming ? "streaming" : "grid";
        if (o.interest_hash) br.interest_sequence = interest_hash.finish().hex();
        if (o.wire_hash) {
            br.wire_sequence = server.server()->wire_digest();
            br.world_hash = ecs::world_hash(server.world());
        }
        if (hasher) br.world_sequence = world_stream.finish().hex();
        worst = std::max(worst, br.server_ms_mean);
        report.repeats.push_back(br);
        if (stop) break;
    }
    const double measured = static_cast<double>(report.repeats.size()) * o.seconds * o.hz;
    per_client_ns /= std::max(1.0, measured);
    fixed_ns /= std::max(1.0, measured);
    report.load = worst / report.budget_ms;
    report.clients_per_core = per_client_ns > 0 ? std::max(0.0, (report.budget_ms * 1e6 - fixed_ns) / per_client_ns) : 0;
    report.ok = true;
    if (!o.out.empty()) {
        (void)platform::create_directories(o.out);
        std::string csv = "repeat,second,server_ms,server_ms_max,kbps_per_client,interest,connected,corrections_per_client\n";
        for (const BenchSecond& s : report.series)
            csv += std::to_string(s.repeat) + "," + std::to_string(s.second) + "," + fmt(s.server_ms, 4) + "," + fmt(s.server_ms_max, 4) + "," + fmt(s.kbps_per_client, 2) + "," +
                   fmt(s.interest, 1) + "," + std::to_string(s.connected) + "," + fmt(s.corrections_per_client, 3) + "\n";
        const std::string json = bench_json(report), graph = svg(report);
        (void)platform::write_file(platform::join(o.out, "bench.csv"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(csv.data()), csv.size()));
        (void)platform::write_file(platform::join(o.out, "bench.json"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(json.data()), json.size()));
        (void)platform::write_file(platform::join(o.out, "bench.svg"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(graph.data()), graph.size()));
        if (o.world_hash) {
            std::vector<std::vector<std::uint64_t>> hashes;
            for (const BenchRepeat& b : report.repeats) hashes.push_back(b.world_hashes);
            std::string error;
            if (!write_world_hashes(o.out, hashes, error)) core::emit(core::Severity::Error, "net", "net session bench: " + error);
        }
    }
    return report;
}

std::string bench_json(const BenchReport& r) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Object o;
    o.emplace_back("clients", Value(static_cast<std::int64_t>(r.options.clients)));
    o.emplace_back("npcs", Value(static_cast<std::int64_t>(r.options.npcs)));
    o.emplace_back("hz", Value(static_cast<std::int64_t>(r.options.hz)));
    o.emplace_back("seconds", Value(r.options.seconds));
    o.emplace_back("profile", Value(r.options.profile));
    o.emplace_back("radius", Value(static_cast<double>(r.options.radius)));
    o.emplace_back("area", Value(static_cast<double>(r.options.area)));
    o.emplace_back("predict", Value(r.options.predict));
    o.emplace_back("scene", Value(r.options.scene));
    o.emplace_back("authority", Value(r.options.authority));
    o.emplace_back("push_every", Value(static_cast<std::int64_t>(r.options.push_every)));
    o.emplace_back("workers", Value(static_cast<std::int64_t>(r.options.workers)));
    o.emplace_back("budget_ms", Value(r.budget_ms));
    o.emplace_back("load", Value(r.load));
    o.emplace_back("clients_per_core", Value(r.clients_per_core));
    Array reps;
    for (const BenchRepeat& b : r.repeats) {
        Object e;
        e.emplace_back("violations", Value(b.violations));
        e.emplace_back("authority_ms_mean", Value(b.authority_ms));
        e.emplace_back("authority_ms_p50", Value(b.authority_p50));
        e.emplace_back("authority_ms_p99", Value(b.authority_p99));
        e.emplace_back("authority_ms_max", Value(b.authority_max));
        e.emplace_back("server_ms_mean", Value(b.server_ms_mean));
        e.emplace_back("server_ms_p50", Value(b.server_ms_p50));
        e.emplace_back("server_ms_p99", Value(b.server_ms_p99));
        e.emplace_back("server_ms_max", Value(b.server_ms_max));
        e.emplace_back("replication_ms", Value(b.replication_ms));
        e.emplace_back("receive_ms", Value(b.receive_ms));
        e.emplace_back("capture_ms", Value(b.capture_ms));
        e.emplace_back("interest_ms", Value(b.interest_ms));
        e.emplace_back("encode_ms", Value(b.encode_ms));
        e.emplace_back("queue_ms", Value(b.queue_ms));
        e.emplace_back("transport_ms", Value(b.transport_ms));
        e.emplace_back("simulation_ms", Value(b.simulation_ms));
        e.emplace_back("slot_visits_per_snapshot", Value(b.slot_visits_per_snapshot));
        e.emplace_back("parse_ms", Value(b.parse_ms));
        e.emplace_back("sets_cpu_ms", Value(b.sets_cpu_ms));
        e.emplace_back("encode_cpu_ms", Value(b.encode_cpu_ms));
        e.emplace_back("workers", Value(static_cast<std::int64_t>(b.workers)));
        e.emplace_back("kbps_per_client_mean", Value(b.kbps_per_client_mean));
        e.emplace_back("kbps_per_client_max", Value(b.kbps_per_client_max));
        e.emplace_back("interest_mean", Value(b.interest_mean));
        e.emplace_back("shared_ratio", Value(b.shared_ratio));
        e.emplace_back("connected", Value(static_cast<std::int64_t>(b.connected)));
        e.emplace_back("ghosts", Value(static_cast<std::int64_t>(b.ghosts)));
        e.emplace_back("ticks", Value(static_cast<std::int64_t>(b.ticks)));
        e.emplace_back("wall_seconds", Value(b.wall_seconds));
        e.emplace_back("interest", Value(b.interest));
        if (!b.interest_sequence.empty()) e.emplace_back("interest_sequence", Value(b.interest_sequence));
        if (!b.wire_sequence.empty()) {
            e.emplace_back("wire_sequence", Value(b.wire_sequence));
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(b.world_hash));
            e.emplace_back("world_hash", Value(std::string(hex)));
        }
        if (!b.world_sequence.empty()) e.emplace_back("world_sequence", Value(b.world_sequence));
        if (r.options.predict) {
            e.emplace_back("corrections_per_client_s", Value(b.corrections_per_client_s));
            e.emplace_back("corrections_max_client_s", Value(b.corrections_max_client_s));
            e.emplace_back("resimulated_ticks", Value(static_cast<std::int64_t>(b.resimulated_ticks)));
        }
        reps.emplace_back(Value(std::move(e)));
    }
    o.emplace_back("repeats", Value(std::move(reps)));
    return core::json::write(Value(std::move(o)));
}

}  // namespace jage::replication
