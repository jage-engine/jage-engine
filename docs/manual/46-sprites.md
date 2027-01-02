# 46 - Sprites: sprite sub-assets of textures, the manifest keys of sprite mode, the sprite table, the import key, renames, sprite atlases and their packer, drawing sprites, Sliced and Tiled, sorting layers, the transparent order, the draw-call bound, sprite masks, sorting groups, builds, release, streaming and preload of sprites, scripts (Sprite, SortingLayer, Sprites.Preload), UI images from sprites, the editor (hot reload, picking, markers), sprite.slice, sprite.pack, sprite.reset_size, sprite.mask_fit, sorting_layers, jage sprite, jage-dev render sprites and sprite-masks, the bench scene renderer/sprites

## Game guide - Inspect a sprite sheet

A sprite is a rectangular part of a texture. Check the saved sprite data when a character jumps between frames or appears at the wrong size.

### Find the right frame

1. Import `assets/characters/hero.png` and slice it into named sprites in the editor.
2. Save the changes and inspect the texture's sprite table.
3. Select a frame named `idle` by adding its name to the asset path.

```sh
jage sprite info . characters/hero.png --json
jage sprite info . 'characters/hero.png#idle' --json
```

### Give a sprite your own picture

1. Put the picture, for example a PNG, into the project's `assets` folder.
2. Select an object and drag the picture from the Project window onto the **Sprite** field of its `SpriteRenderer`, pick it in the field's list, drag the picture directly into the flat **2D** Scene view to create a sprite object at the pointer, or drop it onto the Hierarchy to create one under the target parent.

JAGE imports the picture as a sprite. The Console reports the conversion once. You can keep editing while the picture loads. If a scene puts a file of the wrong kind in a sprite field, the error names the file.

One undo takes back the assignment and the import settings together. Dropping several images at once places all of them and switches their settings in one undo step. If a material shows the picture too, it looks there as before.

In a project made from the 2D template every new picture comes in as a sprite, with sharp pixels and 32 pixels to one unit. That is a setting of the project, in `project.json` under `settings`:

```json
"sprites": { "new_pictures": { "sprite_mode": "single", "pixels_per_unit": 32, "filter_mode": "point" } }
```

Take `new_pictures` out, and new pictures come in as ordinary textures. Pictures the project already has keep their settings.

### Align the frames

| Setting | What to check |
|---|---|
| Rectangle | Does it include the whole character and exclude its neighbours? |
| Pivot | Do the feet stay on the same spot? |
| Pixels per unit | Do all frames use the same world scale? |
| Border | Which edges should keep their width when a panel stretches? |

Assign each frame to the same `SpriteRenderer` in turn. Keep the transform fixed while checking the feet. If the image moves, adjust the pivot before changing animation timing.

### The transparent order

Transparent things are drawn one after another, from back to front. Change the order when something lies on the wrong side.

| Setting | Meaning |
|---|---|
| `sorting_layer` | The group, for example background, characters or effects |
| `order_in_layer` | The place in the group; a higher number is in front |

Both also apply to particles and transparent 3D objects. Solid objects do not need them.

## Engine reference

A sprite is a rectangle of a texture with a pivot, a border for nine-slicing and a size in world units given by its pixels per unit. Sprites are sub-assets of the texture they cut: a texture in sprite mode imports one sub-asset per sprite, and a component, a script or a document names a sprite by that sub-asset's id. The asset part is the draw path its sections 3.3, 3.6 and 5.1 to 5.3, sorting layers and the transparent order its sections 3.4, 3.5 and 5.4, the draw-call bound, its scene and its measurements sections 5.5 and 13, sprite masks and sorting groups section 7, builds, release, streaming and preload section 9, scripts, UI images and the editor section 8.

The code: `engine/assets/include/jage/assets/sprite.hpp` and `engine/assets/src/textures/sprite.cpp` hold the manifest keys' parser, the sprite table, `read_sprite`, the grid and alpha slicers and the rename of an entry; the texture importer (`engine/assets/src/textures/texture_importer.cpp`) runs them; `engine/assets/include/jage/assets/sprite_atlas.hpp` and `engine/assets/src/textures/sprite_atlas.cpp` hold the atlas document, the packer, the blob and the derivation; `engine/editor/src/sprite_commands.cpp` holds `sprite.slice` and `sprite.rename`, `engine/editor/src/sprite_atlas_commands.cpp` the atlas commands; `engine/renderer/src/sprite_commands.cpp` holds `jage sprite`; `engine/renderer/src/sprite_draw.cpp` the renderer's pages and bindings, `engine/renderer/include/jage/renderer/sorting_layers.hpp` and `engine/renderer/src/sorting_layers.cpp` the sorting layers' reader, `engine/renderer/src/transparent_order.cpp` the transparent order, `engine/renderer/include/jage/renderer/sprite_assets.hpp` and `engine/renderer/src/sprite_assets.cpp` the pages as the binders read them and the project binder, `engine/assets/include/jage/assets/sprite_build.hpp` and `engine/assets/src/textures/sprite_build.cpp` a built client's sprite table, `engine/build/src/sprite_stage.cpp` the build's sprite stage, `engine/renderer/tests/scenes/sprite_scene.cpp` the sprite scene and its probe, `engine/shaders/library/renderer/sprite.slang` the program; `csharp/Jage.Runtime/Rendering.cs` holds the C# types and `engine/scripting/bindings/src/render_bindings.cpp` their ABI rows, `engine/ui/src/painter.cpp` draws sprite images and `engine/scripting/bindings/src/ui_bindings.cpp` resolves them, `engine/editor/src/viewport_world.cpp` holds the editor's page reload and picking, `engine/editor/shaders/viewport_ids.slang` the id pass's sprite entries.

## Sprite sub-assets

A texture whose import settings (its manifest entry's `settings`, chapter 10) set `sprite_mode` to `single` or `multiple` gets one sub-asset per sprite:

- **Single:** one sprite over the whole image, named after the file stem: `assets/ui/icon.png` gives the sub-asset `sprite:icon`.
- **Multiple:** one sprite per entry of `sprites`, named `sprite:<name>`.
- **Ids:** a sprite's id derives from the texture's id and the sub-asset name (`AssetId::sub`, chapter 10, "Identity"), so it stays while the texture keeps its id and the sprite its name. A rename keeps it through an alias ("Renames").
- **Lookup:** `assets::read_sprite(db, id, info)` returns the sprite's texture, its `SpriteDef` (name, rect, pivot, border), its pixels per unit and the texture's size. It takes a sprite's id, an alias of one, or the id of a Single texture, which stands for its one sprite. A collider built from a sprite reads this untrimmed rect and the texels through `read_texture_image`.

## The manifest keys

The keys are JAGE's own; a converter writes them from whatever its source holds.

```json
{ "sprite_mode": "multiple", "pixels_per_unit": 32,
  "sprites": [ {"name": "hero_0", "rect": [0, 16, 16, 16]},
               {"name": "panel", "rect": [16, 0, 32, 16], "pivot": [0.5, 0], "border": [4, 4, 4, 4]} ] }
```

| Key | Value | Default |
|---|---|---|
| `sprite_mode` | `none`, `single`, `multiple` | `none` |
| `pixels_per_unit` | number 0.01 to 10 000: texels per world unit | 100 |
| `sprites` | Multiple: `[{name, rect: [x, y, w, h], pivot: [x, y], border: [l, b, r, t]}]` | none |
| `pivot` | Single: `[x, y]` | `[0.5, 0.5]` |
| `border` | Single: `[left, bottom, right, top]` | `[0, 0, 0, 0]` |
| `alpha_dilate` | `true`, `false`: at import, every alpha-0 texel inside a sprite's rect takes the rgb of its nearest texel of alpha above 0 ("Alpha dilation"); alpha stays 0 | `true` |

- **Rects** are in source texels with the origin at the bottom-left corner of the image, width and height at least 1.
- **Pivots** are shares of the rect from its bottom-left corner: `[0.5, 0]` is the middle of the bottom edge. A pivot outside 0 to 1 lies outside the rect; each coordinate lies within -1000 to 1000 (`kMaxPivot`).
- **Names** are 1 to 64 bytes without `#`, `/`, `\`, `:` or control characters (`sprite_name_ok`): `#` separates a path from a sprite name in `jage sprite info` and in pickers. A Single sprite's name is the file stem, so a file stem breaking the rule fails the import.
- **Count:** at most 65 536 sprites per texture (`kMaxSprites`).
- **Borders** are texels from each edge: left, bottom, right, top, each 0 to 65 535.
- **Validation:** the import fails, naming the key (`sprites[1].rect lies outside the 64 x 32 image`), for a rect outside the image, a border wider than its rect (left plus right over the width, bottom plus top over the height), a duplicate name, a name breaking the rule above, more than 65 536 entries, a pivot outside its range, a pixels per unit outside its range, or a key of the wrong type. Names are checked for duplicates through a sorted copy, so a table at the bound reads in n log n. A failed import shows the texture's placeholder and lists the issue (chapter 10).
- **Editing import keys.** Set any key in the table through `asset.settings.set` in the CLI or MCP. For example, `jage edit asset.settings.set --project Game path=icons/coin.png field=sprite_mode value=single` imports the whole image. Use `asset.settings` to see the explicit settings and the effective texture defaults (chapter 10).
- **Defaults of a sprite-mode texture:** `mipmaps` false, `wrap_u` and `wrap_v` `clamp`, `role` `color` (whatever the file name says, so `icon_n.png` is no normal map). Without a `compression` key a sprite-mode texture takes it from its filter: `none` (lossless RGBA8) with `filter_mode` `point`, so the hard texel edges point sampling shows are not smeared by a block format, and the profile's block format otherwise (the same rule as an atlas, "Filter and compression"). An explicit key keeps its value. A texture in `sprite_mode` `none` imports as any other texture.

### Own pictures on a sprite field

A sprite field (tag `sprite`) also takes a picture in `sprite_mode` `none`, by a drop, in its picker, with `property.assign` and with `property.set` and the texture's id: all of them end in `property.set`, which makes the picture a sprite (`set_with_sprites`, `engine/editor/src/sprite_commands.cpp`). The field takes the texture's own id at once, which stands for the sprite of a Single texture, so it does not wait for the import.

- **The settings:** the picture's own, then those of `settings.sprites.new_pictures` that it lacks, and `sprite_mode` `single`. They and the assignment are one undo step, the import runs beside the frame in a window, and one line of subsystem `assets` in the Console names the picture. The result of both commands lists the paths as `made_sprites`.
- **Another user:** the project is searched as `asset.users` does, beside the frame in a window. A picture that a material, another scene or any other file names (a sprite atlas aside) keeps the look an ordinary texture has there: the settings sprite mode would change are written out, as far as the picture has none of its own (`mipmaps` true, `wrap_u` and `wrap_v` `repeat`, `alpha_dilate` false, the `role` its name gives), and its `filter_mode` stays. They join the same undo step when nobody edited meanwhile, and the Console's line names the first user. The same holds when the search could not run.
- **Refused:** a `.hdr` or `.exr` picture, a cube texture, a file of a package, a picture whose import failed, a `multiple` texture without an entry (the message names the Sprite Slicer) and one whose file stem is no sprite's name. Nothing changes then.
- **In Play** the field's value goes back at Stop as every edit of a running game; the picture stays a sprite.

### New pictures

`settings.sprites.new_pictures` of `project.json` is an object of the keys above (and any other import setting of a texture, chapter 10) that a new picture's manifest entry starts with. The walk that finds a source no entry names reads it (`assets::new_picture_settings`), so the editor, `asset.scan` and `jage assets scan` agree; a source that has an entry is never touched. It holds for pictures a sprite may be cut from (`takes_new_picture_settings`): no `.hdr` or `.exr`, a file stem that is a sprite's name, and none whose name says another role than colour, so `hero_n.png` stays a normal map. An object that does not read is named in one warning, and the pictures come in as ordinary textures; `sprites` is refused in it, as a sheet's cuts belong to one picture. Without the key nothing changes. The template `2d` sets it to what its own sprites have (chapter 39).

## The sprite table

The import writes the parsed sprites into its metadata under `sprites`: `{version, mode, pixels_per_unit, entries: [{name, rect, pivot, border}]}`, every field written. `assets::read_sprite_table` reads it back and refuses a table of another version, a mode `none`, more than 65 536 entries, an entry without pivot or border, an empty rect, a border wider than its rect, a pivot outside its range, a name breaking the rule or taken twice, or a Single table of more than one entry. `read_sprite` also refuses a rect that does not lie inside the texture's width and height, so a reader of the texels through it stays inside the image. `write_sprite_import` and `read_sprite_table` are inverses: the fuzz harness `assets_sprite_table` (chapter 01) round-trips every table and every set of keys they accept.

## The import key

Sprite mode adds fields to a texture's import output, and the texture importer's version (`kTextureImporterVersion`, 9) stays as it is, so the textures of every project keep their keys:

- **The hook:** `Importer::key_version` is a function of the import settings and the path. When it returns a number other than 0 the database mixes it and the asset's path into the import key (`assets::import_key`) and records it in the asset's index record (`key_version`, written only when not 0; a built player's index carries it too). The path is in the key because a Single sprite is named after it: two files of the same bytes in sprite mode import apart, so a cache server never hands one the other's sprite names.
- **The texture importer's hook** returns `kSpriteTableVersion` (1) for valid settings in sprite mode and 0 for other valid settings. A malformed `srgb` value sets the high bit so a cached import of that texture picks up the role default (chapter 10). A valid texture without sprite keys therefore has the import key, the intermediate, the metadata and so every derivation key it had before sprite mode, byte for byte: `assets.digest` pins the key (row `texture-keys-without-sprites`, with `texture-keys-with-sprites` beside it).
- **A new table format** steps `kSpriteTableVersion`. A record whose `key_version` differs from what the hook returns for its settings now imports again, the same rule as an importer version, so only the sprite textures import again. A record of an index from before the field reads as 0, which is what the hook returns for a valid texture without sprite keys: it does not import again.

## Renames

`sprite.rename` renames an entry of a Multiple sheet and keeps the old name as an alias of the new one in the texture's manifest entry (`aliases`, chapter 10, "Renamed sub-assets"): the old id resolves to the renamed sprite, so scenes, prefabs and scripts saved against it keep binding, `jage assets scan` lists each document that still uses the old id, and re-pointing it removes the line. A second rename moves the existing aliases to the newest name, so every former id reaches the sprite. A rename to a name an alias holds is refused when that alias reaches another sprite, because references saved against the alias's id would silently move to the renamed one; renaming a sprite back to a former name of its own is allowed and drops that alias (A to B to A leaves the alias B of A). `Database::rename_subasset` makes the settings change and the alias one manifest edit.

## Sprite atlases

An atlas packs the sprites of many textures into one 2D array texture per profile, so sprites of different sheets draw from one texture. It is a document `assets/<path>.spriteatlas.json`:

```json
{ "include": ["sprites/hero", "sprites/props/crate.png"], "exclude": [],
  "max_page_size": 2048, "padding": 2, "extrude": 1, "trim": true,
  "mipmaps": false, "mip_levels": 4, "scale": {"mobile": 0.5} }
```

| Key | Value | Default |
|---|---|---|
| `include`, `exclude` | paths below `assets/`: a texture file, or a folder and everything below it | none |
| `max_page_size` | a power of two 256 to 8192; clamped to the profile's cap (desktop 8192, low, mobile-astc and mobile-etc2 2048, the format table's) | 2048 |
| `padding` | 0 to 16 texels between cells | 2 |
| `extrude` | 0 to `padding / 2` texels of edge replicated outward | 1, or 0 with a padding below 2 |
| `trim` | crop alpha-0 rows and columns of sprites without a border | `true` |
| `mipmaps`, `mip_levels` | mips per cell, 1 to 8 levels | `false`, 4 |
| `scale` | per profile (`desktop`, `low`, `mobile-astc`, `mobile-etc2`, or `mobile` for both mobile profiles, a profile's own key over it): 1, 0.5, 0.25 or 0.125 | 1 |
| `filter_mode` | `point`, `bilinear`, `trilinear` | the members' |
| `compression` | `normal`, `none`, `high`, `low` | from the filter |

- **Members** are the sprites of the included textures in sprite mode, in ascending sprite id; the packer sorts them itself, so the order they come in never changes the bytes. A sprite claimed by two atlases fails both derivations, each naming the other.
- **Import:** the document imports like any JSON document and is checked by `parse_sprite_atlas`; a wrong or unknown key fails the import naming it. It has the sub-asset `layers`, the array texture of a derivation's profile.
- **Errors:** a malformed document, a member that is not 8-bit RGBA (16-bit and floating-point textures), a member whose sRGB differs from the first member's, and more than 256 layers (the GL ES 3.0 minimum of array layers) fail the derivation naming the member or the atlas.

### Filter and compression

- **`filter_mode` absent:** the members' filter when all agree; members that differ give `bilinear` and one warning naming the first two (`sprite.pack` and `jage sprite pack` print it).
- **`compression` absent:** `none` for the point filter (lossless RGBA8 sRGB); otherwise `normal`, the profile's block format: BC7 sRGB on desktop and low, ASTC 6x6 sRGB on mobile-astc, ETC2 RGBA8 sRGB on mobile-etc2.
- **`compression` present:** it wins on every profile (`high` is BC7 and ASTC 4x4, `low` BC7 and ASTC 6x6).
- **Colour space:** members imported linear (`"srgb": false`) take the linear twin of the format (RGBA8, BC7 and ASTC without sRGB decoding), so the GPU reads their texels as they are (`sprite_atlas_encoded_format`).
- **Quality:** the encoders run at the textures' rule: `high` at the high quality, `low` at the fast one, `normal` at the default.

### The packer

`assets::pack_sprite_atlas(input, profile, blob, error)` in `jage_assets` (a STRICT target, chapter 02) works in integers on one thread:

1. **Scale:** each member's untrimmed rect is box-filtered by 2^k for the profile's scale 1 / 2^k (integer averages, rounded); its border shrinks by the same factor and its pixels per unit too, so its world size stays.
2. **Block:** `B` is the least common multiple of the format's block width and height (1 uncompressed, 4 BC and ETC2, 6 ASTC 6x6), `L` the levels (`mip_levels` with `mipmaps`, else 1), `b = B x 2^(L-1)`. Cell sizes and origins are multiples of `b`, so at every level `k` a cell's size and origin are multiples of `B x 2^(L-1-k)` and no block of any level holds texels of two cells. With mips on mobile-astc `b` is 48: mips cost padding there.
3. **Trim** (`trim` true, sprites whose borders are all 0): alpha-0 rows and columns at the rect's edges go; the entry keeps the trimmed rect's offset in the untrimmed one. A fully transparent sprite keeps a 1 x 1 rect.
4. **Cell:** the trimmed size plus `padding`, each side rounded up to a multiple of `b`; the sprite sits `ceil(padding / 2)` texels in from the cell's top-left corner.
5. **Packing:** cells in the order largest side, height, width (each descending), sprite id; MaxRects with the best short side fit and no rotation over the open layers in order (ties: the lowest y, then the lowest x); a new layer opens when none fits. When every cell fits one layer, the layer is the smallest power-of-two square from `b` up that holds them; with more layers each is `min(max_page_size, cap)`.
6. **Texels:** the trimmed rect is copied in, then alpha dilation runs over the whole cell, then `extrude` replicates edge texels outward (corners from corners, with their alpha); the rest of the layer is transparent black.
7. **Mips per cell:** each cell runs through `build_mips` alone (`MipSettings` border and alpha-is-transparency: clamped edges, colour weighted by alpha) and level `k` is written at `origin >> k`; a cell's filter never reads another cell.
8. **Encoding:** each layer through the format table at the resolved compression, one layer after another: a layer's levels are filled, encoded and freed before the next, so memory holds one layer's levels at a time.

A cell larger than a layer fails naming the sprite, the profile and the size. `check_sprite_atlas_profiles` runs that check for every profile, and every derivation that misses the cache and `sprite.pack` call it, so an atlas that fits desktop but not mobile-astc fails on desktop too; a hit skips it, since the key holds every input of the check.

### Alpha dilation

`assets::dilate_alpha`: every alpha-0 texel of a region takes the rgb of its nearest texel of alpha above 0, nearest by Chebyshev distance, then the lowest y, then the lowest x of the source, found by an integer breadth-first sweep (each sweep reaches the texels one step further; among sources arriving in the same sweep the one first in row order wins). Alpha stays 0, so nothing becomes visible; bilinear filtering and mips at a sprite's edge then blend towards its own colour instead of black. The packer runs it per cell; a loose sprite texture runs it per sprite rect at import when `alpha_dilate` is true (its texels outside every rect stay as they are), whatever its pixel format: 8-bit, 16-bit (alpha 0 is the value 0) and floating point (alpha 0 is any alpha not above 0).

### The blob and the derivation

`JAGESPA1`, little-endian, with no time, path or name in it:

- **Header:** magic, format version 1, profile (length-prefixed; empty for a non-block-compressed atlas), filter, compression, mip levels, layer size, layer count, entry count.
- **Entries** in ascending sprite id: sprite id (u64); layer; x, y, width, height (the trimmed rect in layer texels, origin top-left); trim x, y (the trimmed rect's offset in the untrimmed one, origin bottom-left like a sprite's rect); untrimmed width and height; border left, bottom, right, top (all u16); pivot x and y and pixels per unit (f32).
- **Layers:** each a length-prefixed `JAGETEX3` texture (chapter 10) of the layer size and the mip levels.

`deserialize_sprite_atlas` accepts an empty profile only when `compression` is `none` (refusing an empty profile on a compressed atlas and any unknown non-empty profile outside `desktop`, `low`, `mobile-astc` and `mobile-etc2`), and refuses a layer size that is no power of two, entries out of order, a rect past its layer or past its untrimmed size, borders wider than the untrimmed size, more than 256 layers, layers whose size or levels disagree with the header, a layer format other than the one the header's profile and compression give in the layer's colour space, and layers of different colour spaces (`sprite_atlas_matches_profile` checks an atlas blob against a requested profile). `derive_sprite_atlas(db, path, profile, blob, error)` collects the members (`collect_sprite_atlas`) and, on a cache miss, checks every profile and packs through the project's derivation cache. Its key (`sprite_atlas_key`) is relaxed (`DerivationCache::relaxed_key`, chapter 10) and holds the document's bytes; per member texture its source hash, manifest settings, sprite table, importer version and `key_version`, so a member that imports again with another output derives the atlas again; for a block-compressed atlas the profile, or for an uncompressed atlas (`compression` `none`) the resolved `scale_shift` without the profile name (format-neutral key); the profile's layer cap; the resolved format with the members' colour space; the texture encoder version and the packer version (`kSpriteAtlasPackerVersion`); for ASTC the encoder's release, and for ETC2 its version (`kEtc2EncoderVersion`).

## Animated sprite sheets

Import the sheet in Multiple mode and name each sprite (chapter 10). Place a `SpriteAnimator` and `SpriteRenderer` on the character. Each child with `SpriteFrame2D` names a clip, index, duration in simulation ticks and sprite sub-asset. For a shared sheet put those children below a library entity and set the animator's `library` reference. Only enabled direct frame children are read. Use the same pixels per unit and pivot across the sheet to keep the feet planted.

For a three-pose swing at 60 ticks per second, set these four rows. The sprite column gives the name to pick from the sheet.

| clip | index | ticks | sprite | marker | next |
|---|---:|---:|---|---|---|
| idle | 0 | 8 | standing | | |
| strike | 0 | 4 | windup | | |
| strike | 1 | 2 | contact | hit | |
| strike | 2 | 5 | recovery | | idle |

Set `clip` for the starting state. An empty name chooses the first in name order. Each fixed step, `sprite.flipbooks` in LateSimulation at order -500 consumes `request` before advancing. Requesting the same name restarts it. An unknown request leaves the current state running. Entering a state resets the cursor and resumes playback. Write `playing = false` to pause. On the tick after its final frame a clip loops, enters `next`, or stops on its last sprite when `hold` is set. For the table above, request strike on tick 1 to get the hit on tick 5 and idle on tick 12. Interrupt it by requesting idle on tick 5 and the hit never fires.

A nonempty marker writes `SpriteAnimator.marker` for its entry tick only, and increments `serial`. Read it after the system or at the start of the next simulation step. `sprite_events(world)` returns that tick's SpriteFrameEvent rows sorted by actor id, without consuming them. The animation cursor and event counter are component data. Each animator has its own time and state even when actors share frames.

The C++ surface in `jage/renderer/flipbook.hpp` derives a Flipbook from the frame rows, sorted by clip name then index. Its hash includes each name, index, duration, sprite id, marker, transition and hold bit. Hierarchy order and entity ids do not enter it. Indices may have gaps. Duplicate indices in one clip, missing sprites or names, zero durations, duration overflow, transitions before the end, a missing destination or a simultaneous hold and transition fail derivation. The system reports a broken library once per reason, and a paused animator writes nothing. The system derives each distinct library once per step. The profiler zone is `sprite.flipbooks`. The `renderer/flipbook` probe checks the displayed sprite and entry event. The editor uses the same sampler (chapter 14, "Clip preview").

## Drawing sprites

`SpriteRenderer` (chapter 15, "Components") draws a sprite as a quad through the instance store: one `GpuInstance` record per sprite, one instanced draw per bucket of equal material, page and mesh. The draw happens in the forward pass's transparent part. Sprites test depth with `LessEqual`, write no depth, take no fog, and stay out of the prepass, the shadow views and the occluders.

| Field | Meaning | Default |
|---|---|---|
| `sprite` | a sprite sub-asset, an alias of one, or a Single texture's own id (tag `sprite`) | none |
| `color` | tint, sRGB as authored with alpha linear; the record holds it linear | white |
| `flip_x`, `flip_y` | mirror about the pivot (the record's negative determinant; the program draws both faces) | false |
| `draw_mode` | Simple (the sprite's own size), Sliced, Tiled | Simple |
| `size` | Sliced and Tiled: the drawn size in units | 1, 1 |
| `sorting_layer`, `order_in_layer`, `sort_point` | the transparent order's keys | 0, 0, Center |
| `mask_interaction` | None, VisibleInsideMask, VisibleOutsideMask | None |
| `material` | a `JAGE/Sprite-Unlit` material; none draws the built-in one | none |
| `layers` | render layer mask | 1 |

- **An entity with a `MeshRenderer` and a `SpriteRenderer`** draws the `MeshRenderer`; the renderer reports it once per entity and world.
- **Per-sprite values** go through `RendererUserValue`; a `MaterialOverride` on a sprite entity is ignored and reported once per entity and world.
- **Unbound sprites:** a row whose sprite id the renderer has no binding for is withheld (`ExtractStats::withheld`): it draws nothing until the id binds, and a binding rebuilds the sprite chunks in the next extract.

### Parallax and pixel placement

Add `Parallax2D` to a sprite, mask or parent. The nearest component wins. For each axis the rendered corner is the world corner plus `(eye - origin) * (1 - factor)`. Use a factor of zero for a sky fixed to the view, 0.5 for hills moving at half speed, one for the playfield and more than one for foreground scenery. Regular cameras ignore the component.

A pixel camera snaps the resulting corner of the trimmed quad, including flips and the pivot offset, to a source pixel boundary. Odd reference dimensions need a half-pixel offset from the world origin on that axis. Both the culling bounds and the draw record use the adjusted positions. The profiler zones are `sprite-layers-2d` and `sprite-placement-2d`. The `renderer/sprites` probe checks nine frames of fractional motion in a 301 by 203 target against the expected coverage of a 16 by 16 square on a half-speed layer.

### Pages and bindings

A page is the texture sprites sample: an atlas's 2D array texture (one per atlas and profile) or the 2D texture of a loose or runtime sprite.

- `Renderer::add_sprite_page(page, texture_key, array)` gives the page an internal property block that sets `_BaseMap` to the texture and `_SpriteArray` to its kind (the material feature `kFeatureSpriteArray`). Every material a sprite draws with derives per page through `resolve_material_override`, so the texture index and the array-or-2D branch are uniform per draw.
- `Renderer::bind_sprite(id, SpriteBinding, owner)` places a sprite in its page for an `AssetOwner` (section "Builds, release, streaming and preload"): layer, trimmed rect (page texels, origin top-left), page size, trim offset, untrimmed size, border, pivot and pixels per unit. `sprite_binding(id)` reads it back; `unbind_sprite` drops it.
- **Projects:** `bind_sprite_asset(renderer, db, id, error, profile, owner)` binds a sprite, an atlas id or a Single texture's id: a built client's from its sprite table (section "Builds, release, streaming and preload"), a loose project's derived now. An atlas member binds the atlas's derivation of the profile (`derive_sprite_atlas`) as one page under the key `sprite-atlas:<atlas id>:<profile>:<content>`, its layers uploaded with `TextureStore::add_encoded_array` (whole blocks where the device samples the format, decoded levels otherwise, the atlas's filter and clamped edges), and every member of the atlas binds with it. An atlas with more layers than the device's `Capabilities::max_texture_layers` fails naming both counts; the packer's cap of 256 is the GL ES 3.0 minimum, so a conforming device takes every atlas. A loose sprite binds its texture's derivation of its own import settings as a 2D page under the key `sprite-texture:<texture id>:<content>`, with the rect in source texels; a profile without block formats (mobile) uploads the import's image instead. A Single texture's own id binds to its one sprite. The scene binder (`bind_project_assets`, chapter 15) binds every `SpriteRenderer`'s sprite this way with its material, so `jage play` and a built player draw a scene's sprites from its first frame.
- **Import settings:** the renderer reads a texture's effective import settings (`assets::texture_effective_settings`), the ones its import ran under. A sprite texture therefore binds without mips, with clamped edges and, under point filtering, uncompressed, though its manifest entry names none of it.
- **Runtime sprites:** `Renderer::create_sprite(texture_key, rect, pivot, pixels_per_unit, border)` makes a sprite over any texture the store holds (a runtime texture, a render texture or a bound asset texture), its rect in texels from the bottom-left corner; it returns a runtime id, 0 when the key names no texture or the rect leaves it. `destroy_sprite` frees the sprite, its page and its block. A runtime sprite owns no asset: no release frees it, only `destroy_sprite`. Over a render texture it shows what the texture last held, so a texture panel (a UI document drawn into a render texture, chapter 13) shown by a `SpriteRenderer` is text in the world that sorts by that renderer's `sorting_layer` and `order_in_layer` (test `renderer.spritesgpu` `a_runtime_sprite_over_a_render_texture_sorts_as_world_text`). On texture slots the page's material reads a render, drawable runtime or storage texture through an alias in its own window, as it reads an atlas page (chapter 15, "Texture windows"). C#'s `Sprite.Create` makes one ("Scripts").

### Extraction and the record

The extractor visits `SpriteRenderer` with `Transform`, and with `AffineTransform` without `Transform`, both without `MeshRenderer`, after the mesh renderers. A chunk's entry versions `LocalToWorld`, `SpriteRenderer`, the enabled bits, `RendererUserValue` and the renderer's sprite bindings. Each sprite row gives one `ExtractedInstance` (the built-in quad for Simple, the built-in 4 x 4 grid for Sliced and Tiled, the material, the page's block, the layers) and one `SpriteExtract` beside it in `Extractor::sprites`, which `ExtractedInstance::sprite_entry` indexes (1-based). The quad's world is

`L2W x S(flip_x ? -1 : 1, flip_y ? -1 : 1, 1) x T(-pivot.x x s.x + trim.x, -pivot.y x s.y + trim.y, 0) x S(t.x, t.y, 1)`

with `s` the untrimmed size and `t` the trimmed size in units (Simple; `size` for Sliced and Tiled, which are never trimmed) and `trim` the trim offset in units, so culling, the bounds and the id pass see the drawn rect.

`store_record` writes the sixteen sprite words into the bytes of `world_inverse_transpose`, copied as `uint32`, and sets `kInstanceSprite` (`0x08u`). Both origin passes move the world of such a record and leave its words. A still sprite writes no record and uploads 0 bytes; a recoloured one writes its one record of 240 bytes.

### Sprite words

All words are `uint32`, read raw and decoded by integer arithmetic (`float(u) / 65535.0`), never through `asfloat`:

| Word | Bits | Content |
|---|---|---|
| 0 | 0-15, 16-31 | rect x, y in page texels (trimmed, origin top-left) |
| 1 | 0-15, 16-31 | rect width, height |
| 2 | 0-15, 16-31 | page width, height |
| 3 | 0-15; 16-17; 18-19; 24-31 | layer; draw mode; mask interaction; sorting layer rank |
| 4 | 0-15, 16-31 | colour r, g (unorm16, linear) |
| 5 | 0-15, 16-31 | colour b, a |
| 6 | 0-15, 16-31 | border left, bottom (texels) |
| 7 | 0-15, 16-31 | border right, top |
| 8 | 0-15, 16-31 | Sliced and Tiled: the left and bottom borders' shares of the drawn size (unorm16) |
| 9 | 0-15, 16-31 | Sliced and Tiled: the right and top borders' shares |
| 10 | | Tiled: the centre's repeats along x, unsigned 16.16 fixed point |
| 11 | | Tiled: the centre's repeats along y |
| 12 | 0-15 | a sprite mask's alpha cutoff (unorm16); 0 for sprites |
| 13 to 15 | | 0 |

### Sliced and Tiled

A sprite with a border (`border` of its sprite table entry, in texels) draws in three columns and three rows when its `draw_mode` is Sliced or Tiled, at `size` units whatever its own size:

- **Borders** keep their size in units (texels over pixels per unit). Two borders of one axis wider than `size` together shrink in proportion until they meet and leave no centre. Their shares of the drawn size go to words 8 and 9.
- **Sliced** stretches the centre and the edge strips to fill the rest.
- **Tiled** (Unity's Continuous) repeats the centre at its own size, `(size - borders) / (centre texels / pixels per unit)` times per axis (words 10 and 11), the last tile cut where the size ends. The four edge strips repeat along their long axis with the centre's count; the corners draw once.
- **Mesh:** the built-in grid (`Renderer::kSpriteGridMeshId`, `jage/sprite-grid`): 4 x 4 vertices at 0, 1/3, 2/3 and 1 of the unit quad, so culling, the bounds and the id pass see the drawn rect. `sprite_vertex` moves the inner lines to the borders' shares and gives each vertex its texel position from the rect's bottom-left corner (`SpriteVertex::cell`): for Tiled unwrapped, the centre spanning its repeats.
- **Sampling:** `fsSprite` folds Tiled's unwrapped position into the centre, inset by half a texel, so a tile edge never filters in a border's texels, and samples with the unwrapped uv's derivatives (`SampleGrad`), so a tile edge keeps the mip level of its neighbours: no seam. The half-texel inset keeps border texels out only at full resolution (level 0): a minified Tiled sprite samples smaller levels, whose texels at a tile edge already mix the border's colour in. Every mode clamps to the rect inset by half a texel as Simple does; `fsSprite` takes the rect's size in texels exactly from word 1 (`SpriteVertex::rect_texels`), so a centre of one texel tiles too.
- **Runs:** Simple draws the quad and the other two the grid, so a run (below) holds Simple sprites or Sliced and Tiled ones.
- **Trim:** a sprite with a border is never trimmed (the packer trims only sprites whose borders are all 0); a trimmed sprite drawn Sliced or Tiled stretches its trimmed rect.

### The program and the material

`sprite.slang` holds `vsSprite` and `fsSprite`, program 18 (`Renderer::kSpriteProgram`), and `vsSpriteMask` and `fsSpriteMask`, program 19 (`Renderer::kSpriteMaskProgram`, "Sprite masks"; `kMaterialPrograms` 20), with no depth-normals or shadow entry. Its public functions are the interface a lit sprite program builds on:

- `sprite_words(entry)`: the record's words 16 to 31, read raw through `instance_words`.
- `sprite_vertex(entry, grid_uv)` returns a `SpriteVertex`: the clip position, the page uv (Tiled: unwrapped), the layer, the record's flags, the position in the quad (0 to 1; Sliced and Tiled with the grid's inner lines moved), the linear colour, the world position, the world axes as rows (`world_axes[0]` the world matrix's x axis, its first column), the x axis negated when the record carries `kInstanceNegativeDet` (the tangent frame; a sprite record has no inverse transpose), the sorting layer's rank, the rect in page uv and the page size, the rect's size in texels, the draw mode, the texel position from the rect's bottom-left corner (`cell`), the border in texels and Tiled's repeats.

`fsSprite` folds a Tiled position into the centre (above), clamps the uv to the rect inset by half a texel, samples the page with the unwrapped uv's derivatives (the array layer or the 2D texture by `kFeatureSpriteArray`), multiplies by the sprite's colour and `_BaseColor`, and writes rgb `blend_output(colour x pre-exposure)`: exposed once, no fog, a Multiply blend's colour a factor (chapter 15, "Where pre-exposure applies", row Sprites). Alpha is the product. The blend factors per mode, colour then alpha: Alpha SrcAlpha, OneMinusSrcAlpha and One, OneMinusSrcAlpha; Premultiply One, OneMinusSrcAlpha and One, OneMinusSrcAlpha; Additive SrcAlpha, One and One, One; Multiply DstColor, Zero and Zero, One. Alpha and Premultiply keep a transparent render texture's coverage.

`JAGE/Sprite-Unlit` is a material shader of the Surface family: `_BaseMap`, `_BaseColor` and `_Blend` (Alpha, Premultiply, Additive, Multiply) apply; it is always transparent and two-sided, at queue 3000 unless the material sets one. A `SpriteRenderer` whose material is of another shader draws with the built-in material, reported once per material and world.

### Picker and probe

- **Picker:** an asset field of tag `sprite` (`SpriteAssetTag`) lists every sprite sub-asset of the project as `<path>#<name>`, and a Single texture by its path, sorted by label.
- **Probe:** `renderer/sprites` (`jage test-scene --headless`) renders the sprite scene (`build_sprite_scene`): a red atlas sprite, a trimmed and flipped blue one, a green runtime sprite and a grey Multiply sprite over the red one, and checks each sample's colour and four visible renderers; `renderer/sprites-low-profile` compiles `vsSprite`, `fsSprite`, `vsSpriteMask` and `fsSpriteMask` to SPIR-V in the `low` profile, clean and uniform; the GL ES texture slots of `fsSprite` and `fsSpriteMask` are rows of `shaders.gles` (chapter 07).

## Sorting layers

A project lists its sorting layers in `project.json` under `settings.sprites`:

```json
{ "sorting_layers": [ {"id": 0, "name": "Default"}, {"id": 1, "name": "Foreground"} ], "next_sorting_layer_id": 2,
  "transparency_sort": "default", "transparency_sort_axis": [0, 1, 0] }
```

- **Order:** the list is the draw order. A layer's rank is its index; a layer drawn later draws over the ones before it.
- **Default:** id 0, named `Default`, is always listed. It can move, and it keeps its name and its place in the list.
- **Ids:** whole numbers 0 to 4294967295, each once, never reused. `next_sorting_layer_id` is the table's high-water mark: the id the next added layer takes, then one more. The reader takes it as at least the largest listed id plus one (absent, exactly that), so a layer added after the highest one was removed gets a new id, and the renderers that still name the removed id keep drawing as Default instead of moving into the new layer. Once every id up to 4294967295 was given, `sorting_layers.add` is refused. Names are 1 to 64 bytes without control characters, each once. A project has at most 255 layers.
- **Unknown ids:** a renderer that names an id the list does not hold (a removed layer) draws as Default. The renderer reports it once per world and id.
- **`transparency_sort`:** the one metric every transparent unit of a camera sorts by, larger first: `default` and `orthographic` the view-space depth (a 3D bucket's mean of its instances' depths, as before sorting layers), `perspective` the distance to the camera, `custom_axis` the dot product of the point with `transparency_sort_axis` (a 3D bucket's point is its instances' mean centre). `default` takes the depth under a perspective camera too: 2D and 3D units share one metric, and the 3D buckets' is the view depth.
- **Reader:** `renderer::parse_sprite_settings` (fuzzed as `renderer_sprite_settings`) names the key that does not read; `project_sprite_settings` gives the defaults and one line for a project whose section does not read. `Renderer::set_sprite_settings` takes them: the player at start (`engine/player/src/host.cpp`), the editor's scene view (again whenever a `sorting_layers` command changes them, `Session::sprite_settings_revision`), `jage render` and the scene render command. A changed table orders the next frame and rewrites the sprites' records, whose word 3 holds the rank.

## The transparent order

`MeshRenderer`, `ParticleRenderer`, `SpriteRenderer`, `ProceduralDraw` and `DrawParams` carry `sorting_layer` (a layer id) and `order_in_layer` (-32768 to 32767). They act on transparent materials; opaque draws keep their state order. `MeshRenderer::sort_key` is gone (schema version 3; the migration from version 2 drops it): `order_in_layer` is the one tiebreak a game sets. Water is a `MeshRenderer` material and takes the fields from it. A `WorldText` sorts by its own layer and order, then by the distance to the centre of its letters with its sort bias added. Screen documents compose after the frame by their `sorting_order` and are not in this order. The inspector shows a sorting layer field (schema attribute `choices("sorting_layers")`) as a dropdown of the project's layers in rank order, valued by id; an id the list does not hold stays visible as itself.

`Renderer::order_transparents` runs before the camera's buckets are sorted. It gives every transparent unit a key and the buckets a place (`Bucket::transparent_seq`); `bucket_draws_before` and its texture-slot twin compare transparents by that place alone. The units are the camera's sprite entries (one each), its transparent store buckets (one per cull key: a transparent material's camera key carries the interned sorting layer, order and group, `CullCameraKey::sort_group`), its procedural draws (particles and trails) and its indirect draws. A unit's key, compared field by field:

| Field | Value |
|---|---|
| rank | the sorting layer's rank (an unknown id: Default's) |
| order | `order_in_layer` + 32768 |
| phase | 1 for units; a sprite mask's events take 0 (a group's head), 2 (after the units of a range key) or 3 (a group's tail), "Sprite masks" |
| event | 0 a mask's push, 1 a drawn unit or a sorting group, 2 a mask's pop: at one key a push comes before a pop |
| queue | the material's render queue |
| depth | the metric's value, larger first; a sprite's measured at its sort point (its centre or its pivot) and rounded to steps of 2^-10 units, a 3D unit's as it was |
| material, page, mesh | a sprite's material id, atlas id (or its loose or runtime page's id) and mesh id; 0 for 3D units |
| stencil | a sprite's mask interaction |
| class, value | 0 a store bucket and its key's place, 1 a procedural draw and its index, 2 an indirect draw and its index, 3 an entity unit (a sprite, a mask's event or a sorting group) and its entity id |

Each unit is in one list: the camera's root list or a sorting group's ("Sorting groups"); class, event and value are unique within a list (a mask's push and pop differ in event, and an entity that is a group and a sprite puts the group in its parent's list and the sprite in its own), so any sort gives one order, and the same scene gives the same order for one job worker and for four. The depth is the float metric's bits after `+ 0.0f` in an order that matches the floats', so -0 and +0 are one depth. The renderer is a RELAXED target (chapter 02, "Floating point"): the order is deterministic per machine and may differ between arm64 and x86-64 where two units' depths round apart.

- **Today's order kept:** with every transparent at Default, order 0 and in no group, the key of a 3D unit reduces to (queue, depth, class, value): store buckets by their keys' places, then procedural and indirect draws in the order they were added at equal queue and depth. That is the order before sorting layers.
- **A key's place** (`CullState::camera_places`) is the first store slot that draws the key, then the level and variant within that renderer. It is the order in which tables made from nothing number their keys, but it does not read the number: a key made again after its material changed may take any free number, and two draws of one depth keep their order.
- **Rounding:** sprites at z = 0 under a parent turned about y, or composed through several parents, differ in the last bits of their depth. Rounded to steps of 2^-10 units, such depths usually share one value, and their page and material decide; two depths that straddle the middle between two steps still round apart. Above 8192 units from the camera a float's own step is 2^-10 or coarser, so rounding merges nothing there and the depths compare as the floats do.
- **NaN:** a depth that is not a number (a NaN position) takes one fixed value above every number, so it draws first in its (rank, order, queue) on every machine, whatever sign the arithmetic gave it.
- **Runs:** after the sort, consecutive sprites of one material, page, mesh and mask interaction draw as one instanced draw (a run bucket, `Bucket::sort_class` 3), whatever their layer, order, depth or sorting group, so a Y-sorted game of one atlas keeps its batches; a flipped sprite joins the run, since the program draws both faces. A 3D bucket stays one draw. An instanced draw rasterises its instances in order, so a run keeps the emitted order. `Renderer::sprite_draws()` counts the last frame's runs.
- **Run breaks:** `Renderer::set_sprite_run_break(SpriteRunBreak::Rank)` breaks runs where the rank changes, for a pass that works per sorting layer (lit sprites); the default is `None`.
- **Re-packing** an atlas changes layers, not the atlas id, so it keeps the order.
- **Cull keys:** a transparent 3D renderer's sorting layer and order split its camera keys (`CullCameraKey::sort_group`); a sprite's do not, since every sprite is a unit of its own. The first kind that needs a sorting group interns it. When the last such kind drops its keys, it gives the group number back for the next order (chapter 15, "Cull stage"). Group zero stays for the default order. `Renderer::cull_lists` lists each sprite under its own camera key, one block per key, although a run draws under its first sprite's key.
- **Unique without the extract:** a sprite entry whose extract row is not found (a slot the extract did not visit this frame) keys by its slot's entity, else by its slot, so the tie stays unique.

## The draw-call bound

Sprite draws are runs: 1 + the number of adjacent changes of (material, page, mesh, mask interaction) between consecutive sprites in the emitted order, plus the 3D buckets between them. One atlas and one material draw every stretch of sprites that no 3D transparent interrupts as one instanced draw, at any depth and on any layer, so a Y-sorted game keeps its batches; loose sprites break runs at every texture change.

- **Statistics:** `RenderStats::sprites` (the camera's visible sprites and masks) and `RenderStats::sprite_draws` (the sprites' runs, as `Renderer::sprite_draws()`); `store_stats_json` gives them as `sprites` and `sprite_draws`. `Renderer::mask_draws()` counts the last frame's runs of mask events.
- **Profiler:** the zone `sprite-sort` holds `order_transparents` (every transparent unit keyed, sorted and emitted). It sits in the frame's part `sort-args`, after `cull-camera`, since the order needs the procedural and indirect draws, which are made after the camera's lists. The counters `sprites` and `sprite-draws` (subsystem renderer) report the statistics per frame.
- **The scene:** `build_sprite_bound_scene(renderer, world, SpriteBoundOptions, out, error)` (`engine/renderer/tests/scenes/sprite_scene.cpp`): `count` sprites (10 000) over `images` generated one-colour images (800) of `size_px` texels (120), packed lossless and point-filtered with padding 2 into `atlases` atlases (1; at 120 texels 16 cells of 122 a layer of 512, 50 layers), on `sorting_layers` layers (2: Default and `Layer 1`) taken in turn at orders 0 and 1, every third flipped in x, on a square grid half a unit apart at z = 0 under an orthographic camera that frames the grid of max(`count`, `frame_count`) sprites (`frame_count` 0: the grid itself).
- **The acceptance** (`renderer.spritesgpu` `ten_thousand_sprites_in_fifty_layers_draw_in_one_draw`): the scene at 320 x 320 draws its 10 000 sprites in exactly 1 sprite draw, in 2 with `SpriteRunBreak::Rank`, in 1 under `custom_axis` (0, 1, 0), and matches the reference `sprites-10k` of the backend (`engine/renderer/tests/ref`, through `jage::test::load_reference`). Metal, D3D12, Vulkan and GL ES each have their file in the tree (`sprites-10k.rgba`, `.d3d12.rgba`, `.vulkan.rgba`, `.gles.rgba`; the D3D12 one is written on the software adapter, `JAGE_D3D12_SOFTWARE=1`, as the Windows VM renders, the Vulkan one on lavapipe, the GL one on llvmpipe under `JAGE_RHI_DEVICE_CLASS=gl31`), written by a run with `JAGE_WRITE_REFERENCES=1`, and a missing one fails the test (a missing GL file skips the comparison, as for every GL stem). Both GL classes read the one GL file: gl31 byte for byte, gl30 within the test's four levels.
- **`jage-dev render sprites --out <png> [--size WxH] [--write-ref]`** renders the scene, prints the sprites, their draws and the atlas layers, and with `--write-ref` writes the backend's `sprites-10k` (at 320 x 320 only).

### The bench scene

`renderer/sprites` (`jage bench run renderer/sprites [--param <name>=<value>]...`; defaults 600 steps after 30 warm-up at 1280 x 720) steps the draw-bound scene through `run_bench_frames` with `frame_count` 10 000: the camera stays where it frames 10 000 sprites (about 14 x 14 pixels a sprite at 1280 x 720), so a sprite covers the same pixels at any `count` and the GPU cost per 1 000 includes its fill. Parameters: `count` (10000, 1 to 1 000 000), `atlases` (1, 1 to 800), `layers` (2, sorting layers, 1 to 255), `moving` (0; 1 moves every sprite each step, so every record is written again), `size_px` (120, 4 to 510; layers of 512 up to 254, of 2048 from 255, so 800 images fit one atlas at every size; a scene that would need more than 256 layers in one atlas is refused with the layers it needs), `mode` (`simple`, `sliced`, `tiled`: 1.5 x 1 units with borders of an eighth of the image), `sort` (`default`, `custom_axis` along (0, 1, 0)), `masks` (0; masks two units wide of the first image spread over the grid, mask m covering order 0 of sorting layer m mod `layers` from order 1 of the layer before, so the ranges never overlap, and every fourth sprite drawn inside them; more than 15 masks on one layer drop the rest with a Warning each frame, so the row of 50 masks runs with `layers=4`) and `groups` (0; sorting groups at the origin, each the parent of every `groups`-th sprite, at orders 0 to 2 in turn). Per step it reports the counters `sprites`, `sprite_draws`, `mask_draws` and `store_bytes`; the record carries the CPU zones (`sprite-sort`, `cull-camera`) and the GPU pass times (`forward`) as every bench record does, and the fact `atlas_layers`. The cost per 1 000 sprites is (cost at 10 000 minus cost at 1 000) / 9 over the medians of three runs per case; the rows per 1 000 sprites measured on the M5 Pro Mac mini are with the commit they were measured on.

## Sprite masks

A `SpriteMask` writes its sprite's shape into the stencil, and a `SpriteRenderer` whose `mask_interaction` is VisibleInsideMask or VisibleOutsideMask draws only inside or only outside the masks open where it draws.

| Field | Meaning | Default |
|---|---|---|
| `sprite` | the sprite whose alpha is the mask (tag `sprite`) | none |
| `alpha_cutoff` | texels of alpha below it are outside the mask (0 to 1) | 0.2 |
| `custom_range` | false: the mask covers its sorting group, or every unit of the camera; true: the range below | false |
| `front_sorting_layer`, `front_order` | the range's front key, inclusive | 0, 0 |
| `back_sorting_layer`, `back_order` | the range's back key, exclusive | 0, 0 |
| `sort_point` | the point its depth is measured at | Center |
| `layers` | render layer mask | 1 |

A mask is extracted as a Simple sprite of its sprite (its own quad, page and words, the cutoff in word 12) and drawn with the built-in material `JAGE/Sprite-Mask` (`Renderer::kSpriteMaskMaterialId`): program 19, `vsSpriteMask` (the sprite's vertex stage, which also reads the record's last four words for the cutoff; `vsSprite` reads no cutoff) and `fsSpriteMask`, which discards a texel whose alpha times the colour's is below the cutoff and writes no colour (blend Zero, One), no depth, no velocity, with the depth test Always. An entity with a `MeshRenderer` or a `SpriteRenderer` draws that instead of its mask, and the renderer reports it once per entity and world ("a SpriteMask beside a renderer masks nothing", `Extractor::mask_beside_renderer`).

- **Bits:** sprite masks own stencil bits 0x0F; 0xF0 are a material's. A mask draws twice: its push (compare Always, pass IncWrap) and its pop (compare Always, pass DecWrap), both with read and write masks 0x0F, so a pop undoes its push exactly and never touches 0xF0. A sprite inside draws with compare LessEqual and reference 1 (1 <= s & 0x0F), outside with Equal and reference 0, read mask 0x0F and write mask 0 (`sprite_mask_stencil`, `sprite_interaction_stencil`).
- **Depth:** push and pop draw the same vertices with the same discard and the depth test Always, so they cover the same samples whatever was drawn between them: a transparent that writes depth inside the range (JAGE/Water) cannot make the pop fail. The masked sprites test depth as every sprite does.
- **Ranges:** without `custom_range` the push is the first unit of the mask's list (phase 0 at the lowest key) and the pop its last (phase 3 at the highest), so the mask covers its sorting group, or at the root every transparent unit of the camera. With it the push comes after the units of the back key (back rank and order, phase value 2) and the pop after those of the front key (phase value 2), so the units after the back key up to the front key are masked. A front key that is not above the back key emits no event and is one Warning per mask and world ("empty or inverted range"). Push and pop come from one visible mask, so both draw or neither does. The forward pass keeps that rule for pipelines too: it draws a push only when the pop's pipeline is ready as well, and a pop only with its push's, so while either is still made off the frame (chapter 15, "Pipelines off the frame") or the device refused it, neither event draws and no frame leaves the plane changed.
- **Count bound:** in the emitted order at most 15 masks are open at once (pushes minus pops). The push that would open a sixteenth is dropped with its pop, with one Warning per frame and camera, so the low bits never pass 15 and a wrap never changes what an interaction reads.
- **Runs:** consecutive pushes of one page and material draw as one instanced draw, consecutive pops likewise: fifty masks of one range draw in two draws (of which the bound keeps fifteen open). The events' buckets carry `Bucket::sprite_stencil` 1 or 2 and `id_skip`; a sprite run with an interaction carries 3.
- **Materials that share the bits:** while a camera draws a mask or a sprite with a mask interaction, a material whose stencil read or write mask overlaps 0x0F draws with both masks cut to 0xF0 (`stencil_outside_sprite_masks`, over the fields of `unpack_material_stencil`; its compare, operations and reference unchanged; a state that then writes nothing and compares Always is no stencil state), and the renderer reports it once per material: "sprite masks own stencil bits 0x0F". A material author keeps to 0xF0.
- **The stencil target:** masks need the `D32FloatS8` scene depth of chapter 15 ("Stencil and after-depth-copy opaques"). `project_uses_stencil` also scans the project's `scenes/` and `prefabs/` for a `SpriteMask` or a sprite with an interaction, so a loose project and a built game turn it on; the editor turns it on (`enable_stencil_for_editor`) when the document it binds has one (`document_uses_sprite_masks`). Without a target masks draw nothing, every sprite draws as without an interaction, and the renderer says so once per run. With a target and no mask, a sprite inside draws nothing and one outside everything.
- **Memory:** the stencil plane (chapter 15: Metal +2.23 MiB at 1920 x 1080, 1x MSAA); a mask's record is a sprite's 240 bytes and its entry is twice in the camera's list.
- **The scene:** `build_sprite_mask_scene(renderer, world, out, error)` (`engine/renderer/tests/scenes/sprite_scene.cpp`): a disc mask of the range (Default 0, Default 2], a red sprite inside it and a blue one outside it at order 1, a green one inside it at order 3 (past the range, so hidden) and a plain green one at order 3. `jage-dev render sprite-masks --out <png> [--size WxH] [--write-ref]` renders it at 128 x 128, prints the sprites, their draws and the mask draws, and with `--write-ref` writes the backend's `sprite-masks` reference; the probe `renderer/sprite-masks` (`jage test-scene --headless`) checks the red disc, the blue around it, the plain green, the clear colour and two mask draws.

## Sorting groups

A `SortingGroup` makes its entity's subtree one unit of the transparent order: the renderers below it sort among themselves and draw together where the group sorts.

| Field | Meaning | Default |
|---|---|---|
| `sorting_layer`, `order_in_layer` | the group's key as one unit | 0, 0 |
| `sort_at_root` | the group sorts in the camera's root list, not in an enclosing group's | false |

- **Membership:** a renderer (a sprite, a mask, a `MeshRenderer` with a transparent material, a particle system's draws through `ProceduralDraw::entity`, or `ProceduralDraw::sorting_group_entity` when its source names one) belongs to the nearest enabled `SortingGroup` on its entity or an ancestor. A group's parent is its nearest enabled ancestor group, or the root with `sort_at_root`.
- **The table:** the extract keeps the enabled groups by entity id (`Extractor::sorting_groups`, `ExtractedInstance::sorting_group` 1-based) and every entity below one to its group (`sorting_group_of`). It makes them again when a `SortingGroup` column or a `Parent` column of the world changed since the last extract (its change version, its rows or its chunk), and rebuilds the instances of only the chunks that hold an entity whose group changed (another group, or its group at another place in the table), so a plain node moved from one group to another takes its renderers along in the next frame and every other chunk keeps its extract; a group's key is read from the table each frame. A group's position is read each frame and moves with the render origin (`kRenderOriginGrid`, 1024 units) as the sprites' points do.
- **Order:** a group is one unit of its parent's list with the key (its rank, its order, phase 1, event 1, queue 3000, its entity's position measured by the camera's metric and rounded as a sprite's, no material, page or mesh, class 3, its entity id). Emission walks the root list and draws a group's own list where the group's unit stands; nesting is walked with a stack, not recursion.
- **3D members:** a transparent material's camera keys split by the group as by layer and order (`CullCameraKey::sort_group`, the interned (layer, order, group entity)), so a store bucket holds the members of one group.
- **Batching:** runs merge across group boundaries ("The transparent order"): a hundred groups of five sprites of one atlas draw in one draw.

## Builds, release, streaming and preload

**The sprite stage.** A client build has a stage `sprites` after the texture derivations and before the texture table is written (`engine/build/src/sprite_stage.cpp`, chapter 28 "Sprite atlases"): it derives every atlas that takes a member, and the derivation of every loose sprite texture (a sprite-mode texture no atlas takes) with its own import settings, for the build's texture profile through the project's `cache/derived`. The keys are the ones a loose project computes: the atlas key is in the relaxed form (`DerivationCache::relaxed_key`) over the document, the members' source hashes, settings, sprite tables, importer and key versions, the profile, its layer cap, the format and `kTextureEncoderVersion`. A derivation that fails fails the build naming the atlas or the texture. The blobs go into a pack of their own, `jage.sprites` (`kSpritePack`, deflated), which a client without sprites does not have; a blob whose atlas or loose texture sits in an encrypted pack goes into that pack's `<pack>.sprites` under its key, and one whose owner's pack does not ship on the platform ships nothing. An atlas page carries its members' pixels, so an atlas that ships and its members sit in clear packs or all in one encrypted pack, with no member in a pack that does not ship there; otherwise the build fails naming the atlas, both packs and the two fixes (put the atlas into its members' pack, or split it; chapter 28, "Sprite atlases"), and `jage packs validate` and the editor's build panel name it too. A mobile client with texture packs (chapter 28, "Texture packs"; `jage build --platform android`) runs the stage once per format of `player.android_textures`, with the profile `mobile-astc` or `mobile-etc2`, and its blobs go into that format's pack `jage.textures-<format>` instead, deflated, each under the pack rules of the atlas or texture that owns it.

**The sprite table.** `cache/sprites/atlases.json` (`assets::sprite_build_table_json`, format 1, `kSpriteBuildTablePath`) is a project item in the content pack, like `cache/textures/derived.json`: the profile; per atlas (ascending id) its id, path below `assets/`, profile, layer size, layer count and blob key; per sprite (ascending id) its id, its atlas's id or 0, its texture's id, whether it is the one sprite of a Single texture (the texture's id binds it too), the layer, the trimmed rect in page texels (origin top-left), the trim offset, the untrimmed size, the page size, the border, the pivot, the pixels per unit, and for a loose sprite its texture's derivation key (none on a profile without block formats, where the source ships and is decoded). A mobile client with texture packs has one table per format: the first listed format's at that path, any other's at `cache/sprites/atlases-<format>.json` (`assets::sprite_format_table_path`). A built player reads it through `assets::project_sprite_table` (only below a mounted content tree; `jage play` and the editor compute keys themselves), which takes the table that goes with the active texture table (`assets::sprite_table_of_texture_table`: `derived-etc2.json` gives `atlases-etc2.json`), and binds a sprite from it and the pack's blob. So the texture pack the player chose (chapter 26) decides the sprite pages too: a device that samples ETC2 and no ASTC binds the ETC2 pages natively, and no sprite page is decoded on the CPU. A 2048 sprite page costs 1.80 MiB as ASTC 6x6 and 4.01 MiB as ETC2 RGBA8, of which the pack stores about a sixth and a tenth deflated; chapter 28 ("Sprite atlases") has the APK size per format with the payload apart from the pack padding. On the Pixel 8a a test game with one such page and four sprites of it in its first scene reaches `startup: assets_bound` in 474.0 ms with the ASTC pack, 510.4 ms with the ETC2 pack (`--capability-off astc`) and 533.8 ms with both formats off, where the page decodes to RGBA8 on the CPU (median of three cold starts each, `SpriteProof-r2.apk`, sha256 `bece4744`, 2026-12-10; chapter 28 has the method). With the pages stored instead (`SpriteProof.apk`, sha256 `4e8d7e99`) the same starts took 429.7, 446.9 and 506.6 ms: deflate makes the default APK about 1 MB smaller than main's and costs about 44 ms at startup there. That cost was the inflation of the pages on the loader thread while the scenes bound; a built player now inflates the atlas pages this table names, and nothing else of the pack it chose, on a low-priority thread while its renderer starts (chapter 28, "Inflated ahead"), so the bind takes the inflated bytes: on the M5 Pro Mac mini the Pixel proof project built for macOS went from 30.5 to 2.6 ms between `game_code_loaded` and `scenes_booted` and from 352.5 to 329.2 ms to `assets_bound` (medians of seven starts). On the Pixel 8a, in one interleaved session of four rounds (chapter 28, "Inflated ahead", has the method and why four), `SpriteProof-2563r2.apk` (sha256 `b1d0028b`) reached `assets_bound` in 431.0, 456.5 and 493.0 ms with the ASTC pack, the ETC2 pack and both formats off, against 437.5, 459.5 and 504.5 ms with the pages stored (`SpriteProof.apk`) and 471.5, 503.0 and 528.5 ms deflated without the ahead (`SpriteProof-r2.apk`), medians of four starts each: at or below the stored pages, within the spread from start to start of about 40 ms. The pages of an atlas in an encrypted pack are not read ahead and inflate at their first read. When the device samples no listed format the player's warning `textures: the device samples no listed format` counts the decoded sprite pages with the other decoded textures (`TextureStore::decoded_held`). `parse_sprite_build_table` refuses another format or profile, ids out of order or twice, a path outside `assets/` or of no atlas, a key that is not 64 hex digits, a layer size that is no power of two or past 8192, more than 256 layers, a rect empty or past its page or layer, a trim or border past the untrimmed size, a sprite of an atlas the table lacks, a loose sprite with a layer or a trim, a pivot outside -1000 to 1000, pixels per unit not above 0 or past 10 000, two Single rows of one texture, a Single texture id that is another sprite's id, and more than 65 536 atlases or 1 048 576 sprites; a refused table fails every bind naming the table and the reason. A Single texture's id finds its row through an index the reader builds (`SpriteBuildTable::singles`), not a scan. A blob whose layer size, count or profile disagrees with its row is refused too, and so is a loose sprite whose page size is not its texture's size in the shipped record (or a shipped image of another size). The table, the pack and its blobs are deterministic: no time, path or id of the machine (tests `build.determinism` `a_sprite_project_has_zero_delta`, and for a mobile client's per-format tables and texture packs `a_mobile_sprite_project_has_zero_delta`).

**Sources.** A texture an atlas packs ships its source only when something else reads it: a material (chapter 28, "Derived textures"), a UI reader, `keep_source` or a `build.loose` folder. A `SpriteRenderer`'s sprite in a document keeps no source, since the sprite draws from its atlas; a document that names the member texture by its own id through another component still does. A member whose source stays home is a stripped texture as a material-only one is: the texture table (every format's, on a mobile client with texture packs) lists it with `source: false` and the derivation of its own import settings as its `by_path` blob, which ships beside it, so a load by id or path (C# `Texture.FromAsset`, `bind_texture_asset`) works in a built game and binds that derivation, while a byte read (`Assets.Read`) fails with the Error that names `keep_source`. A profile without block formats derives no such blob, and there the member's source ships. A loose sprite's texture ships its source. The build summary has the line `sprites: profile <p>, <a> atlases in <l> layers, <n> sprites, <s> member sources shipped, <MiB>`, and `--json` the object `sprites` with `profile`, `atlases`, `layers`, `sprites`, `member_sources_shipped` and `bytes`.

**Release.** `bind_sprite(id, binding, owner)` takes an `AssetOwner` as meshes and materials do (chapter 15, "Releasing assets"). The binders bind the requested id for its owner and the other sprites of its page for the scenes, so a scene's sprite id is a candidate of `release_unused_assets` (a `SpriteRenderer`'s `sprite` is an `AssetRef`, which `count_asset_users` counts) and an unused sprite of a page goes at the next frame start. A binder asked for a page's own id (an atlas id, or a Multiple texture's id) binds every sprite of the page for its owner, and the page id too: a caller's atlas is the caller's in every sprite, so a scene release frees none of them, and a streamed atlas is the streamer's, so the release of its chunk frees the page. An asset's page answers for its id while it is bound (`asset_bound_now`, `IsBound`). A page counts its bound sprites: with the last one unbound its property block is destroyed (its derived materials return their record slots) and its texture is freed from the store, when the page is an asset's (`add_sprite_page(..., owns_texture)`) and nothing else reads the texture (a runtime sprite or a property block over its key keeps it until the first release after its last reader). A runtime sprite's page goes with `destroy_sprite`, the scene of the draw-call bound keeps its pages. A pin (`pin_asset`) on a sprite keeps it, and a pin on an atlas id keeps all its sprites; a pinned sprite whose streamed chunk goes passes to the scenes, so the first release after the unpin frees it and its page.

**Re-packing.** A page's store key ends in 16 hex digits of its content (the atlas blob's key, the loose texture's derivation key or its image's hash). `refresh_sprite_page(renderer, db, id, error)` reads a bound page again; when its content changed (a re-packed atlas, a changed member or texture) the page takes the new texture under its new key, every bound sprite of it its new rect with its owner kept, a sprite the page no longer holds is unbound, and the old texture goes unless something else reads it. The editor's viewport reads its pages again in two steps, `prepare_sprite_page` on a job and `upload_sprite_page` at a frame start ("The editor").

**Streaming and the gate.** While the renderer awaits assets (chapter 15, "Assets code names"), a `SpriteRenderer` whose sprite or material is not bound is withheld and its ids go to the awaiter, the sprite's with the gate's slot kind `kSpriteSlot` beside the mesh and material slots; without an awaiter the binder (`set_asset_binder`, `MissedAsset::Sprite`) binds it at the next frame start through the scene binder. The streamer (`StreamedAssets::want_assets`) has the kind `sprite`: for a sprite, an atlas or a Single texture id it reads the page once (`prepare_sprite_page`: the table and the pack's blob in a built client, the atlas's or the loose texture's derivation in a project; every id of one page wanted while it is read shares that read), and its upload step uploads the page and binds every sprite of it; the row draws from the frame after. `Assets.Bind` (`StreamedAssets::bind_ahead`) takes sprite and atlas ids with the same meaning, and `IsBound` answers for a bound sprite and a bound atlas. Where ids bind at the call (the renderer awaits no assets, as in a deterministic run), `Assets.Bind` binds a sprite, an atlas or a Single texture id with its page through `bind_sprite_asset` for the scenes.

**Preload.** `Renderer::preload_sprites(ids)` pins each id and hands an unbound one to the awaiter at once (to the binder at the next frame start without one), so a flipbook's frames are bound before it shows them and no frame of it is withheld; an atlas id preloads all its sprites. `release_preloaded_sprites(ids)` takes the pins off; what nothing names goes at the next release. C#'s `Sprites.Preload` is its handle ("Scripts").

**Temporal anti-aliasing.** With `aa_method` set to `temporal`, choose a sprite material's
`temporal_response` according to what the player sees (chapter 15, "Temporal anti-aliasing").

- `surface` follows a moving sprite. `surface_reactive` also reduces the history weight by `reactive_scale`.
- `reactive` keeps the motion behind the sprite. Its blend and scale decide how much history it gives up. This is the default for a blended sprite with `auto`.
- `none` leaves both values alone. Masks still write only stencil.

The vertex shader projects the same local point through the current and previous sprite and camera transforms.
Simple uses the unit quad. Sliced and Tiled use the positions of the grid lines after the borders have been fitted,
before a repeated texture coordinate folds back. An empty texel of an alpha blend leaves the motion behind it.
The linear depth remains that of the opaque draw. Test `renderer.taa_history`
`sprite_motion_and_reactivity_follow_the_material_across_a_wall` measures motion, reactive coverage and the resolved
edges against 16 samples with a still wall and a moving wall.

## Scripts

The C# types sit in `Jage.Rendering` (`csharp/Jage.Runtime/Rendering.cs`, chapter 22):

- **`Sprite`** (`IAssetBacked`, so a data asset names one by id): `Sprite.Of(id)` takes a sprite sub-asset's id, an alias of one, a Single texture's id or a runtime sprite's id, null for 0 and for an id that names no sprite; `FromAsset(AssetRef)` is the same. `Id`, `Rect` (`RectInt`, texels from the texture's bottom-left corner), `Pivot` (shares of the rect), `PixelsPerUnit`, `Border` (`Vec4`: left, bottom, right, top in texels), `Bounds` (in the sprite's own space: units from its pivot, z 0), `Texture` (the texture it cuts) and `IsRuntime`. A wrapper reads its sprite once per run.
- **`Sprite.Create(texture, rect, pivot, pixelsPerUnit = 100, border = default)`** makes a runtime sprite over a runtime, render or asset texture (`Renderer::create_sprite`); null when the rect leaves the texture, a border pair is wider than the rect, the pixels per unit are not above 0 or no renderer is bound. `Dispose` frees it and its page; on an asset sprite it does nothing. The run's end frees what a script made. A runtime sprite reads its texture as it is now (`Renderer::sync_runtime_sprites` at each frame start and at `destroy_texture`): after a resize its rect keeps its texels from the bottom-left corner in the new size; while the texture is gone (destroyed or released) or too small for the rect, the sprite draws nothing, its page is released so no property block names the texture, `sprite_info` answers 0 and a UI image of it draws nothing; a size that holds the rect again draws it. The `Sprite` wrapper keeps the values it read at creation (test `renderer.spritesgpu` `a_runtime_sprite_follows_its_resized_texture_and_draws_nothing_once_it_is_gone`).
- **`Renderers.Sprite(world, entity)`** and **`Renderers.SetSprite(world, entity, sprite)`**: the sprite a `SpriteRenderer` draws; setting it adds the renderer with its defaults. A flipbook sets one frame after another and preloads them.
- **`SortingLayer`**: `Layers` (each with `Id`, `Name` and `Value`, its rank), `NameToID(name)` (0, Default's, for a name not listed), `IDToName(id)` ("" for an id not listed), `GetLayerValueFromID(id)` (the rank it draws at: Default's for an id not listed). The table is the renderer's, which the player and the editor give the project's (a `sorting_layers` command reaches it in the next frame), else the project's own `settings.sprites`, read again only when `project.json` changed.
- **`Sprites.Preload(sprites)`** (`ReadOnlySpan<Sprite>`, or `ReadOnlySpan<AssetRef>` for atlas ids) returns a `SpritePreload` in the form of `Assets.Bind`'s handle: `Pending` counts its ids not bound yet, `IsDone`, and `Dispose` takes off the pins it took: a handle made while no renderer was bound pinned nothing and unpins nothing. Its state is presentation-only.
- **`DrawParams.SortingLayer`** and **`OrderInLayer`** sort a draw without an entity ("The transparent order").
- **`Assets.Bind`** and **`Assets.IsBound`** take sprite and atlas ids ("Builds, release, streaming and preload"); **`UI.Image.Sprite`** shows a sprite in a document ("UI images").

The ABI rows are the group `JAGE_ABI_SPRITES` (`sprite_info` into a `JageSpriteInfo`, `sprite_create`, `sprite_destroy`, `sorting_layer_count`, `sorting_layer_at`, `sorting_layer_rank`, `sprites_preload`, `sprites_preload_state`, `sprites_preload_release`), appended to `JageApi`; `JageDrawParams` has `sorting_layer` and `order_in_layer` appended, which changes its size and the layout hash only (chapter 22, "The C ABI").

## UI images

A style names a sprite as an image source (chapter 13, "Sprite images"): `background-image: url('sprite:<path>#<name>')`, `url('sprite:<path>')` for a Single texture, or `sprite:<16-digit id>`; an `Image`'s `src` takes the same, and C#'s `Image.Sprite` writes `sprite:<id>`, a runtime sprite's too.

- **What draws:** the sprite's rect of its texture, never a texel outside it. With a border the rect is nine-sliced by it (`DrawList::image_sliced` with a sub-rect), so the border keeps its size in layout pixels (times `background-slice-scale`); a style's `background-slice` (a converter writes Unity's `-unity-slice-*` there) replaces the border, and `background-slice: 0` switches it off, so the rect stretches whole. `background-scale` fits or crops the rect; `background-size` and `background-repeat` do not tile sprites.
- **Loading:** the image provider resolves a sprite source to its whole texture (`asset:<texture path>`, or `jage-texture:<id>` for a runtime sprite), so the texture loads and uploads as any image does, and `ImageProvider::sprite` gives the rect and border. The game's provider reads them through `assets::find_sprite` and `read_sprite` and keeps them until the assets change.
- **Unknown sources:** a `sprite:` source that names no sprite of the project and no live runtime sprite draws nothing and is one Warning per source, until it names one again.
- **Builds:** a document or stylesheet that names a sprite by its texture's path, by the sprite's id or by the alias id of a renamed sprite ships the texture's source (chapter 28, "Derived textures"), an atlas member's too. A sprite only a script sets needs `keep_source` on its texture, as an image a script sets does.
- `jage ui render` opens no project, so a `sprite:` source draws nothing there and is a Warning that says so.

## The editor

- **Picker and inspector:** an asset field of tag `sprite` picks sprites ("Picker and probe"); a sorting layer field is a dropdown of the project's layers ("The transparent order"). The other fields are the schema's widgets.
- **Hot reload:** every asset poll records the assets it imported again, changed or removed (`Session::take_asset_changes`; past 65 536 ids one marker says that everything changed, kept until the next take). At a frame start the viewport marks each bound page of an asset (an atlas, a sprite texture) whose id or whose member's texture is among them, and every such change moves the page read to half a second after it, so a burst of saves reads the page once, after its last change. The read runs on a background job (`prepare_sprite_page`, under the asset lock), while the frame keeps drawing the pages it has; at the first frame start after the job it swaps them in (`upload_sprite_page`: the new texture under its new key, the sprites' new rects, their owners kept) and the view draws again. A page whose read fails (its sheet removed, a file that does not decode) keeps drawing what it had and is one Warning until a read of it succeeds again. During play every change is read at once on the frame thread, without the half second, and a play start reads the pages pending there before its first frame. Play never waits for a job: a job still running when play starts is left to end on its own, its result dropped, and its pages are read on the frame thread, so a frame thread that holds the services lock (which the job needs) cannot deadlock against it. Tests `editor.viewport` `an_edited_sprite_sheet_swaps_its_page_at_a_frame_start`, `a_burst_of_sheet_edits_reads_the_page_once_after_the_last` (two saves 300 ms apart read once, no sooner than 500 ms after the second import) and `a_play_start_draws_its_first_frame_with_the_edited_sheet` (a job held by the services lock the frame thread holds, and a change no job read yet, are both in the first play frame).
- **Picking:** the id pass (chapter 14, "Viewport") draws a sprite run through `vsIdsSprite` and `fsIdsSprite` of `viewport_ids.slang`: they read the record's sprite words as `sprite_vertex` does, sample the run's page (its material's base map, in its bindless window) and discard a texel whose alpha times the sprite colour's alpha times the material's base colour alpha is below 0.5, so a click picks the sprite drawn under the cursor and not a transparent margin of one in front. A sprite mask's push and pop draw no id (`Bucket::id_skip`). When the frame draws a mask or an interaction, the id pass has a stencil plane of its own (`D32FloatS8`) and replays the frame's pushes and pops on it (their cutoff, no colour, the depth test Always) and tests the interaction runs with their states, so a click through a mask picks the sprite behind it and a sprite inside or outside a mask takes a click only where it shows. They sample as the draw does, at the level the unwrapped uv's derivatives pick, and Sliced and Tiled place and fold their texels by the functions `sprite.slang` draws with (`sprite_grid_line` and `sprite_fold` of the module `sprite_grid.slang`). Tests `editor.viewport` `a_click_picks_the_opaque_sprite_not_a_transparent_margin` and `sliced_tiled_and_flipped_sprites_pick_by_the_texels_they_draw`.
- **Markers:** an entity with a `SpriteRenderer` has no viewport marker; it draws itself. A `SpriteMask` draws no colour and no id, so it keeps the marker of an empty, which picks it.
- **Stencil:** a bound document with a `SpriteMask` or a sprite with a mask interaction turns the view's stencil on ("Sprite masks").

### Sprite Slicer

Select a texture in Project and choose **Slice Sprites** in its details, or open **Window > Sprite Slicer**. The tab docks beside Scene. A texture with a sprite table opens with its saved rectangles. Equal cells aligned to their own size supply the initial grid dimensions. Irregular rectangles open in Alpha mode. The table stores the cuts, so check the slicing options before applying again. Select another texture to change sheets. Package textures are read-only.

1. Choose **Grid** for evenly spaced frames. Enter width and height in **Cell size**, then the left and top offsets and horizontal and vertical spacing. **Skip empty cells** keeps the grid numbering. Choose **Alpha** for irregular artwork, set the opacity threshold from 1 to 255 and switch off **Join corners** to separate diagonal neighbours.
2. Enter the normalized horizontal and vertical **Pivot** measured from each rectangle's bottom left. Choose **Preview**. The blue outlines show the proposed sprites. The highlighted outline and cross mark the selected sprite and its pivot. The thumbnail worker replicates small source pixels by an integer factor up to a 1024 pixel preview and shrinks larger sheets to that bound. The Project list keeps its own thumbnail. Coordinates refer to the full source.
3. Click a rectangle to inspect its name, size and bottom-left position in texels. Click again to cycle through overlapping rectangles. **Prev** and **Next** visit every entry in order.
4. **Apply** replaces the entire sprite table, including existing names and pivots, and reimports the texture. Editing a field invalidates the preview. If the source changed, rescan and preview again. Changing selections or closing the tab does not apply the cuts.

The panel (`engine/editor/src/sprite_slicer_panel.cpp`) uses `sprite.slice` for preview and apply. The profiler zone `sprite.slicer.paint` measures outlines and the pivot. The headless editor can show the saved table using `--run asset.show '{"id":"<texture id>"}' --run window.show '{"panel":"slicer"}'`.

## Editor commands

Each is a CLI command (`jage edit <name> --project <dir> key=value ...`) and an MCP tool of the same name. A sheet edit writes the manifest and imports the texture again. A slice preview leaves the table unchanged. The `sorting_layers` commands write `settings.sprites` of `project.json` and save it. Each edit of the table, as each import setting edit (`asset.settings.set`), is one undo step beside the scene's, and the scene stays saved (chapter 14, "What an undo takes back"). An undone add leaves `next_sorting_layer_id` where it rose to, so no id is given twice.

| Command | Arguments | Effect |
|---|---|---|
| `sprite.slice` | `path`, `mode` (default `grid`), `pivot` [x, y] (default [0.5, 0.5]), `preview` (default false). Grid uses `cell`, `offset`, `spacing`, `skip_empty`. Alpha uses `threshold`, `diagonals`. | previews or replaces a Multiple table, with each sprite named `<stem>_<n>` in top-down scan order. See "Slicing a sheet". |
| `sprite.atlas.create` | `path` (ending `.spriteatlas.json`), `include` (a path or an array) | writes a new atlas document with the default keys; an existing file is refused |
| `sprite.atlas.include` | `atlas` (ending `.spriteatlas.json`), `add`, `remove`, `exclude` (each a path or an array) | adds include paths, removes paths from both lists, adds exclude paths |
| `sprite.pack` | `atlas`, `profile` (default `desktop`) | derives the atlas after checking every profile; returns the sprites, layer size and count, levels, sprites and fill share per layer and overall, the resolved filter, compression and format, and the filter warning; it writes no file and is not logged |
| `sprite.rename` | `path`, `from`, `to` | renames an entry and writes its alias (above); the result names the alias id and the new id; a `to` that an alias of another sprite holds is refused, naming that sprite |
| `sprite.reset_size` | `id` (default the primary selection) | sets a `SpriteRenderer`'s `size` to its sprite's own size in units, the rect over the pixels per unit (Unity's Reset for Sliced and Tiled); one undo step of the scene; refused for a renderer that draws Simple, which takes its sprite's own size, for an entity without a renderer and for one with no sprite of the project |
| `sprite.mask_fit` | `id` (default the primary selection), `sprites` (local ids; default the other selected entities) | places and scales a `SpriteMask` in its parent's frame, its rotation cleared and its z kept, so its sprite's untrimmed rect about its pivot covers the bounds of the sprites' quads (their untrimmed rect, or `size` for Sliced and Tiled) there; one undo step of the scene; refused for an entity without a mask, a mask or sprite with no sprite of the project, and with no sprite to cover |
| `sorting_layers.list` | | the layers in rank order with id, name and rank, and `transparency_sort`; not logged |
| `sorting_layers.add` | `name`, `index` (default last) | adds a layer at `index` with the id `next_sorting_layer_id` and raises the mark; the result names its `id` |
| `sorting_layers.rename` | `id`, `name` | renames a layer; Default keeps its name |
| `sorting_layers.move` | `id`, `index` | moves a layer to rank `index`; Default can move |
| `sorting_layers.remove` | `id` | removes a layer; Default stays; components keep the id and draw as Default |

The Settings panel's "Sorting Layers" box lists the layers in rank order with a name field, Up, Down and remove buttons and a field for a new layer; each runs one of these commands.

### Slicing a sheet

For a uniform sheet, set `cell` to [width, height] in texels. The grid starts at `offset` [x, y] from the top left and leaves `spacing` [x, y] between cells. Both default to [0, 0]. With `skip_empty=true` (the default) a fully transparent RGBA8 cell keeps its number but does not produce a sprite. At most 65 536 cells fit in one grid, including skipped cells.

For artwork with uneven spacing, use `mode=alpha`. Each connected region gets the smallest rectangle that contains all its foreground texels. The default `threshold=1` selects opacity at least 1/255. Use an integer up to 255 to ignore faint edges. RGBA16 and RGBA32F compare at source precision. Side neighbours connect. Corner neighbours connect unless `diagonals=false`. A gap separates a detached detail from the rest of the drawing. Rectangles can overlap, for example when a small shape sits inside a ring. Slicing keeps the source texels inside each rectangle, including any neighbouring artwork.

```sh
jage edit sprite.slice --project Harbour path=cast.png mode=alpha threshold=128 diagonals=false preview=true
jage edit sprite.slice --project Harbour path=cast.png mode=alpha threshold=128 diagonals=false
jage sprite info Harbour cast.png --json
```

The preview adds `regions` to the usual `path`, `count` and `sprites` result. Each entry has the same name, rect, pivot and border that applying the command writes. Rects are [left, bottom, width, height] in source texels. The normalized pivot measures from the bottom left of each rect and each coordinate must lie within -1000 to 1000. Applying replaces the complete table. Check the preview before replacing hand-named entries. Use `sprite.rename` after slicing to name a frame.

Alpha regions are numbered by the first foreground texel encountered from the top left, even if a later row joins two spans. A fully transparent sheet, a threshold that excludes every texel, more than 65 536 regions or arguments from the wrong mode fail before changing settings. The asset API `slice_sprite_alpha` retains only the spans crossing between rows and completed bounds. The profiler records `sprite.slice.alpha` under `assets`.

## jage sprite

`jage sprite info <project> <asset> [--json]` imports what changed (it assigns no new ids and writes no manifest) and prints the texture's sprite table: path, texture id, mode, pixels per unit, size, and per sprite its id, name, rect, pivot and border. The asset is a path below `assets/`, `<path>#<name>` for one sprite, a texture id or a sprite id (an alias resolves); a path is looked up whole first, so a file name holding `#` still works, and a sprite name never holds one. The MCP twin is `cli.sprite`. Exit 1 names the reason: no such asset, no texture, a failed import, a texture without sprites, a malformed sprite table (with the reader's error), no such sprite.

`jage sprite pack <project> <atlas> [--profile desktop|low|mobile-astc|mobile-etc2] [--out <dir>]` derives the atlas like `sprite.pack` and prints one line: sprites, layers and their size, levels, filter, compression and format, then the filter warning when there is one. With `--out` it writes each layer's top level as `layer_<n>.png`, the entries as `entries.json` and the derivation's bytes as `atlas.jagespa`.

## Tests

- `editor.panels` `sprite_slicer_previews_picks_and_rejects_stale_sheets` opens the panel from Project, picks a grid region, changes modes, checks invalid input, applies an alpha cut and rejects a changed source.

- `editor.panels` `sprite_slice_previews_regions_and_only_applies_a_valid_table` checks the grid, preview, rejected arguments and reimported rect and pivot.
- `assets.sprite`:
  - The `alpha_slicing_` cases cover bridged spans, diagonal contact, scan order, opacity thresholds, malformed data, empty images and the exact sprite limit.
  - `unity_free_import_keys_map_single_and_multiple`: Single and Multiple keys, the Single name, the defaults and an explicit key over them, `sprite_mode` `none`, and each validation failure naming its key.
  - `a_texture_without_sprite_keys_keeps_its_import_and_derivation_keys`: the import key equals the one without the hook, metadata and intermediate as before; a sprite texture carries `key_version` 1; two Single files of the same bytes have two keys and two names; a reopen over an unchanged index imports nothing (the plain texture's record has no field), and an index record of another `key_version` imports that texture again and no other.
  - `a_renamed_entry_keeps_its_references`: the grid slicer's names and rects and its refusal of a 1 x 1 grid over 65 536 cells, a rename's alias, the scan's line for a scene that uses the old id, the refusal of a rename onto another sprite's alias, the A to B to A cycle, and the old id after a reopen, a changed source and a second rename.
  - `packing_is_byte_identical_whatever_the_input_order`: the acceptance set, 800 sprites of 120 x 120 with padding 2, uncompressed, in exactly 50 layers of 512, 16 a layer; reversed and swapped members give the same bytes; the blob reads back to the same bytes; a member twice is refused; the reader refuses an unknown profile, a layer format other than the header's compression and a border past the untrimmed size; a member of another colour space, a 16-bit member and 257 cells of one layer each fail naming the member or the atlas.
  - `level_two_texels_at_a_cell_edge_never_mix`: a red and a blue cell side by side with 4 levels: on desktop (BC7, b 32), mobile-etc2 (ETC2 RGBA8, b 32) and mobile-astc (ASTC 6x6, b 48) no level-2 texel of one cell holds the other's colour.
  - `trim_dilation_and_extrusion`: the trimmed rect and its offset, a bordered sprite kept whole, the extruded edge and corner, dilated texels beyond it, the tie rule on 8-bit and 16-bit texels, a transparent sprite's 1 x 1 rect.
  - `sprite_textures_dilate_alpha_at_import`: a sprite texture's transparent texels take the nearest colour, with `alpha_dilate` false they stay; the key's type.
  - `atlas_compression_follows_the_filter`: point gives RGBA8, other filters BC7 or ASTC 6x6, differing filters bilinear with the warning naming the first two, the document's compression and filter win, linear members take BC7, ASTC 6x6 and RGBA8 without sRGB, the quality follows the compression; a loose point sprite texture imports with compression none, an explicit key keeps normal.
  - `every_profile_is_checked_and_scale_halves_mobile`: a cell that fits desktop but not low fails naming the sprite, size and profile; scale halves a mobile sprite, its border and its pixels per unit, `mobile` for both mobile profiles and a profile's own key over it; the document's bounds.
  - `an_atlas_derives_from_its_project_and_a_sprite_claimed_twice_fails_both`: members from a folder and a file, the `layers` sub-asset, a cache hit on the second derivation, two atlases over one texture failing each naming the other, a malformed document's import naming its key, and a derivation again after the members import under another `key_version`.
  - `uncompressed_atlas_shares_a_format_neutral_key_and_bytes_across_mobile_formats`: an uncompressed (`compression` `none`) atlas derives the same format-neutral key and byte-identical `JAGESPA1` bytes with an empty profile header on `mobile-astc` and `mobile-etc2` (distinct from `desktop`'s 8192 cap); a per-profile `scale` override yields distinct keys; a compressed atlas keeps distinct keys and rejects an empty profile header in `deserialize_sprite_atlas`.
- `build.mount` `the_player_reads_its_content_through_the_verified_mount`: a Single sprite texture's record in a built player's index carries `key_version` and reads through `read_sprite`.
- `assets.digest` rows `texture-keys-without-sprites`, `texture-keys-with-sprites`, `sprite-atlas-desktop`, `sprite-atlas-mobile-etc2` and `sprite-atlas-mobile-astc` (BC7, ETC2 RGBA8 and ASTC 6x6 atlases of two ramps with mips, one framed by alpha-0 rows and columns that trim removes).
- `assets.sprite` `new_pictures_start_with_the_projects_settings`: a new picture takes them, one with an entry, a normal map by its name and one whose name fits no sprite do not, and four settings that do not read leave the next picture ordinary; `editor.new_project` `a_new_picture_in_a_2d_project_comes_in_as_the_templates_sprites_do`, with a project of `game` as the other side.
- `editor.commands` `an_own_picture_on_a_sprite_field_becomes_a_sprite_in_one_undo_step`, `a_picture_a_material_draws_keeps_its_look_there_when_it_becomes_a_sprite` (without and with a window's frame loop) and `a_picture_that_cannot_be_a_sprite_is_refused_and_unchanged`; `editor.panels` `a_sprite_fields_picker_lists_ordinary_pictures_and_the_pick_makes_one_a_sprite`; `editor.viewport` `an_own_picture_given_to_a_sprite_field_shows_in_the_scene_view`.
- `fuzz.assets_sprite_table`, `fuzz.assets_sprite_atlas_document`, `fuzz.assets_blob_sprite_atlas`, `fuzz.assets_sprite_build_table`.
- `assets.sprite` `the_build_table_reads_back_and_refuses_what_leaves_its_bounds`: a table of an atlas member and a loose Single sprite writes back to its own bytes, its pivot and pixels per unit exact; another format, a key of 63 digits, an upper-case id, an unknown profile, a path above `assets/` or of no atlas, a layer size of no power of two, 257 layers, a layer past the count, a rect past its layer or empty, a trim and a border past the size, no pixels per unit, a pivot far outside, an atlas the table lacks, sprites out of order, a trimmed loose sprite, a loose rect past its texture, two Single rows of one texture and a Single texture id that is another sprite's are each refused naming what they break.
- `build.sprites` `a_built_player_draws_an_atlas_sprite_from_its_table`: a project of a four-frame sheet in an atlas, a loose Single icon and a scene naming a frame and the icon builds with one atlas in one layer and five sprites, the pack `jage.sprites` and the project's table; the sheet's source is not in the content, the icon's is; the mounted content binds the frame from the table (no derivation missed) and draws the same pixels as the loose project, its centre green; the stripped sheet is in the texture table with `source: false` and a by-path blob (one counted), and `bind_texture_asset` of the sheet's id binds it with no error.
- `build.sprites` `a_mobile_client_ships_one_copy_of_an_uncompressed_atlas_page_across_formats`: a two-format mobile build (`astc` and `etc2`) over point/`none` sprites ships one deflated copy in `jage.sprites` (no `jage.textures-*`, no `texture_format`), referenced by both format tables, binds and draws under ASTC, ETC2 and both-off with zero CPU decodes, inflates only the atlas page ahead via `Content::inflate_ahead`, and ships one encrypted copy in `<pack>.sprites` for an encrypted owner pack.
- `build.sprites` `a_mobile_client_carries_sprite_pages_per_format_and_each_table_resolves_a_stripped_member`: that project with a compressed atlas and a compressed sheet, built for a mobile runtime, has no `jage.sprites` pack; per format (`astc`, `etc2`) its sprite table has the format's profile and its atlas blob is in `jage.textures-<format>`, the two atlas keys differ, the format's texture table lists the stripped sheet with a by-path blob in the same pack, and the pack holds the atlas blob and the by-path blob deflated; the sheet's source is not in the content. The test turns formats off on the device and picks the pack with `choose_texture_pack` itself, as the player's start does for `--capability-off`. With both off it takes the ASTC pack and the page decodes (one texture, 16 384 bytes), and `decoded_held` counts it, which the player's warning reports. With ASTC off it picks the ETC2 pack, the frame draws green from the ETC2 sprite table (`sprite_bind_profile` `mobile-etc2`, no derivation missed) with `decoded_textures` 0, the sheet binds by its id with no error as `etc2-rgb8-srgb` and no texture decoded, and a bind ahead of the frame through `StreamedAssets` (the preload path) binds it from the deflated page with no failure and no decode. Before, the ETC2 table lacked the sheet, the page decoded and the load by id failed; the blobs were stored, and the player's warning counted 0 decoded textures beside the renderer's decoded page.
- `build.packs` `an_atlas_whose_members_sit_in_a_pack_of_other_rules_fails_the_build_naming_both_packs`: that project with its sheet in pack `art` and its atlas in `ui` fails the build naming the atlas, both packs and the fixes when `art` is encrypted and `ui` clear (a mobile client, where the pages went into the clear `jage.textures-<format>` before), `ui` encrypted and `art` clear, both encrypted under two keys, or `art` with `ship: false`, and `jage packs validate` finds each layout invalid; `check_atlas_packs` names an atlas or member that is no item of the build.
- `build.sprites` `an_atlas_and_its_members_in_one_encrypted_pack_ship_pages_and_by_path_blobs_under_its_key`: the sheet, its atlas and the loose icon in the encrypted pack `art`, built for the desktop and for a mobile client: every page, the sheet's by-path blob and the icon's derivation ship in `art`, `art.sprites` or `art.textures-<format>`, all encrypted, none in a clear pack; a read without the key fails naming the encryption and one with `art`'s key alone reads each of them. With the sheet and its atlas in a pack with `ship: false`, neither the page nor the by-path blob ships, and the icon's derivation of the clear pack `ui` is in `jage.sprites`.
- `build.packs` `a_pack_named_jage_or_like_a_part_of_another_pack_is_refused`: the atlas and sheet in an encrypted pack `jage`, the icon in the clear `ui` with a derivation that sorts after the page, is refused by the build and by `jage packs validate` naming the pack; before, the page shipped in the clear `jage.sprites`. `parse_packs` refuses `jage`, `art-2` beside `art` and `art-12` before `art`, and takes `art-1`, `art-02`, `jage-art` and `ui-2` without `ui`.
- `build.determinism` `a_sprite_project_has_zero_delta`: two clean checkouts of that project build the same build id, sprite table, texture table and `jage.sprites` pack, with zero patch delta.
- `build.determinism` `a_mobile_sprite_project_has_zero_delta`: two clean checkouts of that project with a compressed atlas, built for a mobile runtime, write byte-equal sprite tables (`atlases.json`, `atlases-etc2.json`), texture tables (`derived.json`, `derived-etc2.json`) and texture packs (`jage.textures-astc`, `jage.textures-etc2`), the same build id and zero patch delta. A later format pass that wrote the project's path into its sprite table fails it, naming the ETC2 table, while the desktop test above stays green.
- `renderer.spritesgpu` `a_released_scene_frees_its_pages`: a scene's frame and icon bind through the scene binder for the scenes (two pages, the atlas's counting its four sprites); without the frame's entity a release frees the atlas's sprites and page (the store back to one texture over the start), a runtime sprite over the icon's page texture keeps that texture when the icon's page goes, and destroyed, the store holds as many textures as before the scene; then the caller binds the atlas by its id and a release keeps all four sprites, `asset_bound_now` answering for the atlas.
- `renderer.streamedassets` `a_coded_sprite_binds_through_the_streamer`: a sprite only code names is withheld in the first frame and awaited once; the streamer binds it with the four sprites of its page off the frame, the next frame draws it in one sprite draw (its blue at the centre), the binder is asked nothing; `bind_ahead` of a loose sprite and then of the atlas id end their groups with no failure and `asset_bound_now` answers for both.
- `renderer.streamedassets` `a_streamed_atlas_is_the_streamers_and_a_pin_keeps_it`: an atlas a chunk names binds with its four sprites, all the streamer's and the atlas bound; the chunk's release frees the page and its texture; pinned when its chunk goes, it keeps its four sprites, and after the unpin the first release frees the page.
- `renderer.sprites` `a_repacked_atlas_rebinds_its_page`: a caller's frame of a bound atlas whose sheet changes is read again with `refresh_sprite_page`: a new store key, the old texture freed (the store count unchanged), four sprites on the page, the frame drawn in its new blue, and the caller's frame kept through a release.
- `services.visual_ready` `assets_bind_binds_sprite_and_atlas_ids_at_the_call`: with a renderer that awaits no assets, `Assets.Bind` of an atlas member, of the atlas id and of a Single texture id fails none, binds each with its page and `IsBound` answers 1.
- `renderer.sprites` `a_preloaded_flipbook_never_withholds_a_frame`: four frames preloaded through the streamer draw in each of eight frames with a release between frames, which keeps the four pins; a sprite nothing preloaded is withheld the frame it is named; released, the frames and their page go; the atlas preloaded by its id binds and keeps all four sprites through a release, and released, its page goes.
- `renderer.sprites`:
  - `every_sprite_entry_compiles_for_gl_es`: `vsSprite`, `fsSprite`, `vsSpriteMask`, `fsSpriteMask`, the fixture's `vsSpriteWords` and `fsSpriteWords` and the editor's `fsIdsSprite` compile to GLSL ES 3.00 in the `slots` profile with `sprite.slang`'s split, four array units (chapter 07, "Texture slots"); a file that imports `sprite` declares that split itself, since a module reads the split of the entry's file.
  - `sprite_words_are_read_raw`: a Sliced sprite's word 3 (draw mode 1) and a word 5 whose bits are a NaN as a float (`0xFF80FFFF`) reach the record bit for bit, a fragment entry over `sprite.slang` (fixture `shaders/sprite_words.slang`, `fsSpriteWords`, four words a texel of an RGBA32Uint target 7 texels wide, so GL ES reads the record through its record textures as the draws do) reads all sixteen back through `sprite_words` bit for bit on the device's backend, and the scene draws the colour they encode; the same entry reads `world_axes` of the blue sprite, turned 30 degrees about z, stretched twice along x and flipped in x, as the world matrix's columns with x negated.
  - `a_still_sprite_uploads_nothing`: a still frame of the sprite scene writes no record and uploads 0 bytes; one recoloured sprite writes one record of 240 bytes.
  - `an_origin_move_keeps_the_sprite_words`: after `move_scene_origin` every sprite record holds the words it held and the scene draws the same; a camera that crosses the render origin's grid leaves them too. Both moves make `update_store` write every chunk again from its extract, so today the skip in the origin passes saves the inverse and the test pins the words if a move ever stops writing every chunk.
  - `a_loose_bilinear_sprite_keeps_its_dilated_border`: a loose Single sprite with a transparent border plans its derivation from the import's intermediate, not its source, and the derived corner texel holds the opaque colour at alpha 0.
  - `a_project_sprite_binds_through_its_page_with_the_sprite_defaults`: an atlas member binds as an array layer with every member of its atlas; a Single texture's id binds its sprite as a 2D page with one level, clamped and point-filtered.
- `renderer.exposuregpu` `every_forward_path_of_the_engines_scenes_doubles_from_ev100_15_to_14`: the sprite scene, its Multiply sprite included, doubles from EV100 15 to 14.
- `editor.panels` `a_sheets_second_sprite_is_picked_through_the_picker`: the picker lists a Single texture, its sprite and a sheet's two sprites; picking the sheet's second writes its id.
- `renderer.spritesgpu` `sliced_and_tiled_keep_borders_and_have_no_seam`: a 16 x 16 frame with mips (borders 4, 4, 2, 2 texels: red, yellow, blue, magenta around green) under trilinear sampling at 640 x 360: Sliced keeps the red border 0.25 and the blue one 0.125 units wide at 1.6 x 1.0; flipped in x, the narrow blue border is on the left; at 0.3 x 0.3 the borders shrink in proportion to 0.2 and 0.1, so x = 0.02 is red (an even split ends red at 0), word 8 holds two thirds and nothing lies outside; the centre is green in its left half and dark green in its right, the bottom strip yellow and orange: Tiled at 2.9 x 0.8 repeats the centre 4.04 times, its second tile shows both halves and the bottom strip repeats with it, and none of 451 samples along the centre's row, the three seams included, takes a border's colour; the GPU reads words 8 to 11 as the shares and repeats the test computes.
- `renderer.spritesgpu` `ten_thousand_sprites_in_fifty_layers_draw_in_one_draw`: the acceptance above.
- `renderer.bench` `sprite_scene_reports_sprites_runs_and_the_sort_zone`: 1 000 moving sprites report 1 000 sprites, 1 sprite draw and 240 000 store bytes a step, the record holds the zone `sprite-sort`; with `masks=8` and `groups=4` 1 008 sprites (the masks counted) and 4 mask draws (two ranges, a push and a pop run each); `mode=wavy` is refused.
- `renderer.spritesgpu` `sorting_layer_and_order_decide_the_order`: in the sprite scene with the layers Background (5), Default (0) and Foreground (9), a far red sprite on Foreground draws over a near blue one, a far grey one at order 3 (on the unknown id 77, so Default) over a near green one, a transparent `MeshRenderer` on Background draws first and a particle draw on Foreground at order -5 before the far red; the transparent draws come in exactly that order, the pixels show red and grey, word 3 holds ranks 2 and 1, and with Foreground moved first the blue covers the red in the next frame.
- `renderer.sprites`:
  - `depth_bits_order_as_the_floats`: `depth_order_bits` gives -0 and +0 one value and a NaN of either sign one value; five keys at depths 2, +0, -0, -1 and -2 sort as the floats did, -0 and +0 by their tie.
  - `three_d_transparent_order_is_unchanged`: the test scene with an equal-depth triple of a transparent store bucket, a particle draw and an indirect draw (a transparent shader graph) at depth 7.325603, and two draws whose centres lie behind the camera, and the material layers scene. The oracle is the order before sorting layers computed from the scene, not from the buckets: each store bucket's depth is its entities' mean mesh centre in the camera's view, a draw's its bounds' centre, then queue, depth larger first, cull key, procedural and indirect draws as added. The triple draws store, particle, indirect; the two behind the camera draw last, the farther last.
  - `an_animated_order_keeps_the_cull_keys_bounded`: a transparent quad and a sprite whose orders change in each of 600 frames: only the first frame builds the tables, the sorting groups fit in one per kind plus the default and no camera key in `cull_lists` reaches 600 (unbounded, the 600 orders mint about 1200).
  - `a_turned_parent_keeps_one_sort_key`: 24 sprites of an atlas and a loose page at z = 0 under three parents turned 180, 60 and 120 degrees about y draw in exactly two runs.
  - `a_rank_break_splits_runs_at_sorting_layers`: two atlas sprites on Default and Foreground draw in one run, in two with `SpriteRunBreak::Rank`.
  - `the_sort_is_one_order_for_one_worker_and_four`: 604 sprites and 40 transparent quads on three layers and five orders draw in the same order with one job worker and with four.
- `renderer.components` `mesh_renderer_v2_loads_without_sort_key`: a version 2 `MeshRenderer` with `sort_key` and a version 1 one load without an issue, the rest kept; a written renderer holds `sorting_layer` and `order_in_layer` and no `sort_key`.
- `editor.panels` `sorting_layers_commands_edit_the_table_each_as_one_undo_step`: the five commands through `jage edit`'s session and their refusals; the edits are in the command log, an undo gives the removed layer back, a redo takes it again, and the scene stays clean; a layer added after the highest id was removed takes a new id (3, the mark 4 in `project.json`); the inspector's sorting layer dropdown.
- `fuzz.renderer_sprite_settings`.
- `renderer.spritesgpu` `a_runtime_sprite_over_a_render_texture_sorts_as_world_text`: a runtime sprite over a 16 x 16 render texture cleared green, behind the flipped blue sprite on Foreground, draws last and covers it; on Background the blue covers it; the texture cleared magenta shows magenta in the next frame; `destroy_sprite` unbinds it.
- `renderer.spritescli` `sorting_layer_and_sprite_commands`: `jage sprite info --json` lists the sheet's four sprites, `jage sprite pack` packs them in one layer, `jage edit sorting_layers.add` gives Front the id 1 and `sorting_layers.list` lists it, `jage edit sprite.reset_size` sets a Sliced renderer of 3 x 2 units to its sprite's 1 x 1 and saves the scene, and an entity without a renderer is refused.
- `services.render` `sprites_sorting_layers_and_a_draws_sorting_fields_through_the_surface`: through C#, a Single icon's rect, pivot, pixels per unit, texture and bounds; a runtime sprite's rect and border, and the two refusals; `Renderers.SetSprite` adds the renderer with its defaults; the layer table, its lookups and an unknown id's Default rank; a preload pending until a frame start and its pin gone with `Dispose`; a draw's sorting layer 7 and order -3 in the renderer's queue; a disposed sprite gone.
- `ui.render` `a_sprite_nine_slices_from_its_sheet`: a 16 x 16 sprite with a border of 4 beside a magenta one on a sheet, as a 64 x 48 background (`background-slice: 0` stretches it whole): its red border 4 pixels wide at every edge, green inside, no magenta pixel; with `background-slice: 1 1 1 1` the border's texels stretch.
- `assets.sprite` `a_ui_source_finds_its_sprite`: `find_sprite` by `<path>#<name>`, by a Single texture's path, by a sprite's id and by an alias; a missing name or path finds none.
- `editor.viewport` `a_click_picks_the_opaque_sprite_not_a_transparent_margin` (with a mask left of the ring's hole and a three-unit inside-mask sprite in front of the ring: the view's stencil on, two mask draws, the hole and the ring's border outside the mask pick the back sprite and the ring, a click inside the mask picks the inside-mask sprite, the mask's marker picks the mask, and `sprite.mask_fit` places the one-unit mask over the ring's two units at (0, 1) with its z kept, undone in one step), `sliced_tiled_and_flipped_sprites_pick_by_the_texels_they_draw`, `an_edited_sprite_sheet_swaps_its_page_at_a_frame_start`, `a_burst_of_sheet_edits_reads_the_page_once_after_the_last` and `a_play_start_draws_its_first_frame_with_the_edited_sheet` ("The editor"); `sprite_reset_size_is_one_undo_step_and_refuses_a_simple_renderer`: a Sliced renderer of 3 x 2 units reset to 1 x 1 and back with one undo, a Simple one refused.
- `renderer.spritesgpu` `a_runtime_sprite_follows_its_resized_texture_and_draws_nothing_once_it_is_gone`: a runtime sprite over a render texture resized from 16 to 32 texels keeps its rect at the bottom-left (its binding's page size 32, y 24) and draws; at 4 x 4 and after `destroy_texture` it draws nothing and its page is gone; at 16 x 16 again it draws.
- `renderer.sprites` `a_render_texture_page_is_read_through_its_materials_window_on_texture_slots`: a material over a render texture holds an alias of it in its own window on `gl31` and `gl30` and the global index on the null device; the store's mark goes with the texture. Before, GL ES drew both runtime sprite cases above white.
- `services.ui` `a_sprite_image_cuts_its_rect_through_the_games_provider`: through C# and the game's own image provider, a sheet's sprite by `Image.Sprite`, by path and name and by a renamed sprite's alias draws its bottom rows' green and measures 16 x 8; a runtime sprite of a runtime texture draws the same, draws nothing once the texture is too small or destroyed (`sprite_info` 0) and draws again at its size; an unknown sprite draws nothing and warns once over two documents.
- `build.sprites` `a_stylesheet_naming_a_sprite_by_id_or_alias_ships_its_sheet`: a stylesheet naming an atlas member's sprite by its id, and one naming it by a renamed sprite's alias id, each ship the member's source.
- Sprite masks and sorting groups ("Sprite masks", "Sorting groups"):
  - `renderer.spritesgpu` `a_sprite_mask_shows_inside_and_outside_within_its_range`: the mask scene's five samples, two mask draws (the push and the pop of the one mask, left out of the id pass, with the push and pop states) and the backend's `sprite-masks` reference (Metal, D3D12, Vulkan and GL ES each have their file in the tree, the GL one read by both classes, which the night's job `linux-gl` runs with the rest of `renderer.sprites` and `renderer.spritesgpu`, chapter 08, "OpenGL ES device").
  - `renderer.sprites` `an_inverted_range_emits_nothing`: a front key below the back key and a front key equal to it emit no event, warn once per mask over two frames, and the sprite inside is hidden while the one outside shows at the disc's centre.
  - `renderer.spritesgpu` `a_depth_writing_transparent_inside_a_range_leaks_nothing`: a JAGE/Water sheet that writes depth in front of the mask draws between its push and pop; an outside-mask sprite after the range shows at the disc's centre, so the stencil there is 0 again.
  - `renderer.spritesgpu` `a_stencil_material_and_masks_share_the_plane_without_collision`: an invisible quad over the view that writes stencil 8 first draws with read and write masks 0xF0 and one Warning, and the scene's samples hold; a material that writes 0x80 on 0xF0 keeps its state, and a yellow quad after the range that reads Equal 0x80 on 0xF0 shows.
  - `renderer.sprites` `a_sixteenth_open_mask_is_dropped_whole`: of 16 default-range masks in a sorting group 15 push in one draw and the same 15 pop in one; the sixteenth by entity order is in neither; one Warning per frame; an outside-mask sprite after the group shows where only the dropped mask lies and at a kept one.
  - `renderer.spritesgpu` `a_mask_whose_pop_is_not_ready_draws_neither_event`: with the pop's pipeline refused (`Renderer::refuse_pipelines`, the cause naming the stencil state) the push does not draw either: the inside-mask sprite past the range stays hidden at the disc's centre and the outside one shows there and beside it.
  - `renderer.spritesgpu` `a_mask_cuts_the_same_picture_while_the_frames_targets_change` checks both mask draws and the whole picture as the frame asks for linear depth. With HDR and independent blending the sprites keep their old programs until the depth programs arrive. Without independent blending the HDR frame splits and the transparent sprites keep the colour pass (chapter 15). An LDR frame has no linear depth target. Both colour paths need just one frame.
  - `renderer.spritesgpu` `a_stencil_material_is_cut_beside_mask_interactions_without_a_mask`: without a mask, a quad that writes stencil 8 over the view draws cut to 0xF0 with one Warning, so the outside-mask sprite shows at the centre and beside it.
  - `renderer.spritesgpu` `without_a_stencil_target_masks_draw_nothing`: with stencil configured off no mask draws, no draw carries a stencil state, one Warning over two frames, the inside-mask sprite shows beside the disc and the one past the range at its centre. The other mask tests check, when the renderer has no stencil target, that the device lacks `D32FloatS8`.
  - `renderer.sprites` `a_sprite_mask_beside_a_renderer_warns_once`: a mask beside a `SpriteRenderer` and one beside a `MeshRenderer` warn once each over two frames, naming their entities.
  - `renderer.sprites` `fifty_masks_of_one_range_draw_in_two_draws`: fifty masks of one range (beside the scene's own) push in one draw and pop in one, fifteen each.
  - `renderer.spritesgpu` `a_sorting_group_sorts_its_subtree_as_one_unit`: a group at order 1 holds sprites at -5 and 10, a nested group holding a sprite at 100, a transparent mesh at 50, a particle draw's entity at 20 and a nested group with `sort_at_root` at 7; a root sprite at 5: the draws come as -5, the nested group's 100, 10, the particle draw, the mesh, the root sprite, then the root-sorted group's sprite, and the root sprite covers the one at 10.
  - `renderer.sprites` `a_node_moved_between_groups_changes_membership`: a plain node with a sprite moved from a group at order 0 to one at order 10 moves the sprite from before a root sprite at 5 to after it in the next frame.
  - `renderer.sprites` `a_membership_change_rebuilds_only_its_chunks`: of three renderer chunks (a root sprite, a group member of its own archetype, the moved node's sprite) a still frame rebuilds none and the move rebuilds one.
  - `renderer.sprites` `a_sorting_group_keeps_its_order_past_the_render_origin`: under Y-sort a group at y 0.2 and a loose sprite at y 0.5 draw in the same order with the camera and both 2000 units up (the render origin at 2048).
  - `renderer.sprites` `one_hundred_groups_of_one_atlas_draw_in_one_draw`: 100 groups of five atlas sprites at three orders draw 500 sprites in one draw.
  - `renderer.rendersettings` `a_scene_with_a_sprite_mask_turns_stencil_on`: a project whose scene holds a sprite with an interaction, or a `SpriteMask`, uses stencil; with neither it does not; `document_uses_sprite_masks` agrees.
  - `cli.test_scene_headless`: the probe `renderer/sprite-masks`, and `renderer/sprites-low-profile` compiling `vsSpriteMask` and `fsSpriteMask` too.
  - `shaders.gles` `array_and_3d_reads_reach_their_units_and_a_read_without_units_fails`: the row of `fsSpriteMask`, four array units.

## Lights, normals and shutters

Set up a layer with `Light2D` and `Occluder2D` as in chapter 15. Use the
inspector, the scene component commands or their MCP twins. Scripts can
move the entities or change the light kind, height, colour, range, cone,
shadow flag and softness through the generated components. A positive
local X direction casts rays toward the right. One short vertical edge
between a point light and a wall creates a moving band of shade.

The sprite program reads the material's `_BumpMap` as a linear two-channel
normal field. Encode tangent X and Y from -1 to 1 into red and green from
0 to 1. The shader multiplies them by `_BumpScale`, reconstructs positive
Z and applies both transformed sprite axes including flips. Without a map
the normal points out of the plane. Match the normal texture to the whole
page layout, including trimmed rectangles, and use the same normal layout
on all layers of an array. Sliced and tiled sprites use the same folded UV
and unwrapped gradients for colour and normals.

The `renderer.spritesgpu` lighting case checks all three light kinds, layer
selection, flipped normals, emitter width and a moved occluder. Its shared
128 by 128 Metal reference allows one level on Metal. Other backends allow
four levels and at most 80 outlying bytes along the penumbra boundaries.
The test also alternates 15 pairs of warm 640 by 640 readbacks with and
without 24 lights. The median paired difference divided by 24
includes CPU submission.

## Sprites on a tile grid

A tile rule (chapter 11) uses the same sprite sub-asset as a sprite renderer.
Use centre pivots and a one-unit sprite for square tiles. The layer scales
the entire block by `cell_size` in X and Y, positions it at `depth` and
applies `sorting_layer` and `order` to the generated sprites. Sprites on
one atlas page with compatible sorting and materials can share a draw
across block boundaries. Use scene tiles for individually animated objects.
