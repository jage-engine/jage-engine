#pragma once
#include <compare>
#include <cstddef>
#include <functional>
#include <optional>
#include <set>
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
};
struct Node {
    std::string id, title;
    float x = 0, y = 0;
    std::vector<Port> ports;
    std::vector<Node> blocks;
    std::string issue;
    std::string title_class;
    std::string note{};
    float width = 190, height = 0;
    std::function<void(ui::Element&)> preview{};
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
};

struct Actions {
    std::function<void()> changed;
    std::function<void(const std::string&, bool)> fold;
    std::function<void(const std::string&, float, float)> move;
    std::function<void(const std::vector<std::string>&, float, float)> move_nodes;
    std::function<void(const Socket&, const Socket&)> connect;
    std::function<void(const std::string&, const std::string&, std::size_t)> reorder;
    std::function<void()> remove, copy, paste, duplicate, undo, redo;
};

class Canvas {
public:
    std::string selected;
    std::vector<std::string> selection;
    float pan_x = 0, pan_y = 0;
    std::map<std::string, std::pair<float, float>> carried;  // where nodes were dropped, until the panel has read the graph that says so
    void reset();
    [[nodiscard]] bool dragging() const { return wiring_ || panning_ || !drag_.empty(); }
    void build(ui::Element& canvas, const Document& doc, const std::string& prefix, Actions actions);
private:
    struct Layout;
    void paint(const Layout& layout, const ui::Element& canvas, ui::DrawList& out) const;
    void pointer(const Layout& layout, ui::Element& canvas, const ui::PointerEventRef& event);
    void handle_key(const Layout& layout, ui::Element& canvas, ui::KeyboardEvent& event);
    std::optional<Socket> armed_;
    std::string drag_, parent_;
    float down_x_ = 0, down_y_ = 0, origin_x_ = 0, origin_y_ = 0;
    bool moved_ = false, panning_ = false, wiring_ = false;
    float wire_x_ = 0, wire_y_ = 0;
};

}  // namespace jage::editor::graph
