# 48 - Vegetation: cells per terrain quad, the cover table and its limits, client package section 7, the chunks around the camera

## Game guide - Place vegetation on terrain

Vegetation cells tell JAGE what should grow on a patch of ground. Inspect a small area first when a field is bare or plants look too short.

### Check the cover table

For a streamed world called `valley`, check which cover types the terrain uses.

```sh
jage vegetation info . valley --json
jage vegetation validate . valley --json
```

1. Check the cover table for the plant type you expect.
2. Choose a terrain chunk that contains the patch.
3. Read a small rectangle of cells. This example reads four cells in each direction from the corner of chunk `0,0`.

```sh
jage vegetation get . valley --chunk 0,0 --rect 0,0,4,4 --json
```

### Give a plant its own levels

Keep the same root, units and upright direction on every mesh. Make the far mesh cover more ground if it represents a group. Use the same plant material class, vertex layout and texture layers throughout.

1. Put meshes named `Tuft_LOD0`, `Tuft_LOD1` and `Tuft_LOD2` in one model under `assets/`. The first shows individual blades, the last can be a pair of crossed cards.
2. Open the world and clear the selection. In **Vegetation Table**, choose one of the meshes for the plant and use the button for the set. The Inspector shows triangles per level from the import report, then the counts the scene view draws.
3. Set **From** in metres for each level after the first. Leave it at zero to switch when a triangle of the previous mesh covers about four pixels. With zero a low plant of the row switches nearer to you than a tall one, at its own size on screen. A distance in metres holds for every height.
4. Set **Share** to the number of places one plant represents. Use `1` for every place and `8` for one of eight. Each place has a fixed rank, so turning the camera keeps the same clumps.

For example, give plant 0 in the world `valley` two switches. Use the model path relative to `assets/`. Give the set name without its suffix when a file contains several plants.

```sh
jage edit vegetation.levels --project . world=valley plant=0 model=field.glb name=Tuft 'from=[8,20]' 'share=[1,8]'
jage edit vegetation.levels --project . world=valley plant=0
```

These triangle counts are starting points for making meshes. Check the silhouette while walking backwards through each switch.

| Plant | Near | Middle | Far | Places per far mesh |
| --- | ---: | ---: | ---: | ---: |
| Grass | 76 | 44 | 8 | 8 |
| Fern | 120 | 48 | 8 | 1 |
| Shrub | 480 | 120 | 16 | 1 |
| Tree | 6000 | 1500 | 160 | 1 |

A table has 128 keys. Each plant uses one key per level, including the first. For example, 31 plants with three levels each use 93 keys. To use the levels derived from a single mesh again, clear the list of own levels.

### Choose how a plant changes its level

Painted plants need no setting. Each one changes at its own distance: it shrinks to nothing and grows back as the next mesh, so no two meshes of it are ever mixed.

A tree or shrub placed as a prefab changes with its `LodGroup`. Turn on `cross_fade` and `animate_cross_fade` there. The change then takes half a second, also the one to the far picture of an `Impostor`, and a camera that rests always sees one whole plant. With `cross_fade` alone the plant stays a mix of two levels for as long as the camera stands between them.

### Interpret the cell values

| Field | What it means |
|---|---|
| Type | Zero means bare ground. One selects the first cover row |
| Density | The share of available places that contain a plant |
| Growth | How tall the plant appears. Zero hides it |
| Bits | The lowest bit keeps a plant still in the wind |

Density and growth each run from 0 to 255. Check both before increasing the number of plants in the cover table.

### Cells

Plants grow on the terrain in cells of one square of its grid. Each cell holds four values.

| Value | Meaning |
|---|---|
| Type | Which plant; 0 means none |
| Density | How many of the places hold a plant |
| Growth | How tall it is |
| Still | It does not move in the wind |

Trees that a player can run into are placed objects and not cells. Paint them with the object brush of the editor (chapter 14, "Paint Objects").

### Shadows on plants

The nearest sun shadow uses the same mesh as the plant you see. The outer rings
draw a simpler shape where the difference fits inside one pixel of the shadow
map. Set `Quality.ShadowLodThreshold` to `0.5f` in C# for half that difference,
or to zero to keep the plant's own detail in every ring at a higher cost.

### Grass beside water

For a bank rule make a cover with a single named plant. The ready rules look for **Grass**. Other names work when the rule's `plant` matches. A mixed cover does not count. The bank takes only empty cells. Chapter 37, "Dress both banks", shows the steps.

### Plants on a slope

Plants grow straight up on every slope, with their feet on the ground. A plant whose `lean` is 1 tips down the slope instead. When you write a cover table by hand, give every plant its `lean`: 0 stands upright, and a plant without the value counts as one of an older table and leans.

### Grass in a gust

In a gusty wind the plants lie down where a gust runs over the meadow and stand up again behind it (chapter 38, "Let gusts run over a meadow"). Grass that lies shows its bright side, and that is what makes a gust visible from afar.

A new game brings a material for this, `assets/materials/grass.material.json`. Name it as the material of a class in the cover table and give the plants of that class a picture of their leaves for `_Leaves`. Then set two values.

- **Gust Sheen** (`_GustSheen`) is the color that lying grass gains. A pale yellow or silver green looks natural. Black switches it off.
- **Smoothness** is the shine of grass that stands. Lying grass shines more by itself, most of all against the sun.

In a shader graph of your own the same comes from the output **Bend** of the node **Vegetation Instance**: 0 for a plant that stands, 1 for one that lies flat.

### C#

Change the plants while the game runs, for example where a player has mown the grass. `Vegetation.GetCells` reads a rectangle of cells and `Vegetation.SetCells` writes it. The part of the world must be loaded. `Vegetation.Stats` shows how many plants the last frame drew. Call `Vegetation.GetLevels(0)` for the triangles, switch distance, share and drawn places of each level of plant 0.

### Triangle budget

Plants share the frame's triangle budget with meshes and impostors (chapter 15).
Give a plant simpler mesh levels to let the view save triangles. It keeps the same
places and changes which mesh it draws there. A plant with one level keeps that level.

Without a budget each plant picks its mesh by its own size on screen, as a placed
mesh does. `Quality.MeshLodThreshold` in C# makes all of them simpler or finer. Set
it to `2` to let every level begin at half its distance.

### GPU stage

High and Medium can skip groups of plants behind solid ground or an opaque wall.
The camera uses the same `culling.occlusion` setting as other meshes. Low and Deck leave
it off. Plants hidden from the camera can still shade a path. Check `Vegetation.Stats`
for the number of blocks tested and how many blocks and plants were left out.

On most devices the graphics card places the plants, so large meadows cost the processor almost nothing. Older phones do this work on the processor and show fewer plants. You do not have to change anything for them.

### Plants in a second camera

A camera that draws into a texture grows its own plants on the loaded terrain around it.
For example, a minimap can show a meadow several chunks away while the player walks
through a wood. Keep the terrain and cells for both places loaded. If both cameras see
the same patch, mowing it changes both pictures.

## Engine reference

`engine/vegetation` (`jage::vegetation`, header `jage/vegetation/vegetation.hpp`) is the vegetation core of a streamed world with terrain (chapters 41 and 42): four bytes per terrain quad say which cover grows there, how dense and how tall, and the GPU grows them into plants. The library is in the server profile and in every client profile, because the client bake of the streaming checks the cells; it links the scene, the schema and the assets (deflate) and nothing that draws. Scatter rules, the paint tool, erosion and imports write cells through the commands below; the core reads no rule.

## Cells

A cell is the terrain quad of its index (the large-world game: 1 m, 512 x 512 a chunk), so cells need the world's terrain block; a cut quad grows nothing.

| Byte | Field | Meaning |
|---|---|---|
| 0 | type | the cover's row, 0 none; type `t` reads cover row `t - 1` |
| 1 | density | share `d / 255` of the cover's places that hold a plant |
| 2 | growth | `g / 255`, a factor on the plant's drawn height; 0 draws nothing; the graph reads it raw |
| 3 | bits | bit 0 still (no wind); bits 1 to 7 are zero and a set one is refused by name |

`Cell` and `cell_word` / `cell_of` give the word (byte 0 the low byte). A cell holds no collider, stable id or transform: trees and placed objects stay placements.

### Trees from a survey

`vegetation::plant_survey_trees` reads each chunk's `survey.trees` from a landscape import (chapter 42). Choose the cover and confidence threshold in `SurveyPlantOptions`. The output uses the same `vegetation.cells` as painted trees.

### The file

`chunks/<key>/vegetation.cells` beside `terrain.paint` (`kCellsFile`, `scene::kVegetationCellsFile`): magic `JAGEVEGC`, u32 version 1, u32 quads per axis, u32 zero (20 bytes), then the raw deflate (RFC 1951, `assets::zlib_deflate` without its zlib frame, fixed Huffman, so equal cells give equal bytes) of `quads * quads` u32 at `z * quads + x`.

- `cells_bytes`, `check_cells`; `check_cells_head` and `inflate_cells` are its two halves, `deflate_cells` and `check_cell_words` the stream's.
- At most 512 quads per axis (`kMaxQuads`): a place's position in its chunk is 16 bits at 1/128 quad.
- Every refusal names what it refuses: the magic, the version, a quad count other than the tile's (`48 quads per axis, the tile has 64`), a stream that does not inflate to `quads^2 * 4` bytes, a type past the table's covers and a set bit past bit 0 with the cell's index, x and z (`cell 247 (x 7, z 5) sets bit 6 of its bits byte; only bit 0 (still) is defined`).
- At the large-world game's scale: 1 MiB inflated a chunk; the ERGC maps of the same grid deflate to 33 MB for the world with two colour bytes more a texel, so the cells stay below that.

## The cover table

`scene.json` of the world names its table, a path below the world's folder; a world without the block pays nothing:

```json
"vegetation": {"table": "vegetation/island.vegtable.json"}
```

`scene::Document::vegetation_table()` holds it; a malformed block is one Issue and the world loads without cells. The table is the schema struct `VegetationTable` (its fields are the inspector's, `docs/api/components.md`): the wind's `wavelength` and `gust_share`, and three lists.

- **Classes** (`VegetationClass`): a graph material of the vegetation domain, up to 4 texture-array properties of the graph (`arrays`, an empty name ends the list), the side of their layers (`array_texels`, a power of two from 16 to 4096), the tint mode (`Surface` or `LayerMean`) and the contact shadow flag (`Auto`, `On`, `Off`).
- **Plants** (`VegetationPlant`): the class row, a mesh and up to three more meshes or its first 1 to 4 derived levels (a key is one mesh level of a plant), the least and greatest height at growth 255, the mesh's own height, the sink, the range (`full`, `reach`, `fade`, `far_share`: every place kept to `full` metres, drawn to `reach`, shrinking over the last `fade` metres, `far_share` kept at the reach), the wind, the `sway_period` in seconds (0: from the drawn height, "In the gust fronts"), the caster reach, the variation of the graph's `Value`, the `lean` ("Lean and foot"), one texture per class array and the 8 graph values.
- **Covers** (`VegetationCover`): places a cell (1 to 16), up to 7 plants with their shares, summing to 1 at most (a share of 0 ends the list), and the world layers the cover grows on (`layers`, eight words: layer i at bit i % 32 of word i / 32; all 0 grows on every layer, as a table written before the field does). See "Covers and layers".

`compile_table` checks every limit and refuses by name; `load_world_table` reads the world's table and compiles it with the grid's cell as a chunk's side.

| Limit | Value | Why |
|---|---|---|
| covers | 255 | a cell's type byte |
| plants | 1023 | the record's 10-bit plant row |
| keys (plant mesh levels) | 128 | the count dispatch's key table; a key field is u16, so 256 is two keys a counting thread without a format change |
| layers a class array | 256 | the least `maxImageArrayLayers` and `GL_MAX_ARRAY_TEXTURE_LAYERS` a device gives (chapter 8) |
| places a cell | 16 | the constant bound of every place loop |
| plants a cover | 7 | a cover row of 64 bytes: 32 for places and plants, 32 for the layer mask |
| reach | 15/16 of a chunk's side | the eye's 1/32768 of a chunk's side over the 3 x 3 ring: a squared distance below 2^31 (480 m at the large-world game's 512 m) |

The compiled table (`Table`) holds the covers with cumulative u16 shares (`round(65535 * running sum)`), each plant's first key, its layer in each class array (the distinct textures of the class's plants in row order) and `max_places`, the greatest place count of a cover with a plant. One vertex layout a class is checked by the render twin, which knows the meshes.

### Plant levels

A row's `mesh` is level zero. A row without levels of its own draws the first `levels` levels derived from that mesh (chapter 10, `derive_mesh`): of a turf or a tuft of blades the first keeps every blade with fewer triangles each, the later ones hold the covered area with fewer blades. Its optional `own_levels` holds up to three `VegetationPlantLevel` entries in order. For example, after the row's first mesh:

```json
"own_levels": [
  {"mesh": "0000000000000023", "from": 8, "share": 1},
  {"mesh": "0000000000000024", "from": 20, "share": 8}
]
```

- The list ends with its last entry. The Inspector sees the three slots, with empty slots at the end. The writer drops empty slots and omits the field when all are empty, preserving the old canonical JSON and its digest. Only then does `levels` select steps of the one mesh's chain.
- Each entry supplies a mesh. Material, class, scale, height, colour, wind phase and textures belong to the plant. A level with its own material or class field is refused. The class checks the layout of every key. `Table::key_meshes[first_key + l]` holds the mesh id and its step, zero for an authored mesh. A key with a partial mesh maps its authored level to the resident slot at bake time and again as the mesh gains levels. For example, with levels 2 and 3 present, level 2 uses slot 0. A missing mesh of an authored level uses the nearest coarser bound mesh, then the nearest finer one, in both the camera and sun keys. At least one mesh must be bound. The height and rank choice still picks the original key. Collection restores the mesh on that key when it arrives and refreshes the draw plan even on the same buffer page. The plant keeps its meshes, including levels from the same model. Only its own level counts, handles, slots and pages affect that plan. The cumulative `plan_builds` counter stays still when another mesh loads. Prepared chains match the model hash and primitive name together.
- Positive `from` values rise and stay below `reach`. Zero uses the previous mesh's triangle count T and the greatest plant height H. The switch is where half the square of the projected height equals 4T pixels, at a distance of `1080 * H / (2 * tan(fov / 2) * sqrt(8 * T))` in a camera of 1080 lines at one pixel of `lod.mesh_threshold`; a place takes it at its own height ("A plant's own height"). A screen choice of the greatest height outside neighbouring fixed distances splits the available interval with the other automatic levels and holds in metres for every height. The reach lever scales the distances too.
- `share` is one of N, a whole number from 1 to 256 that can only stay the same or rise. A place switches at its own distance inside the band ending at `from`. The width is the least of the row's positive fade, a quarter of the distance and the room since the last band. The squared switch distance is the squared start plus the squared span times the size byte divided by 256, rounded down after multiplication. This spreads even a band of fewer than 256 squared grid units. The place shrinks to zero over a sixth of the band on the way in and grows from zero on the way out if it stays. There is only one record. At the switch the lowest `round(256 / N)` ranks survive. Their rank relative to this count is tested against the ordinary keep byte. A switch leaves the 64 keep bytes untouched.
- Each frame row has 31 words. Words 3 to 5 are the squared ends, 24 to 26 the squared starts, 27 holds the three greatest ranks in its low bytes and bit 24 marks authored levels. Words 28 to 30 belong to the next section. `scaled_switches` scales both ends by the inverse squared error. `kept_level` returns the chosen level or `kNoLevel` for a place that ends. The camera, gust pass and directional casters use the same choice. Kept shadows include the level in the block's content and pass through zero when the level changes.

### A plant's own height

A row's places differ in height: the hashed size between its least and greatest height, times the cell's growth. A wood stores its trees in one row of 36 m and a growth of 64 for a tree of 9 m. What depends on the size on screen therefore follows the place:

- `height_share(least, record)` gives the drawn height over the row's greatest in 1/65536, from the record's growth and size byte and the row's `least_height`: `(least * (255 - size) + 65536 * size) * growth / 65025`, rounded down. Growth 255 with one height gives 65536, and every number below is then the row's own.
- A switch by the size on screen stands in the frame for the greatest height. A place compares its squared distance with that square times the square of its share, in 32-bit integers on both stages. A tree of half the height switches at half the distance.
- The switch of the greatest height can lie past the reach while a low plant meets it inside. `level_d2`, `band_d2` and the pixel reach therefore hold a square over a power of two up to 2^15 (`PlantFrame::shift`). A switch further out than that never comes.
- A switch in metres (`from` over zero, or an automatic one that split the interval between two of them) holds for every height. An automatic switch behind one in metres comes no nearer than it, so a low plant can pass from the first mesh to the third.
- Word 28 of a frame row holds `least_height` in its low 17 bits and in bits 17 to 19 which switches go by height, word 29 four bits of shift for each switch and then for the pixel reach, word 30 the squared pixel reach ("Plants in reflection probes").
- `level_switches` takes the view's lines and the threshold from `mesh_lod_scale` as placed meshes do (chapter 15, "When a level switches"): at 2160 lines a level lasts twice as far as at 1080, at a threshold of 2 half as far.

### Lean and foot

`lean` is 0 to 1, and a new plant starts at 0.

- **0, Upright**: the plant grows against gravity on any slope and its foot stands on the ground under it: each vertex goes up or down to the slope, whole at the root and by nothing 0.5 m above it. A foot goes at most 0.5 m up, the height over which the shift fades, so nothing folds, also in a plant lower than that; it goes at most 1 m down, so no air stands under the falling side out to where the ground lies 1 m below the root: 1 m from it at 45 degrees, 1.19 m at 40. The foot of a wider trunk hangs past that, 0.5 m at the edge of one 3 m wide at 45 degrees; a `sink` of as much closes it. Where the ground lies more than 0.5 m above the root, the foot stays in it.
- **1**: every point moves sideways down the slope by its height times the sine of the slope, and the foot stays level: its falling side hangs over the ground, its rising side is in it.
- What lies on the ground, such as branches and litter, takes 0: it is low, so the foot's rule lays it along the slope within the same two limits.
- The rule moves vertices, so a card of two triangles bends over its whole height. A level made of such cards needs a row of vertices 0.5 m above its root, else it stands beside the mesh it follows: on a 40 degree slope the card of an 8 m tree, 2 m from the trunk and 1 m up, stands 0.44 m above its mesh on the rising side and 0.88 m below it on the falling one.
- A plant in a table file that does not name `lean` was written before the field and reads as 1, which keeps its look. A table file written by hand therefore names it. The command `vegetation.table` always holds the field, so a plant row given to it without one is new and starts at 0.

### Covers and layers

A cell names its cover; the terrain layer painted under it decides whether that cover grows there. A place grows when the cell's type, density and growth are not 0, the quad is not cut and the cover's mask holds the quad's layer, so painting rock into a meadow clears the grass cover on the rock without a change to the cells, and painting the meadow back brings it back. Under a paint or hole stroke (`TerrainRenderer::update_surface`) the blocks whose quads changed grow again, the rest stay ("The chunks around the camera").

- The table holds the mask over world layers, the indices the palette lists and the paint brush writes. `table_buffer` turns it into a mask over the array layers the stages read (`Ground::quad` on the CPU stage, the terrain's surface map on the GPU stage), through the material's remap (`TerrainGround::remap`): both stages test the same bit of the same word. The remap gives every world layer with a material its own array layer, so the two masks say the same; a world layer without a material draws as array layer 0 and counts as that one.
- `compile_table` refuses a mask naming layer 255, the hole mark. `cover_grows_on(table, type, layer)` answers for a world layer.
- `VegetationRenderer::suppressed()` lists, per resident chunk, cover and world layer, the cells that would grow but whose cover does not grow on the layer under them. `vegetation.info` returns them as `suppressed` (chunk, cover, layer, its name, cells), and the Terrain panel's Plants page shows them (chapter 14, "Terrain panel").
- The large-world game's table gives each cover the layers whose cover class it is in the large-world game's `cover-classes.json` (each staged layer names one class), so no cover grows on sand, roads, asphalt or salt ground and the grass covers stay off rock. The test fixture `engine/vegetation/tests/fixtures/large-island.vegtable.json` is that table: eight covers (dry grass, sparse grass, earth, gravel, rock, scrap, crystal, swamp) over the large-world game's 219 staged layers.

## Client package section 7

A chunk with `vegetation.cells` bakes a client package of version 4 (chapter 41, "Client packages"): the six sections of version 3 and section 7, a 16-byte head (`ClientVegetationHead`: quads per axis, the stream's bytes, two zero words) and the file's deflate as it is. A chunk without the file bakes version 3 byte for byte as before; its derivation key does not change, and a chunk with cells adds `vegetation 4` and the file's SHA-256 to its key (`unit_package_key`; `terrain::ValidateReport::TileFiles::cells`).

- `decode_client_package` reads both versions: version 3 with six sections, version 4 with seven. Section 7's quads must be the terrain section's samples minus one; the decode job does not inflate the deflate; `Resident::admit` inflates it whole to check it when the chunk enters the ring and keeps the stream, and a slot inflates it again when it takes the chunk.
- The bake (`bake_client_vegetation`) refuses a cells file in a world without a terrain block, one of another quad count, and every refusal of the file above but the cover type: the bake reads no table, so a type past the table's covers is refused by `admit` when the chunk enters the ring; the server package carries no cells.

## The chunks around the camera

`Resident` holds one deflate per streamed chunk. Each camera keeps a window of nine slots
for the 3 x 3 chunks around its eye. A slot holds the blocks in rows. Each block of
16 x 16 cells occupies one 1 KiB page (`paged_index`).

The frame camera uses window zero, including each redraw at a reference offset.
Texture cameras, lower screen cameras and mirrors
keep separate windows by camera entity and occurrence in the frame. A mirror can have
the same entity as the frame camera. Each window keeps its block bounds, candidates,
casters and triangle counts. Even two eyes in the same chunk can reach different blocks.
After a whole frame without a secondary view, the next camera collection releases its
window and buffers. Cube probe faces use what the last camera grew.

- `admit` (a chunk streams in: its file or section 7, checked), `evict`, `centre(cx, cz)` (a chunk that stays in the ring keeps its slot; one that leaves frees it), `slot_of`.
- `set_cells(chunk, rect, cells)` writes a rect, checked against the table's covers and the bits, and marks each page it touches; `take_dirty` hands a slot's marked pages to the upload in ascending order. A change of one cell marks one page, which is 1024 bytes to upload and one block to grow again.
- When windows overlap, a new slot copies the current cells from the other window. An edit marks the page in each window independently. The last slot to release an edited chunk deflates the cells back into the kept stream. A replacement or eviction applies to every window.
- At 512 quads per side a full window takes 9 MiB of CPU cells and, on the GPU stage, 9 MiB of device cells plus its arena and view buffers. The CPU stage keeps its candidates per window instead.

## Grow and cull

The stages turn cells into instances in integer arithmetic only, so the result is byte-equal on every backend, machine and the CPU stage for the same frame words; the level switch distances enter the frame from the view's tangent in the platform's maths library ("Drawing"), so a place exactly on a switch boundary of a plant with several levels can take the neighbouring level on another machine, while candidates, counts and positions stay equal (`jage/vegetation/stage.hpp`; `engine/shaders/library/renderer/vegetation_core.slang` mirrors every function bit for bit).

- **Hash.** `hash(x, z, place, salt)`: `mix32` (a 32-bit multiply-xorshift mix) chained over the global quad (`chunk * quads + quad`), the place and a salt (`kSaltLive`, `kSaltPose`, `kSaltSize`); pinned by fixed vectors in `vegetation.grow`.
- **Grow** (`grow_block`): one block of 256 cells into `256 * max_places` candidates at `cell * max_places + place`. A place lives when the cell's cover has it (`place < places`), the quad is not cut, density and growth are not 0 and the live hash's low 16 bits are below `density * 257 * total >> 16` (`total` the cover's last cumulative share); the high 16 bits scaled by `total` pick the plant against the cumulative shares. The pose hash gives the position in the quad (7 bits an axis), yaw and rank (8 bits each), the size hash the size. The ground height is the level-0 surface on the quad's diagonal from (0, 0) to (1, 1), the terrain's own split, from the four u16 codes in 1/256 code; the slope two clamped code differences shifted by `slope_shift(quantum, spacing)` (twice a 63 degree slope fits a signed byte).
- **Record**, 16 bytes, candidate and instance: word 0 x and z in the chunk at 1/128 quad (16 bits each); word 1 height (24 bits, 1/256 code) and yaw; word 2 plant row (10), chunk slot (4), rank (8), size (8), still (1); word 3 the cell's raw growth, slope x, slope z, the quad's terrain layer (after the material's remap). A place that holds no plant is all zero (growth 0).
- **Type table** (`table_buffer`): a head of 8 words (covers, plants, `max_places`, quads, slope shift, keys, where the rows start), cover rows of 8 words (places and count, then plant row and cumulative share per plant) and plant rows of 16 words (first key and levels, class, the layer in each class array, heights, mesh height, sink, wind, variation as f32, the 8 graph values as f16, the lean as f32, the sway period as f32).
- **Frame** (`cull_frame`, `frame_words`): the eye at 1/32768 of a chunk's side (`kEyeUnits`) in its chunk, each slot's chunk offset, per plant the squared reach and caster reach in those units, the 64-step keep table over squared distance (step `ceil(reach2 / 64)`), the squared switch distances of its levels at its greatest height; made on the CPU in strict code. The steps span the drawn reach (the plant's, cut at 15/16 of a chunk). The keep share is 1 to `full`, falls linearly to `far_share` at `reach - fade` and from there linearly to 0 at the reach, as the large-world game's GroundCover.cs keeps its blades; the vertex stage shrinks places as they leave; all times the density lever (`density_at`: 1 within 12 m, `vegetation.density` past 24 m, a smoothstep between, as manual 15's `vegetation_density_at`); a keep byte `k` keeps ranks up to `k`.
- **Height** (`rank_fade`, `veg_rank_fade`): clamp `(keep + 1 - rank) / min(25.6, 256 - rank)` to 0 through 1 so only ranks above 230 need a shorter band to stand tall at full density. Interpolate these heights between successive steps in squared distance so even rank 255 shrinks to zero before it leaves.
- **Cull** (`place_key`): a place is dropped when it does not live, when `abs(dx)` or `abs(dz)` passes `reach_q` (before any product: `reach_q` is at most 30 720, so `dx * dx + dz * dz` stays below 2^31 and never wraps a u32), when its squared distance passes its plant's reach or the pixel reach of its height and when its rank passes the keep byte of its step; the switch distances at its height pick its level, plant and level its key. `cull` writes per key a count and a prefix and the instances in the order key, block, cell, place, split over jobs per block when the pool runs and the same on one thread.
- **CPU stage** (`CpuStage`): the candidates of each slot's blocks kept, a block grown again when its page changes and every block when the slot takes another chunk, on jobs. It is the tests' oracle and the path of a device without compute buffers.

## Drawing

To compare the lists to the other draws of a frame, use the capture in chapter 26, "Find what a camera draws". The `plants` rows use the level in the plant table, even when each mesh has only level zero in the store. A far place standing for eight counts as one drawn place. The first-level comparison applies each place's switch to the unscaled table. A shadow uses the caster list of its own tile and a box that includes sway when testing the camera frustum.

The renderer twin `jage_vegetation_render` (header `jage/vegetation/render.hpp`, not in the server profile, a RELAXED target of manual 02 whose stage decisions stay in the STRICT `jage_vegetation`) draws a world's cells. It links the terrain's twin, the renderer, the streaming and the shader graphs; the renderer links nothing of it and calls the registered `renderer::VegetationSource` (`Renderer::set_vegetation_source`), as it calls a `TerrainSampleSource`.

- **Ground** (`terrain::TerrainRenderer::ground()`): the two slot arrays, the quads per chunk axis, base, quantum and quad spacing, the material's layer remap and the array layers' mean colours. The CPU stage grows a slot's blocks on its resident `RenderTile`: codes with their one-sample apron and the surface map with its one-quad apron as `vegetation::Ground`, under the same remap, so the record's layer byte is the array layer. A slot grows once its chunk's tile is in a terrain slot, and every block again when the slot takes another chunk.
- **Project sources** (`project_bake_sources`) check both the plant material and its graph against the asset path rules in chapter 10 at each load, including after a link changes. Subgraphs and Custom Function files a class's graph names lie beside the graph, as for every material (`vegetation.table` `a_class_finds_its_graphs_function_file_beside_the_graph`).
- **A class without a shader** draws nothing, and one whose graph fails in a single form (a caster, a debug view) is left out there alone. The renderer reports the compile error with the graph's file, as for a terrain graph, and the source warns once per class: "vegetation class 2 is not drawn where its graph ... did not compile" (`Renderer::left_out_graphs`). `lit.slang`, which stands for a failing graph of an ordinary mesh, reads its instances from the store, where plants have none (`vegetation.render` `a_class_whose_shader_does_not_compile_draws_nothing_and_says_so`).
- **Table bake** (`bake_table`): per class its graph material, generated in the vegetation domain (manual 21, "Vegetation domain"), and its texture arrays: each array's layers are the plants' textures in row order at the class's `array_texels`, each slice built with its texture's own `mip_preserve_coverage` and `alpha_cutoff` (manual 10) and the array made by `add_encoded_array` in the role and colour space of its textures' imports (`PlantTexture`: a normal map's import makes a linear normal array, a colour map's an sRGB one, a data map without a colour space linear; an array mixing roles or colour spaces is refused, naming both textures); the material's array property names that array. Per key the plant's mesh (the renderer's bound mesh of its id) and level. `check_class_limits` refuses by name the 257th layer of a class array, a second vertex layout in a class, and on a texture slots device a fourth array of a class; `bake_table` also refuses a fourth own 2D texture there, a texture or material that does not load and a mesh with fewer levels than its plant draws. A class's contact shadow flag `Auto` is off for a material with alpha clip and both faces (the policy of the per-kind ground cover path this chapter replaced: it casts into the prepass and receives none), on otherwise. `project_bake_sources` reads a project's materials and textures through its asset database (a material's `graph` and textures are paths below the assets folder, as every graph material of the engine names them) and binds every plant mesh from its model through `bind_plant_meshes`: a mesh a scene bound before is claimed for the caller (`own_asset(id, AssetOwner::Caller)`), so no release of the scenes' assets frees it under the plants (test `vegetation.render` `a_plant_mesh_a_scene_bound_first_is_the_plants_to_keep`), and the textures a class material reads are pinned (`pin_texture`) for the same reason; a mesh whose plants draw one level binds its first level, one whose plants ask more is derived into the engine's level chain (`derive_mesh` with `lod_levels` the most levels a plant of it asks, up to 4, in the project's derivation cache) and binds every level, so a Megascans grass, fern or debris with its levels draws them all; a chain that gives fewer levels than a plant asks is refused by name.
- **Table start** (`TableStart`): the same objects over the frames of a streamed world's start. What needs no GPU comes first, on the thread that prepares the world (`prepare_project_table`): the plants' meshes with their levels, every class's material and graph, the encoded layers of its arrays, and the graph's own 2D textures decoded (`graph_texture_references`), so no step reads a file of the project. The constructor lays the arrays out in upload buffers and records their copies on a background job (`stage_encoded_array`, `record_staged_array`, chapter 15), so the step that takes one submits a list; OpenGL ES and WebGPU make the texture in that step. Each `step` on the frame thread then makes one part: one plant mesh, one array or one class's material; `Waits` says that the job still runs. `run(slice_ns)` makes parts until the time is over; the client gives it 4 ms a frame and leaves the next part pending while the graphics device recovers from a hang. A start that waits (a scripted run) takes all of them at once. Both ways make the same table (`vegetation.table`, `a_table_made_in_parts_is_the_one_made_at_once_and_reads_no_file`).
- **Whose they are**: every vegetation renderer bakes under a key of its own (`vegetation#<n>`), so a table changed between two plays of an editor draws its own arrays, and its materials and arrays leave the stores with it. The plants' meshes stay bound under their asset ids.
- **Frame** (`VegetationSource::collect`, after the cull stage's camera lists): the ring is centred on the camera's chunk, each grown slot's changed pages grow again, `cull_frame` takes the eye, the frame's `vegetation.reach` and `vegetation.density` ("Quality keys") and per plant the switch distances where its greatest height falls below the screen fraction its next level switches in at (that fraction is of the mesh's diameter, so a plant wider than high takes its levels over nearer than where their error is a pixel, by its diameter over its height: a flat turf 5 to 7 times. At 1440 lines its second level comes at 6 to 7 m, where a blade of the full mesh is about 2 pixels wide and one of the level about 5 to 6.5), by the view's lines and `lod.mesh_threshold`; each place takes them at its own height ("A plant's own height"). The camera's blocks are those within the greatest reach whose box (the block's codes, the deepest sink with the 1 m a foot goes down, the tallest plant) meets the cull frustum (zone `vegetation.cull-camera`), in ascending global order; the CPU stage's `cull` or the GPU stage writes their list. The plants that cast are listed on the CPU under both stages ("Sun shadows" below).
- **Relief** (`TerrainRenderer::ground_relief`, chapter 42 "Relief"): where the terrain draws a relief, the vertex stage puts each plant's root on it (`veg_relief` in `shadergraph_vegetation.slang`), with the terrain's own ring heights and fade, so a plant in a rut stands in the rut. The frame's words are 28 (`kFrameHeadWords`); word 24 (`kFrameReliefWord`) says where the relief's block starts, 28 words and two for each slot's chunk, and 0 means no relief: then the stage reads that one word more and nothing else. Neither grow nor cull reads the relief, the block boxes grow by its greatest height, and the caster lists' keys carry its version.
- **Class buffer** (one a frame, the draws' `gDrawBuffer`): a head of 20 words (where the table, the frame, the slots' chunk origins, the layer means and the class rows start, the wind's wavelength and gust share, quantum, base, spacing, the slope's scale, the counts, the camera list's first word, the words, the bends' first word or 0 and the bends a list has, two words free), the type table of `table_buffer`, `frame_words`, the nine slots' chunk origins relative to the render origin, 4 words a layer mean, 4 words a class (tint mode, contact flag), then the camera list, 16 bytes an instance, and in a gusty wind its bends ("GPU stage", 4 bytes an instance). The casters have a class buffer of their own in a frame that draws any: the same head, then one list per directional view that draws. Every read in the shader is clamped to the buffer's words (`gPush.draw_stride`), so the Vulkan device without robust buffer access reads inside it (manual 08).
- **Draws**: per class and geometry page (manual 15, "Geometry pool"; a key outside the pool is a page of its own) one `VegetationDraw`: its `DrawCountRecord`s, the keys with instances first and zero records after them, and its `DrawCountRange` in one buffer. The places are fixed by the plan (the classes' pages in class and page order): a record a key, then the ranges, so both stages write the same bytes; the casters' records hold the keys with instances alone, view after view. Levels that arrive beside the frames in another page make a new plan, and every view's next frame dispatches for it, also when nothing else of the view changed. The CPU stage hands a draw that holds instances; the GPU stage hands every draw of the plan when the list has blocks, its count is the GPU's. The renderer makes one bucket of each (`Bucket::vegetation`), drawn in the forward pass with the motion target, the depth-normals prepass with the hard clip and, for the casters, the ShadowCaster stage: one `draw_indexed_indirect_count` with push word 0 at 0 (D3D12 writes each record's base into it, Metal and Vulkan carry it as first instance); without `Capabilities::draw_count` one `draw_indexed_indirect` a key from the record's second word; on a device without a base instance or indirect draws (the GL classes `gl32`, `gl31`, `gl30`) one instanced `draw_indexed` a key with its first instance in push word 0, from the CPU stage's counts. The draw after a vegetation draw sets its whole push block again (manual 15, "Draw runs"). `RenderStats::vegetation_draws`, `vegetation_shadow_draws` and `vegetation_commands` (counted when recorded) count them.
- **The vertex stage** (`shadergraph_vegetation.slang`, `veg_vertex`): the root from the record (slot origin, 1/128 quad position, height at 1/256 code minus the plant's sink), the yaw, the drawn height (the hashed size between the least and greatest height times growth) over the mesh's height as scale, scaled by the smaller of the rank fade and the growth beside its own switch (a caster carries this height rounded to steps of 1/25.6, with 26 steps giving full height, in place of its rank as steps minus one, marked by bit 31 of the third word), the foot on the ground times 1 minus the plant's `lean` (each vertex goes to the ground plane under it, whole at the root and by nothing 0.5 m above it, at most 0.5 m up and 1 m down, `kVegFootRise` and `kVegFootFall`), the lean along the ground normal times the plant's `lean` ("Lean and foot"), and the wave and gust of the large-world game's ground cover on the squared share of the mesh's height along `Renderer::scene_wind()` at `wind_phase` and, for the motion target, at `prev_wind_phase` under `prev_view_projection`: camera motion and sway, no previous list. The phase counts the metres the wind has blown (`renderer::scene_wind_way`), half a wave for every wavelength, never a speed times the seconds since the start: a wind that rises speeds the wave up and moves it nowhere else (test `a_rising_wind_an_hour_in_does_not_make_the_plants_tremble`). The wind's strength is the plant's `wind` times `1 - still`; masks, not branches, for every plant. The tint is evaluated at the root and passed flat: `surface` through the terrain sample block at a footprint of a quarter quad (the place of one plant among a cell's 16, 0.25 m at the large-world game's 1 m quads, so a layer texture's own patches reach the plants; a footprint of a whole quad read a layer array's coarse level, the layer's mean, and gave `surface` the colour of `layer_mean` everywhere but where layers blend) (manual 42, "Sampling the surface from a mesh graph": the blended surface on near tiles where `terrain.sample` is `full`, the colour map where it is `colour` or the tile is far), the layer's mean colour where no terrain answers, `layer_mean` always the mean.
- **Temporal method** (manual 15, "Temporal anti-aliasing"): the domain's forward fragments are the shader graph's Lit and Unlit passes, so a class follows its material's response like a mesh graph: an opaque or cut-out one that states nothing is `Surface`, its motion (camera and sway, without the jitter), a reactive value of 0 and its linear depth; `temporal_response` and `reactive_scale` in the class's material file state another.
- **Sun shadows** (manual 15, "Sun shadow cache"): a plant that casts (its `caster_reach` is above 0) stands in the static tiles of the sun's levels as a caster at rest does, and a frame that changes nothing draws none (`src/casters.hpp`, `Casters`; the same on both stages, the GPU stage keeps the camera's list alone).
  - **Who casts**: the places of the blocks within the greatest caster reach whose cells hold a caster plant and grow, tested one by one against their plant's caster reach and keep byte in `place_key`'s integers. The CPU stage has them grown; under the GPU stage `grow_casters` grows the casting places of such a block again on the CPU, once until its cells or its ground change.
  - **How a level holds a plant**, from the furthest way its tip sways at the wind the plants are held for and from the level's texel: up to one texel (`vegetation.shadow_sway`, "Quality keys") it rests, drawn unbent; further, but no more than that in the eighth of a second a turn takes at 60 frames, it turns: it stands in the static tile bent as the wind had it, and the level draws its eight bands anew one after another, once round before the fastest tip has gone a texel ("The pace of the bands"), so where the newest band meets the oldest a tip stands no more than a texel apart, inside the narrowest filter; faster than that it sways in the level's moving tile, drawn in every frame. Under gust fronts the furthest way is that of the strongest front the field can show at the held wind, its gustiness and the ground's greatest exposure taken up to the next eighth, and its fastest change sets how far a tip goes in a turn. A plant on a still cell rests everywhere. A plant whose cut-out reads the frame (the time, the view, a texture the renderer writes: `Renderer::caster_reads_frame`; for a Custom Function manual 21, "Shadows that rest") is in the moving tiles of every level.
  - **The wind they are held for** is a step of a ladder (0, 0.5, 0.75, 1, 1.5, 2, 3, 4, 6, 8, 12, 16 and 20 m/s) at or above the scene wind. It rises at once and falls after 600 frames that stayed below it, so gusts move no plant between the tiles; a level whose plants change between resting and turning takes the change band by band, one whose plants enter or leave its moving tile draws whole.
  - **The pace of the bands** (`VegetationLevel::turn`, bands a frame) follows the way of the tips, not the frames: per frame the wave's own way by the metres the wind has blown since the last frame, and beside it the way of the change of wind, whatever made it (a gust, a storm that rises, a game that sets the wind). A plant's way follows its own swing: a low plant answers a gust sooner than a tree and hurries none, whether it stands beside the tree or only in the table. Eight bands are due for a texel of the way of the turning plant whose tip goes furthest, so a light wind draws a band every so many frames, a paused game none, a frame that took long more than one, and a wind that leaps by more than a texel draws the level whole in that frame. A step of the ladder that turns rest into turning, or back, has the bands go round at a band a frame.
  - **What draws a level anew**: the kept levels hold per block the places that cast, as they were for the eye that last changed them. A block whose cells or ground changed takes its new places in the frame the camera shows them, one that leaves the ring loses them in that frame, and each redraws the block's rect in the levels it reaches. What a walking eye changes, at the rim of the casters' reach and where the places thin out, a block takes in one step and seldom: only when the eye has walked an eighth of the distance it had to the block at the last step, or the block has left the reach. So a plant 260 m away with a caster reach of 260 m gets its shadow by about 230 m and keeps it to 260 m. The places that step changes grow from nothing or shrink to it over 50 frames, in the thinning's own steps of height; while they do they stand in the moving tiles, the rest of the block in the static ones, so a change costs one rect where a plant leaves the static tile and one where it enters. The blocks take their turn by the eighth of the circle around the eye they lie in, one eighth a frame, so a frame's rects stand close together. A camera cut (`Renderer::cut_camera`), an eye that moves more than 4 m in a frame, `vegetation.reach`, `vegetation.density` and `vegetation.shadows` change every block at once, in that frame and without a fade. A camera that turns changes nothing: the levels hold the plants on all sides of the eye.
  - **On a relief** (chapter 42, "Relief"): the plants of the kept tiles stand on the drawn ground too. A level's record holds the relief's state, so a change of the relief draws the level's plants anew, and every plant's box is as much higher and lower as the relief moves the ground at most.
  - **The mask**: a cut-out plant reads its alpha mask once at the texel's centre, also under a sun with a soft penumbra, where other cut-out graphs read theirs four times (chapter 15, "Cutouts in a soft sun shadow").
  - **Mesh level**. A plant with its own levels casts with the same mesh and rank choice in all rings. Its box covers the bounds of all its meshes. For derived levels, ring zero uses the camera's mesh for each place. The outer rings use the same `shadow_mesh_level` and `shadow_lod_span2` as mesh casters (chapter 15, "The level a shadow view draws"). Zero in `shadows.lod_threshold` (`RenderSettings::shadow_lod_threshold`, C# `Quality.ShadowLodThreshold`) follows the camera in every ring. A positive value allows the ring to use a coarser level. Its error, the bounds diagonal at the plant's height divided by 1080 and the level's screen fraction, must be strictly below that many texels. The height is the place's own, raised to the next sixteenth of its row's greatest: a block keeps its places apart by row, sixteenth and still bit (`Casters::kind_of`), so a ring decides once for each of them. The way of the tips that lets a plant rest in a kept level follows the same sixteenth. A camera switch changes a kept tile only if the resulting mesh changes. A mesh level that arrives or a changed material draws the levels whole.
  - **Lists**. Each directional view that draws gets a list, including strips, rects, bands, moving tiles and other cameras. Extend the snapped square towards the sun by the larger of its diameter and the shadow distance. Test whole blocks, then each plant's box including wind and terrain displacement, against this volume and the filter-padded receiver hull. A kept tile covers every direction the eye can turn. An uncached view needs only the camera's receivers. Both stages use the same ordered records by key, block, cell and place, with one bucket per class and geometry page. A kept view submits no records. With no source the renderer allocates no plant lists or view index.
  - **List size**. For N records and K keys a view holds 16N bytes of places and 8K bytes of counts and offsets. The upload shares one header across views and adds 16N bytes per view plus the indirect records and ranges. Four lists each containing all 10,000 plants would hold 640,000 bytes of places, or 12,800,000 at 200,000 plants. These figures exclude temporary sorting storage, allocator capacity and additional views. `Renderer::plant_shadow_counts()` counts the submitted payload after rejected buckets (chapter 26, "Bench record").
  - Local lights draw no cells, and no cell gives a light a moving layer (contact shadows shade cover under local lights). `set_casters` switches the casters and `set_drawn` the draws, each over its quality key.
- **Alpha to coverage**: a class with `_AlphaToMask` and alpha clip draws forward with alpha to coverage above one sample (manual 15, "Alpha to coverage"); its array's coverage-preserving mips keep a far stem's coverage.
- **Prepass**: `Renderer::prepass_follows_time` asks the source whether a drawn class sways (a plant with wind under a scene wind above 0).
- **Streaming**: the player's client streaming admits a chunk's section 7 into the ring's store when its package is read (`ChunkAssets::vegetation`) and evicts it at the chunk's release; a world whose `scene.json` names a table makes the renderer at the start (`load_world_table` through `open_world`), a world without pays nothing.

### In the gust fronts

Under a gusty wind (chapter 38, "Gust fronts") each plant reads the front at its own root, not the frame's one wind. It answers as an oscillator of a period and a damping of 0.15: the period is the plant's `sway_period`, or 0.9 s times the square root of its drawn height in metres, 15 percent of it to either side by the plant's hash. So blades beside each other never swing in step, a front lays the grass down, and behind it the grass comes up past its rest and back. The wind's pull is the cube of the gust's speed over the mean, so grass that only stirs between the fronts lies down in one, and it bends the plant into an arc of its own length: the top goes over and down, never longer and never past 85 degrees, the root stays, and normals and tangents turn with it. `VegetationInstance` hands the surface graph how far the plant lies (`Bend`, 0 to 1), for the paler underside and the sheen that let a front be seen from afar. A small wave of the plant's own runs on top, `1 - gust_share` strong. The regular wave above holds in a wind without gustiness and gives way over the first 0.05 of it, so an even wind keeps every bit. The last frame's arc comes from the same function with the front one frame's way back: the motion target needs no stored state. Test `vegetation.render` `a_gust_front_bends_the_plants_and_their_motion_says_so` follows the motion of every pixel that moves a pixel or more over 24 frames of a gusty wind of 12 m/s: the last frame's picture taken from where the motion points matches this one, and the same moment drawn again moves nothing. The angle a plant's top is bent by, now and in the last frame, is one sum a plant (`veg_angles` in `vegetation_gusts.slang`): the GPU stage makes it once a frame and the prepass, the shadows and the forward pass read the same word, so a plant and its shadow lie alike; the CPU stage and a plant past the bends' room make it in the vertex stage from the same function. Test `vegetation.render` `both_stages_bend_the_plants_alike_in_the_gusts` holds the pictures of the two against each other. A block is drawn when its box is in the picture. Under a gusty wind the box is longer by the way the plants of its own covers can lie over its edge, along the wind and, by far less, against it (`front_reach`), so a plant that a front lays into the picture from the side is there; a block of grass beside a wood keeps a box of the grass's way, and without gusts the boxes stay as they are. How far and how fast a plant can bend at most is `front_bend` (`front_bend.hpp`, over `weather::gust_bounds`), for this box and for whoever keeps a plant's shadow. Test `vegetation.render` `no_plant_bends_further_or_faster_than_its_bound` holds the stage's own bends against it. Test `vegetation.render` `a_plant_a_front_lays_into_the_picture_is_drawn` looks level along a block's edge beside which every plant roots outside the picture, and compares the tops a storm lays into it with the middle of a wider view: without the longer boxes none of them is drawn.

### Plants in reflection probes

A reflection probe's face draws plants from the last camera's window. It grows no plants, moves no window and uploads no pages. A probe outside that window shows the ground alone.

- **Levels.** A plant takes the level that a view of 1080 lines shows at as many pixels, so its far forms at the size of a face.
- **Reach.** A plant ends where its own height falls below two of the face's pixels (`FrameInputs::limits` for the greatest height of its row), and never past its own reach. The thinning inside stays that of its reach. At 128 pixels grass of half a metre ends at 16 m, a bush of 3 m at 96 m.
- **Shadows.** The plants within their caster reach of the probe cast into its picture as into any camera's (chapter 15, "Vegetation draws"), those whose block the cameras have grown.
- **What stays the camera's.** The lists, the records and the statistics. On the GPU stage the faces have buffers of their own, which are never read back.

`ReflectionProbe::exclude_vegetation` leaves the cells out of a probe. Its culling mask holds for them as for the terrain they stand on. An On Awake probe is captured once more when the cells around the camera are grown (chapter 15, "A capture and its surroundings"). Test `vegetation.render` `a_probe_holds_the_grown_plants_and_leaves_the_camera_its_own`.

## GPU stage

Where `gpu::capable` holds (the cull stage's `gpu_cull_capable`, indirect draws, and draw counts or a base instance: Metal, D3D12, Vulkan), the GPU stage grows and culls (`engine/vegetation/src/gpu_stage.cpp`, kernels in `engine/shaders/library/renderer/vegetation_stage.slang`, which imports `vegetation_core.slang`'s decisions); a GL device and a device without compute buffers run the CPU stage. The key `vegetation.stage` picks it ("Quality keys"); `VegetationRenderer::set_stage` (`StageMode::Cpu`, `Gpu`; `jage vegetation render --stage`) stands over the key, `StageMode::Auto` follows it; a change of stage grows every block again. The kernels are built at their first use, the first frame of a world with a vegetation block that takes the GPU stage, and jage build's census asks their stages (manual 28); a kernel that does not build leaves the CPU stage on with one Error.

- **Cells** on the GPU: one buffer of 1 KiB pages per window, nine chunk slots in `Resident`'s page order ("Partial uploads"). Each window has its own arena and pending pages. The upload and growth budgets apply to each camera collection. The totals `pages_uploaded`, `bytes_uploaded` and `grown_blocks` include all cameras, while `frame_pages` and `frame_grown` describe the last camera.
- **Arena**: per block in reach a slot of `256 * max_places` candidates of 16 bytes. Its size is every block whose box an eye anywhere in its chunk reaches, `(ceil(2 * greatest reach / block side) + 3)^2` slots (the meadow's 60 m: 121; the large-world game's 150 m at 16 m blocks: 484, 5.7 MiB at 3 places), at most the nine slots' blocks. A block in reach takes a slot, one that leaves frees it.
- **Grow once** (`csVegGrow`, one thread a cell, pass `vegetation-grow`): a block grows when it holds an arena slot, its tile is in a terrain slot and its page is on the GPU; nearest first, 8 a frame, every waiting block at a spawn (no block in reach grown yet). It reads the ground through `ITerrainTexels`' `TerrainArrayTexels` over the near terrain's slot arrays (`TerrainRenderer::ground()`'s `codes_index` and `surface_index`, global table indices; the surface map holds array layers, the remap applied as `ground().remap` says), every read clamped inside the apron, and writes `veg_grow_place`'s candidate at `cell * max_places + place`. A grown block stays grown until its page changes or it leaves reach.
- **Cull every frame**, three kernels over the camera list's blocks (two groups of 128 cells a block):
  - `csVegCount` (pass `vegetation-count`): each thread keeps one key byte a place in `groupshared uint gKeys[512]` (thread `t` owns words `4t` to `4t + 3`, `0xFF` none), the key from `veg_place_key` over the class buffer's frame words (`frame_words`, the `IVegFrame` layout); after one barrier the thread of a place without key writes its work word 0, and thread `k` below the key count walks the group's cells over `max_places` bytes and gives each place of key `k` its ordinal: work word `1 | key << 1 | ordinal << 11`, and the group's count of key `k`. No atomic.
  - `csVegScan` (one group, pass `vegetation-scan`): per key the prefix of its counts over the groups (in place) and its total and base (the prefix over the keys); then per draw of the plan its records, the keys with instances first, and its range.
  - `csVegScatter` (pass `vegetation-scatter`): each cell's thread reads its places' work words, decides nothing again and copies each kept candidate to its key's base plus its group's prefix plus its ordinal in the class buffer's list.
  - `csVegLean` (`vegetation_lean.slang`, pass `vegetation-lean`, 64 plants a group): in a gusty wind each frame, also one that dispatches nothing else, the bend of every plant of the camera's list from its record, its plant row, the frame's camera block and the gust field, as one word of two 16-bit angles over 1.5 rad (now and in the last frame) at the record's place behind the list. The sun's casters are listed on the CPU and bend in the vertex stage by the same sums. `csVegScan` writes its groups for an indirect dispatch, so only listed plants cost. A list has room for its first 1 048 576 plants (`kLeanMost`, at most 4 MiB a view), and a view has that room from its first gusty frame on, so a world without gusts pays no memory and no pass.
  - Cost of the gust fronts, the GPU frame's median over 100 frames at 1920 x 1080 with temporal reconstruction (Apple M5 Pro, 2026-12-26, Mac only), each in the order before the fronts, in an even wind, in gusts of 0.75:

    | Scene | Near | Far |
    |---|---|---|
    | A forest with undergrowth | 56.5, 57.8, 57.9 ms | 103.5, 105.0, 103.4 ms (two runs of one build lie up to 2.7 ms apart) |
    | A very dense meadow, 113,273 plants in view near | 402.6, 411.5, 422.2 ms | 416.8, 420.4, 428.3 ms |

    Where each vertex stage makes the bend itself, the same gusts take 71.3 ms in the forest and 658.0 ms in the meadow near.
  - The list is ordered by key, block, cell, place, byte for byte the CPU stage's (`vegetation.cullgpu`). Every place loop is bound by 16 and leaves at `max_places`; every index into the grow and list words, the cells, the arena, the work buffer, the records and the class buffer is clamped to its buffer without a branch (manual 08: Vulkan without robust buffer access).
- **Buffers of a view** (per window): the class buffer (the head of "Drawing" uploaded when it changed, then the camera list, sized for the whole arena, so it never overflows, then the bends of a gusty wind), the records and ranges with the bend kernel's groups after them, the work buffer (`2 * arena * 128 * max_places` place words, `2 * arena * keys` group counts, one mask word per arena slot, two block counters, one skipped count per key and `2 * keys` totals and bases), and a readback slot a frame in flight for the per-key totals.
- **Outside a camera occlusion test, an unchanged frame dispatches only the bends of a gusty wind**: the frame's integers (eye, reach, density, switches), the block list with its arena slots, a block grown and a new view are hashed; an equal hash keeps the lists of the frame before (`RenderStats::dispatched` false). The head still uploads when the render origin moved.
- **Statistics** (`RenderStats`, `VegetationRenderer::stats`): `slots`, `grown_slots`, `blocks` culled for the camera and `caster_blocks` that cast, `draws` handed to the renderer and `caster_draws` of the directional views that drew, `gpu`, `dispatched`, `frame_grown`, `frame_pages`, `frame_bytes`, `pages_uploaded`, `bytes_uploaded`, `waiting_blocks`, `grown_blocks`, `frames`; `casters`, the plants that cast; `instances` and `class_instances` per class from the per-key totals read back, a frame in flight late in a running game and the frame's own after `render_to_image` (`VegetationSource::settle`); the frame's CPU time in `collect_ms` (the whole collect), `grow_ms` (the CPU stage's grow) and `cull_ms` (the frame's integers, the block lists and the CPU stage's cull or the GPU stage's pass words). The renderer counts `RenderStats::vegetation_draws`, `vegetation_shadow_draws` and `vegetation_commands`. `read_lists` reads a frame's lists and records back from either stage. `RenderStats::shadow_casters` and `shadow_triangles` count the plants a frame drew into the sun's tiles. CPU profiler zones `vegetation.casters` (the plants that cast) and `vegetation.shadow-lists` (the lists of the views that draw), `vegetation.collect` (around the rest), `vegetation.cull-camera` (the block boxes), `vegetation.upload` (the GPU stage's pages), `vegetation.grow` (the CPU stage's grow, the GPU stage's grow words), `vegetation.count` (the GPU stage's pass words), `vegetation.cull` (the CPU stage's cull); the graph times the six passes `vegetation-upload`, `-grow`, `-count`, `-scan`, `-scatter`, `-lean` on the GPU (manual 09).

## Plant levels in the triangle budget

With `lod.triangle_budget` on, the camera's ready blocks contribute one price per live
place that survives `place_key`. The CPU stage reads its grown block. For the GPU stage
the CPU grows the same cells from the resident pages and ground under the current eye.
The unscaled frame words, visible blocks, edits of cells and ground and triangle counts
of the loaded keys identify a reusable sum. A cut into a dense stand needs no readback.
Each key costs the index count of its mesh level divided by three. Levels that have not
arrived cost and draw the loaded choice.

`plant_at_error` divides each squared switch distance by the square of the frame factor.
Both stages read the resulting integers. When the factor exceeds one, words 25 and 26 of
the frame carry the signed offset from the renderer's held eye to the live eye in grid units.
Both the level test and its fade use this offset. The keep table uses the live eye.
A plant with its own levels scales both ends of each band. Its cost at each step is
the triangles in that key or zero where the place ends. Its shadow uses the same
choice in every ring, even when the ring takes coarser meshes for derived chains. A sway of up to 0.1 m keeps the
same level eye as the meshes. Keep ranks, plant reach, class and order stay unchanged. The nearest sun level follows the camera's switches. Where the view takes its own
levels, each farther ring multiplies its world texel size by the factor for the mesh test
alone. It takes the coarser of that choice and the place's camera level. Wind holds, receiver tests and
which rings draw stay with the shadow system. Each ring prices only the places on its list.
`vegetation.cullgpu` reads back the keys after a camera cut and compares their triangle
count with the frame counters and the two stages with each other.
The cut brings eight blocks back into reach, all grown on that first frame. The test
checks that no block is waiting before it compares the lists. Both walks look over
the opaque plants at a height of 6 m. Two terrain layers give their surface tint
variation, so the unlimited walk must show a change in the image.

## Camera occlusion

The GPU stage shares the camera's current depth pyramid (chapter 15, "Occlusion culling").
A wood can be expensive in a world with few mesh records. A million plant triangles alone
can start an automatic trial. Fewer could never pay the million-triangle savings threshold
alone. The latest completed list supplies the number, per mesh level after distance and
density selection, including the plants hidden by the test. A view with just terrain and
plants needs no mesh list test. Mesh and plant savings together decide the 64-frame pause.
A camera with no eligible occluders, a capture, the CPU stage and devices without the
compute path keep the ordinary lists.

`vegetation-occlusion` runs `csVegVisibility` once per camera block after the pyramid.
The header's words 20 and 21 locate the six floats of each box and the mask in the work
buffer. Each block keeps one hidden bit in its own word so no two threads write a word.
The block spans the ground codes, root sink, foot movement, relief, greatest height
and gust reach. The test expands it by the mesh's scaled horizontal radius under yaw,
slope lean and bend. A wave reaches at most 0.8 times wind strength times height,
with half its squared displacement downwards. A gust can turn the radius upwards.
The box test uses this picture's jitter, the nearest corner and the farthest covered
sample. Invalid bounds and boxes that reach the near plane stay.

Count still selects the key of each candidate so skipped instances and their triangle
cost are exact. A high bit marks the count of a hidden half block. Scan keeps those
counts separate from the offsets. Scatter skips the whole group. Every tested picture
rebuilds the list because a door can move while the eye stays still. The first untested
picture also rebuilds it. Growth, residency and the directional views' caster lists
do not read the mask. Only matching one-sample depth normals can use the filtered
list. At four samples or without matching coverage the full list draws in the prepass,
then the forward list is rebuilt against the camera pyramid. Growth and uploads run once.

`RenderStats` and the render command's JSON expose `occlusion_tested_blocks`,
`occluded_blocks` and `occluded_instances`. The counters travel with the per-key totals.
The graph times the mask in `vegetation-occlusion`. The `vegetation.render` tests compare
pixels with a moving door, wind, turns and cuts at one and four samples and under temporal
jitter. They also check the plant-only trial and the shadow of a hidden stand.

## Quality keys

Six keys of the render feature registry (manual 15, "Quality") reach the cells through the frame's `RenderSettings`, which `VegetationSource::collect` reads every frame; no preset number is new: every engine tier leaves the five keys of the cells on and at 1, and a project's tier blocks set them (the large-world game: plants reach 150 m, `vegetation.reach` 1 on its Ultra set and 0.47, 70 m, on its High set). `lod.mesh_threshold`, one value per tier (chapter 15, "When a level switches"), moves the mesh levels of the cells beside those of placed meshes: a level by the size on screen begins at 1 / 1.41 of its distance on medium and at 1 / 2.67 on low.

| Key | Setting | States | What it does |
|---|---|---|---|
| `vegetation.cells` | `vegetation_cells` | true, false | off: the source grows, culls, uploads and draws nothing and hands no draw (the world as one without cells); `set_drawn(false)` does the same over it |
| `vegetation.reach` | `vegetation_reach` | 0.25 to 1 | scales every plant's reach, full distance and caster reach (`FrameInputs::reach_scale`) and the greatest reach the blocks are listed within; the arena keeps its size for 1 |
| `vegetation.shadow_sway` | `vegetation_shadow_sway` | 1 to 8 | the texels of a sun level a swaying plant's tip may stand from its shadow in the kept tile ("Sun shadows", "How a level holds a plant"): at 2 a level rests at twice the sway and asks for half the bands |
| `vegetation.shadows` | `vegetation_shadows` | true, false | off (or `shadows.enabled` off): no plant casts, no caster block, no sun caster draw; `set_casters(false)` does the same over it |
| `vegetation.stage` | `vegetation_stage` | auto, cpu, gpu | the stage that grows and culls; auto the GPU stage where `gpu::capable` holds; apply class `variant` as `culling.stage` (its kernels are built at first use); the capability gate turns `gpu` into `cpu` on a device without `compute_buffers`; `set_stage(Cpu or Gpu)` stands over it |
| `vegetation.density` | `vegetation_density` | 0.25 to 1 | High uses 1, Medium 0.75 and Low 0.5. The density multiplier is 1 within 12 m and the chosen value past 24 m, with a smoothstep between (`density_at`, chapter 15, "Density and memory levers"). Each place keeps its rank. As the keep share falls, the plant shrinks over at most a tenth of the rank range before it leaves. |

Tier low (the `low` and `deck` profiles, the mobile family) draws the cells in its existing forms: no depth-normals prepass (the forward pass draws the camera list alone), one sample and so the hard clip of an alpha-clipped class (alpha to coverage needs more than one), the low forms of the Lit target, render scale 0.75, and the tint of a `surface` class from the terrain's colour map (`terrain.sample` `colour`). The deck runs the GPU stage (a Vulkan device with compute buffers), a GL device the CPU stage.

## Partial uploads

`Resident::set_cells` marks the pages a rect touches, `take_dirty` hands them over, and the GPU stage keeps them pending until the upload step copies them (pass `vegetation-upload`, one copy a run of pages) within each camera's budget of 8 MiB a frame (`set_upload_budget`), slots in order; a block whose page waits does not grow. A changed page grows its block again. Each window holding a changed cell uploads 1024 bytes and grows one block in reach (`vegetation.render one_changed_cell_uploads_one_page`). A chunk streaming in uploads its pages once per window (1 MiB at the large-world game's 512 quads, 64 KiB for the meadow's 128). On the CPU stage a change grows its block on a job.

## CLI and MCP

`jage vegetation` (MCP `cli.vegetation`):

- `validate <project> <world> [--json]`: the table and every grid chunk's cells against it and the terrain; counts per cover, growing and still cells; exit 1 with the errors, each naming its chunk.
- `info <project> <world> [--json]`: classes, plants, keys, covers, `max_places`, the greatest reach, quads per chunk axis.
- `import <project> <world> <folder> [--ext <suffix>]`: raw cell grids `<folder>/<key><suffix>` (default `.cells.raw`: `quads^2` little-endian u32 at `z * quads + x`) into every grid chunk's `vegetation.cells`, as `jage terrain import` reads tiles; a grid of another size is refused by name.
- `get <project> <world> --chunk <x,z> [--rect <x,z,w,h>] [--json]` and `set ... [--type] [--density] [--growth] [--bits]`: a rect of a chunk's file, read or written with the given bytes.
- `bench <project> <world> [--reach <m,...>] [--tint surface,layer_mean] [--stage auto|cpu|gpu] [--size WxH] [--frames <n>] [--eye x,y,z] [--target x,y,z] [--layers <table>] [--still] [--no-shadows] [--no-casters] [--no-prepass] [--json]` ("Bench").
- `render <project> <world> [--size WxH] [--frames <n>] [--eye x,y,z] [--target x,y,z] [--stage auto|cpu|gpu] [--tint surface|layer_mean] [--reach <m>] [--layers <table>] [--no-shadows] [--out <png>] [--json]`: draws a project world's cells around the eye (its terrain tiles and cells of the 3 x 3 chunks around it in the project's layer material, `streaming.client.terrain_layers` or the table `--layers` names below the project, the table baked from the project's assets), and prints the stage, the slots grown, the blocks and instances of both lists, the camera and caster draws and the commands (with `--json` also the pages and bytes uploaded). `--tint` overrides every class's tint mode, `--reach` asks `vegetation.reach` as metres over the plants' greatest reach (0.25 to 1), and `--out` writes the last frame as a PNG (the stills of manual 48's measurements).

The build's `jage-dev vegetation render` and `jage-dev vegetation bench` also work without a project.
They use the meadow in `engine/vegetation/tests/scenes`. Its render options include
`--chunks`, `--classes`, `--plants`, `--cards` and `--still`. Only this program links
the generated views, the `vegetation/draw` probe and the `cells-meadow` quality scene.

## Bench

Each JSON run gives `camera_triangles` and `plant_levels` for the last camera list, with `plant`, `level`, `places` and total `triangles` for that key. Compare two tables at the same eye, target, reach, size and stage with `--still`. Subtract `gpu_ms.frame_off` from `gpu_ms.frame_on` for the frame cost of the cells including their shadows.

`jage-dev vegetation bench --occlusion open|hill|house --tier high|medium [--size WxH] [--frames n] [--json]`
uses a flat meadow, a solid terrain ridge or a house with a door. The same wood of
crossed cards grows in each view. Three rounds rotate the first turn among off, a
forced camera pyramid with the plant mask off and the same pyramid with it on.
When only the ground supplies depth, the control exports the pyramid so the graph
keeps it without a reader. A missing occluder pass fails the comparison.
The bench leaves out the four settling frames by the graph frame number of each GPU reading
and takes the remaining times at the end of each turn (chapter 09, "Frame GPU time").
The medians of whole GPU frames give the extra cost of filtering and the full cost
of a probe over off. Positive deltas mean slower. The mask time alone excludes
rebuilding lists. The count frame is outside the timer.

`amortized_delta_gpu_ms` divides the full probe delta by 65 when the savings would
pause the camera. `auto_delta_gpu_ms` compares mean GPU times during an automatic
walk of at least 195 frames and the off turns. Its active and paused counts expose
extra trials in flight. The open view flags `over_open_budget` if either delta
exceeds 0.1 ms. Use a hardware GPU for these measurements.

`jage-dev vegetation bench` measures the cells at given reaches (default 70 and 150 m) and tints (default `surface` and `layer_mean`, a class's tint mode overridden for the run) on the meadow (3 x 3 chunks of 128 m, twelve lit plants in two classes, plants reaching the greatest asked reach up to 15/16 of a chunk, sun casters to 30 m) or on a project world (its terrain tiles and cells of the 3 x 3 chunks around `--eye`, the table baked from the project's assets). Default 1920 x 1080, 60 timed frames after every block in reach grew and four settling frames, the camera walking at 1.4 m/s at 60 frames a second along x so every frame's eye moves and the stage culls (`--still` keeps it). `--wind <m/s>` blows a wind of the bench's own along x in place of the scene's and `--gustiness <0 to 1>` sends its gust fronts through the cells. A reach asks `vegetation.reach` as the asked metres over the plants' greatest reach (0.25 to 1). Each run renders the same frames twice through one graph with GPU timestamps (manual 09), with the cells and with `vegetation.cells` off, and prints the medians: the GPU stage's five passes and their sum, the frame's GPU time with and without the cells and their difference less the stage (the cells' draws in the forward pass, the prepass and the shadow views), every pass with and without the cells, the source's CPU time (`collect_ms`, `grow_ms`, `cull_ms`) and the frame's, the stage, the blocks, instances and casters, the camera and shadow draws and commands, and the pages and bytes uploaded; `--json` writes one object with a row a run. It needs a device with GPU timestamps.

## Editor

The scene view draws a streamed world's cells (`world.open`, manual 14 "Streamed worlds"): when its `scene.json` names a table, the view draws them over the terrain it streams for the world (chapter 42, "Streaming": one layer table, one set of tiles and slots; `CellsView` in `engine/editor/src/cells_view.cpp` holds a `VegetationRenderer` over `StreamedTerrain::near_terrain`). The table is baked from the project's assets. A chunk's cells enter the ring when the residency hands its terrain over and leave when it releases the unit, so a chunk an edit re-bakes takes its cells again with its tile; under a terrain stroke, which changes a tile's heights in place (`TerrainRenderer::update`), and under a paint or hole stroke, which changes its surface map in place (`TerrainRenderer::update_surface`), the blocks whose own heights or quads changed grow again, so a painted plant carries its new layer and none stands in a new hole, nearest first, and stay drawn until they have; they are read from the chunk's `vegetation.cells`, not from the package, so a chunk edited while it was out comes back edited, and a chunk without the file enters as empty cells, so an edit reaches it (test `editor.world` `the_scene_view_draws_a_streamed_worlds_cells_over_its_terrain_also_after_an_edit`); a world without a table pays nothing. A plant is not pickable: the id pass draws the store's records, and cells are none. Each command has its CLI twin (`jage edit <command> --project <folder> --scene <name> key=value ...`) and its MCP tool (`jage mcp`, channel class open):

- `vegetation.set` (`world`, `chunk` [x, z] with `rect` [x, z, width, height] in the chunk's quads, the whole chunk without one, or `world_rect` [x, z, width, height] in the world's quads over chunk borders; any of `type`, `density`, `growth`, `bits`): writes each chunk's `vegetation.cells` (a type past the table's covers or a bit past still is refused by name, before any file is written), hands the rect to the drawn cells at once while the chunk is in the view's ring (`VegetationRenderer::set_cells`), and is one undo step holding the chunks' old files (a chunk that had none loses it again); undo and redo read the files into the ring again. Answers the cells, those it changed, the chunks and whether the view draws them. The paint tool and scatter rules write cells through it. In a window the cells are read, changed and written on a job, as `vegetation.get` reads them.
- `vegetation.get`: the same addressing, the cells as `[type, density, growth, bits]` row by row from the files.
- `vegetation.info`: the table in counts (classes, plants, keys, covers, `max_places`, the greatest reach, quads per chunk axis) and, where the view draws the world's cells, the stage's statistics and each class's geometry pages (a class on more than one page draws one count command a page).
- `vegetation.table`: the table as its JSON with each plant's keys; with `field` (an inspector path such as `plants.3.reach`, or `plants` for the whole list) and `value` one field edited (a plant row without `lean` starts upright, "Lean and foot"), the table checked against every limit (`compile_table`), written as one undo step, and the view's cells baked again.
- `vegetation.levels` (CLI `jage edit vegetation.levels`, same name in MCP): `world` and zero-based `plant` give the row's mesh ids, steps, distances and shares. In the drawn world each matching level also gives `triangles` per mesh, `drawn_from` for the row's greatest height and `places`. Set `model` to a mesh id or a model path and `name` to choose among sets. Optional `from` and `share` arrays set one value per level after the first. The whole change is checked and written as one undo step.
- `viewport.vegetation` (`cells` on, off or project; `stage` auto, cpu, gpu or project): the view's own `vegetation.cells` and `vegetation.stage` over the project's (`SceneView::set_vegetation`); answers both and the drawn cells' statistics.

The inspector shows a world document with nothing selected as its table through the schema-driven widgets of `VegetationTable` (classes, plants, covers); a field edit runs `vegetation.table` with its path. Taking the named levels runs `vegetation.levels`. `jage docs` lists the table's structs (`VegetationTable`, `VegetationClass`, `VegetationPlant`, `VegetationPlantLevel`, `VegetationCover`) under "Structs" in `docs/api/components.md`.

## C#

`Vegetation.GetLevels(int plant)` returns a `VegetationLevel[]` in key order. Fields are `Triangles` per mesh, `From` in metres, `Share` as one of N and `Places` in the camera list. The GPU count comes from the last completed readback. An absent row or renderer gives an empty array. The ABI group `JAGE_ABI_VEGETATION_LEVELS` appends `vegetation_plant_levels` with four numbers per level.

`Jage.Rendering` (chapter 22, ABI group `JAGE_ABI_VEGETATION`): `VegetationCell` (the four bytes, `Still`, `Word`, `FromWord`), `Vegetation.SetCells(chunk, rect, cells)` on a resident chunk (`Int2` grid chunk, `RectInt` in its quads, cells row by row), `Vegetation.GetCells(chunk, rect)`, `Vegetation.Stats` (`VegetationStats`: slots, blocks, draws, instances, casters, the stage, the uploads of the last frame, `OcclusionTestedBlocks`, `OccludedBlocks` and `OccludedInstances`) and `Vegetation.Available`. A run-time change lives while its chunk streams (`Resident::set_cells`). When the chunk leaves its last window, the changed cells deflate into the kept stream. The files keep what the editor wrote. A refusal (nothing draws cells, a chunk not resident, a rect past it, a wrong length, an unknown cover, a bit past still) answers false or null and logs the reason as a Warning.

## The large-world game's ground cover

The cells replace the engine's per-kind ground cover path, which drew a game's blade list (`Renderer::set_ground_cover` with a `GroundCoverFrame` of blades, a visible list and one draw per kind, thinned by `prepare_ground_cover`) through a ground cover material kind (record `GpuGroundCover`) with range, wind, wave and tint vectors of the frame and an impostor model of its own. Nothing of it is left in the engine; the large-world game used none of it (its `GroundCover.cs` scatters, packs and draws through `Graphics.DrawMeshIndirect`, which stays). What each part became:

| Per-kind path | Cells |
|---|---|
| a 32-byte blade a visible instance, uploaded when the list changed | 4 bytes a terrain quad, 1 KiB pages uploaded when a cell changed ("Partial uploads") |
| one bucket a kind (12 for the large-world game) | one count draw a class and pass ("Drawing"; the large-world game's 12 kinds in 2 classes) |
| the blade's packed ground colour | the class's tint mode `surface` (the terrain's own sample at the root, manual 42) or `layer_mean` |
| the Fibonacci hash of the blade's index under `vegetation.density` | the place's rank under the keep table of its plant ("Grow and cull", "Quality keys") |
| `_GroundCoverWind`, `_GroundCoverWave` | `Renderer::scene_wind()` and the world block's wavelength and gust share, the plant's wind times `1 - still` |
| the prepass following time while the cover's wind strength was not zero | `Renderer::prepass_follows_time` asks the vegetation source alone for the cells |
| no contact shadow received by the blade cards | a class's contact shadow flag, `Auto` off for alpha clip with both faces |

The large-world game moves its own path onto cells in its repository: `groundcover.shadergraph.json` becomes a vegetation-domain graph that reads `GroundNormal`, `Tint` and `Value` of `VegetationInstance`, the kinds' properties become each plant's 8 graph values, and `GroundCover.cs` goes. Its world gets cells from its bake of the ERGC maps (a cell takes the map's class as its cover and the density times the clump weight, growth 255, bits 0; the colour bytes go) and a table from `cover-classes.json` (8 covers, 12 plants with their heights and the range 20, 70, 20 m and far share 0.3, 2 classes: 5 kinds with alpha clip and both faces, 7 without).

The per-kind path's tests moved onto cells, each acceptance kept: rank thinning and the ground colour (`ground_cover_thins_by_rank_and_takes_the_ground_colour`) are `vegetation.cull rank_thinning_keeps_the_far_share` and `vegetation.render the_tint_is_the_grounds_surface_and_the_layer_mean_without_a_sample_block`; the camera's motion and the sway (`ground_cover_under_a_panning_camera_writes_the_cameras_motion`) are `vegetation.render a_panning_camera_writes_its_motion_and_the_sway`; the contact shadow that follows the wind (`contactshadows ground_cover_in_the_wind_keeps_its_contact_shadow_following_the_time`) is `vegetation.render cells_in_the_wind_keep_their_contact_shadow_following_the_time`; the density's halving of the far blades (`vegetation_density_halves_the_ground_cover_and_the_foliage`) is `vegetation.render the_lever_halves_the_cells_and_low_draws_its_forms`; the blades kept around a camera 3 km out are the cells' chunk-relative eye (`vegetation.cullgpu both_stages_list_alike` at the world's corner, `vegetation.cull a_plant_two_chunks_off_is_dropped_at_the_greatest_reach`). Gone with the feature: the kind's impostor model (its saturation, ground normal and root occlusion bake) and the kind's schema, record and render queue checks. The cells' quality scene is `cells-meadow`, in `renderer.coherent_off`.

## Measured

`jage-dev vegetation bench` at 1920 x 1080, 60 timed frames, walking camera, sun casters to 30 m, the GPU stage, on 2026-12-12 at 4446b9219, with the keep curve of before the fade (the far share at the reach, so these rows draw more instances than the present curve keeps); the mean of two rounds, each value the median of its frames. The meadow's chunks are 128 m, so its plants reach 120 m (15/16 of a chunk) where the bench asks 150 m; the large-world game's chunks are 512 m and its Core grass rows reach 150 m. The meadow's rows draw its Lit test graph, which receives sun shadows and casts them to 30 m; the large-world game's ported graph receives none and its table casts none, so on the immediate-mode GPUs the meadow's rows hold costs the large-world game's set does not pay.

| Host, GPU | Scene, reach | Instances | GPU stage | Cells' draws | CPU (`collect_ms`) |
|---|---|---|---|---|---|
| the M5 Pro Mac mini, Metal, M5 Pro | meadow 70 / 120 m | 11 692 / 31 600 | 0.20 / 0.24 ms | 1.40 / 1.86 ms | 0.06 ms |
| the M5 Pro Mac mini, Metal, M5 Pro | The large-world game's Core grass 70 / 150 m | 2 955 / 10 263 | 0.09 / 0.12 ms | 0.47 / 0.45 to 1.21 ms | 0.20 ms |
| the Linux test server, Vulkan, GTX 1060 | meadow 70 / 120 m | 11 692 / 31 600 | 0.12 / 0.19 ms | 7.9 / 8.7 to 9.7 ms | 0.19 ms |
| the M1 Mac, Metal, M1 Max (present curve, 2026-12-13) | meadow 70 / 120 m | 9 423 / 25 054 | 0.29 / 0.32 ms | 0.82 / 1.08 ms | 0.04 / 0.12 ms |
| the Windows mini PC, D3D12, AMD Radeon iGPU | meadow 70 / 120 m | 11 692 / 31 600 | 0.18 / 0.36 ms | 51 / 152 ms | 1.21 ms |

the M1 Mac row is of the present keep curve, an installed engine of the review's fix round, the mean of rounds 3 and 4 of four, loads of 4.7 to 6.2, no runner job (rounds 1 and 2, whose frame without the cells took 16 to 17 ms against 3.3 to 3.4 ms, are left out, the cause not determined: their stage took 1.8 to 11.9 ms): on the machine the bound names the stage and the draws take 1.11 ms at 70 m, over the 0.8 ms. The grow and cull hold the design's 0.8 ms on every backend. The draws do not on the immediate-mode GPUs. Their cost follows the pixels (51.2 ms at 1920 x 1080, 17.3 ms at 960 x 540 on the Radeon), not the fragment's placement reads. The forward pass takes no depth from the depth-normals prepass (its D32 is DontCare, chapter 15), so each layer of cards shades with the sun's filter. The caster blocks make every sun level moving each frame, which doubles its gathers (51 ms with casters, 38 ms with `vegetation.shadows` off). A tile-based GPU's hidden-surface removal takes the overdraw, but the M5 Pro misses the bound too (1.40 ms at 70 m): vertex work in three passes, forward +0.3 ms, prepass +0.3 to 0.4 ms, sun views +0.4 to 0.6 ms, the stage 0.2 ms. The cost is answered by a change of its own (an alpha-tested prepass with a forward pass at depth EQUAL, sun gathers per moving tile). `--no-casters` and `--no-prepass` of the bench take these apart.

The large-world game's data out of the tree (29 chunks of its ERGC maps as cells, the class as the cover and the density times GroundCover.cs's clump weight, no exclusion): every candidate within 70 m holds 7 401, 11 776 and 18 773 instances at the game's Nest grass, Polis plateau edge and Core grass, and the High set's thinning kept 4 397, 6 661 and 11 574 of them under the keep curve of before the fade (GroundCover.cs's own curve keeps 2 870, 3 898 and 7 728 of its expectation); the present curve's expectation over the same maps is 2 818, 3 815 and 7 578 (computed).

## Probes and tests

- `vegetation.cullgpu` checks full height and the fade between keep steps on the CPU and in the camera shader, including a rank relative to a level's share (`full_density_keeps_the_highest_ranks_tall_until_thinning`).
- `vegetation.render` checks that nearby plants of ranks 245 and 255 cast at full height (26 steps) (`the_highest_ranks_cast_at_full_height_near_the_eye`).
- `vegetation.render` draws a 5 x 5 meadow with a texture camera three chunks away and with two eyes in one chunk. On both stages ten frames after warm-up must match the screen camera alone in pixels and instance count, with a stable texture and no further page upload or growth. Mowing a page changes only the pictures that see it. The cut survives removal of the texture camera.
- `reference_offsets_reuse_the_frame_cameras_plants` draws the same frame at two pixel offsets on each stage. Neither redraw uploads a page or grows a block.

The plant level checks cover table bytes, digest, key limits, rank and band arithmetic (`vegetation.cull`), two prepared chains with one file hash (`vegetation.table`), camera triangles on both stages, shadow keys and a walk through the switch comparing the plant's pixels (`vegetation.render`). `editor.commands` covers the model offer, undo, CLI and MCP. `services.vegetation` checks the C# result.

`vegetation.render` draws a meadow without `own_levels`, writes and reads its table and draws it again. The digest, ordered instances, counts per key and both frames must match exactly. The second frame also has to match a capture from before plants could supply their own meshes on Metal and Vulkan. On Vulkan, `Capabilities::software` selects the software capture. A hardware adapter has its own capture (chapter 15, "Reference images").

- Probe `vegetation/cells` (`jage test-scene --headless`): a file reads back word for word; a quad count, a type and a bit are refused by name; the table's keys, places and cumulative shares, a reach past 15/16 of a chunk refused; one set cell marks one page of its slot.
- Probe `vegetation/draw`: the meadow's twelve plants in two classes give two camera draws and at least two commands from the stage's lists.
- `vegetation.cells`: `a_bad_file_is_refused_by_name`.
- `streaming.client`: `a_chunk_brings_its_cells_in_section_7_and_a_version_3_package_still_loads` (the chunk's package becomes version 4 and inflates to the cells it was given, the others stay version 3 byte for byte and are reused, the version 3 package of before still decodes, the cells enter the ring and read back, a warm pack whose terrain report comes from the world's state bakes no chunk again, a section 7 cut short is refused); `a_refreshed_chunk_hands_its_cells_over_again_and_a_swapped_one_keeps_them` (the release of a swapped chunk's old half leaves the new cells in the ring).
- `vegetation.grow`: `candidates_hash_alike_on_every_backend` (the hash's fixed vectors, one stored hash of a 64-quad chunk's candidates, a cut quad grows nothing, one changed cell grows its block alone; in a profile with a renderer the same vectors through `csVegHash` and the same stored hash from `csVegGrow` over slot arrays on the test device).
- `vegetation.cullgpu`: `both_stages_list_alike` (a 3 x 3 meadow with casters, eyes in the centre chunk, at a chunk border, at the world's corner and over the far share's band: the camera's list, the lists of every level of the sun and the records and ranges byte for byte alike between the stages).
- `vegetation.cull`: `each_tree_of_a_row_switches_and_ends_at_its_own_height_on_screen` (growth 64, 128 and 255 at three sizes, a switch and a pixel reach inside and past the reach; the greatest height keeps the row's integers) and `a_switch_by_height_comes_no_nearer_than_the_one_in_metres_before_it`. `vegetation.cullgpu`: `each_tree_of_a_row_switches_by_its_own_height_the_views_lines_and_the_threshold` (a wood of three heights at three thresholds on both stages, the mesh and the rest of each tree in the sun's levels).
- `vegetation.cull`: `rank_thinning_keeps_the_far_share` (every place near, the far share where the fade starts, the second level only past its switch, nothing pops when the eye moves away, the lists of 16 blocks byte for byte the same on the jobs and on one thread), `a_plant_two_chunks_off_is_dropped_at_the_greatest_reach` (a place of the diagonal chunk 50 000 units off on both axes, whose `dx * dx + dz * dz` wraps a u32 to 705 032 704, under the reach, without the axis guard, is dropped from the camera's list and casts nothing; one inside the reach is kept), `a_casters_block_spans_its_places_and_a_place_casts_by_the_integers_it_draws_by` and `the_last_fade_metres_thin_to_nothing_and_shrink_the_ring` (a rank 0 place one unit inside the reach has a keep byte under the vertex stage's tenth, the kept share falls in every 4 m band from the fade's start to the reach and below 0.05 in the last, and no place kept in the last metre draws at full size).
- `vegetation.table`: `a_cover_grows_only_on_its_layers_and_the_island_keeps_grass_off_rock_sand_and_road` (the island fixture: grass on Beach_Grass_1 and not on Starter_Area_rock, the rock cover on it, no cover on 14 sand, road and asphalt layers; a cover without a mask grows everywhere; the buffer's bit moves with the remap; layer 255 refused).
- `vegetation.render` also compares both stages' ordered caster lists and the atlas depths in both directions. The nearest tile must match exactly. Elsewhere the depth must lie in the range of the other tile within one texel. `four_hundred_trees_cast_only_into_the_sun_levels_they_reach` places 20 rows of 20 trees three metres apart. The test checks a box crossing the edge and a caster towards the sun beyond the ring's radius.
- `vegetation.render`: `a_cover_leaves_a_layer_painted_over_it_that_it_does_not_grow_on` (both stages: rock painted over 8 x 8 quads of the meadow leaves no plant on them, grows one block again and keeps the rest; painted back, the same plants return).
- `editor.world`: `cells_whose_cover_does_not_grow_on_a_painted_layer_are_named_in_the_terrain_panel` (terrain.paint with a layer the cover does not grow on: fewer plants drawn, vegetation.info and the Plants page name the chunk, cover and layer, undo brings the plants back).
- `vegetation.table`: `the_257th_layer_and_a_second_vertex_layout_are_refused` (by name, also the CPU table's 257th distinct texture and the fourth array on a texture slots device) and `a_normal_array_is_linear_and_a_colour_array_srgb` (a class's colour array is RGBA8 sRGB and its normal array RGBA8 linear; a mask map in the normal array is refused by name).
- `vegetation.render`: `twelve_plants_in_two_classes_record_two_commands` (one command a class from each stage, in the forward pass and in the prepass; a key each without draw counts), `one_changed_cell_uploads_one_page` (the spawn uploads the chunk's 64 pages, a frame that changed nothing dispatches nothing, one set cell uploads 1024 bytes and grows one block), `plants_follow_the_ground_changed_in_place` (a hill written into a tile in place: every plant of both stages stands on the new heights and one block grew again), `project_plants_draw_two_and_four_levels` (plants bound as a project's with 2 and 4 levels draw every level on both stages), `a_panning_camera_writes_its_motion_and_the_sway`, `cut_out_cells_write_the_response_their_material_states` (a frame of the temporal method: a swaying cut-out card that states no response writes its sway and a reactive value of 0, one that states `surface_reactive` the same motion and its scale, one that states `none` neither, and still cells under the jitter at most 0.01 pixels), `a_still_cell_writes_the_cameras_motion_alone` (still cells under the scene wind write the motion of the calm frame), `casters_reach_the_moving_tiles_with_nothing_else_moving` (plants in the wind, both caches on: moving sun tiles over the blocks, the lamp beside them keeps no moving face, the switch draws no caster), `plants_at_rest_stand_in_the_suns_kept_tiles` (no wind, or wind over still cells: six frames draw no caster and equal the frame drawn whole), `a_block_that_leaves_or_appears_draws_its_place_alone_in_the_same_frame`, `a_walking_eye_draws_no_level_whole_for_its_plants` (fewer than half the frames of a walk at 5 m/s change a block, after a walk or a run every plant stands as an eye within an eighth of its distance saw it, no frame of a fade brings an eighth of its change, and a jump or a cut is right in its first frame), `a_shadow_at_the_rim_of_the_casters_reach_grows_from_nothing` (no height changes by more than a step a frame), `plants_in_the_wind_move_in_the_near_levels_and_turn_in_the_far_ones` (no level whole, and the frame drawn whole again ten seconds after the wind), `no_tips_shadow_stands_still_while_the_wind_moves_it_by_more_than_a_texel` (an even wind, a storm in one frame, one that rises for two seconds and gusts, all an hour in: the tips against the waves' own formula, row by row of the far level, which is drawn whole at most once), `a_plant_at_rest_in_an_even_wind_moves_in_the_far_level_under_gust_fronts`, `a_sun_level_draws_its_plants_at_the_mesh_level_its_texels_need`, `a_plant_outside_a_sun_level_is_in_no_draw_of_it` (two beds draw in the four levels together what each draws alone, and the far one is missing from the near levels), `plants_whose_cut_out_reads_the_time_never_rest`, `a_far_field_keeps_its_coverage_at_four_samples` (coverage-preserving mips against plain ones), `the_tint_is_the_grounds_surface_and_the_layer_mean_without_a_sample_block`, `a_project_world_tints_from_its_layer_table_by_surface_and_layer_mean` (a project world painted with two checkered layers at `streaming.client.terrain_layers`, drawn through the CLI's project scene: `surface` gives more than twice the colours of `layer_mean`, and neither shares a colour with the default material, the one colour the project path drew before it read the table).
- `vegetation.render`: `a_plant_without_lean_stands_upright_on_a_slope` (one plant on a 40 degree slope, seen level along the contour at 320 x 180: with lean 0 the top of an 8 m one stands within 0.5 m of its root, with lean 1 more than 4 m beside it; the lowest rows of a 0.4 m tuft at a quarter and three quarters of its width lie more than 0.65 rows a column apart with lean 0, whose foot falls with the ground, and less than 0.55 with lean 1, whose foot is level); `a_low_cushion_and_a_wide_trunk_stand_on_the_slope_across_their_width` (a cushion 0.15 m high and 0.5 m wide at 40 degrees shows 0.05 to 0.25 m over the ground at ten places of its width, a trunk 2 m wide at 45 degrees has at most 5 cm of air under it). `vegetation.table`: `a_plant_without_the_lean_field_keeps_the_ground_and_a_new_one_stands_upright`.
- `vegetation.render`: `cells_in_the_wind_keep_their_contact_shadow_following_the_time` (the meadow under a scene wind at 320 x 180 with contact shadows high: the buffer of a frame 0.7 s later differs from the held one on at least 20 pixels, and the frame that followed the time stays within a tenth of those from a fresh start).
- `vegetation.render`: `the_lever_halves_the_cells_and_low_draws_its_forms` (on both stages `vegetation.density` 0.5 keeps every instance within 12 m and about half of those past 24 m; the engine tier `low`'s settings draw both classes with no prepass at one sample on the stage `auto` picks, and `vegetation.cells` off leaves no block, instance or draw).
- `vegetation.render`: `a_low_plant_hurries_no_band_of_a_wood` (trees of 20 to 36 m every 8 m under gust fronts of 4 m/s and a gustiness of 0.35, the widest level at 0.39 m a texel: over 64 frames it is never drawn whole and asks for as many bands with an undergrowth of 0.55 m in the table as without it, also while the camera walks and turns once around, and rests with `vegetation.shadow_sway` 2).
- `renderer.coherent_off`: the key `vegetation.cells` on every scene of the test, among them the quality scene `cells-meadow` (the lit meadow of one chunk with sun casters; registered by `jage_vegetation_render`): its off image is the world without cells and passes the coherent-image checks.
- `editor.commands`: `a_plant_added_by_the_table_command_is_upright_and_one_of_an_old_file_keeps_its_lean`.
- `editor.commands`: `vegetation_set_reaches_cells_by_command_cli_and_mcp` (a chunk rect by the command, read back by `vegetation.get` and from the file, a cover past the table refused, undo and redo; the same command through `jage edit`; through MCP a world rect over a chunk border; `vegetation.info` and `vegetation.table`).
- `services.vegetation`: `cells_set_read_back_and_stats_through_csharp` (a rect set from C# reads back from C# and from the ring, the statistics are the source's, four refusals). Its ground has no stochastic layer, so the plants' stages hold no search for the ground's cells (chapter 42, "Sampling the surface from a mesh graph"); with it WARP compiled their vertex program for longer than the 600 s a wait lasts.
- `renderer.floor`: `gl31_and_gl30_draw_cells_from_the_cpu_stage` (one instanced draw a key, where a GL device exists).
- Every suite of both test executables is a ctest entry (`tools.test_suites`): `jage_vegetation_tests` runs `cells` and `cull` (and `grow` in the server profile), `jage_vegetation_render_tests` runs `render`, `table`, `grow` and `cullgpu` and compiles `cells` and `cull` out (`JAGE_VEGETATION_GPU_TESTS`).
