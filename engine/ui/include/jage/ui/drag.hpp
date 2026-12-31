#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "jage/core/lifetime.hpp"

// Drag and drop of a document: a press on an element with on_drag_start that moves a few points carries a typed payload to the
// elements with on_drag_over and on_drop (manual 13, "Drag and drop").
namespace jage::ui {

class Document;
class Element;
struct PointerEvent;

struct DragData {
    std::string type;                        // what the items are: targets accept by it ("assets", "entities", "files")
    std::vector<std::string> items;
    std::string origin;                      // where the items are from, for a target that takes them from one place only (a scene)
    std::vector<std::string> files;          // absolute paths other programs take a copy of once the drag leaves the program's windows
    std::string label;                       // the ghost's text beside the pointer
    std::function<void(Element&)> dress;     // adds an icon or a picture to the ghost, which is a row
};

enum class DropPlace : std::uint8_t { Into, Before, After };

struct DragEvent {
    const DragData& data;
    float x = 0, y = 0;
    bool shift = false, ctrl = false, alt = false;
    double rest = 0;                         // seconds the pointer has been over this element
    // the answer of on_drag_over
    bool accepted = false;                   // false: the next element up is asked
    DropPlace place = DropPlace::Into;       // Into lights the element, Before and After draw a line at its edge
    float indent = 0;                        // where that line starts, from the element's left
    std::string verb;                        // what the drop does, shown under the ghost's text
    bool refused = false;                    // the element refuses, `verb` says why: nothing above it is asked
};

class Drag {
public:
    static constexpr float kThreshold = 5;      // points a press moves before it is a drag
    static constexpr float kScrollEdge = 24;    // a scroll view scrolls while the pointer is this near its edge
    static constexpr float kScrollSpeed = 600;  // points a second at the very edge
    static constexpr float kOutside = 24;       // points beyond its window's edge at which a drag with files goes to other programs

    explicit Drag(Document& doc) : doc_(doc) {}
    Drag(const Drag&) = delete;
    Drag& operator=(const Drag&) = delete;
    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] const DragData* data() const noexcept JAGE_LIFETIMEBOUND { return active_ ? &data_ : nullptr; }
    [[nodiscard]] bool accepted() const noexcept { return target_ != nullptr; }
    void cancel();
    // A payload from outside this document, files of the system or another window's drag: true while a target accepts it.
    bool hover(const DragData& data, const PointerEvent& e);
    bool drop(const DragData& data, const PointerEvent& e);
    void leave();

    // The document's calls.
    [[nodiscard]] bool carries() const noexcept { return active_ && !outside_; }  // this document's pointer holds the payload
    void press(Element* hit, const PointerEvent& e);
    bool move(const PointerEvent& e);     // true when the drag took the move
    bool release(const PointerEvent& e);  // true when the release ended a drag
    bool tick(float dt);                  // scrolling at an edge and the rest over a target; true when something changed
    void forget(const Element* subtree);

private:
    void begin(DragData data, bool outside);
    void end();
    void follow(const PointerEvent& e);
    void track();
    void show();
    [[nodiscard]] bool finish();
    Document& doc_;
    DragData data_;
    bool active_ = false, outside_ = false, shift_ = false, ctrl_ = false, alt_ = false;
    Element* source_ = nullptr;   // the pressed element a drag may start on
    Element* target_ = nullptr;   // the element that accepts
    Element* refuser_ = nullptr;  // the element that refuses with a reason
    Element* under_ = nullptr;    // the element the pointer rests on (compared, never read)
    Element* ghost_ = nullptr;
    Element* marker_ = nullptr;
    DropPlace place_ = DropPlace::Into;
    float indent_ = 0;
    std::string verb_;
    float x_ = 0, y_ = 0, press_x_ = 0, press_y_ = 0;
    double rest_ = 0;
};

}  // namespace jage::ui
