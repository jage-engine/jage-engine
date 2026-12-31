#pragma once
#include <cstdint>
#include <string_view>
#include <vector>

#include "jage/assets/speech.hpp"

// Text as the alignment takes it: chunks between two line breaks, and the mouth shapes of Latin letters.
namespace jage::assets::speech {

enum class Pause : std::uint8_t { None, Clause, Sentence, Line };  // what a chunk ends with
struct Sound { Viseme shape = Viseme::Sil; std::uint8_t length = 0; };  // the length against the others'
struct Chunk {
    std::uint32_t begin = 0, end = 0;  // code points
    std::uint32_t length = 0;          // how long it is spoken against the others
    std::uint32_t cells = 0;           // its width in a subtitle, spaces included
    std::uint32_t first_sound = 0, sounds = 0;
    Pause pause = Pause::None;
    bool capital = false;              // begins with a letter that is no small one
};
struct Letters {
    std::vector<char32_t> text;        // without markup tags
    std::vector<Chunk> chunks;
    std::vector<Sound> sounds;         // empty when the text is not in Latin letters
};
[[nodiscard]] Letters read_letters(std::string_view text, std::string_view language);

}  // namespace jage::assets::speech
