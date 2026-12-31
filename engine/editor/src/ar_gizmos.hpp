#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/scene/document.hpp"
#include "jage/spline/spline.hpp"

// What the viewport draws of an AR route (manual 40, "Track and stations"), in the document's world: the track and the map's markers.
namespace jage::editor {

class Session;

struct ArTrackView {
    std::vector<spline::Vec3d> points;  // the control points in the world
    spline::Curve curve;                // through them, as the runtime builds it
    double length = 0;
    bool closed = false;
    [[nodiscard]] spline::Vec3d point(double s) const;  // wraps on a closed track
};
// The route's world, then the track's own position and rotation: where the runtime fires its stations.
[[nodiscard]] bool ar_track_view(Session& s, const scene::Document& doc, scene::LocalId route, scene::LocalId track, ArTrackView& out);

struct ArMarkerView {
    struct Marker {
        std::uint32_t id = 0;
        double size = 0;
        spline::Vec3d corners[5];  // bottom-left, bottom-right, top-right, top-left, centre
    };
    std::vector<Marker> markers;
};
// The route's map read (once a second at most, else relative to the project) and placed in the world; the reason when it does not read.
std::string ar_markers_view(Session& s, const scene::Document& doc, scene::LocalId route, ArMarkerView& out);

}  // namespace jage::editor
