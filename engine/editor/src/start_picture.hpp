#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/platform/start_window.hpp"

// The picture of the start window and of About, drawn on the CPU from one picture file, the baked logo and one font (manual 14, "The start window").
// JAGE.exe compiles this source too, so it uses nothing of the editor.
namespace jage::editor {

struct StartPictureFiles {
    std::string picture;  // any size; it covers the window
    std::string font;
};
// Both below an engine's share folder (share/jage, or the source tree and the build's fonts).
[[nodiscard]] StartPictureFiles start_picture_files(std::string_view share);

class StartPicture final : public platform::StartWindowPainter {
public:
    StartPicture(StartPictureFiles files, std::string version);
    // Without the line and the bar, as About shows it.
    [[nodiscard]] bool paint(std::uint32_t width, std::uint32_t height, float scale, std::vector<std::uint8_t>& rgba) override;
    void paint_line(std::string_view line, double share, std::vector<std::uint8_t>& rgba, std::uint32_t& first, std::uint32_t& rows) override;
    // The line as it is drawn: one the font cannot spell becomes a plain one.
    [[nodiscard]] std::string spelled(std::string_view line) const;

private:
    struct Canvas;
    enum class Align : std::uint8_t { Left, Right };
    // Draws `text` with its baseline at `y`; `x` is its left or right end. Points, as every place of the picture.
    void text(const Canvas& canvas, std::string_view text, float x, float y, float size, Align align, float alpha, bool heavier) const;
    [[nodiscard]] float width_of(std::string_view text, float size) const;  // points
    bool logo(const Canvas& canvas) const;
    StartPictureFiles files_;
    std::string version_;
    assets::Font font_;
    float scale_ = 1;
    std::uint32_t width_ = 0, height_ = 0, foot_first_ = 0;
    std::vector<std::uint8_t> foot_;  // the rows paint_line draws on, as `paint` left them
};

inline constexpr std::uint32_t kStartPictureWidth = 720, kStartPictureHeight = 405;  // points

// The steps of an editor's start, in their order. The bar shows the share that has begun.
enum class StartStep : std::uint8_t { Program, Graphics, Interface, Window, Project };
inline constexpr std::uint32_t kStartSteps = 5;
[[nodiscard]] constexpr double start_share(StartStep step) noexcept { return (static_cast<double>(step) + 1) / (kStartSteps + 1); }
// What the window says during it; `project` is the title of the one that opens, empty without.
[[nodiscard]] std::string start_line(StartStep step, std::string_view project);

}  // namespace jage::editor
