#include "jage/platform/system_font.hpp"

#include <string>
#include <string_view>

#include "jage/platform/file.hpp"

namespace jage::platform {
namespace {

std::string_view attribute(std::string_view tag, std::string_view name) {
    const std::string key = std::string(name) + "=\"";
    const std::size_t at = tag.find(key);
    if (at == std::string_view::npos) return {};
    const std::size_t begin = at + key.size();
    const std::size_t end = tag.find('"', begin);
    return end == std::string_view::npos ? std::string_view{} : tag.substr(begin, end - begin);
}

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\n' || s.front() == '\r' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

float parse_positive_float(std::string_view s) noexcept {
    s = trimmed(s);
    if (s.empty()) return 0.0f;
    double v = 0.0, frac = 0.1;
    bool dot = false, any = false;
    for (const char c : s) {
        if (c >= '0' && c <= '9') {
            any = true;
            if (!dot) v = v * 10.0 + static_cast<double>(c - '0');
            else { v += static_cast<double>(c - '0') * frac; frac *= 0.1; }
        } else if (c == '.' && !dot) dot = true;
        else return 0.0f;
    }
    return any ? static_cast<float>(v) : 0.0f;
}

struct WeightFace {
    std::string file;
    float wght = 0.0f;
};

// The upright face of `weight` inside a <family> element, with its optional variable wght <axis> stylevalue.
WeightFace font_of_weight(std::string_view family, std::string_view weight) {
    for (std::size_t at = family.find("<font"); at != std::string_view::npos; at = family.find("<font", at + 5)) {
        const std::size_t tag_end = family.find('>', at);
        if (tag_end == std::string_view::npos) return {};
        const std::string_view tag = family.substr(at, tag_end - at);
        const std::string_view style = attribute(tag, "style");
        if (attribute(tag, "weight") != weight || (style != "normal" && !style.empty())) continue;
        const std::size_t close = family.find("</font>", tag_end + 1);
        const std::size_t text_end = family.find('<', tag_end + 1);
        if (text_end == std::string_view::npos) return {};
        WeightFace out;
        out.file = std::string(trimmed(family.substr(tag_end + 1, text_end - tag_end - 1)));
        if (close != std::string_view::npos && close > tag_end + 1) {
            const std::string_view body = family.substr(tag_end + 1, close - (tag_end + 1));
            for (std::size_t ax = body.find("<axis"); ax != std::string_view::npos; ax = body.find("<axis", ax + 5)) {
                const std::size_t ax_end = body.find('>', ax);
                if (ax_end == std::string_view::npos) break;
                const std::string_view ax_tag = body.substr(ax, ax_end - ax);
                if (attribute(ax_tag, "tag") == "wght") {
                    const float w = parse_positive_float(attribute(ax_tag, "stylevalue"));
                    if (w > 0.0f) out.wght = w;
                }
            }
        }
        return out;
    }
    return {};
}

std::string join_font(std::string_view dir, std::string_view file) {
    if (dir.empty()) return std::string(file);
    std::string out(dir);
    if (out.back() != '/') out.push_back('/');
    out.append(file);
    return out;
}

}  // namespace

bool parse_android_fonts_xml(std::string_view xml, std::string_view font_dir, SystemFont& out, bool (*file_exists)(std::string_view)) {
    out = SystemFont{};
    const auto check_exists = file_exists != nullptr ? file_exists : &exists;
    const std::size_t family_at = xml.find("<family name=\"sans-serif\"");
    if (family_at == std::string_view::npos) return false;
    const std::size_t family_end = xml.find("</family>", family_at);
    const std::string_view family = xml.substr(family_at, family_end == std::string_view::npos ? std::string_view::npos : family_end - family_at);
    const WeightFace regular = font_of_weight(family, "400");
    if (regular.file.empty()) return false;
    const std::string reg_path = join_font(font_dir, regular.file);
    if (!check_exists(reg_path)) return false;
    out.family = "sans-serif";
    out.regular = reg_path;
    const WeightFace bold = font_of_weight(family, "700");
    if (!bold.file.empty()) {
        if (bold.file != regular.file) {
            const std::string bold_path = join_font(font_dir, bold.file);
            if (check_exists(bold_path)) out.bold = bold_path;
        } else {
            out.regular_weight = regular.wght > 0.0f ? regular.wght : 400.0f;
            out.bold_weight = bold.wght > 0.0f ? bold.wght : 700.0f;
        }
    }
    return true;
}

}  // namespace jage::platform
