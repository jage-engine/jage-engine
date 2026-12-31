#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace jage::ui { class Element; }

namespace jage::editor {

// The line across the top of the window that names the crash of an earlier run (manual 14, "After a crash").
class CrashNotice {
public:
    void look(std::string_view folder);  // the reports no window has named yet; one folder and one file are read
    [[nodiscard]] bool shown() const noexcept { return !text_.empty(); }
    [[nodiscard]] const std::string& text() const noexcept { return text_; }
    [[nodiscard]] const std::string& report() const noexcept { return newest_; }
    void build(ui::Element& root, std::function<void()> show, std::function<void()> dismiss) const;
    // A window has drawn the line: its reports are named now. False when another window was first, and the line goes.
    [[nodiscard]] bool drawn();
    void dismiss() { text_.clear(); }

private:
    std::vector<std::string> fresh_;
    std::string text_, newest_;
};

}  // namespace jage::editor
