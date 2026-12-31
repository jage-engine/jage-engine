#pragma once
#include <optional>

#include "jage/sequencer/document.hpp"
#include "jage/sequencer/registry.hpp"

namespace jage::sequencer {

enum class Move : std::uint8_t { Play, Seek, Skip, Preview, Stop };
struct Interval {
    std::int64_t from_ns, to_ns;
    Move mode = Move::Play;
};

struct TrackFrame {
    std::uint64_t id;
    const Context& context;
    Interval move;
    const tween::KeyTrack* keys;
};

struct StateTrack {
    std::uint64_t id;
    std::string_view type;
    const tween::KeyTrack* keys = nullptr;
};

struct ActionClip {
    std::uint64_t track;
    std::int64_t start_ns, end_ns;
    std::string_view action;
    core::json::Value args = core::json::Object{};
    bool on_seek = false;
    std::optional<bool> on_skip{};
    std::uint32_t scope = 0;
};

// Mis-shaped clips of declared actions in a document's action tracks, one issue each.
[[nodiscard]] std::vector<std::string> action_issues(const Document& document);

class Evaluator {
public:
    [[nodiscard]] bool prepare(std::span<const StateTrack> states, std::span<const ActionClip> clips);
    [[nodiscard]] core::json::Array actions() const;
    void evaluate(Interval move, const Context& context) const;

private:
    struct State {
        std::uint64_t id;
        const TrackType* type;
        std::optional<tween::KeyTrack> keys;
    };
    struct Clip {
        std::uint64_t track;
        std::int64_t start_ns, end_ns;
        mutable ActionRef action;
        mutable core::json::Value args;
        mutable std::string encoded;
        core::json::Value raw;
        bool on_seek, on_skip;
        std::uint32_t scope;
        mutable const Action* refused = nullptr;
    };
    bool rebind(const Clip& clip) const;
    struct Edge {
        std::int64_t time;
        std::size_t clip;
        Phase phase;
    };
    std::vector<State> states_;
    std::vector<Clip> clips_;
    std::vector<Edge> edges_;
    std::vector<std::size_t> spans_;
};

}  // namespace jage::sequencer
