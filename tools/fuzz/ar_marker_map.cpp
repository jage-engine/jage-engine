// parse_marker_map on any bytes: a map or the reason; an accepted map is finite, ordered, unit-rotated and reads back as itself.
#include <cmath>
#include <string>
#include <string_view>

#include "fuzz.hpp"
#include "jage/ar/mapping.hpp"
#include "jage/ar/ride.hpp"
#include "jage/ar/route.hpp"

namespace {

namespace ar = jage::ar;

int run(std::span<const std::uint8_t> input) {
    ar::MarkerMap map;
    std::string error;
    const std::string_view text(reinterpret_cast<const char*>(input.data()), input.size());
    if (ar::parse_marker_map(text, map, error) != ar::Status::Ok) {
        JAGE_FUZZ_REQUIRE(!error.empty());
        return 0;
    }
    for (std::size_t i = 0; i < map.markers.size(); ++i) {
        const ar::MapMarker& m = map.markers[i];
        JAGE_FUZZ_REQUIRE(i == 0 || map.markers[i - 1].id < m.id);
        const float values[] = {m.size, m.pose.position.x, m.pose.position.y, m.pose.position.z, m.sigma_position, m.sigma_yaw};
        for (const float v : values) JAGE_FUZZ_REQUIRE(std::isfinite(v));
        JAGE_FUZZ_REQUIRE(ar::unit_rotation(m.pose.rotation));
    }
    ar::MarkerMap again;
    const std::string json = ar::marker_map_json(map);
    JAGE_FUZZ_REQUIRE(ar::parse_marker_map(json, again, error) == ar::Status::Ok && ar::marker_map_json(again) == json);
    ar::MapCheckResult r;
    (void)ar::check_marker_map(map, {}, {}, r, error);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    auto bytes = [](std::string_view s) { return jage::fuzz::Bytes(s.begin(), s.end()); };
    ar::MarkerMap built;
    std::string error;
    (void)ar::parse_marker_map(ar::marker_list_json(ar::route_markers(4, 20)), built, error);
    built.markers[1].sigma_position = 0.004f;
    built.markers[1].sigma_yaw = 0.3f;
    return {bytes(ar::marker_map_json(built)), bytes(ar::marker_list_json(ar::default_ride_markers())),
            bytes(R"({"markers": [{"id": 3, "size": 0.15, "position": [1e39, 0, 0], "rotation": [0, 0, 0, 1], "sigma_position": -1}]})"),
            bytes(R"({"markers": [{"id": 4, "size": 1e39, "position": [0, 0, 0], "rotation": [0, 0, 0, 1]}]})"),
            bytes(R"({"markers": [{"id": 5, "size": 1e-50, "position": [0, 0, 0], "rotation": [0, 0, 0, 1], "sigma_yaw": 1e39}]})"),
            bytes(R"({"markers": [{"id": 1, "size": 0.15, "position": [0, 0, 0], "rotation": [0, 0, 0, 1]}, {"id": 1, "size": 0.2, "position": [1, 0, 0], "rotation": [0, 0, 0, 2]}]})")};
}

}  // namespace

JAGE_FUZZ_HARNESS(ar_marker_map, run, seeds);
