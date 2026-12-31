#pragma once
#include "jage/framework/settings.hpp"
#include <cstdint>
#include <deque>

namespace jage::ui { class Document; }

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

struct SubtitleStyle {
    bool enabled = true, speaker = true, captions = false;
    double scale = 1;
    int opacity = 75;
    std::string_view color = "#ffffff";
};
struct Comfort {
    double shake = 1, bob = 1, speed = 1;
    bool blur = true, auto_camera = true, reduced_motion = false;
};
[[nodiscard]] SubtitleStyle subtitle_style(const Settings& settings);
[[nodiscard]] Comfort comfort(const Settings& settings);
[[nodiscard]] std::string_view signal_color(const Settings& settings, std::string_view id);
[[nodiscard]] std::string_view setting_hint(const Setting& setting);

class InputTiming {
public:
    void sample(const Settings& settings, std::string_view action, bool down, bool pressed, double seconds, bool paused = false);
    void reset();
    [[nodiscard]] bool held() const { return held_; }
    [[nodiscard]] int presses(double window = 0) const;
private:
    bool held_ = false, down_ = false, toggle_ = false, blocked_ = false;
    int total_ = 0;
    double time_ = 0, fraction_ = 0;
    std::deque<double> history_;
};

struct ReaderNode {
    std::string id, name, role, value, hint;
    bool focused = false, disabled = false;
};
[[nodiscard]] std::vector<ReaderNode> reader_tree(jage::ui::Document& doc, const Settings* settings);
bool reader_running();  // now something takes announcements, not whether the platform could carry a reader
bool reader_confirmed();  // a screen reader certainly speaks them to the player
void announce(std::string_view text);
void read_aloud(std::string_view text, std::string_view language);  // by the system's voice, in place of what it says
#if !defined(__APPLE__) && !defined(_WIN32)
// Android's answer to reader_running(): several calls into Java, so asked anew a second after the last question.
class TouchExploration {
public:
    [[nodiscard]] bool on(std::int64_t now_ns);
private:
    std::int64_t asked_ns_ = 0;
    bool asked_ = false, on_ = false;
};
#endif
class ScreenReader {
public:
    std::function<void(std::string_view)> speak;
    std::function<bool()> confirmed;  // replaces reader_confirmed()
    // When in doubt this is false, so narration is spoken twice rather than not at all.
    [[nodiscard]] bool speaks_for_player() const { return confirmed ? confirmed() : speak || reader_confirmed(); }
    void update(jage::ui::Document& doc, const Settings* settings, std::string_view title, bool entered);
private:
    std::string context_, focus_, notice_;
};

void apply_readability(jage::ui::Document& doc, const Settings* settings);

}  // namespace jage::framework
JAGE_FP_STRICT_END
