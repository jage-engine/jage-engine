#pragma once
#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"

#include "object_brush.hpp"

// What the object brush's jobs share with it.
namespace jage::editor {

struct ObjectBrush::Run {
    brush::Mind mind;
    jobs::Counter done;
    std::atomic<bool> over{true};  // the round ended; set before the editor is woken, the counter after
    bool busy = false;             // a round was started and not taken yet
    void round();
};

struct ObjectBrush::Search {
    std::string project, set;          // its folder; the set, empty for any
    std::vector<std::string> closed;   // the scenes that are not open
    std::vector<std::string> found;
    std::atomic<std::size_t> looked{0};
    std::atomic<bool> cancel{false}, over{true};
    jobs::Counter done;
    void run();
};

}  // namespace jage::editor
