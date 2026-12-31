#pragma once
#include "../../src/project_view.hpp"

namespace jage::vegetation::scene_detail {

struct MeadowOptions {
    std::string_view occlusion_view;
    std::uint32_t chunks = 1;              // per axis, 128 quads each
    std::uint32_t chunk_side = 128;        // metres
    double origin_x = 0, origin_z = 0;     // the grid's corner in the world; look_over and ground_height count from it
    std::uint32_t classes = 2, plants_per_class = 6;
    bool surface_tint = true;              // the classes' tint mode
    bool bend = false;                     // the tint graph shows how far a gust front lays each plant down in place of the tint
    bool through = false;                  // the tint graph adds light that grows with the third power of the mesh's vertex colour, r
    bool lit = false;                      // the tint graph on the Lit target (else Unlit, whose colour is the tint)
    bool cards = false;                    // the classes draw alpha-clipped cards from a texture array with alpha to coverage
    bool pulse = false;                    // the cards' cut-out follows the time
    bool preserve_coverage = true;         // the cards' layers keep their alpha-tested coverage down the mips
    bool still = false;                    // every cell's still bit
    std::string_view response;             // the class materials' temporal_response with a reactive_scale of 0.25, empty: none stated
    std::uint32_t layers = 0;              // the terrain's generated layers
    float reach = 60, caster_reach = 0, wind = 1, min_height = 0.4f, max_height = 0.6f, lean = 1;
    std::uint8_t density = 255;
    std::uint32_t places = 3;
    bool project_levels = false;           // the plants' meshes bound as a project's are, class 0's plants draw 2 levels, class 1's 4
    std::uint32_t cover_layers[kLayerMaskWords]{};  // every cover's layer mask, all 0: every layer
    float low_height = 0;                  // metres: the second class's plants are this low, take the wind in full and cast to 30 m, 0: as the first's
    float card_width = 0;                  // metres a metre of height: cards of 16 x 16 quads a face this wide, 0: the meadow's two triangles, half as wide as high
};
struct Meadow {
    void filter_blocks(bool enabled) { BlockControl::filter(*cells, enabled); }
    [[nodiscard]] renderer::VegetationFeedback feedback() const { return BlockControl::feedback(*cells); }
    terrain::WorldTiles tiles;
    std::unique_ptr<terrain::TerrainRenderer> terrain;
    std::unique_ptr<VegetationRenderer> cells;
    Stage stage;
    ecs::Entity door{};
    Table table;
};
void move_door(Meadow& m, bool open);
[[nodiscard]] assets::MeshBlob card_levels(std::uint32_t levels);  // of a project plant
[[nodiscard]] bool build_meadow(renderer::Renderer& r, const MeadowOptions& o, Meadow& out, std::string& error);
// The meadow's card mesh, bound by meadow_sources; a table of project cells may name it as a plant's mesh.
inline constexpr std::uint64_t kMeadowMesh = 0x56454700001ull;
// The meadow's bake sources: its tint graph (the cards' with their texture array under `o.cards`) for every class material.
[[nodiscard]] BakeSources meadow_sources(renderer::Renderer& r, const MeadowOptions& o);
// The ground's height at world (x, z) from the resident tiles; aims the camera `above` metres over (ex, ez) at the ground at (tx, tz).
[[nodiscard]] float ground_height(const Meadow& m, float x, float z);
void look_over(Meadow& m, float ex, float ez, float above, float tx, float tz);
// The meadow's cells of chunk (x, z): the first half of the chunk's columns the first cover, the rest the next.
[[nodiscard]] std::vector<std::uint32_t> meadow_cells(const MeadowOptions& o, std::uint32_t quads);

}  // namespace jage::vegetation::scene_detail
