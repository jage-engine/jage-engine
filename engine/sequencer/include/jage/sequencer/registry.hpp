#pragma once
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/tween/track.hpp"

namespace jage::sequencer {

struct Handle {
    std::uint64_t world = 0, serial = 0;
    [[nodiscard]] bool valid() const noexcept { return serial != 0; }
    friend bool operator==(Handle, Handle) = default;
};

struct TrackFrame;
struct TrackType {
    std::string_view name, description;
    void (*evaluate)(const TrackFrame&);
};

extern core::Registry<TrackType> track_types;

enum class Shape : std::uint8_t { Instant, Span };
enum class Tier : std::uint8_t { Presentation, Simulation };
enum class Phase : std::uint8_t { Fire, Enter, Update, Exit };
enum class Source : std::uint8_t { Native, Runtime, Managed };

struct Parameter {
    std::string name;
    schema::Kind kind;
    core::json::Value fallback;
    std::string doc;
    std::vector<std::string> choices{};
};

struct ActionCall;
struct Context {
    void* user = nullptr;
    void (*signal)(void*, std::string_view name, std::string_view payload) = nullptr;
    void (*state)(const TrackFrame&, tween::Value) = nullptr;
    Tier tier = Tier::Presentation;
    bool preview = false;
    void (*event)(const ActionCall&) = nullptr;
    ecs::World* world = nullptr;
    Handle handle{};
    ecs::Entity director{};
    ecs::Entity (*resolve)(void* user, std::uint32_t scope, std::string_view name) = nullptr;
};

struct ActionCall {
    const Context& context;
    std::string_view name;
    const core::json::Value& args;
    Phase phase;
    std::int64_t local_ns;
    bool skipped;
    ecs::World* world = nullptr;
    Handle handle{};
    ecs::Entity director{};
    std::uint32_t scope = 0, clip = 0;
    std::string_view encoded{};
    // The entity a binding name of this clip's sequence names, invalid when unbound or dead.
    [[nodiscard]] ecs::Entity binding(std::string_view name) const;
};
using Dispatch = void (*)(const ActionCall&, void* user);

struct ActionDecl {
    std::string_view name;
    std::span<const Parameter> parameters{};
    Shape shape = Shape::Instant;
    Tier tier = Tier::Presentation;
    bool on_skip = false, preview = false;
    Dispatch dispatch = nullptr;
};
extern core::Registry<ActionDecl> action_declarations;

struct Action {
    std::string name, source;
    std::vector<Parameter> parameters;
    Shape shape;
    Tier tier;
    Source origin;
    bool on_skip, preview;
    Dispatch dispatch;
    void* user;
};

using ActionRef = std::shared_ptr<const Action>;

// Main thread. Removal invalidates the dispatch of every cached reference before the source unloads.
[[nodiscard]] bool add_action_source(std::string_view name, std::span<const ActionDecl> declarations,
                                     Dispatch dispatch, void* user = nullptr, Source origin = Source::Runtime);
[[nodiscard]] bool remove_action_source(std::string_view name);
[[nodiscard]] ActionRef find_action(std::string_view name);
[[nodiscard]] std::vector<ActionRef> actions();
[[nodiscard]] bool bind_arguments(const Action& action, const core::json::Value& input,
                                  core::json::Value& output, std::string& error);

}  // namespace jage::sequencer

#define JAGE_SEQUENCE_ACTION(...) JAGE_REGISTER(::jage::sequencer::action_declarations, ::jage::sequencer::ActionDecl{__VA_ARGS__})
#define JAGE_SEQUENCE_TRACK(...) JAGE_REGISTER(::jage::sequencer::track_types, ::jage::sequencer::TrackType{__VA_ARGS__})
