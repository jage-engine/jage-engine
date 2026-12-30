// A Dropdown's `choices`: texts between commas. In a text `\,` is a comma and `\\` a backslash, any other backslash stands for itself.
#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace jage::ui {

// Takes the next text that is not empty off the front of the list: a view into the list, or into `scratch` when the text holds an escape.
[[nodiscard]] bool next_choice(std::string_view& rest, std::string_view& text, std::string& scratch);
[[nodiscard]] std::size_t choice_count(std::string_view choices);
void append_choice(std::string& choices, std::string_view text);  // an empty text adds no choice

// How a typed text names an entry of a list, or the last part of its path: 2 the whole name, 1 its start, 0 neither. Spaces and ASCII case count for nothing.
[[nodiscard]] int name_rank(std::string_view name, std::string_view typed) noexcept;

}  // namespace jage::ui
