#pragma once
#include <cstdint>
#include <string>

#include "jage/replication/session.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The sea, replication's test scene (manual 27): a predicted ship per connection steered by an input, NPC ships interpolated on the
// clients, and server pushes no client predicts, so corrections happen. The tests, the probe, `jage net session` and the bench run it.
namespace jage::replication {

struct SeaHelm {
    float turn = 0;          // radians per second
    float throttle = 0;      // 0 to 1
    InputPress fire{};
};
struct SeaShip {
    float heading = 0;
    float speed = 0;
    std::uint32_t shots = 0;
    std::uint32_t pushes = 0;
};
struct SeaNpc {
    float heading = 0;
    float speed = 0;
    float turn = 0;
};
struct SeaCrew {};           // server: the connection has its ship
struct SeaRules {
    std::uint32_t npcs = 0;
    float area = 400;        // NPCs start inside a square of this side
    std::uint32_t push_every = 150;   // ticks between the server's pushes, 0 for none
    std::uint32_t stop_at = 0;        // from this tick no input steers, no NPC moves and no push comes: everything settles; 0 never
    std::uint64_t seed = 1;
    bool has_origin = false;          // large-world Flat session centred at `origin` with WorldPosition ghosts
    schema::Vec3d origin{};
};

// Prefabs, singletons and systems of the sea for a server or a client session; the server spawns the NPCs.
void install_sea(Session& session, const SeaRules& rules);
// Every ghost of the server present on the client with equal replicated state and enable bit: bit for bit as the wire carries it, a
// predicted ghost within the correction epsilon; `why` names the first difference.
[[nodiscard]] bool sea_matches(Session& server, Session& client, std::string& why);
// The same comparison between processes: once everything rests, `hash` is one number on the server and every client.
struct SeaDigest {
    std::uint64_t hash = 0;     // each ghost's id, enable bit and replicated state in wire form, as a player who does not own it receives it
    std::uint32_t ghosts = 0;
    bool predicted_close = true;  // a client's predicted ghosts agree with the received state they count with here, within the correction epsilon
};
[[nodiscard]] SeaDigest sea_digest(Session& session);

}  // namespace jage::replication

JAGE_SCHEMA_TRAITS_NAMED(jage::replication::SeaHelm, "SeaHelm");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::SeaShip, "SeaShip");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::SeaNpc, "SeaNpc");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::SeaCrew, "SeaCrew");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::SeaRules, "SeaRules");

JAGE_FP_STRICT_END
