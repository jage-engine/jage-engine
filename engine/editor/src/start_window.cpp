// The start window of a person's editor (manual 14, "The start window").
#include "start_window.hpp"

#include <cstdio>
#include <memory>
#include <utility>

#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/ui/window_host.hpp"

namespace jage::editor {

std::string editor_theme_path();  // app.cpp

StartPictureFiles editor_start_picture() { return {platform::join(platform::parent_path(editor_theme_path()), "start-window.jpg"), ui::chrome_font_path()}; }

EditorStart::~EditorStart() { if (open_) platform::close_start_window(); }

void EditorStart::open(const core::json::Value* view) {
    platform::StartWindowDesc desc;
    desc.title = std::string(core::kProductName);
    desc.width = kStartPictureWidth;
    desc.height = kStartPictureHeight;
    desc.painter = std::make_unique<StartPicture>(editor_start_picture(), std::string(core::version_name()));
    const core::json::Value* const at = view != nullptr ? view->find("window") : nullptr;
    if (at != nullptr && at->type() == core::json::Type::Array && at->as_array().size() == 2) {
        desc.on_screen_of = true;
        desc.x = static_cast<std::int32_t>(at->as_array()[0].as_int());
        desc.y = static_cast<std::int32_t>(at->as_array()[1].as_int());
    }
    open_ = platform::open_start_window(std::move(desc));
    step(StartStep::Program);
}

void EditorStart::step(StartStep step, std::string_view project) const {
    if (open_) platform::set_start_window_line(start_line(step, project), start_share(step));
}

void EditorStart::shown(std::int64_t started_at, std::string& window_line, std::string& frame_line) {
    const std::int64_t now = platform::monotonic_ns();
    if (std::exchange(open_, false)) platform::release_start_window();
    if (started_at <= 0) return;
    const double frame = static_cast<double>(platform::wall_ns() / 1000000 - started_at) / 1000.0;
    char text[48];
    if (const std::int64_t picture = platform::start_window_state().shown_ns; picture != 0) {
        std::snprintf(text, sizeof(text), "start: window %.3f s", frame - static_cast<double>(now - picture) / 1e9);
        window_line = text;
    }
    std::snprintf(text, sizeof(text), "start: first picture %.3f s", frame);
    frame_line = text;
}

}  // namespace jage::editor
