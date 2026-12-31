// Play in the local network from C# (manual 29): searches for games, joins by code, and the code of a host.
// source: own, manual 25 "LAN host" and manual 29 "Play in the local network"
#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/host.hpp"
#include "jage/replication/session.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/text_output.hpp"

namespace jage::replication {
namespace {

constexpr std::size_t kKeptSearches = 16;  // ended ones nobody closed; the oldest goes first
constexpr std::uint32_t kLongestSearchMs = 60'000;

struct Search {
    std::atomic<bool> stop{false}, done{false};
    std::atomic<std::uint32_t> changes{0};
    std::uint16_t discovery_port = 0;
    std::mutex mutex;
    std::vector<net::LanGame> games;
};
struct Searches {
    std::mutex mutex;
    std::map<std::uint64_t, std::shared_ptr<Search>> open;
    std::uint64_t next = 1;
};
Searches& searches() {
    static Searches& s = *new Searches();  // never destroyed: a job may still hold a search at the end
    return s;
}
std::shared_ptr<Search> search_of(std::uint64_t id) {
    std::lock_guard lock(searches().mutex);
    const auto it = searches().open.find(id);
    return it != searches().open.end() ? it->second : nullptr;
}
Session* session_at(JageWorld* w) { return w != nullptr ? session_of(scripting::world_of(w)) : nullptr; }

std::uint64_t net_lan_search(std::uint32_t discovery_port, std::uint32_t milliseconds) {
    if (discovery_port > UINT16_MAX || milliseconds == 0 || milliseconds > kLongestSearchMs) {
        core::emit(core::Severity::Error, "net", "a LAN search takes a discovery port up to 65535 and 1 to " + std::to_string(kLongestSearchMs) + " ms");
        return 0;
    }
    const auto port = discovery_port != 0 ? static_cast<std::uint16_t>(discovery_port) : net::kLanDiscoveryPort;
    auto found = std::make_shared<Search>();
    found->discovery_port = port;
    std::uint64_t id = 0;
    {
        Searches& all = searches();
        std::lock_guard lock(all.mutex);
        for (auto it = all.open.begin(); all.open.size() >= kKeptSearches && it != all.open.end();) it = it->second->done.load() ? all.open.erase(it) : std::next(it);
        id = all.next++;
        all.open.emplace(id, found);
    }
    jobs::run({.name = "net.lan-search", .subsystem = "net", .fn = [found, port, milliseconds] {
        const net::Address here = net::Address::ipv4(127, 0, 0, 1, port);  // a host on this machine answers without a network too
        net::LanSearch search;
        search.timeout_ms = static_cast<int>(milliseconds);
        search.discovery_port = port;
        search.extra = std::span<const net::Address>(&here, 1);
        search.stop = &found->stop;
        search.changed = [&found](std::span<const net::LanGame> games) {
            {
                std::lock_guard lock(found->mutex);
                found->games.assign(games.begin(), games.end());
            }
            found->changes.fetch_add(1, std::memory_order_release);
        };
        if (!net::lan_search(search)) core::emit(core::Severity::Warning, "net", "the LAN search did not start: cannot open a UDP socket");
        found->done.store(true, std::memory_order_release);
    }, .background = true, .ahead = true});
    return id;
}

std::uint32_t net_lan_search_state(std::uint64_t id) {
    const std::shared_ptr<Search> s = search_of(id);
    if (s == nullptr) return 0;
    const bool done = s->done.load(std::memory_order_acquire);  // before the count: an ended search has its last one
    return (s->changes.load(std::memory_order_acquire) << 1) | (done ? 0u : 1u);
}

// Each game: players and most players as u16, the lengths of its name and of the address that answers searches as u16, then both texts.
std::uint64_t net_lan_search_games(std::uint64_t id, void** data) {
    if (data == nullptr) return 0;
    *data = nullptr;
    const std::shared_ptr<Search> s = search_of(id);
    if (s == nullptr) return 0;
    std::vector<net::LanGame> games;
    {
        std::lock_guard lock(s->mutex);
        games = s->games;
    }
    std::string bytes;
    for (const net::LanGame& g : games) {
        net::Address host = g.address;
        host.port = s->discovery_port;
        const std::string at = net::to_string(host);
        const std::uint16_t head[4] = {g.players, g.max_players, static_cast<std::uint16_t>(g.name.size()), static_cast<std::uint16_t>(at.size())};
        bytes.append(reinterpret_cast<const char*>(head), sizeof head);
        bytes += g.name;
        bytes += at;
    }
    return scripting::owned_array(std::span<const char>(bytes), data);
}

void net_lan_search_end(std::uint64_t id) {
    std::lock_guard lock(searches().mutex);
    const auto it = searches().open.find(id);
    if (it == searches().open.end()) return;
    it->second->stop.store(true, std::memory_order_relaxed);
    searches().open.erase(it);
}

std::uint32_t net_lan_join_code(JageWorld* w) {
    Session* s = session_at(w);
    return s != nullptr && s->lan() != nullptr ? s->lan()->join_code() : 0;
}

std::int32_t net_lan_join(JageWorld* w, const char* address, std::uint32_t length, std::uint32_t join_code) {
    Session* s = session_at(w);
    if (s == nullptr) return 0;
    net::Address host;
    std::string error = "the address of a LAN host is a numeric IPv4 address with its discovery port";
    if (address != nullptr && net::parse_address(std::string_view(address, length), host) && s->join_lan(host, join_code, error)) return 1;
    core::emit(core::Severity::Error, "net", "the LAN join of " + s->name() + " was refused: " + error);
    return 0;
}

std::uint32_t net_lan_join_state(JageWorld* w) {
    const Session* s = session_at(w);
    return s != nullptr ? static_cast<std::uint32_t>(s->lan_join()) : 0;
}

void fill(JageApi& t) {
    t.net_lan_search = &net_lan_search;
    t.net_lan_search_state = &net_lan_search_state;
    t.net_lan_search_games = &net_lan_search_games;
    t.net_lan_search_end = &net_lan_search_end;
    t.net_lan_join_code = &net_lan_join_code;
    t.net_lan_join = &net_lan_join;
    t.net_lan_join_state = &net_lan_join_state;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::replication
