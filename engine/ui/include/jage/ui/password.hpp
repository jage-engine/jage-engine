#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace jage::ui {

// A password field's text as the screen shows it: the mask glyph once per grapheme cluster, and where each cluster starts in the real text.
struct MaskedRun {
    std::string display;               // UTF-8, one mask glyph per cluster
    std::vector<std::size_t> bounds;   // the real code-point index of every cluster boundary, clusters + 1 entries, the first 0
    // The clusters wholly before a real code-point index: its unit in `display`.
    [[nodiscard]] std::size_t to_display(std::size_t real) const noexcept;
    // The real code-point index where display unit `unit` stands (the end past the last cluster).
    [[nodiscard]] std::size_t to_real(std::size_t unit) const noexcept;
    [[nodiscard]] std::size_t snap(std::size_t real) const noexcept { return to_real(to_display(real)); }
    [[nodiscard]] std::size_t snap_end(std::size_t real) const noexcept { const std::size_t at = to_display(real); return to_real(to_real(at) < real ? at + 1 : at); }  // to the end of the cluster it is inside
    [[nodiscard]] std::size_t clusters() const noexcept { return bounds.empty() ? 0 : bounds.size() - 1; }
};

// The one function that masks: the only place a password field's real text is read for what the screen, a dump or a measure shows.
void mask_text(std::string_view text, char32_t glyph, MaskedRun& out);

}  // namespace jage::ui
