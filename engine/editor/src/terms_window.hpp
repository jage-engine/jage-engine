#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

#include "jage/platform/agreed_terms.hpp"
#include "jage/ui/window_host.hpp"

namespace jage::editor {

// The question about Microsoft's files before a Windows editor opens for the first time (manual 14, "The first start on Windows").
class TermsWindow {
public:
    TermsWindow(platform::AgreedTerms terms, bool german, bool headless);
    [[nodiscard]] bool init(std::string& error);
    bool frame(float dt);  // false once the person answered
    void run();            // until then
    [[nodiscard]] bool accepted() const noexcept { return accepted_; }
    [[nodiscard]] ui::WindowHost& host() noexcept { return host_; }
    std::function<void(std::string_view)> speak;  // tests: in place of the system's screen reader

private:
    void build();
    void answer(bool agrees);
    void open(const platform::AgreedText& text);
    void read_aloud();  // the whole text once, then the control the keyboard reached
    platform::AgreedTerms terms_;
    ui::WindowHost host_;
    std::string unopened_;  // the text the system opened no program for
    std::string focus_;     // the control read last
    bool german_ = false, accepted_ = false, answered_ = false, rebuild_ = false, whole_ = true;
};

[[nodiscard]] bool system_speaks_german();
// Whether an editor started with these arguments shows the window: a person's run outside batch mode.
[[nodiscard]] bool terms_in_window(std::span<const std::string_view> editor_args);

enum class TermsEnd : std::uint8_t { NotAsked, Accepted, Quit };
// Before an editor opens. Without `window` the command line's text stands for the question, and without texts or once they are accepted nothing happens.
[[nodiscard]] TermsEnd ask_terms(bool window);

}  // namespace jage::editor
