#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/thread.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Hosts with a local token issuer (manual 25): loopback for the editor's multiplayer play, LAN for classroom play-together.
namespace jage::net {

// An in-process host: a server on a loopback hub and a random token key; clients join with their own LoopbackLink.
class LoopbackHost {
public:
    explicit LoopbackHost(Config config = {}, std::uint32_t max_clients = 16);
    [[nodiscard]] Server& server() noexcept JAGE_LIFETIMEBOUND { return *server_; }
    [[nodiscard]] LoopbackHub& hub() noexcept JAGE_LIFETIMEBOUND { return hub_; }
    [[nodiscard]] Address address() const noexcept { return Address::local(kServerId); }
    // A token for `client_id`, valid for a minute; the user data travels to the server's Connected event.
    [[nodiscard]] std::array<std::uint8_t, kConnectTokenBytes> token(std::uint64_t client_id, std::span<const std::uint8_t> user_data = {}) const;
    static constexpr std::uint64_t kServerId = 1;
private:
    Config config_;
    LoopbackHub hub_;
    LoopbackLink link_;
    Key key_{};
    std::unique_ptr<Server> server_;
};

constexpr std::uint16_t kLanDiscoveryPort = 47800;
constexpr int kLanAskMs = 12'000;  // how long a join by address and code asks a host that says nothing

struct LanHostConfig {
    std::string name = "JAGE Engine game";
    Address bind = Address::ipv4(0, 0, 0, 0, 0);  // the game port; 0 picks one
    std::uint16_t discovery_port = kLanDiscoveryPort;
    std::uint32_t join_code = 0;                  // six digits; 0 draws one
    std::uint32_t max_clients = 32;
    std::uint32_t away_seconds = kAwaySeconds;    // ServerConfig::away_seconds
    std::int64_t refusal_backoff_ns = 250'000'000;      // after a wrong answer the host listens to no join for this, doubled per refusal
    std::int64_t refusal_backoff_max_ns = 30'000'000'000;
    std::uint32_t rotate_after = 10;              // wrong answers before the join code is replaced by a new one
};

// A game a LAN discovery found.
struct LanGame {
    std::string name;
    Address address;  // the game port at the address the beacon came from
    std::uint16_t players = 0, max_players = 0;
    std::array<std::uint8_t, 32> host_id{};  // random per host, part of the PAKE's channel identifier
};

// A host on the local network: the transport on UDP, discovery beacons, and a join by password-authenticated key exchange
// (CPace on ristretto255 over the join code): both sides prove the code before the host seals a connect token for the client.
class LanHost {
public:
    LanHost();
    ~LanHost();
    LanHost(const LanHost&) = delete;
    LanHost& operator=(const LanHost&) = delete;
    // open, a server of its own and attach.
    [[nodiscard]] bool start(const LanHostConfig& config, Config transport = {});
    // Both ports, the keys and the code; `settings` is what the server that attach takes is made with. False with the port in `error`.
    [[nodiscard]] bool open(const LanHostConfig& config, Config transport, ServerConfig& settings, std::string& error);
    void attach(Server& server);  // the game port becomes its link; the server outlives every update
    // A token for a client of this process at the server's address `at`, which needs no code. On the thread of update.
    [[nodiscard]] std::array<std::uint8_t, kConnectTokenBytes> token(const Address& at);
    void update(std::int64_t now_ns);  // the server, discovery queries and join messages; those two a thread of the host answers while this one stands
    void stop_answering();  // for good, on every thread, an answer under way awaited; the destructor calls it
    [[nodiscard]] Server& server() noexcept JAGE_LIFETIMEBOUND { return *server_; }
    [[nodiscard]] std::uint32_t join_code() const noexcept { return code_.load(std::memory_order_relaxed); }  // changes after `rotate_after` wrong answers
    [[nodiscard]] Address game_address() const noexcept { return game_.local_address(); }
    [[nodiscard]] std::uint16_t discovery_port() const noexcept { return discovery_.local_address().port; }
    [[nodiscard]] std::uint64_t joins() const noexcept { return joins_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t refused_joins() const noexcept { return refused_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t code_rotations() const noexcept { return rotations_.load(std::memory_order_relaxed); }
    struct Exchange;
private:
    void answer_waiting();
    void answer_beside();
    void answer(const platform::SocketAddress& from, std::span<const std::uint8_t> datagram);
    void refuse(const platform::SocketAddress& from, std::span<const std::uint8_t> sid);
    LanHostConfig config_;
    Config transport_;
    UdpLink game_;
    platform::UdpSocket discovery_;
    std::unique_ptr<Server> own_server_;
    Server* server_ = nullptr;
    std::mutex mutex_;             // the discovery port and what its answers change: update, token and the thread beside
    std::condition_variable wake_;
    platform::ThreadHandle beside_;
    bool ends_ = false;
    std::int64_t owner_real_ = 0;  // the latest update, or attach, by the monotonic clock
    Key token_key_{};
    std::array<std::uint8_t, 32> host_id_{};
    // atomics: a lobby thread reads the code and the counters while another thread runs update
    std::atomic<std::uint32_t> code_{0};
    std::uint64_t next_client_ = 1;
    std::atomic<std::uint64_t> joins_{0}, refused_{0}, rotations_{0};
    std::uint32_t wrong_answers_ = 0, consecutive_refusals_ = 0;
    std::int64_t quiet_until_ = 0;  // the global refusal backoff: spoofed sources cannot reset it
    double join_tokens_ = 32;
    std::int64_t join_time_ = 0;
    std::vector<std::unique_ptr<Exchange>> exchanges_;
};

// Broadcasts a discovery query (and asks `extra` addresses directly) and collects the beacons for `timeout_ms`.
[[nodiscard]] std::vector<LanGame> lan_discover(std::uint64_t protocol_id, int timeout_ms, std::uint16_t discovery_port = kLanDiscoveryPort,
                                                std::span<const Address> extra = {});
// Asks the host of `game` for a connect token with the join code; false when it refused or did not answer.
[[nodiscard]] bool lan_join(const LanGame& game, std::uint64_t protocol_id, std::uint32_t join_code, std::uint16_t discovery_port,
                            std::array<std::uint8_t, kConnectTokenBytes>& token, int timeout_ms = 2000);

// lan_discover with its answers as they come: it blocks its thread for `timeout_ms` or until `stop`, and asks again twice a second.
struct LanSearch {
    std::uint64_t protocol_id = kDefaultProtocolId;
    int timeout_ms = 1500;
    std::uint16_t discovery_port = kLanDiscoveryPort;
    std::span<const Address> extra;
    const std::atomic<bool>* stop = nullptr;
    std::function<void(std::span<const LanGame>)> changed;  // on the searching thread: every game so far, after each new one and each change
};
[[nodiscard]] bool lan_search(const LanSearch& search);  // false when no socket opens

// How a join by address and code ended.
enum class LanAnswer : std::uint8_t {
    Granted, WrongCode, NoAnswer, OtherVersion, Full,
    Waits,    // the host answers searches and takes no code now, as for a moment after a wrong one
    Stopped
};
struct LanAsk {
    Address host;  // where the host answers searches: its address and discovery port
    std::uint64_t protocol_id = kDefaultProtocolId;
    std::uint32_t join_code = 0;
    int timeout_ms = kLanAskMs;  // for the host's first word
    int code_ms = 2000;          // for its answers to the code after that
    const std::atomic<bool>* stop = nullptr;
};
// Finds the game at `ask.host` and joins it with the code; blocks its thread for `timeout_ms`, 250 ms for the last question and `code_ms` at most.
[[nodiscard]] LanAnswer lan_ask(const LanAsk& ask, LanGame& game, std::array<std::uint8_t, kConnectTokenBytes>& token);

// lan_ask in steps, one at a time, for a caller that keeps no thread waiting while a host says nothing (Session::join_lan).
class LanAsker {
public:
    explicit LanAsker(const LanAsk& ask) : ask_(ask) {}
    // Reads what came and asks when it is time: nothing yet returns at once, and the step that reads the host's first word exchanges the code as well.
    [[nodiscard]] std::optional<LanAnswer> step(LanGame& game, std::array<std::uint8_t, kConnectTokenBytes>& token);
    void wait(int ms) { (void)socket_.wait(ms); }  // until something came
private:
    void ask_again(std::int64_t now);
    [[nodiscard]] LanAnswer join(const LanGame& game, std::array<std::uint8_t, kConnectTokenBytes>& token);
    LanAsk ask_;
    platform::UdpSocket socket_;  // from the first step on
    platform::SocketAddress host_;
    std::int64_t end_ = 0, next_ask_ = 0;
    int asked_ = 0;
    bool last_ = false;  // the question after the end: a caller who stood himself asks once more
};

}  // namespace jage::net

JAGE_FP_STRICT_END
