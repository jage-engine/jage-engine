#pragma once
#include <atomic>
#include <memory>
#include "jage/assets/image.hpp"
#include "jage/editor/panels.hpp"
#include "jage/roads/street.hpp"
#include "jage/roads/railway.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::editor::road_window {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using roads::XZ;
using ui::Element;
using ui::Rect;

inline const Value& field(const Value& v, std::string_view key) {
    static const Value missing;
    const auto* p = v.find(key);
    return p ? *p : missing;
}
inline const std::string& str(const Value& v, std::string_view key) { return field(v,key).as_string(); }
inline XZ position(const Value& at) {
    const auto& pair = at.as_array();
    return pair.size() == 2 ? XZ{pair[0].as_double(),pair[1].as_double()} : XZ{};
}
inline Value pair(XZ p) { return Array{p.x,p.z}; }

struct Map {
    XZ centre;
    double zoom = 5;
    [[nodiscard]] XZ screen(const Rect& r, XZ p) const {
        return {static_cast<double>(r.x) + static_cast<double>(r.width)*0.5 + (p.x-centre.x)*zoom, static_cast<double>(r.y) + static_cast<double>(r.height)*0.5 + (p.z-centre.z)*zoom};
    }
    [[nodiscard]] XZ ground(const Rect& r, double x, double y) const {
        return {centre.x + (x-static_cast<double>(r.x)-static_cast<double>(r.width)*0.5)/zoom,centre.z + (y-static_cast<double>(r.y)-static_cast<double>(r.height)*0.5)/zoom};
    }
};
struct Photograph {
    assets::Image image;
    XZ first, last;
    std::uint64_t revision = 0;
    [[nodiscard]] XZ pixel(double column, double row) const {
        return {first.x + (last.x-first.x)*(column+0.5)/image.width, first.z + (last.z-first.z)*(row+0.5)/image.height};
    }
};
struct Handle {
    std::string id, way;
    XZ at;
    bool node = false;
};
struct Trace {
    std::vector<XZ> points;
    bool broken = false;
};
enum class RailInk { head, sleeper, route, platform, open, closed };
struct RailStroke {
    XZ a, b;
    RailInk ink;
};
struct RailStrokes {
    XZ low{1e20,1e20}, high{-1e20,-1e20};
    std::vector<RailStroke> lines;
};
struct Path {
    std::vector<RailStrokes> rails;
    std::vector<roads::Sample> samples;
    std::vector<double> ground;
    std::vector<std::uint32_t> triangles;
    XZ low{1e20,1e20}, high{-1e20,-1e20};
};
struct SceneFoot {
    std::string id, entity, name, tag, mesh;
    jage::scene::Mat4 world;
    Value needs, baseline, collider, placed;
    XZ pivot;
};
struct Response {
    std::string title, answer, label;
    std::optional<roads::Sample> road;
    [[nodiscard]] Rect label_box(XZ at, XZ centre, double zoom, bool selected, float box_width, float box_height) const;
    roads::Problems reasons;
    std::vector<std::string> issues;
    double height = 0;
    std::array<std::vector<XZ>,3> outlines;
};
struct PlanMesh {
    roads::StreetMaterial material{};
    XZ low{1e20,1e20}, high{-1e20,-1e20};
    std::vector<XZ> points;
    std::vector<std::uint32_t> indices;
};
struct Drawing {
    std::string terrain_source;
    roads::Document hand, network;
    std::vector<roads::Document> surveys;
    std::vector<roads::Kind> kinds;
    roads::Lines lines;
    roads::Railway railway;
    std::vector<roads::RailRoute> routes;
    roads::Problems rail_checks;
    std::map<std::string,double,std::less<>> stations;
    roads::Problems problems;
    roads::StreetReview review;
    std::vector<PlanMesh> surface;
    std::map<std::string,SceneFoot,std::less<>> objects;
    std::map<std::string,Response,std::less<>> responses;
    std::string scene_name;
    std::uint64_t revision = 0, prefabs = 0, assets = 0;
    [[nodiscard]] const roads::Thing* foot(std::string_view id) const;
    [[nodiscard]] const Value* thing(std::string_view id) const;
    [[nodiscard]] const Value* part(std::string_view id) const;
    void build_surface();
    Array checks;
    std::map<std::size_t,roads::Problem> street_checks;
    std::vector<Handle> handles;
    std::vector<Trace> survey;
    std::map<std::string,Path,std::less<>> paths;
    roads::Ground ground;
    std::function<roads::Ground()> worker_ground;
    void rebuild(const roads::Ground& below);
    [[nodiscard]] const roads::Way* way(std::string_view id) const;
    [[nodiscard]] Handle place(const Value& row) const;
};
struct Drag {
    Handle handle;
    XZ start, now;
    bool active = false, pan = false;
    double change = 0;
    bool left = false;
    Value operation;
};
struct Slope {
    std::atomic<bool> ready{false};
    XZ direction;
};
struct Draft {
    XZ at;
    Value end;
    std::string way;
    std::shared_ptr<Slope> pending;
    std::optional<XZ> gradient, click;
};
struct Preview {
    std::atomic<bool> ready{false};
    std::shared_ptr<Drawing> drawing;
    std::uint64_t serial = 0;
};
struct State final : CommandState {
    std::uint64_t project = 0;
    std::string file = "roads/main.network.json", path, message, picture, corners = "0,0,100,100";
    std::shared_ptr<const Drawing> drawing;
    std::shared_ptr<Photograph> photograph;
    double strength = 0.65, rail_seconds = 0;
    bool top = false, show = true, refresh = false;
    Map map;
    std::string corner_area, corner_pair;
    bool corner_changed = false;
    Drag drag;
    Handle selected;
    std::string stretch, range_way, from, to;
    std::string tool = "move", kind = "mountain-road", snap = "roads";
    bool cut = false, whole_row = false;
    double every = 33.333, separation = 2, start = 10;
    std::string along;
    std::optional<Draft> draft;
    XZ cursor;
    std::uint64_t serial = 0;
    std::shared_ptr<Preview> pending;
    std::shared_ptr<const Drawing> finished;
    std::optional<std::size_t> current;
    std::size_t next = 0;
};
State& state(Session& s);
std::unique_ptr<Panel> make_panel();
std::unique_ptr<Panel> make_profile();
void properties(Session& s, Element& list, const roads::Way& w);
bool scene(Session& s, Element& root);
bool inspector(Session& s, Element& root);
void edit(Session& s, Value op);
void select(Session& s, Handle handle, bool centre);
ui::Color token(const Element& e, std::string_view name);
Element& button(Element& parent, std::string_view id, std::string_view title, bool on = false);
Element& bar(Element& parent);
void input(Element& parent, std::string_view id, std::string& text);
void take(Session& s, Element& parent, std::string_view target = {});
void tool_bar(Session& s, Element& parent);
std::string kind_title(std::string_view kind);
std::string way_title(const State& st, std::string_view id, bool brief = false);
std::string node_title(const State& st, std::string_view id);
std::string point_title(const State& st, const roads::Way& way, std::string_view place);
std::string corner_title(const State& st, std::string_view key);
std::string finding_text(const State& st, const roads::Problem& finding);
void kinds(Session& s, Element& parent);
bool tool_down(Session& s, XZ at, int button);
void gesture(Session& s, XZ at, bool commit);
void poll_snap(Session& s, Element& map);
void preview(Session& s, Element& map);
void outline(const State& st, const Element& e, ui::DrawList& out, const Rect& r);
void paint_paths(const State& st, const Element& e, ui::DrawList& out, const Rect& r);
void cancel(State& st);
bool current_object(Session& s, const Drawing& drawing, const SceneFoot& object);
void snapshot_objects(Session& s, Drawing& drawing);
void footprints(Drawing& drawing, const std::string& root);
void drop_objects(Session& s, Element& map);
std::string pillar_title(std::string_view part);
void thing_tools(Session& s, Element& parent);
bool thing_inspector(Session& s, Element& parent);
void place_thing(Session& s, XZ at);
Value move_foot(const Drawing& drawing, const roads::Thing& foot, XZ to);
void paint_things(const State& st, const Element& e, ui::DrawList& out, const Rect& r);
void paint_surface(const State& st, const Element& e, ui::DrawList& out, const Rect& r);
}  // namespace jage::editor::road_window
