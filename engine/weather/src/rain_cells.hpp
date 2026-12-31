#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "jage/renderer/math.hpp"
#include "jage/weather/rain.hpp"

namespace jage::renderer { struct RenderSettings; }

// What of the rain a camera sees (manual 38, "The rain's drops"): cells of lattices that fall and drift with the drops in them.
namespace jage::weather {

struct RainTravel {
    double metres[2] = {0, 0}, at = -1;
    std::uint64_t world = 0;
    void advance(std::uint64_t id, const renderer::RenderSettings& settings, double seconds, const double (&speed)[2]);
};

// Drops of a kind: their sizes, the side of their lattice's cells and how far off one still shows.
struct DropKind { float side, from_mm, to_mm, reach; };
inline constexpr std::array<DropKind, 7> kDropKinds{{{0.9f, 1.0f, 1.3f, 2.2f}, {1.2f, 1.3f, 1.6f, 3.2f}, {1.8f, 1.6f, 2.0f, 4.6f}, {2.6f, 2.0f, 2.5f, 6.6f},
                                                     {3.6f, 2.5f, 3.0f, 9.0f}, {4.6f, 3.0f, 3.7f, 12.0f}, {5.4f, 3.7f, 5.0f, 14.0f}}};
// Behind them sheets of streaks, each octave twice as far and twice as large: their cells' side and where one begins to show.
inline constexpr std::uint32_t kSheetOctaves = 4;
inline constexpr std::uint32_t kSheetWhole = 2;       // the nearest octaves, which keep every sheet at any density: before a near tree no others stand
inline constexpr float kSheetSide = 7, kSheetFrom = 8, kSheetFirst = 0.8f, kSheetLast = 2.4f;  // from kSheetFirst to kSheetLast times its distance
inline constexpr float kSheetReach = kSheetFrom * static_cast<float>(1u << (kSheetOctaves - 1)) * kSheetLast;
inline constexpr double kSheetFall = 6.5;             // m/s, of the drops that carry most of the light
inline constexpr std::uint32_t kDropBlock = 32;       // the drops an instance draws
inline constexpr std::uint32_t kRainCells = 512;      // instances a draw takes its cells for

struct RainCell { float corner[3]; std::uint32_t key; };  // relative to the render origin; the key: 20 bits of its own, 3 the kind, 9 the block
static_assert(sizeof(RainCell) == 16);

struct RainView {
    renderer::Frustum frustum{};                      // of positions relative to the render origin
    double eye[3] = {0, 0, 0}, origin[3] = {0, 0, 0};  // the camera and the render origin in the world (Renderer::world_origin_double)
    double seconds = 0, carried[2] = {0, 0};          // the clock and the wind's way so far
    std::uint32_t seed = 0;
    float rain = 0;                                   // the most round the camera, 0 to 1
    float density = 1;                                // the quality's share of the drops and of the sheets behind the nearest
    double top = 0;                                   // no rain above it
    const CloudSky* sky = nullptr;                     // the rain at a sheet
};
struct RainSeen {
    std::vector<RainCell> drops, sheets;
    std::uint32_t count = 0;                          // the drops themselves
};
void see_rain(const RainView& view, RainSeen& out);

}  // namespace jage::weather
