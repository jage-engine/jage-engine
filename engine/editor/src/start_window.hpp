#pragma once
#include <string_view>

#include "jage/core/json.hpp"
#include "start_picture.hpp"

// The start window of a person's editor: who opens it, its steps and its end (manual 14, "The start window").
namespace jage::editor {

[[nodiscard]] StartPictureFiles editor_start_picture();  // of the running engine
// About's picture as an Image's source, two pixels for each of its 480 points.
inline constexpr std::string_view kStartPictureSource = "start-picture";
inline constexpr std::uint32_t kAboutPixels = 960;

class EditorStart {
public:
    EditorStart() = default;
    ~EditorStart();  // a start that ends early takes its window along
    EditorStart(const EditorStart&) = delete;
    EditorStart& operator=(const EditorStart&) = delete;
    // `view` of an editor that restarts: on the screen its window stood on. Nothing in batch mode or without a display.
    void open(const core::json::Value* view);
    void step(StartStep step, std::string_view project = {}) const;
    // The editor's window has shown its first picture. `started_at` (Unix milliseconds, 0 unknown) gives the log the two times.
    void shown(std::int64_t started_at, std::string& window_line, std::string& frame_line);

private:
    bool open_ = false;
};

}  // namespace jage::editor
