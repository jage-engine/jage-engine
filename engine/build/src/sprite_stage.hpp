#pragma once
// jage build's sprite stage: a client's atlases and loose sprite textures for the target profile and its sprite table (manual 28, "Sprite atlases").
#include <cstdint>
#include <set>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/sprite_build.hpp"
#include "jage/core/sha256.hpp"

namespace jage::build::detail {

struct SpriteStageBlob {
    std::string path;                // cache/derived/..
    std::string owner;               // the atlas or loose texture below assets/ whose pack item it goes with
    core::Sha256 key;
    std::vector<std::uint8_t> bytes;
    bool format_neutral = false;     // uncompressed RGBA8: ships once in jage.sprites across mobile texture formats
};
struct SpriteStageOutput {
    assets::SpriteBuildTable table;
    std::vector<SpriteStageBlob> blobs;  // by path
    std::map<std::string, std::string, std::less<>> members;  // texture path below assets/ an atlas packs, to that atlas's path
    std::vector<std::string> warnings;  // an atlas whose members' filters differ
    std::uint64_t layers = 0, bytes = 0;
    [[nodiscard]] bool empty() const noexcept { return table.atlases.empty() && table.sprites.empty(); }
};
// Derives every atlas of the project and every loose sprite texture for `profile` through the project's derivation cache (the
// relaxed keys a loose project computes too); false with `error` naming the atlas or texture whose derivation failed.
[[nodiscard]] bool sprite_stage(assets::Database& db, std::string_view profile, SpriteStageOutput& out, std::string& error, const std::set<std::string>* excluded_paths = nullptr);

}  // namespace jage::build::detail
