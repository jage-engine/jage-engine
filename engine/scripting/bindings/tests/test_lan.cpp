// Play in the local network through the C# surface (manual 29): tests/services/Lan.cs.
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/service.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scripting;
namespace rp = jage::replication;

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

// A guest in no session registry: another process to the host beside it. Its clock runs ahead while the host stands.
struct LanGuest {
    std::int64_t ahead = 0;
    rp::Session session;
    LanGuest() : session([this] {
        rp::SessionOptions o;
        o.role = rp::NetRole::Client;
        o.name = "lan guest";
        o.clock = [this] { return jage::platform::monotonic_ns() + ahead; };
        return o;
    }()) {}
};
std::unique_ptr<LanGuest> g_lan_guest;

std::uint32_t lan_guest_request(sc::TextOutput out, JageWorld*, const char* text, std::uint32_t length) {
    jage::core::json::Value request;
    jage::core::json::ParseError broken;
    if (!jage::core::json::parse(std::string_view(text, length), request, broken)) return out.copy("no request");
    if (const auto* port = request.find("port"); port != nullptr) {
        std::string error;
        g_lan_guest = std::make_unique<LanGuest>();
        const auto to = jage::net::Address::ipv4(127, 0, 0, 1, static_cast<std::uint16_t>(port->as_double()));
        const bool asks = rp::join(g_lan_guest->session) && g_lan_guest->session.join_lan(to, static_cast<std::uint32_t>(request.find("code")->as_double()), error);
        return out.copy(asks ? "True" : error);
    }
    if (request.find("end") != nullptr) {
        g_lan_guest.reset();
        return out.copy("ended");
    }
    rp::Session& guest = g_lan_guest->session;
    if (request.find("stand") != nullptr) {
        const bool heard = jage::test::hears(3 * jage::net::kSilenceSeconds, g_lan_guest->ahead, [&] { return guest.transport_client()->connection_stats().packets_received; }, [&] { guest.update(); });
        return out.copy(heard && guest.lan_join() == rp::LanJoinState::Joined ? "True" : "False");
    }
    guest.update();
    return out.copy(guest.lan_join() == rp::LanJoinState::Joined ? "joined" : "state " + std::to_string(static_cast<int>(guest.lan_join())));
}

// Hosts in the local network and listens to the next code soon after a wrong one; answers the game port.
std::uint32_t lan_host_request(sc::TextOutput out, JageWorld* world, const char* text, std::uint32_t length) {
    jage::core::json::Value request;
    jage::core::json::ParseError broken;
    rp::Session* host = world != nullptr ? rp::session_of(sc::world_of(world)) : nullptr;
    if (host == nullptr || !jage::core::json::parse(std::string_view(text, length), request, broken)) return out.copy("0");
    rp::SessionOptions o;
    o.lan = true;
    o.lan_config.name = "Harbour";
    o.lan_config.join_code = static_cast<std::uint32_t>(request.find("code")->as_double());
    o.lan_config.discovery_port = static_cast<std::uint16_t>(request.find("discovery")->as_double());
    o.lan_config.refusal_backoff_ns = o.lan_config.refusal_backoff_max_ns = 1'000'000;
    std::string error;
    const bool hosts = host->configure_host(o) && rp::host(*host, "lan harbour") && host->listen_udp(jage::net::Address::ipv4(0, 0, 0, 0, 0), error);
    return out.copy(std::to_string(hosts ? host->lan()->game_address().port : 0));
}

}  // namespace

JAGE_SCRIPT_SERVICE("lan_host", "a host in the local network that soon listens again after a wrong code", &lan_host_request);
JAGE_SCRIPT_SERVICE("lan_guest", "a guest that is another process to the host", &lan_guest_request);

// A game hosts under a name with no token key about, another world finds it, joins with the code of the moment and steers its player.
JAGE_TEST(sessions, a_lan_host_is_found_by_name_and_joined_with_its_code) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const jage::jobs::ScopedStart pool(4);
    const Results r = call("LanFindAndJoin", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("hosted") == "True" && r.at("found") == "True");
    JAGE_CHECK(r.at("before") == "None" && r.at("starts") == "True");
    JAGE_CHECK(r.at("joined") == "Joined True" && r.at("steers") == "True" && r.at("own") == "True");
    JAGE_CHECK(r.at("code_in_log") == "False");
}

JAGE_TEST(sessions, a_join_by_code_that_ends_says_why_and_logs_no_code) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const jage::jobs::ScopedStart pool(4);
    const Results r = call("LanRefusals", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("wrong") == "True WrongCode False" && r.at("silent") == "True NoAnswer");
    JAGE_CHECK(r.at("right") == "True Joined" && r.at("full") == "True Full False");
    JAGE_CHECK(r.at("told") == "True" && r.at("code_in_log") == "False");
    JAGE_CHECK(r.at("addresses") == "10.0.0.5:47800 10.0.0.2:5000 ");
}

JAGE_TEST(sessions, the_code_of_a_running_lan_host_may_change) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const jage::jobs::ScopedStart pool(4);
    const Results r = call("LanCodeChanges", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("changed") == "True" && r.at("joined") == "Joined" && r.at("code_in_log") == "False");
}

JAGE_TEST(sessions, a_search_and_a_join_by_code_run_beside_the_frames) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const jage::jobs::ScopedStart pool(4);
    const jage::core::FrameThread frame("lan frames");
    const auto before = jage::core::frame_load_waits().count;
    const Results r = call("LanFrames", w, s);
    if (r.empty()) return;
    std::printf("    %s frames during a search of 1 s, %s during a join nobody answers\n", r.at("search_frames").c_str(), r.at("join_frames").c_str());
    JAGE_CHECK(std::strtol(r.at("search_frames").c_str(), nullptr, 10) > 20 && r.at("found") == "0");
    JAGE_CHECK(std::strtol(r.at("join_frames").c_str(), nullptr, 10) > 20 && r.at("join") == "Asking" && r.at("given_up") == "None");
    JAGE_CHECK(jage::core::frame_load_waits().count == before);
}

// The host's main thread stands for 3 s once it listens, in which the guest is let in, and later three times as long as a connection may be silent.
JAGE_TEST(sessions, a_lan_host_whose_main_thread_stands_keeps_its_guest) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const jage::jobs::ScopedStart pool(4);
    const Results r = call("LanStandingHost", w, s);
    g_lan_guest.reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("hosted") == "True" && r.at("asks") == "True" && r.at("held") == "state 2" && r.at("joined") == "joined");
    JAGE_CHECK(r.at("stands") == "True" && r.at("after") == "joined" && r.at("guests") == "1");
}

JAGE_TEST(sessions, the_lan_words_of_a_games_command_line_reach_its_settings) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("LanArguments", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("read") == "Ada's harbour 424242 47801" && r.at("none") == "null");
    JAGE_CHECK(r.at("bad_code") == "refused" && r.at("code_in_log") == "False" && r.at("no_name") == "refused" && r.at("local") == "refused");
    JAGE_CHECK(r.at("taken") == "True" && r.at("again") == "True");
}
