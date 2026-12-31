#pragma once
#include "jage/water/bank.hpp"
#include "jage/water/lake.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform { class ResolvedRoot; }
namespace jage::water::detail {

struct BankBody {
    Water water;
    scene::Mat4 matrix;
    std::uint64_t id = 0;
    spline::Spline path;
    spline::SplineSweep sweep;
    std::shared_ptr<const LakeShape> outline{};
};
struct BankModel {
    std::uint64_t mesh = 0, material = 0;
    scene::Mat4 local;
};
struct Layout {
    std::string name, text;
    double metres = 0;
    BankRule rule;
    std::map<std::string,std::vector<BankModel>> models;
    BankPlan plan;
    BankEdits edits;
    std::map<BankCell,std::shared_ptr<const BankChunk>> chunks;
};
[[nodiscard]] inline const std::string* piece_model(const Layout& layout, const BankPiece& piece) {
    if (piece.band >= layout.rule.bands.size()) {
        auto it = layout.edits.find(piece.id);
        return it == layout.edits.end() || it->second.prefab.empty() ? nullptr : &it->second.prefab;
    }
    const auto& names = layout.rule.bands[piece.band].prefabs;
    const auto i = (piece.variant & 255) / 4;
    return i < names.size() ? &names[i] : nullptr;
}
struct BankContext {
    std::shared_ptr<const platform::ResolvedRoot> root, cache;
    scene::WorldTerrain terrain;
    scene::WorldGrid grid;
    bool streamed = false;
    std::string directory;
    std::map<std::uint64_t, std::shared_ptr<const Layout>> packed;
};
[[nodiscard]] bool build_bank(const BankBody& body, const BankContext& context, const Layout* old, Layout& out, std::string& error);
[[nodiscard]] bool bank_body(const scene::Document& doc, scene::LocalId id, BankBody& body);

}  // namespace jage::water::detail

JAGE_FP_STRICT_END
