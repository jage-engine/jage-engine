#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/persist/hosted_world.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/server_events.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::replication { class Session; }
namespace jage::sim { struct Tick; }

namespace jage::persist {

// Where a body may be: below the kill height or beside the bounds it is recovered. Metres of the frame the world is authored in, as the
// zone map's cells: in a Geodetic world the level frame of frame_ecef, whose heights fall below the ground (manual 33).
struct ZoneBounds {
    bool set = false;
    double kill_y = -1000;
    double min_x = 0, min_z = 0, max_x = 0, max_z = 0;  // empty when min equals max: no horizontal bound
    double margin = 15;
    schema::Vec3d respawn{};
};

struct HostedServerConfig {
    std::string project;                    // its project.json may hold the authority policy
    std::string authority, authority_file;  // the policy as JSON text; a file of it, which wins
    ZoneBounds bounds;
    double linger_seconds = 0;              // a body whose connection was lost stays this long for a login of its character; 0 leaves at once
    double drain_notice = 0;                // seconds for the game to prepare the end
};

struct HostedServerCounters : HostedWorldCounters {
    std::uint64_t despawned = 0, failsafes = 0;
    std::uint64_t refused = 0;                   // admissions refused, each with its ZoneRefusal
    std::uint64_t lingered = 0, reattached = 0;  // bodies left waiting after a lost connection; logins that took one back
    std::uint64_t kept = 0;                      // marked bodies the game gave another owner in their marked step
};

// The players of a hosted server: their logins, their bodies when a connection ends, and the notice before the server ends (manual 33).
class HostedServer {
public:
    struct Leaver {
        ecs::Entity body;
        std::uint64_t character = 0;
    };
    using Login = std::pair<ecs::Entity, replication::NetAdmission>;  // a connection and what it asked
    // What a server with records of its own adds; the defaults are the open server's. All on the main thread.
    struct Owner {
        // A login of a character without a body, whose request may be gone already. False leaves it to the game, which spawns the body.
        [[nodiscard]] virtual bool admit(ecs::Entity, const replication::NetAdmission&, ecs::Entity) { return false; }
        // A login turned away before anything else; the owner tells the client why.
        [[nodiscard]] virtual bool barred(ecs::Entity, const replication::NetAdmission&) { return false; }
        // A login's ticket before its character's body is looked for: a body it has outlived may end here.
        virtual void arrives(const replication::NetTicket&) {}
        // Whether a body may become its connection's character.
        [[nodiscard]] virtual bool binds(ecs::Entity) const { return true; }
        // A body that is not to be marked as leaving now.
        [[nodiscard]] virtual bool stays(ecs::Entity) const { return false; }
        // A body beside the bounds that is meant to be there.
        [[nodiscard]] virtual bool passes_bounds(ecs::Entity, const schema::Vec3d&) const { return false; }
        // Bodies that go beside those whose connection ended; `open` holds the ids of the live connections.
        [[nodiscard]] virtual std::vector<ecs::Entity> leave_too(const std::unordered_set<std::int32_t>&) { return {}; }
        // These characters' bodies are destroyed after this returns; what the log line of it adds.
        [[nodiscard]] virtual std::string leaving(const std::vector<Leaver>&) { return {}; }
        virtual void taken_back(ecs::Entity, ecs::Entity, std::uint64_t) {}  // a connection, its body, the character
        // The streamed world for a game's own commit: this capture's number, 0 with the reason when there is none; `stored`: the last one a commit stored.
        [[nodiscard]] virtual std::uint64_t capture_streamed(KvBatch&, [[maybe_unused]] std::uint64_t stored, std::string& why) { why = "this server stores its world itself"; return 0; }
        // Starts a content patch from `origin`, empty: the one of the settings. False with the reason when none starts; how it ends is in the log.
        [[nodiscard]] virtual bool patch_content(std::string_view, std::string& error) { error = "this server takes its content patches another way"; return false; }

    protected:
        ~Owner() = default;
    };
    enum class Ground : std::uint8_t { Ready, Waiting, Refused };

    HostedServer(Owner& owner, HostedWorld& world, HostedServerCounters& counters, HostedServerConfig config);
    ~HostedServer();
    HostedServer(const HostedServer&) = delete;
    HostedServer& operator=(const HostedServer&) = delete;
    // Runs on this session from here: exit_requested counts it. The world is opened before or after, and stopped before this goes.
    void attach(replication::Session& session);
    // The hosted server of a world, whichever provider attached it.
    [[nodiscard]] static HostedServer* of(const ecs::World& w) noexcept;

    [[nodiscard]] Owner& owner() noexcept JAGE_LIFETIMEBOUND { return owner_; }
    [[nodiscard]] HostedWorld& world() noexcept JAGE_LIFETIMEBOUND { return world_; }
    [[nodiscard]] const std::string& label() const noexcept JAGE_LIFETIMEBOUND { return world_.label(); }  // "server coop"

    // The policy of project.json, then of the settings, then `stored`, then of the file; the last one named is set.
    [[nodiscard]] bool load_policy(std::string stored, std::string& error);

    // The step: close_refused, cleanup after the world's stream, step_waits and logins, failsafe after movement, track at the end.
    void close_refused(bool all = false);  // those whose time came, or all now
    void cleanup(const sim::Tick& tick);
    void step_waits();
    void logins();
    void failsafe();
    void track();

    // The client gets the code and the text, `told` instead of `why` when it is set; its connection closes 2.5 s later.
    void refuse(ecs::Entity connection, std::uint64_t character, ZoneRefusalCode code, const std::string& why, std::string_view told = {});
    // Every waiting admission request; `but_lingering` leaves the logins that find their lingering body.
    void refuse_requests(ZoneRefusalCode code, const std::string& why, std::string_view told, bool but_lingering = false);
    // The logins waiting for the guest spawn's chunk or for the ground of their pose.
    void refuse_waits(ZoneRefusalCode code, const std::string& why, std::string_view told);
    // A connection that is told nothing more: no login of it counts, no refusal closes it again.
    void forget_login(ecs::Entity connection);
    [[nodiscard]] bool turned_away(ecs::Entity connection) const { return turned_away_.contains(connection.id()); }
    [[nodiscard]] bool closing() const noexcept { return !to_close_.empty(); }  // a refused connection waits for its close
    [[nodiscard]] bool refused_open() const;                                     // a refused connection is still alive
    [[nodiscard]] bool waits_for_earlier(std::uint64_t character) const;         // a login waits for the character's earlier session to end
    [[nodiscard]] std::vector<std::pair<ecs::Entity, ecs::Entity>> requests() const;  // each admission request and its connection

    // Gives an admission to the game, now or again.
    void hand_back(ecs::Entity connection, const replication::NetAdmission& admission);
    // The game names where a login will stand: Ready when it may spawn the body now; else its request goes and comes back, or the login is refused.
    [[nodiscard]] Ground hold_admission(ecs::Entity connection, const schema::Vec3& position, std::string& why);
    // Every login of a character on its way in that `drop` takes: it is called with the connection and the admission.
    void drop_logins(const std::function<bool(ecs::Entity, const replication::NetAdmission&)>& drop);
    // Its body leaves with the next step, lingering or not, and its connections close with the game's code.
    void kick(std::uint64_t character, std::uint16_t code);

    // Characters on their way in, by connection, and the characters in play, by body.
    [[nodiscard]] std::unordered_map<std::uint64_t, ecs::Entity>& admitting() noexcept JAGE_LIFETIMEBOUND { return admitting_; }
    [[nodiscard]] std::unordered_map<std::uint64_t, ecs::Entity>& bodies() noexcept JAGE_LIFETIMEBOUND { return body_of_; }
    void forget_admitting(std::uint64_t character, ecs::Entity connection);
    [[nodiscard]] std::uint32_t players() const;    // connections
    [[nodiscard]] std::uint32_t lingering() const;  // bodies waiting for a login

    // The notice before the end: false without one in the settings. step_notice is true once, when the game is ready or its time ran out.
    [[nodiscard]] bool begin_notice(std::string_view source);
    [[nodiscard]] bool step_notice();
    [[nodiscard]] bool drain_ready() noexcept;
    [[nodiscard]] bool notice_begun() const noexcept { return notice_ != Notice::Idle; }
    [[nodiscard]] bool notice_pending() const noexcept { return notice_ == Notice::Requested || notice_ == Notice::Waiting || notice_ == Notice::Ready; }
    [[nodiscard]] const std::string& notice_source() const noexcept JAGE_LIFETIMEBOUND { return notice_source_; }

private:
    enum class Notice : std::uint8_t { Idle, Requested, Waiting, Ready, Over };
    struct Closing {
        ecs::Entity connection;
        double at = 0;
        std::uint16_t code = 0;
    };
    struct Earlier {  // a login that waits until its character's earlier session ended
        Login login;
        double since = 0;
    };
    struct GroundWait {
        Login login;
        double handed = 0;  // when its request went back to the game, 0 while it waits
    };
    [[nodiscard]] bool reattach(ecs::Entity connection, ecs::Entity body);
    void admit(ecs::Entity connection, const replication::NetAdmission& admission, ecs::Entity request);
    void close_earlier_login(ecs::Entity old);
    void close_later(ecs::Entity connection, std::uint16_t code);

    Owner& owner_;
    HostedWorld& world_;
    HostedServerCounters& counters_;
    HostedServerConfig config_;
    replication::Session* session_ = nullptr;
    ecs::World* w_ = nullptr;
    std::unique_ptr<ecs::Query> requests_q_, connections_q_, actors_q_, persistent_q_, lingering_q_, leaving_q_, owned_q_;
    std::unordered_map<std::uint64_t, ecs::Entity> body_of_, admitting_;
    std::unordered_set<std::uint64_t> handed_back_;  // connections whose admission went back to the game
    std::unordered_set<std::uint64_t> turned_away_;  // connections refused, closing
    std::vector<Closing> to_close_;
    std::vector<Login> spawn_held_;  // admissions going to the game, waiting for the guest spawn's chunk
    std::vector<GroundWait> ground_;
    std::vector<Earlier> earlier_;
    Notice notice_ = Notice::Idle;
    ecs::Entity notice_entity_{};
    std::string notice_source_;
    double notice_deadline_ = 0;
};

}  // namespace jage::persist

JAGE_FP_STRICT_END
