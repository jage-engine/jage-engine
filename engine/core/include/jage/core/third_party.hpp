#pragma once
#include <cstddef>
#include <span>
#include <string_view>

// The licence texts of the engine and of every third-party dependency in this build (cmake/JageThirdParty.cmake).
namespace jage::core {

// An entry a game for this build's platform can contain: with its feature (csharp) and its file of the layout where it names one.
struct GameNotice {
    std::string_view name, feature, file;
    std::size_t begin, size;  // its text in third_party_notices()
};

[[nodiscard]] std::string_view third_party_notices() noexcept;
[[nodiscard]] std::span<const std::string_view> third_party_names() noexcept;  // JAGE Engine, then sorted
[[nodiscard]] std::span<const GameNotice> game_notices() noexcept;             // in the same order
// SHA-256 over the licence texts a person agrees to before the first use (jage_agreed_terms in the same module); empty: this build has none.
[[nodiscard]] std::string_view agreed_terms_hash() noexcept;

}  // namespace jage::core
