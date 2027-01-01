#pragma once
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/editor/graph_layout.hpp"
#include "jage/editor/panels.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::editor::graph {

// What a gesture asks of the panel. One that is not set is not offered; points are places of the graph.
struct Actions {
    std::function<void()> changed;  // the selection or the view of a node: build again
    std::function<void(const std::string&, bool)> fold;
    std::function<void(const std::string&, bool)> open;  // show or hide a node's extra ports
    std::function<void(const std::string&, float, float)> move;
    std::function<void(const std::vector<std::string>&, float, float)> move_nodes;  // also turns on the selection of several nodes
    std::function<void(const Socket&, const Socket&)> connect;
    std::function<void(const Socket&, float, float)> wire_dropped;  // a wire let go over empty canvas
    std::function<void(float, float)> add_at;                       // a double click on empty canvas
    std::function<void(const std::vector<std::string>&)> tidy;      // the selection, or nothing for all
    std::function<void(const std::string&, const std::string&, std::size_t)> reorder;
    std::function<void()> remove, copy, paste, duplicate, undo, redo;
};

class Canvas {
public:
    std::string selected;
    std::vector<std::string> selection;
    View view;
    std::map<std::string, std::pair<float, float>> carried;  // where nodes were dropped, until the panel has read the graph that says so
    void reset();
    [[nodiscard]] bool dragging() const { return wiring_ || panning_ || boxing_ || !drag_.empty(); }
    void build(ui::Element& canvas, const Document& doc, const std::string& prefix, Actions actions);
    // The buttons Show All and Tidy Up in the panel's own toolbar; they act on the canvas built last.
    void tools(ui::Element& bar, const std::string& prefix);
    void tick();       // once a frame: goes on with wires that still wait for their way
    void show_all();
    void show_result();     // the look at a graph just opened: all of it, or the end of its wires where its names would be too small to read
    void show_selection();  // all when nothing is selected
    void zoom_at(float x, float y, float by);  // (x, y) in the window
    // The picture of a node. It stays through every build while the node is there; a texture whose content changed needs this call alone.
    void set_picture(const std::string& node, ui::TextureRef picture);
    [[nodiscard]] const ui::TextureRef* picture(const std::string& node) const;
    [[nodiscard]] const Router& router() const noexcept { return router_; }
private:
    struct Layout;
    void paint(Layout& layout, const ui::Element& canvas, ui::DrawList& out);
    void measure(Layout& layout);
    void looked(Layout& layout);
    void show(const Layout& layout, const std::vector<std::string>& nodes);
    void pointer(Layout& layout, ui::Element& canvas, const ui::PointerEventRef& event);
    void handle_key(Layout& layout, ui::Element& canvas, ui::KeyboardEvent& event);
    [[nodiscard]] bool chosen(const std::string& node) const;
    std::weak_ptr<Layout> live_;  // dies with the elements it points to
    Router router_;
    std::map<std::string, ui::TextureRef> pictures_;
    std::optional<Socket> armed_;
    std::string drag_, parent_;
    float down_x_ = 0, down_y_ = 0, origin_x_ = 0, origin_y_ = 0;
    float width_ = 0, height_ = 0;
    bool moved_ = false, panning_ = false, wiring_ = false, boxing_ = false, fit_ = false, result_ = false;
    float wire_x_ = 0, wire_y_ = 0;
    DoubleClick twice_;
};

}  // namespace jage::editor::graph
