#pragma once
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "jage/ui/element.hpp"

namespace jage::editor::graph {

// One editor document projected from the kind's resolved nodes, never a second file format.
struct Port {
    int id = 0;
    std::string label;
    bool output = false;
    bool flow = false;
    int field = -1;
    std::string key{};
    std::string issue{};
    std::string value_type{};
    std::optional<ui::Color> color{};  // of the socket and its wires; else by value_type
    bool extra = false;                // behind the chevron of the title while nothing is connected
};
struct Node {
    std::string id, title;
    float x = 0, y = 0;
    std::vector<Port> ports;
    std::vector<Node> blocks;
    std::string issue;
    std::string title_class;
    std::string note{};
    std::string kind{};   // beside the title, where there is room
    bool paired = false;  // an input and an output share a line
    float width = 190, height = 0;
    std::function<void(ui::Element&)> preview{};
    std::string group{};  // nodes of one group stand in one titled frame
    float picture = 0;    // height of the picture area; Canvas::set_picture fills it
    bool last = false;    // Tidy Up puts it into the last column
    [[nodiscard]] bool can_fold() const;
};
struct Socket {
    std::string node;
    int port = 0;
    bool flow = false;
    int field = -1;
    std::string key{};
    auto operator<=>(const Socket&) const = default;
};
struct Edge { Socket from, to; };
struct Annotation {
    std::string text;
    float x = 0, y = 0, width = 0, height = 0;
    bool note = false;
};
struct Document {
    std::vector<Node> nodes;
    std::vector<Edge> edges;
    std::vector<Annotation> annotations;
    std::set<std::string> folded{};
    std::set<std::string> opened{};  // nodes that show their extra ports
};

// Where a canvas looks: graph point p shows at (x, y) + p * zoom from the canvas's corner.
struct View {
    float x = 0, y = 0, zoom = 1;
    [[nodiscard]] ui::Point at(float px, float py) const { return {(px - x) / zoom, (py - y) / zoom}; }
    void zoom_at(float px, float py, float by);                     // (px, py) from the canvas's corner keeps its graph point; 20 to 200 %
    void show(const ui::Rect& what, float width, float height);     // all of it in the middle, never larger than it is
};

struct Measure { float width = 0, height = 0; };
using Measures = std::map<std::string, Measure>;
// Sizes without a window, from the rows a node has.
[[nodiscard]] Measures estimate(const Document& doc);

struct Frame {
    std::string group;
    ui::Rect rect, title;
    std::vector<std::string> nodes;
};
// The frame of each group around its nodes, in the order the groups appear.
[[nodiscard]] std::vector<Frame> frames(const Document& doc, const Measures& sizes);

struct Place {
    std::string node;
    float x = 0, y = 0;
    bool operator==(const Place&) const = default;
};
struct TidyWork { std::size_t visits = 0; };  // edges and nodes looked at
// Columns by the longest way from the sources. `only`: these nodes, kept where their upper left corner is. The same graph gives the same places.
[[nodiscard]] std::vector<Place> tidy(const Document& doc, const Measures& sizes, std::span<const std::string> only = {}, TidyWork* work = nullptr);

struct Obstacle {
    std::string id;
    ui::Rect rect;
};
struct Link {
    std::string from, to;          // the obstacles it joins
    std::string source, target;    // its two sockets; links of one source share their way
    float ax = 0, ay = 0, bx = 0, by = 0;
    bool flow = false;
};
struct Route {
    enum class Form : std::uint8_t { Pending, Plain, Around, Below };
    Form form = Form::Pending;
    std::vector<float> points{};   // x0 y0 x1 y1 ... from socket to socket, square corners; Around only
    ui::Rect reach{};              // what its search looked at
};

// The unobstructed wire between two sockets: a curve, or right angles for flow. `to` is missing while it is pulled.
[[nodiscard]] std::vector<float> plain_wire(ui::Point a, ui::Point b, const ui::Rect& from, const ui::Rect* to, bool flow);
// A line of square corners with its corners rounded.
[[nodiscard]] std::vector<float> rounded(std::span<const float> points, float radius);

// Keeps the ways of a graph's wires around its blocks and titles. `set` lets go only of those a change reaches.
class Router {
public:
    struct Work { std::size_t routed = 0, steps = 0; };  // wires searched and places visited, since the caller last set it to zero
    Router();
    ~Router();
    Router(Router&&) noexcept;
    Router& operator=(Router&&) noexcept;
    void set(std::vector<Obstacle> obstacles, std::vector<Link> links);
    bool step(std::size_t steps);  // searches until so many places are visited, one wire's search over as many calls as it needs; true when no wire waits
    [[nodiscard]] bool waiting() const noexcept { return pending_ != 0; }
    [[nodiscard]] const std::vector<Route>& routes() const noexcept { return shown_; }
    [[nodiscard]] const std::vector<Link>& links() const noexcept { return links_; }
    Work work;
private:
    struct Search;
    [[nodiscard]] bool route(Search& search, std::size_t until);
    void lay(Search& search, const ui::Rect& from, const ui::Rect& to);
    [[nodiscard]] bool fill(Search& search, std::size_t until);
    [[nodiscard]] bool walk(Search& search, std::size_t until);
    void spread();
    std::vector<Obstacle> obstacles_;
    std::map<std::string, std::size_t, std::less<>> index_;
    std::vector<Link> links_;
    std::vector<Route> routes_, shown_;
    ui::Rect bounds_;
    std::size_t pending_ = 0;
    std::unique_ptr<Search> search_;  // the wire that waits for its next frame
};

}  // namespace jage::editor::graph
