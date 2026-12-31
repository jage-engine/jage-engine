#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/water.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::water {

enum class Bend { Any, Inner, Outer };
struct BankBand {
    float from = 0, to = 1, fade = 0.3f, spacing = 1, density = 1;
    float small = 1, large = 1, sink = 0, low = 0, high = 90;
    std::uint32_t seed = 0;
    std::string plant;
    Bend bend = Bend::Any;
    std::string layer;
    std::vector<std::string> prefabs;
};
struct BankRule {
    std::vector<BankBand> bands;
    std::uint64_t hash = 0;
};
[[nodiscard]] bool bank_name(std::string_view name);
[[nodiscard]] std::string bank_preset(std::string_view name);
[[nodiscard]] bool read_bank(std::string_view text, BankRule& out, std::string& error);

struct BankPiece {
    std::uint64_t id = 0;
    Vec3 position{};
    schema::Quat rotation{};
    float scale = 1;
    std::uint32_t band = 0, variant = 0;
};
struct BankEdit {
    BankPiece piece;
    bool removed = false;
    std::string prefab{};
};
using BankEdits = std::map<std::uint64_t, BankEdit>;
[[nodiscard]] bool read_bank_edits(std::string_view text, BankEdits& out, std::string& error);
[[nodiscard]] std::string write_bank_edits(const BankEdits& edits);
struct BankEdge {
    Vec3 a{}, b{};
    float outside = 1;
    Bend bend = Bend::Any;
};
struct BankCell {
    std::int32_t x = 0, z = 0;
    auto operator<=>(const BankCell&) const = default;
};
struct BankTile {
    std::uint64_t source = 0, seed = 0;
    double x = 0, z = 0, size = 0;
    std::vector<BankEdge> edges;
    std::vector<BankPiece> kept;
};
using BankPlan = std::map<BankCell, BankTile>;
struct BankMark {
    std::uint32_t x = 0, z = 0, band = 0;
    std::uint8_t density = 0, growth = 0;
    std::uint16_t reserved = 0;
};
struct BankChunk {
    std::uint64_t source = 0;
    std::vector<BankPiece> pieces;
    std::vector<BankMark> marks;
};
struct BankGround {
    float height = 0;
    Vec3 normal{0, 1, 0};
};
using BankSample = std::function<bool(double, double, BankGround&)>;

[[nodiscard]] std::vector<BankEdge> bank_edges(const scene::Mat4& world, Vec3 lake, const spline::SweepMesh* river);
[[nodiscard]] BankPlan plan_bank(const BankRule& rule, std::uint64_t body, std::uint32_t seed, std::span<const BankEdge> edges,
                                 const BankEdits& edits, const scene::WorldGrid* grid = nullptr);
[[nodiscard]] BankChunk lay_bank(const BankRule& rule, const BankTile& tile, const BankEdits& edits, const BankSample& ground = {}, std::uint32_t quads = 0);
[[nodiscard]] std::vector<std::uint8_t> bank_bytes(const BankChunk& chunk);
[[nodiscard]] bool read_bank_chunk(std::span<const std::uint8_t> bytes, const BankRule& rule, BankChunk& chunk);

}  // namespace jage::water

JAGE_FP_STRICT_END
