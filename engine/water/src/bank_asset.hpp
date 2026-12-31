#pragma once
#include "jage/scene/scene_hooks.hpp"
#include "jage/water/bank_build.hpp"
#include "water_asset.hpp"

namespace jage::platform { class ResolvedRoot; }
namespace jage::water::detail {

using BankAsset = WaterAsset<BankContext>;
void bind_bank(ecs::World& world, ecs::Entity entity, std::shared_ptr<BankAsset> asset);
[[nodiscard]] std::shared_ptr<BankAsset> bank_asset(ecs::World& world, ecs::Entity entity);
void register_banks();
bool pack_banks(const platform::ResolvedRoot* root, const scene::Document& doc, std::vector<std::uint8_t>& out, std::string& error);
bool unpack_banks(std::span<const std::uint8_t> bytes, scene::SceneBinding& bind, std::string& error);
[[nodiscard]] BankChunk from_tile(const Layout& layout, BankCell cell, const scene::WorldTerrain& block,
                                  std::span<const std::uint16_t> codes, std::span<const std::uint8_t> surface);
template<class T> struct BankPaint {
    std::map<std::size_t,T> applied;
    bool put(std::span<T> cells, std::size_t i, T value) {
        if (i >= cells.size() || cells[i] || !value) return false;
        cells[i] = value;
        applied[i] = value;
        return true;
    }
    bool clear(std::span<T> cells) {
        bool changed = false;
        for (auto [i,v] : applied) if (i < cells.size() && cells[i] == v) { cells[i] = 0; changed = true; }
        applied.clear();
        return changed;
    }
};
struct Stone {
    std::vector<Vec3> positions, normals;
    std::vector<schema::Vec4> tangents;
    std::vector<Vec2> uv;
    std::vector<std::uint32_t> indices;
};
[[nodiscard]] Stone bank_stone(std::string_view kind, unsigned variant, unsigned level);

}  // namespace jage::water::detail
