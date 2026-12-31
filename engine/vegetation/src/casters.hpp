#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>
#include <vector>

#include "jage/renderer/renderer.hpp"
#include "jage/vegetation/render.hpp"
#include "jage/vegetation/stage.hpp"
#include "jage/weather/gusts.hpp"

// The plants of the sun's levels (manual 48, "Sun shadows"): both stages' casters, held at rest over frames and listed per directional view.
namespace jage::vegetation {

inline constexpr float kFootRise = 0.5f, kFootFall = 1.0f;  // veg_vertex's kVegFootRise and kVegFootFall

// A block of the ring as this frame finds it; x and z: its chunk's corner from the render origin.
struct CasterSite {
    std::uint32_t slot = 0, block = 0;
    std::int32_t chunk_x = 0, chunk_z = 0;
    std::int64_t gx = 0, gz = 0;
    float x = 0, z = 0;
    bool in_reach = false;  // a cell of it grows a caster and the eye is within the casters' reach
    bool ready = false;     // its plants are drawn: the stage grew them
};
[[nodiscard]] inline PlantFrame plant_at_error(PlantFrame p, unsigned step) noexcept {
    return scaled_switches(p, static_cast<double>(renderer::level_error(step)));
}

struct CasterFrame {
    unsigned error_step = 0;
    std::span<const PlantFrame> full_plants;
    const CullFrame* cull = nullptr;
    GridEye eye, screen;
    float base = 0;         // the ground's base height from the render origin
    float wind_x = 0, wind_z = 0, wind = 0;  // m/s, and the speed
    double seconds = 0;     // the frame's time
    double blown = 0;       // m the wind has blown by then, which the plants wave by
    weather::GustField gusts;   // the fronts in that wind, and the greatest exposure of the ground
    float open = 1;
    float shadow_lod_threshold = 0;
    float sway_texels = 1;  // of a level: how far a tip may stand from its shadow in the kept tile
    bool casting = false;   // the cells cast at all
    bool primary = false;   // the camera whose levels are kept over frames
    bool cut = false;       // it did not walk here
    std::uint64_t relief = 0;  // the state of the terrain's drawn relief (manual 42, "Relief")
    float lift = 0;            // metres it moves a foot by at most
    std::span<const CasterSite> sites;
    std::function<void(const CasterSite&, std::vector<Record>&)> grow;  // a block's casters, on any thread
};

class Casters {
public:
    void reset(renderer::Renderer& r, const Table& table, const TableBake& bake, double quantum, double spacing, float slope, std::uint32_t quads);
    [[nodiscard]] std::span<const std::uint8_t> covers() const noexcept { return cover_casts_; }  // per cover whether a plant of it casts
    [[nodiscard]] std::span<const std::uint8_t> plants() const noexcept { return plant_casts_; }
    [[nodiscard]] float reach() const noexcept { return reach_; }                                 // metres, the furthest caster reach
    void take_slot(std::uint32_t slot, std::uint32_t blocks);   // the slot holds another chunk: nothing of the one before casts
    void touch(std::uint32_t slot, std::uint32_t block);        // its cells or its ground changed
    // Grows what is in reach, and for the primary camera moves the kept levels' blocks to what casts now.
    void look(const CasterFrame& frame);
    void boxes(std::vector<renderer::local_shadows::Box>& out) const;
    [[nodiscard]] bool outside(const Record& r, float x, float z, const renderer::Frustum& camera) const {
        const auto box = plant_box(r, x, base_, z, true);
        return !camera.intersects_box(box.lo, box.hi);
    }
    [[nodiscard]] std::uint32_t blocks_in_reach() const noexcept { return static_cast<std::uint32_t>(now_.size()); }
    [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
    void level(const renderer::ShadowView& v, renderer::VegetationLevel& out) const;
    // Each view's plants by key, a caster's record carrying its fade and its rest (shadergraph_vegetation.slang, veg_place).
    void list(std::span<const renderer::ProceduralShadowView> views, std::vector<CasterList>& out, renderer::TriangleDemand* demand = nullptr) const;

private:
    // How a level holds a plant: Rests unbent, Turns bent as the wind had it when its band last drew, Sways and Always in the moving tile
    enum class Hold : std::uint8_t { Rests, Turns, Sways, Always };
    struct Form {
        float radius = 0, rise = 0, drop = 0;       // of the mesh, per metre of its height scale
        float across = 0;                           // the bounds' diagonal at the tallest plant, metres
        float sway = 0, travel = 0;                 // its tip at the held wind: its furthest way, and its way while a level turns once in eight frames
        std::array<std::uint32_t, kMaxLevels> triangles{};
        std::array<float, kMaxLevels> fraction{};   // the screen fraction from which each loaded level draws
        std::uint32_t levels = 1, loaded = 0;       // the mesh levels to draw with, those in the store
        bool always = false;                        // its shadow reads the frame
    };
    // per kind its places that cast and stand as they are, and the mesh levels the camera shows them at, hashed
    struct Kind {
        std::uint16_t kind = 0;
        std::uint32_t count = 0;
        std::uint64_t places = 0;
        std::array<std::uint64_t, kMaxLevels - 1> levels{};  // places at each coarser camera level
        [[nodiscard]] bool operator==(const Kind&) const = default;
    };
    struct Shown {
        std::vector<Kind> kinds;
        std::uint32_t count = 0, fading = 0;        // the places of `kinds`, and those that grow or shrink
    };
    // A place's height in the kept levels, in steps of the thinning's fade (0: it does not cast): before the block's last change and after it
    struct Stood {
        std::uint32_t steps = 0, level = 0;         // level: of a plant whose levels have meshes of their own, which the place draws in every shadow level
        [[nodiscard]] bool operator==(const Stood&) const = default;
    };
    struct Stand {
        Stood was, is;
        [[nodiscard]] bool steady() const noexcept { return was == is; }
        [[nodiscard]] Stood at(std::uint32_t frames) const noexcept;
    };
    struct Block {
        std::vector<Record> records;
        std::vector<std::uint16_t> kinds;           // ascending: a plant's row, its height in sixteenths of the greatest, kStill for its places on still cells
        std::vector<std::array<std::uint32_t, 2>> heights;  // beside each the least and the greatest height share of its places
        std::uint64_t content = 0;
        schema::Vec3 lo{}, hi{};                    // from the chunk's corner and the ground's base, unbent
        bool stale = true, touched = true;
        // what the kept levels hold of it: its places as `eye` found them, which the eye leaves only an eighth of its distance on
        GridEye level_eye, before_level;            // held mesh eye paired with each range eye
        GridEye eye, before, screen;                // before: the eye of the places it fades from; screen: that of the mesh levels on screen
        bool casts = false, cast = false;           // in reach from `eye`, from `before`
        std::uint32_t fades = 0;                    // frames into the fade from one to the other, 0: none
        Shown shown;
        std::uint64_t span = 0;                     // one mesh level a plant over the whole block at `screen`, hashed; 0 where they differ
        renderer::local_shadows::Box box{};
        std::uint64_t turned = 0, seen = 0;         // the step of its last turn, the last look that found it
    };
    struct Place { const Block* block = nullptr; const CasterSite* site = nullptr; };
    struct ScreenChange { std::uint16_t kind; std::uint32_t level; };
    struct Change { renderer::local_shadows::Box box; std::vector<std::uint16_t> kinds; std::vector<ScreenChange> screen; };
    static constexpr std::uint16_t kStill = 0x8000;

    [[nodiscard]] Stood stand_at(const Record& r, const GridEye& eye, const GridEye& screen, const CasterSite& s) const noexcept;
    [[nodiscard]] Stand stand_of(const Block& b, const Record& r, const CasterSite& s) const noexcept;
    [[nodiscard]] Shown show(const Block& b, const CasterSite& s) const;
    [[nodiscard]] std::uint64_t span_of(const Block& b, const CasterSite& s) const;
    [[nodiscard]] bool walked(const Block& b, const CasterSite& s) const noexcept;
    [[nodiscard]] renderer::local_shadows::Box plant_box(const Record& r, float x, float base, float z, bool sways) const noexcept;
    [[nodiscard]] renderer::local_shadows::Box block_box(const Block& b, const CasterSite& s) const noexcept;
    [[nodiscard]] std::uint16_t kind_of(const Record& r) const noexcept;
    // both by the top of the kind's sixteenth of the height
    [[nodiscard]] Hold hold(std::uint16_t kind, float texel) const noexcept;
    [[nodiscard]] std::uint32_t mesh_level(std::uint16_t kind, const renderer::ShadowView& view, unsigned step) const noexcept;
    [[nodiscard]] std::uint32_t screen_level(const Record& r, const GridEye& eye, const CasterSite& s) const noexcept;
    void finish(Block& b) const;
    [[nodiscard]] bool take_forms();                // true: a mesh's bounds changed
    void take_wind(const CasterFrame& f);
    void adopt(Block& b, const CasterSite& s, Shown now);
    void drop(Block& b);

    renderer::Renderer* rnd_ = nullptr;
    const Table* table_ = nullptr;
    const TableBake* bake_ = nullptr;
    double quantum_ = 0, spacing_ = 0;
    float slope_ = 0, reach_ = 0;
    std::uint32_t quads_ = 0;
    std::uint64_t serial_ = 0;
    std::vector<std::uint8_t> cover_casts_, plant_casts_;
    std::vector<std::uint32_t> least_;              // per plant, least_height
    std::vector<Form> forms_;
    std::array<std::vector<Block>, kSlots> blocks_{};
    std::vector<Change> changed_, gone_;
    std::vector<Place> now_, kept_;                 // in global order: within the eye's reach, and what the kept levels hold
    std::vector<CasterSite> sites_;
    CullFrame frame_;
    unsigned error_step_ = 0;
    std::vector<PlantFrame> full_plants_;
    GridEye screen_;
    GridEye eye_, last_;                            // this look's, the primary camera's last
    float base_ = 0, lift_ = 0, shadow_lod_threshold_ = 0, sway_texels_ = 1;
    std::uint64_t relief_ = 0;
    std::uint64_t looks_ = 0, steps_ = 0, count_ = 0, tables_ = 0;  // steps_: the primary camera's looks
    bool primary_ = false, looked_ = false;
    float wind_ = 0, lull_ = 0;                     // the wind the plants are held for, the strongest since it fell below
    weather::GustField gusts_;                      // the fronts of this look
    float open_ = 1;
    std::vector<float> ways_;                       // per plant row the way of its tallest one's tip since the primary camera's last look, metres
    float blown_[2]{};                              // the wind of that look, no more than bends a plant,
    double cycles_ = 0, seconds_ = 0;               // and the wave's phase and clock
    std::uint32_t quiet_ = 0, settles_ = 0;         // settles_: the frames in which the levels still draw what a wind before bent
};

}  // namespace jage::vegetation
