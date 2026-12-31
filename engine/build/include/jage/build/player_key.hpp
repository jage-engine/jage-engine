#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// The slot in a player's program file that takes the public key of its game: sixteen bytes of a marker, then the key (manual 28, "A game's own release key").
namespace jage::build {

inline constexpr std::size_t kPlayerKeyBytes = 32;

// False without a slot or with more than one. An empty `public_hex`: the slot is unfilled, so the player trusts the key of its engine.
[[nodiscard]] bool read_player_key(std::span<const std::uint8_t> program, std::string& public_hex);

// Fills the slot of a copied player, before the copy is hashed or signed. The ad hoc signature a Mach-O file has from its linker is made again over the
// new bytes, and a signature with an identity gives way to one: the same input gives the same bytes. Refused for a filled slot and for the development key.
[[nodiscard]] bool write_player_key(std::span<std::uint8_t> program, std::string_view public_hex, std::string& error);
// Gives `program` the release key the player `from` holds; true too where `from` holds none and where `program` has it already.
[[nodiscard]] bool copy_player_key(std::span<const std::uint8_t> from, std::span<std::uint8_t> program, std::string& error);

// The key the player inside a built folder trusts: the one in its slot, else trusted_manifest_key(). `build` is the build's folder or its layout.
[[nodiscard]] std::string trusted_manifest_key(std::string_view build);

}  // namespace jage::build
