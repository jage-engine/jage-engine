#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/session.hpp"
#include "jage/editor/view_tool.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

#include "triangle_tree.hpp"

// The Scene view's side of the libraries' tools (manual 14, "Tools of a library"): their meshes in the edit stage, the hand, one undo step a drag.
namespace jage::renderer { class Renderer; }
namespace jage::rhi { class Device; }

namespace jage::editor {

class ViewTools final : public CommandState {
public:
    explicit ViewTools(Session& s) : s_(s) {}

    [[nodiscard]] static const ViewTool* find(std::string_view name);  // by id or title
    [[nodiscard]] const ViewTool* active() const;                      // null unless the Scene view's tool is one of them
    void choose(const ViewTool& tool);

    bool pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height);  // true when a tool took it
    [[nodiscard]] bool takes_right(const ui::PointerEventRef& press) const;  // the chosen tool asked for this press of the right button
    [[nodiscard]] int held_button() const noexcept { return held_ != nullptr && hand_ == ToolButton::Right ? 2 : 1; }  // as ui::PointerEventRef counts
    [[nodiscard]] ToolButton button() const noexcept { return button_; }  // of the drag the tool is in
    bool escape();                                            // true when a drag was taken back
    bool key(platform::Key key, bool shift);
    void paint(ui::DrawList& out, const ui::Rect& r);

    // A drag without a pointer: the first input presses, the others drag; false when the tool does not take it.
    [[nodiscard]] bool stroke(std::span<const ToolInput> inputs, float width, float height, bool cancel);
    [[nodiscard]] bool surface(const ViewTool* tool, const Camera& camera, float width, float height, ToolInput& input, bool wait, bool pose_now);

    void tick();                                              // between frames: the points since the last one
    void stop();                                              // before Play and the project's end: a held drag goes back, a finished stroke ends
    void frame(renderer::Renderer& renderer, rhi::Device& device);  // within a frame of the Scene view: the tools' meshes
    void renderer_leaves(renderer::Renderer& renderer, rhi::Device& device);
    void project_leaves();
    [[nodiscard]] std::uint64_t revision() const;             // moves when a still view has to draw again
    [[nodiscard]] bool waiting() const noexcept { return !events_.empty() || asks_; }
    [[nodiscard]] bool pressed() const noexcept { return held_ != nullptr; }

private:
    // A tool's mesh as the edit stage and a ray have it.
    struct Live {
        std::uint64_t revision = 0, mesh = 0;
        std::size_t vertices = 0, parts = 0;
        unsigned streams = 0;                                 // which arrays beside the positions it was made with
        std::vector<std::uint64_t> materials;
        std::vector<TriangleTree> trees;
        bool drawn = false, treed = false, seen = false;
    };
    struct Shown { ToolPicture picture; std::map<std::uint32_t, Live> meshes; };

    // What the hand did, in its order: a place over a mesh that is still read keeps itself and all after it here.
    struct Event {
        enum class Kind : std::uint8_t { Press, Move, Release } kind = Kind::Move;
        ToolInput input{};
        Camera camera{};                                      // as it stood then
        const ViewTool* tool = nullptr;                       // of a press
        bool asked = false;                                   // and it was on no handle
        float width = 0, height = 0;
    };
    enum class Asked : std::uint8_t { Refused, Taken, Waits };

    void look(const ViewTool& tool);                          // asks the tool for its picture
    [[nodiscard]] Asked press(Event& at, bool wait);
    void settle();                                            // the tool was left: its held drag goes back, a finished stroke ends
    Asked deliver(bool wait);                                 // what stands in the queue; what the last press in it came to
    void finish();                                            // all of it, a held stroke ends where it is
    void end();                                               // after the last point
    void drop();                                              // the held drag and what it changed; strokes before it end
    void hover();                                             // tells the tool what lies under a pointer that holds no button
    void off();                                               // and that it is over the view no more

    Session& s_;
    std::map<std::string_view, Shown> shown_;                 // by tool
    const ViewTool* pressed_ = nullptr;                       // took the press; its drag runs
    const ViewTool* held_ = nullptr;                          // the hand still holds the button for it
    ToolButton hand_ = ToolButton::None, button_ = ToolButton::None;  // of held_; of the drag that is delivered
    bool grabs_ = false, delivering_ = false;
    SceneHandle grabbed_;
    std::int64_t hot_ = -1;
    ToolInput last_;
    const ViewTool* over_ = nullptr;                          // the pointer is over the view for it
    ToolInput over_at_, told_;                                // where; what it was told last
    float over_width_ = 0, over_height_ = 0;
    bool told_once_ = false, asks_ = false;                   // asks_: a mesh under the pointer is still read
    std::deque<Event> events_;
    Session::EditMark began_;
    float width_ = 0, height_ = 0;
    std::vector<std::uint64_t> left_;                         // meshes nobody shows any more, to destroy in the next frame
    std::uint64_t revision_ = 1, stage_ = 0;
    bool staged_ = false;                                     // the last frame drew one
};

[[nodiscard]] ViewTools& view_tools(Session& s);
[[nodiscard]] ViewTools* find_view_tools(Session& s);  // null before the first use
[[nodiscard]] std::string tool_hint(Session& s);       // of the chosen tool; empty without one

}  // namespace jage::editor
