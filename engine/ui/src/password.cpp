#include "jage/ui/password.hpp"

#include <algorithm>
#include <cstdint>

#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"

namespace jage::ui {

std::size_t MaskedRun::to_display(std::size_t real) const noexcept {
    if (bounds.empty()) return 0;
    const auto it = std::upper_bound(bounds.begin(), bounds.end(), real);
    return static_cast<std::size_t>(it - bounds.begin()) - 1;
}

std::size_t MaskedRun::to_real(std::size_t unit) const noexcept {
    if (bounds.empty()) return 0;
    return bounds[std::min(unit, bounds.size() - 1)];
}

void mask_text(std::string_view text, char32_t glyph, MaskedRun& out) {
    out.display.clear();
    out.bounds.assign(1, 0);
    std::vector<char32_t> cps;  // one per byte that is no continuation byte, the unit the caret counts, also in invalid UTF-8
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) == 0x80) continue;
        std::size_t end = i + 1;
        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;
        cps.push_back(text::utf8_first(text.substr(i, end - i)));
    }
    if (cps.empty()) return;
    std::vector<std::uint8_t> breaks;
    text::grapheme_boundaries(cps, breaks);
    for (std::size_t i = 1; i <= cps.size(); ++i) {
        if (i < breaks.size() && breaks[i] == 0 && i != cps.size()) continue;
        out.bounds.push_back(i);
        text::utf8_append(out.display, glyph);
    }
}

}  // namespace jage::ui
