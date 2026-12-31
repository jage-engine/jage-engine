#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/net/simulator.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scripting/host.hpp"

// What the server and the client share: message kinds, ghost types, ghost images, input presses.
namespace jage::replication::detail {

std::uint64_t copy_received(const ReceivedEvent& e, void* value, std::uint32_t size, std::uint64_t* connection);

enum class Msg : std::uint8_t { Welcome = 1, InGame = 2, Snapshot = 3, Commands = 4, Event = 5, Version = 6, Promotions = 7 };

constexpr std::size_t kPromotionsPerMessage = 64;

constexpr std::uint32_t kMaxGhostComponents = 64;

// What one slot of a correction table counted.
struct CorrectionCount {
    std::uint64_t first = 0, near_step = 0;
    double max_gap = 0;
};
// The causes of a correction that belong to the whole ghost, the first slots of its type's table; None: apart past 64 buffers.
enum class CorrectionCause : std::uint8_t { NoRecord, Enabled, Components, ComponentEnabled, Field, None };
constexpr std::uint32_t kCorrectionGhostSlots = 4;

// A ghost type a world knows: a registered prefab, or the replicated component set of a ghost built without one.
struct GhostType {
    std::uint64_t hash = 0;
    std::string name;
    ecs::Entity prefab{};
    GhostConfig config;
    std::vector<std::uint64_t> components;  // replicated component types, ascending
    std::vector<const Program*> programs;   // one per component, refreshed per send (refresh)
    std::int32_t transform = -1;            // the index of Transform among the components
    std::int32_t world_position = -1;       // the index of WorldPosition among the components
    [[nodiscard]] bool posed() const noexcept { return transform >= 0 || world_position >= 0; }
    std::uint64_t enableable = 0;           // components with an enable bit; every image carries the off bits after the offsets
    std::uint32_t layout = 0;               // raised when a reload gave a component another program: older images are dropped
    bool adhoc = false;                     // no prefab: a spawn names the components
    bool predicted_grid = false;            // an owner needs a distinct image for lossless replay
    bool scoped = false;                    // a field goes only to the owner or only to the others: the wire names the audience
    std::string counter;                    // the profiler counter of its bytes
    std::uint32_t index = 0;                // its place in GhostTypes::all
    std::uint64_t ghosts = 0, bytes = 0, window_bytes = 0;
    double kbps = 0;
    // a client's correction table (manual 27, "Correction attribution"): the ghost's own causes, then per component its enable bit and leaf fields
    std::vector<CorrectionCount> corrections;
    std::vector<std::uint32_t> correction_base;  // each component's enable bit slot; its leaf fields follow
    [[nodiscard]] std::uint32_t count() const noexcept { return static_cast<std::uint32_t>(components.size()); }
    [[nodiscard]] std::size_t header_bytes() const noexcept { return 8 + 4 * static_cast<std::size_t>(count()) + 8; }
    void refresh();  // the programs again: a hot reload may have changed a layout
};

class GhostTypes {
public:
    GhostType* add(std::uint64_t hash, std::string name, ecs::Entity prefab, const GhostConfig& config, std::vector<std::uint64_t> components, bool adhoc) JAGE_LIFETIMEBOUND;
    [[nodiscard]] GhostType* find(std::uint64_t hash) const noexcept JAGE_LIFETIMEBOUND;
    // the type of a ghost built without a prefab: its replicated components decide
    GhostType* adhoc(std::vector<std::uint64_t> components) JAGE_LIFETIMEBOUND;
    [[nodiscard]] const std::vector<std::unique_ptr<GhostType>>& all() const noexcept JAGE_LIFETIMEBOUND { return all_; }
private:
    std::vector<std::unique_ptr<GhostType>> all_;
    std::unordered_map<std::uint64_t, GhostType*> by_hash_;
};

// The replicated components of a set of component types, ascending.
void replicated_components(std::span<const ecs::TypeId> types, std::vector<std::uint64_t>& out);
// The components of an entity's archetype.
void entity_components(const ecs::World& w, ecs::Entity e, std::vector<ecs::TypeId>& out);
// Marks every descendant of a registered ghost prefab as a disabled template entity (preserving hidden children).
void mark_prefab_descendants(ecs::World& w, ecs::Entity root);
// Returns true and emits an Error naming the rule if any descendant or ancestor of a ghost prefab carries NetGhost or NetGhostPrefab.
[[nodiscard]] bool has_nested_ghost(const ecs::World& w, ecs::Entity root, std::string_view prefab_name);
// Warns with the names when a prefab with a Traversal lacks what a predicted crossing is restored from.
void check_traversal_prefab(const ecs::World& w, ecs::Entity prefab, std::string_view prefab_name);
[[nodiscard]] std::uint64_t adhoc_hash(std::span<const std::uint64_t> components) noexcept;

// A ghost image: a presence mask, the offset of each present component's image, then the images (codec.hpp).
[[nodiscard]] inline std::uint64_t image_mask(const std::uint8_t* image) noexcept {
    std::uint64_t m;
    std::memcpy(&m, image, 8);
    return m;
}
[[nodiscard]] const std::uint8_t* image_part(const std::uint8_t* image JAGE_LIFETIMEBOUND, std::uint32_t index) noexcept;
// The enableable components whose bit is off, as a mask over the type's components.
[[nodiscard]] std::uint64_t image_disabled(const GhostType& t, const std::uint8_t* image) noexcept;
enum class Capture { Grid, Replay };
void capture_image(const Program& p, const void* component, std::vector<std::uint8_t>& out, const EntityMap* map, std::vector<NonFiniteLane>* non_finite, Capture form);
// From live component pointers (null where absent), one per type component, and the mask of those whose enable bit is off.
void capture_ghost(const GhostType& t, std::span<const void* const> components, std::vector<std::uint8_t>& out, const EntityMap* map = nullptr, std::uint64_t disabled = 0,
                   std::vector<NonFiniteLane>* non_finite = nullptr, Capture form = Capture::Grid);
void capture_ghost(const GhostType& t, const ecs::World& w, ecs::Entity e, std::vector<std::uint8_t>& out, const EntityMap* map = nullptr,
                   std::vector<NonFiniteLane>* non_finite = nullptr, Capture form = Capture::Grid);

// The non-finite lanes a world wrote into what it sends (capture sends each as its default): every one counted, each entity's lane told once.
class NonFiniteReport {
public:
    std::vector<NonFiniteLane> lanes;  // the main loop's capture scratch
    // Counts and tells `found` and empties it; safe from any thread.
    void tell(ecs::Entity e, std::string_view side, std::uint64_t& counter, std::vector<NonFiniteLane>& found);
    void tell(ecs::Entity e, std::string_view side, std::uint64_t& counter) { tell(e, side, counter, lanes); }
private:
    std::mutex mutex_;
    std::unordered_set<std::uint64_t> told_;
};
// The two parts of a predicted ghost's replicated state.
[[nodiscard]] bool prediction_difference(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience, FieldDifference& out) noexcept;
void restore_server_fields(const Program& p, const std::uint8_t* image, void* component, const EntityMap* map, Audience audience);

[[nodiscard]] bool ghost_equal(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b) noexcept;
// A predicted image against the server's, in image order: presence, enable bits, then predicted fields.
struct GhostDifference {
    CorrectionCause cause = CorrectionCause::None;
    std::uint32_t component = 0;
    FieldDifference field;
};
[[nodiscard]] bool ghost_first_difference(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience, GhostDifference& out) noexcept;
// The table slot of a difference (UINT32_MAX for a component past the table) and its count there; neither allocates.
[[nodiscard]] std::uint32_t correction_slot(const GhostType& t, const GhostDifference& d) noexcept;
void count_correction(GhostType& t, const GhostDifference& d) noexcept;
// The component and field name of a slot; false past the table.
bool correction_slot_name(const GhostType& t, std::uint32_t slot, std::string& component, std::string& field, double& step);
void encode_ghost(const GhostType& t, const std::uint8_t* base, const std::uint8_t* now, BitWriter& w, const EntityMap* map, Audience audience = Audience::All);
// parse_only reads past a body whose baseline is gone; `out` is then not an image
[[nodiscard]] bool decode_ghost(const GhostType& t, const std::uint8_t* base, BitReader& r, std::vector<std::uint8_t>& out, Audience audience = Audience::All,
                                bool parse_only = false);
// Writes the image into the entity, adding components it carries and the entity lacks.
// fields the audience never receives keep the entity's own values
void restore_ghost(const GhostType& t, const std::uint8_t* image, ecs::World& w, ecs::Entity e, const EntityMap* map, Audience audience = Audience::All);
void interpolate_ghost(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b, float f, float teleport, std::vector<std::uint8_t>& out);
void extrapolate_ghost(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b, float f, std::vector<std::uint8_t>& out);
// The position of a ghost image's WorldPosition or Transform, false when it has neither.
[[nodiscard]] bool image_position(const GhostType& t, const std::uint8_t* image, schema::Vec3& out) noexcept;
[[nodiscard]] bool image_pose(const GhostType& t, const std::uint8_t* image, schema::Vec3& position, schema::Quat& rotation) noexcept;
[[nodiscard]] bool image_world_position(const GhostType& t, const std::uint8_t* image, schema::Vec3d& out) noexcept;
[[nodiscard]] bool image_world_pose(const GhostType& t, const std::uint8_t* image, schema::Vec3d& position, schema::Quatd& rotation) noexcept;

// The byte offsets of an input type's press counters (InputPress fields, also inside nested structs).
[[nodiscard]] const std::vector<std::uint32_t>& press_offsets(std::uint64_t type);
// Running totals: the presses of this tick added to the previous totals (running may be null for zeros).
void to_running(std::uint64_t type, std::uint8_t* value, const std::uint8_t* previous_running);
// This tick's presses: running minus what was applied before (never below zero), and `applied` moves to running.
void to_presses(std::uint64_t type, std::uint8_t* value, const std::uint8_t* running, std::uint8_t* applied);
// Running totals counted from those of `before` (null: as they are).
void take_presses(std::uint64_t type, std::uint8_t* running, const std::uint8_t* before);

// The worlds that replicate, for server_of and client_of.
void bind_world(const ecs::World& w, ServerReplication* server, ClientReplication* client);
void unbind_world(std::uint64_t world_id);  // by the id the owner kept: its world may be gone already

[[nodiscard]] std::size_t active_simulated_links() noexcept;
void note_simulated_link_delta(std::ptrdiff_t delta) noexcept;

// A link behind the network simulator, owning the link it wraps.
class OwnedSimulatedLink final : public net::Link {
public:
    OwnedSimulatedLink(std::unique_ptr<net::Link> inner, const net::SimProfile& up, const net::SimProfile& down, std::uint64_t seed, std::function<std::int64_t()> clock)
        : inner_(std::move(inner)), sim_(*inner_, up, down, seed, std::move(clock)) {
        note_simulated_link_delta(1);
    }
    ~OwnedSimulatedLink() override {
        sim_.drain_outgoing();
        note_simulated_link_delta(-1);
    }
    bool send(const net::Address& to, std::span<const std::uint8_t> d) override { return sim_.send(to, d); }
    std::ptrdiff_t receive(net::Address& from, std::span<std::uint8_t> out) override { return sim_.receive(from, out); }
    [[nodiscard]] net::Address local_address() const override { return sim_.local_address(); }
    [[nodiscard]] std::size_t max_datagram(const net::Address& peer) const override { return sim_.max_datagram(peer); }
    [[nodiscard]] platform::SendFailure send_failure() const override { return sim_.send_failure(); }
    [[nodiscard]] std::uint64_t passed_over() const noexcept override { return sim_.passed_over(); }
    [[nodiscard]] net::SimulatedLink& simulated() noexcept JAGE_LIFETIMEBOUND { return sim_; }
private:
    std::unique_ptr<net::Link> inner_;
    net::SimulatedLink sim_;
};

// A ghost type's line of type_stats.
[[nodiscard]] GhostTypeStats type_stats_of(const GhostType& t);
[[nodiscard]] NetVersionStatus refusal_status(const NetProtocolVersion& client, const NetProtocolVersion* server) noexcept;
[[nodiscard]] NetVersionStatus protocol_status(std::uint64_t local, std::uint64_t target) noexcept;
[[nodiscard]] std::string version_advice(NetVersionStatus status);

// The version message: a client's first, the server's reply to a refused one (41 bytes). The engine part is read before the length,
// so another engine's message of any length reads as OtherEngine; this engine's must be exactly its six parts.
enum class VersionRead : std::uint8_t { Ok, OtherEngine, Malformed };
void write_version(BitWriter& w, const NetProtocolVersion& v);
[[nodiscard]] VersionRead read_version(BitReader& r, NetProtocolVersion& v);
// Which of two different game codes is Debug and which Release, as far as this process knows (manual 27, "Protocol version"); empty when it does not.
[[nodiscard]] std::string debug_release_note(const scripting::RunningCode& own, std::uint64_t own_code, std::uint64_t other_code, std::string_view own_side, std::string_view other_side);
// The server's Warning for a refusal: every part in `mask` with both values and the parts that are equal.
[[nodiscard]] std::string refusal_line(std::int32_t id, std::uint32_t mask, const NetProtocolVersion& client, const NetProtocolVersion& server, bool other_engine, const scripting::RunningCode& own);
// What a refused client's game reads: version_refusal_text, and that note.
[[nodiscard]] std::string client_refusal_text(const NetProtocolVersion& client, const NetProtocolVersion* server, const scripting::RunningCode& own);
// The client's Warning when the server refused its version: the parts that differ with both values, or that the server's did not arrive.
[[nodiscard]] std::string client_refusal_line(const NetProtocolVersion& client, const NetProtocolVersion* server, const scripting::RunningCode& own);
// A transport reason in replication's terms: a plain close the other end asked for is ClosedByPeer.
[[nodiscard]] NetDisconnectReason reason_of(net::DisconnectReason r, bool closed_here) noexcept;
[[nodiscard]] net::DisconnectReason wire_reason(NetDisconnectReason r) noexcept;
// What a client's log says of a connection that ended without its doing.
[[nodiscard]] std::string lost_connection_line(std::int32_t connection, net::DisconnectReason reason, std::uint16_t game_code, bool by_server);
[[nodiscard]] std::string server_stands_line(std::int32_t connection);
[[nodiscard]] std::string server_runs_line(std::int32_t connection, float seconds);

// The clock's time, the monotonic clock without one.
[[nodiscard]] std::int64_t now_or(const std::function<std::int64_t()>& clock) noexcept;

// The process network clock's stepping state (manual 27, "Time"); a test that steps the clock reads it first and puts it back.
struct NetworkClockState {
    bool stepped = false, warned = false, forward = false;  // forward: the newest named time was a forward step
    std::int64_t base = 0, first = 0, last = 0, prev = 0;   // prev: the time named before the newest
    std::int64_t from = 0, top = 0, top_before = 0;         // the newest step back's start; the largest forward step since it, before the newest
    std::uint32_t since = 0;                                // named times since the newest step back, at most 16
    std::uint64_t repeats = 0, unsaid = 0;                  // the second stepper's step backs, the step backs that went without a line
    std::int64_t unstepped_read = 0;                        // newest unstepped net_now reading so the first stepped update starts there
    bool connect_anchored = false;                          // true when an unstepped connect pinned unstepped_read until the first step
};
[[nodiscard]] NetworkClockState network_clock_state_for_tests();
void set_network_clock_state_for_tests(const NetworkClockState& state);

// Process-wide in-process loopback hub and ephemeral client ids shared by Session and the scripting ABI.
[[nodiscard]] net::LoopbackHub& process_loopback_hub();
[[nodiscard]] std::uint64_t next_client_loopback_id() noexcept;

}  // namespace jage::replication::detail
