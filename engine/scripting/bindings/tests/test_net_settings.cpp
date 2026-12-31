// The send settings, replication tags and correction table of manual 27 through the C# surface: tests/services/NetSettings.cs, NetCorrections.cs
// and NetBetweenSteps.cs.
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/net/simulator.hpp"
#include "jage/replication/codec.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scripting;

namespace {

using Results = std::map<std::string, std::string, std::less<>>;

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%" PRIx64, v);
    return b;
}

// Runs ServicesFixture.Calls.<method> on the world and simulation; its key=value lines (empty when the runtime is not built in).
Results call(const char* method, jage::ecs::World& world, jage::sim::Simulation& sim) {
    Results r;
    if (!jage::test::require_csharp()) return r;
    jage::renderer::link_renderer_components();
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const jage::test::TempDir out_dir(std::string("services-out-") + method);
    const std::string out = out_dir.child("out.txt");
    JageSim* s = sc::bind(sim);
    std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
    argument += '\0';
    argument += hex(reinterpret_cast<std::uintptr_t>(s));
    argument += '\0';
    argument += out;
    std::int32_t result = -1;
    const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", method, argument, result, error);
    sc::unbind(s);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(out, text));
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at), eq = text.find('=', at);
        if (eq < end) r[text.substr(at, eq - at)] = text.substr(eq + 1, end - eq - 1);
        at = end == std::string::npos ? text.size() : end + 1;
    }
    if (!called || result != 0) std::printf("%s: %s %s\n", method, error.c_str(), r.count("error") != 0 ? r["error"].c_str() : "");
    JAGE_CHECK(called && result == 0);
    return r;
}

}  // namespace

// A server world's NetSendSettings.send_hz written from C# is the rate NetTickRate publishes; the tags are added, read and removed.
JAGE_TEST(net, the_send_settings_and_replication_tags_answer_through_cs) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetSettings", w, s);
    if (r.empty()) return;
    for (const char* k : {"before", "send_hz", "sees_all", "sees_all_removed", "extrapolation", "extrapolation_removed", "new", "zero"}) std::printf("  %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(r.at("before") == "30" && r.at("send_hz") == "15");
    JAGE_CHECK(r.at("sees_all") == "True" && r.at("sees_all_removed") == "True");
    JAGE_CHECK(r.at("extrapolation") == "20" && r.at("extrapolation_removed") == "True");
    JAGE_CHECK(r.at("new") == "20" && r.at("zero") == "0");
}

// A C# world without a zone's radius shows everything, but a type of 400 m from 400 m on alone; an entity's own radius goes before it.
JAGE_TEST(net, a_ghost_types_own_radius_and_an_entitys_hold_from_cs) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetOwnRadius", w, s);
    if (r.empty()) return;
    for (const auto& [k, v] : r) std::printf("  %s = %s\n", k.c_str(), v.c_str());
    JAGE_CHECK(r.at("server_prefab_clean") == "True" && r.at("client_prefab_clean") == "True" && r.at("found_viewer") == "True");
    JAGE_CHECK(r.at("at_390") == "1" && r.at("at_430") == "0" && r.at("too_high") == "0");
    JAGE_CHECK(r.at("own_at_590") == "1" && r.at("removed") == "0");
}

// The server moves the client's own predicted ghost three times: NetWorlds.Corrections reads the one row of the engine's table, the reset clears it.
JAGE_TEST(net, the_correction_table_answers_through_cs) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetCorrections", w, s);
    if (r.empty()) return;
    for (const char* k : {"listen", "connect", "spawned", "reset", "log", "corrections", "rows", "after_reset", "server_rows"}) std::printf("  %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(r.count("spawned") != 0 && r.at("spawned") == "True");
    if (r.count("rows") == 0) return;
    JAGE_CHECK(r.at("reset") == "True" && r.at("log") == "True" && r.at("corrections") == "3");
    JAGE_CHECK(r.at("rows") == "corrections.ship Transform position 3 0 2 0.001");
    JAGE_CHECK(r.at("after_reset") == "0" && r.at("server_rows") == "0");
}

// A client set to its steps' poses before it connects: the ghost stands where the last step left it, to the bit; drawn between them it moves in
// every frame, and switched while it moves no frame takes it further than a step beyond the frame's own way. An entity that names it moves with it.
JAGE_TEST(net, a_cs_client_switches_the_drawing_between_steps) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetBetweenSteps", w, s);
    if (r.empty()) return;
    for (const auto& [k, v] : r) std::printf("  %s = %s\n", k.c_str(), v.c_str());
    JAGE_CHECK(r.at("default") == "True" && r.at("server") == "False" && r.at("before_connect") == "True");
    JAGE_CHECK(r.at("connect") == "True" && r.at("arrived") == "True");
    if (r.count("switched_longest") == 0) return;
    const auto number = [&](const char* k) { return std::strtod(r.at(k).c_str(), nullptr); };
    JAGE_CHECK(number("off_at_step") == 180 && number("off_moved") >= 58 && number("off_moved") <= 62);
    JAGE_CHECK(number("on_moved") >= 178 && number("on_at_step") <= 90);
    JAGE_CHECK(number("beside") == 90 && number("beside_away") >= 45);
    JAGE_CHECK(number("switched_longest") <= (6.0 / 30 + 6.0 / 90) * 1.01);
    JAGE_CHECK(r.at("again") == "True" && r.at("kept") == "True");
}

// SvHeading.yaw carries [Period(360)]: loaded as a unit, the registry, the component reference and the C# surface hold it, and 359.99 and -0.01 are one value.
JAGE_TEST(net, a_cs_field_with_a_period_reaches_the_schema_the_references_and_compares_modulo_it) {
    if (!jage::test::require_csharp()) return;
    jage::renderer::link_renderer_components();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    sc::ScriptHost host(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    const bool loaded = host.load_assembly(sc::find_script_file("ServicesFixture.dll"), error);
    if (!loaded) std::printf("  load: %s\n", error.c_str());
    JAGE_CHECK(loaded && host.units().size() == 1);
    if (!loaded || host.units().size() != 1) return;
    const std::uint32_t unit = host.units()[0].id;
    const jage::schema::Type* t = jage::schema::find_type("SvHeading");
    JAGE_CHECK(t != nullptr && t->fields.size() == 1);
    if (t == nullptr || t->fields.size() != 1) return;
    std::printf("  period = %g\n", t->fields[0].period);
    JAGE_CHECK(t->fields[0].period == 360.0);
    std::string reference, surface;
    jage::schema::docs_components(reference);
    jage::schema::docs_csharp(surface);
    const std::size_t section = reference.find("\n## SvHeading\n");
    JAGE_CHECK(section != std::string::npos);
    const std::string own = section != std::string::npos ? reference.substr(section, reference.find("\n## ", section + 1) - section) : std::string();
    JAGE_CHECK(own.find("\n| yaw | f32 | `0.0` | period 360 | replicated  |  |\n") != std::string::npos);
    JAGE_CHECK(surface.find("[FieldOffset(0)] [Jage.Replicated] [Jage.Period(360)] public float yaw;") != std::string::npos);
    const jage::replication::Program* p = jage::replication::replicated_program(t->hash);
    JAGE_CHECK(p != nullptr);
    if (p == nullptr) return;
    float a = 359.99f, b = -0.01f;
    std::vector<std::uint8_t> ia, ib;
    jage::replication::capture(*p, &a, ia);
    jage::replication::capture(*p, &b, ib);
    JAGE_CHECK(jage::replication::close(*p, ia.data(), ib.data(), 0.001));
    b = 1.0f;
    ib.clear();
    jage::replication::capture(*p, &b, ib);
    JAGE_CHECK(!jage::replication::close(*p, ia.data(), ib.data(), 0.001));
    JAGE_CHECK(host.unload(unit, error) && host.units().empty());
}

// A client connected to an in-process server through SimulatedLink (75 ms one-way, 5% loss) reproduces bit-equal RTT,
// lost datagrams and world state across two runs, including when the second run runs under full CPU load.
JAGE_TEST(net, a_simulated_link_reproduces_bit_equal_under_full_cpu_load) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetSimulatedLink", w, s);
    if (r.empty()) return;
    for (const char* k : {"connected", "spawned", "rtt_ms", "rtt_equal", "packets_equal", "link_equal", "world_equal", "lost_total", "client_events", "udp_sim_ok"})
        std::printf("  %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(r.at("connected") == "True" && r.at("spawned") == "True");
    const double rtt = std::strtod(r.at("rtt_ms").c_str(), nullptr);
    JAGE_CHECK(rtt >= 140.0 && rtt <= 220.0);
    JAGE_CHECK(r.at("rtt_equal") == "True");
    JAGE_CHECK(r.at("packets_equal") == "True");
    JAGE_CHECK(r.at("link_equal") == "True");
    JAGE_CHECK(r.at("world_equal") == "True");
    JAGE_CHECK(std::strtoull(r.at("lost_total").c_str(), nullptr, 10) > 0);
    JAGE_CHECK(std::strtol(r.at("client_events").c_str(), nullptr, 10) >= 15);
    JAGE_CHECK(r.at("udp_sim_ok") == "True");
    // Pin C# SimProfile.Named against C++ net::sim_profile for every named profile (manual 25).
    for (const std::string_view pname : jage::net::sim_profile_names()) {
        jage::net::SimProfile expected{};
        JAGE_CHECK(jage::net::sim_profile(pname, expected));
        const std::string key = "profile_" + std::string(pname);
        JAGE_CHECK(r.count(key) == 1);
        if (r.count(key) == 1) {
            double vals[9]{};
            unsigned long q = 0;
            const int parsed = std::sscanf(r.at(key).c_str(), "%lf|%lf|%lf|%lf|%lf|%lf|%lf|%lf|%lf|%lu",
                                           &vals[0], &vals[1], &vals[2], &vals[3], &vals[4], &vals[5], &vals[6], &vals[7], &vals[8], &q);
            JAGE_CHECK(parsed == 10 && vals[0] == expected.latency_ms && vals[1] == expected.jitter_ms && vals[2] == expected.loss &&
                       vals[3] == expected.burst_loss && vals[4] == expected.burst_length && vals[5] == expected.duplicate &&
                       vals[6] == expected.reorder && vals[7] == expected.reorder_ms && vals[8] == expected.bandwidth_kbps && q == expected.queue_bytes);
        }
    }
}

JAGE_TEST(net, events_past_max_events_per_tick_close_the_client_with_protocol_error_and_count_on_the_server) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetEventLimit", w, s);
    if (r.empty()) return;
    for (const char* k : {"const_val", "joined_before", "at_bound_ok", "joined_after", "client_state", "client_reason",
                          "client_event_reason", "server_event_reason", "send_after", "server_connections", "server_in_game",
                          "server_events_received", "server_overflow_closed", "json_ok", "server_json", "client_json"})
        std::printf("  %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(r.at("const_val") == "256");
    JAGE_CHECK(r.at("joined_before") == "True" && r.at("at_bound_ok") == "True");
    JAGE_CHECK(r.at("joined_after") == "False" && r.at("client_state") == "Disconnected" && r.at("client_reason") == "ProtocolError");
    JAGE_CHECK(r.at("client_event_reason") == "ProtocolError" && r.at("server_event_reason") == "ProtocolError" && r.at("send_after") == "False");
    JAGE_CHECK(r.at("server_connections") == "0" && r.at("server_in_game") == "0" && r.at("server_overflow_closed") == "1");
    JAGE_CHECK(r.at("json_ok") == "True");
}
