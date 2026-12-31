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

}  // namespace jage::ui
