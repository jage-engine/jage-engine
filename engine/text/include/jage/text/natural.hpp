#pragma once
#include <string>
#include <string_view>

// The order people expect of file and entity names, as sort keys compared byte by byte (manual 12, "Natural order").
namespace jage::text {

// Lower case without accents, for a search that ignores both: "Äpfel" and "apfel" fold alike, "ß" is "ss".
[[nodiscard]] std::string fold_for_search(std::string_view utf8);
// Letters without case, accents beside their letter, digit runs by value; equal names fall back to their own bytes.
[[nodiscard]] std::string natural_key(std::string_view utf8);
// natural_key per '/' level: a folder's whole content stays together, "ui/x" before "ui-old".
[[nodiscard]] std::string natural_path_key(std::string_view path);

}  // namespace jage::text
