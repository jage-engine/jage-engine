#pragma once
#include <array>
#include "jage/roads/line.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

struct RailPoint {
    double x = 0, y = 0, z = 0;
    friend bool operator==(const RailPoint&, const RailPoint&) = default;
};

struct RailFrame {
    RailPoint centre, forward, left, up;
    [[nodiscard]] RailPoint point(double across, double above = 0, double along = 0) const noexcept;
};

struct RailPlatform {
    double from = 0, to = 0, distance = 1.7, height = 0.55;
    int side = 1;
};

struct RailTrack {
    std::string id;
    Line line;
    double gauge = 1.435, cant = 0.15, ease = 30, sleeper = 0.6, joint = 25, speed = 120;
    bool wooden = false, suspended = false, closed = false, buffer_from = false, buffer_to = false;
    int masts = 0;
    std::vector<RailPlatform> platforms;
    struct Transition {
        double metre, before, after, radius;
    };
    struct Level {
        double from, to;
    };
    std::vector<Transition> transitions;
    std::vector<Level> level, decks;
    [[nodiscard]] double board_edge() const noexcept { return head()+1.18; }
    void prepare();
    [[nodiscard]] RailFrame at(double metre) const noexcept;
    [[nodiscard]] double head() const noexcept { return suspended ? 0 : (gauge + 0.072) * 0.5; }
};

struct RailSwitch {
    std::size_t main, branch;
    double metre;
    // The branch leaves in direction along on the main line, from its start or its end.
    int along;
    bool from, divert, continuation;
    double blade = 0;
    struct Reach {
        double lead = 0, frog = 0, end = 0;
    };
    Reach through{}, fork{};
    double gap = 0, separation = 0;
    double opposite = 0, inner = 0, outer = 0;
    int side = 0;
};

struct RailCrossing {
    std::size_t track;
    std::string other;
    double metre, other_metre, half_width;
    RailFrame road;
    bool diamond;
};

struct RailService {
    std::size_t start = 0, cars = 1;
    double speed = 0, dwell = 15;
    std::vector<double> stops;
};

struct RailLeg {
    std::size_t track;
    double begin, from, to, joints;
};

struct RailAxle {
    RailFrame frame;
    RailPoint left, right;
    std::size_t track;
    double metre, rotation;
    std::uint64_t joints;
};

struct RailCar {
    RailFrame body;
    std::array<RailFrame,2> bogies;
    std::array<RailAxle,4> axles;
    RailPoint front, rear;
};

struct RailMotion {
    double travel = 0, speed = 0;
};

struct RailRoute {
    RailService service;
    std::vector<RailLeg> legs;
    double length = 0, loop = 0, loop_joints = 0;
    [[nodiscard]] RailMotion motion(double seconds) const noexcept;
    [[nodiscard]] double train_length() const noexcept { return 20.0 * static_cast<double>(service.cars); }
};

struct RailRun {
    const RailRoute& route;
    double travel;
};

struct Railway {
    std::vector<RailTrack> tracks;
    std::vector<RailSwitch> switches;
    std::vector<RailCrossing> crossings;
    std::vector<RailService> services;
    [[nodiscard]] std::size_t find(std::string_view way) const noexcept;
    bool can_switch(std::size_t index, std::span<const RailRun> running, Problems& problems) const;
    bool set_switch(std::size_t index, bool divert, std::span<const RailRun> running, Problems& problems);
    bool route(const RailService& service, RailRoute& out, Problems& problems) const;
    [[nodiscard]] RailFrame at(const RailRoute& route, double distance) const noexcept;
    [[nodiscard]] RailCar car(const RailRoute& route, std::size_t car, double travel, double previous) const noexcept;
};

core::json::Value control_railway(std::uint64_t id, std::string_view way, std::string_view field, bool on, double seconds, Problems& problems);
bool build_railway(const Document& document, Kinds kinds, const Ground& ground, Railway& out, Problems& problems);

}  // namespace jage::roads
JAGE_FP_STRICT_END
