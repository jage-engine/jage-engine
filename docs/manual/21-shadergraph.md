# 21 - Shader graph

## Game guide - Check a shader graph

A shader graph connects calculations to the surface of a material. Inspect it when an input is missing or a material works on one graphics backend and fails on another.

New Unlit graphs follow scene fog unless you set `"fog": false` in `target`, while an older file without that setting stays clear and warns once by name on import until you save it or set `"fog": true`.

### Trace a colour

1. Open a graph in the editor and locate the final surface inputs.
2. Follow the base colour back to its source. Check whether each input expects a number, a colour or a texture.
3. Give the tint a recognisable value and preview the material.

```text
texture sample -> multiply by tint -> base colour
```

### Check the graph file

For a mesh graph saved as `paint.shadergraph.json`, inspect its properties before compiling.

```sh
jage shadergraph describe paint.shadergraph.json
jage shadergraph check paint.shadergraph.json --target spirv
jage shadergraph generate paint.shadergraph.json --out paint.slang
```

| Operation | Result |
|---|---|
| `describe` | The graph's material inputs |
| `check` | A compilation check for the chosen target |
| `generate` | Shader source for inspection |

Edit the graph to fix an input. Generating the source again replaces edits to the output file.

### Find a graph from a script

For a graph whose **Path** is `Surfaces` and **Name** is `Clay`, use the menu name with the
same capital letters. If the path is empty, ask for `Clay`. The file can have a different name.

```csharp
var shader = Jage.Rendering.Shader.Find("Surfaces/Clay");
if (shader != null)
{
    var material = new Jage.Rendering.Material(shader);
    material.SetFloat("_Level", 0.75f);
    // Assign the material to a renderer and destroy it when finished.
}
```

Here the graph exposes a float with reference `_Level`. A spelling mistake returns null and
prints nearby names once. Library names and aliases take priority. If only code uses the graph,
[include its file in the build](28-build.md#graphs-used-by-scripts). Play warns if the player
would lack a graph it finds.

### Change a property for one renderer

Only `hybrid_per_instance` properties take a block from `SetPropertyBlock`.
Choose that declaration for a tint that varies from one copy to the next.
A `per_material` value belongs to the shared material. The graph check names
these properties so you can see which overrides a block would lose.

### Choose the right world space

Two spaces carry the word world, and a graph must not mix them.

| Space | Measured from | Use it for |
|---|---|---|
| `world` | A point the engine keeps near the camera | Distances and directions inside one frame, and everything that goes back into the mesh |
| `absolute_world` | The scene's zero point | Patterns that must stay in place while the camera travels, such as noise, stripes or a height limit |

Near the scene's zero point both give the same numbers. Far away from it they differ, so a mistake shows up only after the camera has travelled.

To move a vertex in the world and hand it back to the mesh, let Transform start in the space Position was read in:

```text
Position (absolute_world) -> your change -> Transform (absolute_world to object) -> vertex position
```

Transform set to `world` with a position from `absolute_world` moves the mesh out of sight.

### Choose a noise pattern

Gradient Noise blends directions, Simple Noise blends values at three scales and
Voronoi gives the distance to the nearest point and the value of its cell.
Use **Scale** on the first two nodes and **Cell Density** on Voronoi to control
the size of the pattern. Leave **Hash** at `deterministic` for the extra mixing
step. The `legacy` choice skips that step. Both choices give the same cell
values across graphics backends.

**Release note.** Patterns made with Gradient Noise, Simple Noise and Voronoi
move to new positions. Their scale and contrast stay the same.

### Checking existing materials

The node names, port numbers and defaults stay the same. Check your materials under their
usual lighting. Contrast holds the middle of an sRGB ramp fixed. White Balance moves towards
a warmer white with positive Temperature and towards magenta with positive Tint.

Blackbody
now follows lamp colours, fading from dark red to black below 1000 K. Metal Reflectance uses
new swatches, including a deeper gold. Dielectric Specular sets ice to the same reflectance
as water and the Common range to 3 through 5 percent. Fixed gradients switch immediately
after a key.

Checkerboard averages small checks as they recede. The sides of rounded shapes stay in place
as you change the corners. Polar Coordinates uses an exact turn, with the seam on negative Y.

Normal From Texture takes its steps in texels, so inspect relief on non-square maps.
Parallax Occlusion Mapping follows the first crossing of the height field. Fade Transition
keeps both ends fixed as you adjust noise. Noise Sine Wave varies continuously between
integer inputs. Random Range still repeats for a given seed but gives a different pattern.

### Read indirect light in a graph

The Baked GI node returns visible sky plus the cell bounce at the supplied position and normal
when `gi.bounce` is active. This includes Unlit surface graphs on terrain. Light Translucency uses
the same irradiance. Ambient Sky, Ambient Equator, Ambient Ground and Sample SH read the probe alone.

On a mesh these nodes and the Lit stack follow its local ambient light. A `RendererAmbient`
wins over an `AmbientVolume`, including a black value. The three Ambient outputs sample the
selected probe along world +Y, +X and -Y. See chapter 15, "Ambient light in a moving room".

### The engine's own values in a Custom Function

The engine runs a graph several times for one picture: in the prepass, which writes depth and
normals, in the shadow passes and in the forward pass, which writes the colour. A Custom
Function runs in each of them. Its inputs and the functions that start with `sg_` are made for
every pass, so use those where you can. The ones that give light give black where no colour is
written.

The code can also read `gPush`, the values of the current draw, and the engine's lists of lamps
and shadow views. Some of them mean another thing in another pass:

| value | prepass | shadow passes | forward pass |
| --- | --- | --- | --- |
| `gPush.ssao` | nothing (`0xFFFFFFFF`) | the shadow view that is drawn | the texture of the ambient occlusion, or nothing |
| `gPush.depth`, `gPush.opaque` | nothing | nothing | the copies of the scene's depth and colour, or nothing |
| `caster_view(gPush.ssao)` | not the view of this draw | the shadow view that is drawn | not the view of this draw |
| `gPush.material`, `gPush.instance_base` | this draw | this draw | this draw |
| the lamps near a point (`gClusterLights`) | may be those of an older picture | may be those of an older picture | this picture |

Test a value against `0xFFFFFFFF` before you use it as a texture. `caster_view` gives the last
shadow view of the list for an index that is too large: that is safe to read and means nothing.
Let the alpha, the position and the normal depend only on values that are the same in all
passes. Otherwise the prepass cuts another shape than the forward pass.

## Engine reference

`engine/shadergraph` (`jage::shadergraph`) is JAGE's shader graph on Slang: a deterministic JSON graph document, a node library with JAGE's own node functions, a code generator that writes one Slang program per keyword variant through the renderer's material pipeline, Lit and Unlit master stacks with their surface options, graph materials in the renderer, and the Shader Graph panel of the editor. The large-world game's nine graphs are in the shader library and render in the shader graph scene against a stored reference.

Sources: `engine/shadergraph` (graph, node library, node functions in `node_functions.cpp`, generator, material schema, CLI), `engine/shaders/library/renderer/shadergraph.slang` (the runtime every generated file imports) `shadergraph_array.slang` (texture arrays) and `shadergraph_volume.slang` (3D textures), `engine/renderer/src/graph_materials.cpp` (graph materials), `engine/renderer/tests/scenes/shadergraph_scene.cpp` (the large-world scene and its probes), `engine/editor/src/shadergraph_panel.cpp` (the editor commands and the panel). The runtime library (`shadergraph.slang`, `shadergraph_array.slang`, `shadergraph_volume.slang`) is JAGE's code, with the sources named in its comments. The generator writes JAGE's names only, and custom function code calls the runtime and the node functions by JAGE's names.

## The graph document

A graph is a `*.shadergraph.json` (sub-graphs `*.shadersubgraph.json`) with `"format": "jage-shadergraph"`, version 1 (`jage/shadergraph/graph.hpp`):

| Part | Content |
|---|---|
| `target` | the master stack: `material` (`lit`, `unlit`), `allow_material_override`, `surface` (`opaque`, `transparent`), `alpha_mode` (`alpha`, `premultiply`, `additive`, `multiply`), `render_face` (`front`, `back`, `both`), `alpha_clip`, `cast_shadows`, `receive_shadows`, `ztest`, `zwrite`, `workflow` (`metallic`, `specular`), `normal_space`, `clear_coat`, `preserve_specular`, `alpha_to_mask` (alpha to coverage on an opaque cutout under MSAA, chapter 15, "Alpha to coverage"), optional `stencil_compare`, `stencil_ref`, `stencil_read_mask`, `stencil_write_mask`, `stencil_pass`, `stencil_fail`, `stencil_depth_fail` (omitted when default; chapter 15, "Stencil and after-depth-copy opaques"), `gi_albedo` (0 to 1, default 0.5, omitted at default), and JAGE's own `depth_normals` (false keeps every material of the graph out of the depth-normals prepass, chapter 15; written only when false, and no material overrides it), `fog` (always written, on for new graphs, off when missing in an older file, used only by Unlit targets, applies built-in `mix_fog` in `sg_forward_unlit` and `sg_terrain_forward_unlit`), and `fog_max` (Lit target only, range 0 to 1, default 1.0 and written only when not 1.0: caps the fog opacity applied in `sg_forward_lit`), `translucency_distance` (Lit target with `subsurface` `leaf`, metres, 0 everywhere, written only when not 0), and `subsurface` (Lit target only: `none`, `skin`, `transmission`, `leaf` ("Light through leaves" below), omitted when `none`; `skin` emits `sg_forward_lit_skin<true>` with `kNeedsSkin` and joins `forward-skin` / `skin-scatter` when opaque, `transmission` emits `sg_forward_lit_skin<false>` for backlit Burley transmission on foliage, cloth or wax without a split pass, paired with the `SurfaceDescription.Thickness` master block, default 1.0) |
| `properties` | the blackboard: `id`, `name`, `reference` (the material property name, `_BaseColor`), `type` (`float`, `vector2` to `vector4`, `color`, `boolean`, `texture2d`, `texture2d_array`, `texture3d`, `cubemap`, `matrix2` to `matrix4`, `sampler_state`, `gradient`), its value, float mode and range, HDR colour mode, default texture and default type, `use_tiling_offset`, `exposed`, `declaration`, sampler filter and wrap, gradient keys, `custom_binding` (sub-graph inputs whose connection Branch On Input Connection tests) |
| `keywords`, `dropdowns` | boolean and enum keywords (`reference`, entries, default), sub-graph dropdowns |
| `nodes` | `id` (stable across saves; `n<number>` for nodes the editor adds), `kind`, canvas position, `settings` (the kind's serialised fields under JAGE names), `inputs` (unconnected input values that differ from the port default: value, UV channel, space, screen mode, texture) |
| `edges` | `from_node`, `from_port`, `to_node`, `to_port`; one edge per input |
| `vertex_blocks`, `fragment_blocks` | the master stack: Block node ids in stack order |

Equal graphs write equal bytes: nodes sorted by id, edges sorted and deduplicated, floats written as the shortest text that reads back as the same float (`Graph::to_json`, `canonicalise`). `from_json` checks every reference (edge ends, property nodes, blocks) and names the first problem.

## Node library

`jage shadergraph nodes` lists 195 node kinds (`node_kinds()`, `library_json()`) with their category, title and ports. The ports carry slot ids, names, types and defaults, which graph files reference. 107 kinds compute one function per node and mode (`function_kind`): the 160 node functions of the next section. The others (Multiply, DDX, DDY and DDXY, the texture samplers, Property, Keyword, Sub Graph, Custom Function, Swizzle, Split, Transform, Parallax Occlusion Mapping, the noise nodes, Terrain Surface, Terrain Surface At Position, the Scene and Camera nodes, Switch, ...) have hand-written generators. The generator resolves connected inputs and uses each free port's binding or default. The section on construction below defines the resulting values.

### Noise hashes

`shadergraph_noise.slang` uses the XOR combination of Jarzynski and Olano,
*Hash Functions for GPU Rendering*, sections 4.1 and 5, and the 32-bit primes
and first fold of the [xxHash specification](https://github.com/Cyan4973/xxHash/blob/dev/doc/xxhash_spec.md).
This is a lattice hash for textures. The combination trades the long-range
repetition risk of a linear combination for fewer operations than hashing each
axis in turn. JAGE offsets the Y product by PRIME32_5 so that opposite cells
around zero do not share the same sign symmetry.

1. Multiply X by PRIME32_1 and Y by PRIME32_4, offset Y and XOR the two words.
   For a volume add Z times PRIME32_3. All integer arithmetic wraps at 32 bits.
2. With `hash` absent or `deterministic`, XOR the word with itself shifted right
   by 15. With `legacy`, omit the fold. Use different odd multipliers for the
   outputs, in order PRIME32_2 (PRIME32_4 for the fast path), PRIME32_3 and
   PRIME32_1. This keeps the first result independent of the width requested.
3. The float result is the upper 24 bits divided by 16777216, exactly in [0, 1).
   For a finite float argument, clamp each component to [-2147483648, 2147483520],
   the limits representable both as float and signed 32-bit integer, then truncate
   towards zero and take the unsigned bits. The nodes take the floor of the scaled
   UV first, so that a negative UV lies in the same cell as its interpolation.

The Custom Function names are `sg_hash_fold_2_1_float` and its variants with
input and output widths 2 to 1, 2 to 2, 2 to 3, 3 to 1 and 3 to 3. Replace
`float` with `uint` for integer arguments and results. The fast forms are
`sg_hash_fast_2_1_float` and `sg_hash_fast_2_2_float`. Generation translates
earlier hash identifiers in saved inline and file functions. The graph and
the digest of an included file keep the supplied spelling.

`sg_noise_corners` shares the two axis products across four corners in row
order. Gradient Noise uses the quintic fade of Perlin and Simple Noise uses
the cubic fade with octave weights 1/8, 1/4 and 1/2. For Worley's nearest
point, `sg_noise_row` shares one Y product across three neighbours. The
first point in row order wins a tie. The angle still deforms the feature
positions after the hash. The interpolations and trigonometry have the
ordinary float tolerance of the renderer.

### Node functions

`node_functions()` in `engine/shadergraph/src/node_functions.cpp` describes 160 node functions. Each has a name, slots and a Slang body. The slot ids, parameter names, types, defaults, bindings, colour flags and stages form the interface that saved graphs use.

Names follow one scheme: `sg_` and the node in snake case (`sg_lerp`, `sg_replace_color`), then `_` and the mode for a node with modes (`sg_blend_overlay`, `sg_rotate_degrees`, `sg_colorspace_linear_to_rgb`, `sg_scene_depth_eye`, `sg_sample_gradient_v1` for the node's version 1); the generated function appends the concrete type of its dynamic vector or dynamic matrix slots (`sg_add_float3`, `sg_matrix_transpose_float3x3`), functions without dynamic slots keep the base name (`sg_contrast`). JAGE generates single precision, so no precision suffix is needed. A body names the concrete dynamic types `$vector` and `$matrix`; `node_function_text` writes the function for a pair of them and `generate_node_function` adds the call with the node's inputs and output variables.

Custom Function code calls node functions by their JAGE names at the concrete type (`sg_lerp_float3`): the generator finds those calls (`node_function_uses`) and adds the functions before the code.

Sign selects -1, 0 or 1 per component by comparing the input with zero. Both signed zeros give 0. This keeps the negative result explicit even when the compiler reduces a lane to a single comparison. On D3D12 a signed one-bit conversion of that comparison gave +1 for -1.6 on a Radeon.

Modulo takes the sign of the dividend. The shader subtracts the nearest multiple of the divisor's magnitude from the dividend's magnitude, adds one divisor back for a negative remainder and restores the dividend's sign. Taking the fractional part of the quotient in `fmod` gave almost 3.5 for 7 modulo 3.5 on the Radeon. On Metal, for a dividend one float closer to zero than -7 and a divisor of -3.5, `fmod` gave a small positive value instead of nearly -3.5. The `shadergraph.shadergraphnodes` cases check the exact multiple and its two neighbouring floats.

The large-world game's node kinds come first and are all present: Property, Block, Multiply, Sample Texture 2D, Add, Lerp, Clamp, Branch, Time, Sine, Vector 1, Normal Strength, Power, Swizzle, UV, One Minus, Divide, Saturation, Normal Blend, Rotate, Parallax Occlusion Mapping, Tiling And Offset, Scene Depth, Screen Position, Hue and the ones used once or twice.

JAGE's typing rules (`library.hpp`) give every dynamic slot its concrete type and every connection its conversion: the dynamic slot rule (`dynamic_vector_type`: a dynamic vector takes the smallest connected width other than 1, Float when nothing or only scalars connect; `dynamic_matrix_type`: the smallest connected matrix), the output adaptation rule (`adapt`: narrowing truncates, widening pads with 0 and a final 1 for Vector4, a scalar repeats), the slot default rule (`default_value_text`: an unconnected input reads its value, its binding such as `inputs.uv0.xy` or `inputs.world_position`, a colour slot's sRGB value through `sg_srgb_to_linear`), Multiply by its connected types (with one matrix the matrix keeps its size and the other input and the output take its vector width, a Vector3 into a Matrix4 read with w = 1; two matrices multiply at the smaller size; otherwise the component-wise product), Boolean slots as `float`. Hand-written nodes that need a function generate JAGE's (`sg_refract_safe`, `sg_parallax_occlusion_mapping`, `sg_voronoi`, ...).

A node of a kind the library does not have stays in the graph's shape, is reported in the generation's `unsupported` list, and its outputs read zero.

### Construction of node bodies

The node library defines the ports, their numbers, modes, defaults and stages. Simple arithmetic,
comparisons, component selection, matrix rows and columns, and calls to runtime readers have their
ordinary mathematical or data-layout meanings. The following rules define the other outputs.
Color reads RGB as sRGB except for HDR in version 1 and above, where the stored components are
linear. Alpha stays linear. Constant rounds the selected mathematical constant to a float.
Tau is twice pi.

| Node | Definition |
|---|---|
| Contrast | Scale linear colour about the decoded sRGB midpoint so a half-grey swatch stays put. |
| Hue | Add the offset in turns to the HSV hue, keeping the minimum and maximum channel values. |
| Colorspace Conversion | Pass through like spaces, convert between linear and encoded sRGB with the runtime curves and take HSV on encoded RGB. |
| Saturation | Interpolate from the Y component of linear sRGB to the input. |
| White Balance | Move the neutral white along the daylight axis and across it for tint, adapting colours in cone space. |
| Replace Color | Blend to the target inside the colour mask. |
| Color Mask | Fill a ball of radius Range in RGB, fading linearly to zero across Fuzziness, with a hard boundary at zero fuzziness. |
| Channel Mixer | Multiply by a matrix whose rows are the three channel settings. |
| Invert Colors | Complement selected channels about one half, leaving the other channels alone. |
| Blend | Mix the base with the selected two-input operation by Opacity. |
| Dither | Subtract one of sixteen ordered thresholds selected by the screen pixel. |
| Fade Transition | Ramp from zero to one with noise ordering the transition and contrast narrowing its width. |
| Normal Blend | Add slopes and multiply heights for whiteout, or turn the detail normal with the base for reorientation. |
| Normal Reconstruct Z | Lift the disk onto the upper unit hemisphere, projecting points outside it onto the rim. |
| Normal Strength | Move from the flat normal to the supplied normal, extending only the slopes past full strength. |
| Normal Unpack | Decode the tangent map with the runtime reader or expand object RGB from the unit interval to signed components. |
| Normal From Height | Subtract the surface gradient of the scaled height from the world normal and express the unit result in the requested frame. |
| Normal From Texture | Use three red samples to estimate the slopes across the texture along U and V. |
| View Vector | Point to the camera in perspective or to the point on its plane along a parallel ray in orthographic projection. |
| Scene Depth | Read device depth or reconstruct linear depth in far-plane units or eye units. |
| Scene Depth Difference | Subtract the fragment's depth from the sample, projecting for raw mode and using view distance for eye or near-to-far distance for linear mode. |
| Blackbody | Look up the lamp's linear colour at the supplied kelvin value and fade the coolest shade to black at zero. |
| Sample Gradient | Locate the colour and alpha segments independently and interpolate their endpoints in the selected mode. |
| Dielectric Specular | Return normal-incidence reflectance for the material, common slider or specified index of refraction. |
| Metal Reflectance | Select a linear colour swatch by metal. |
| Calculate Level Of Detail | Use the sampler for clamped level, or the logarithm base two of the longest screen step in texels since each mip halves both axes. |
| Random Range | Scale a repeatable fraction of the two-component seed into the requested interval. |
| Noise Sine Wave | Add a repeatable offset between the two bounds to each sine. |
| Sawtooth, Square, Triangle | Repeat every unit, wrapping the signed ramp at half a turn, switching sign there or reflecting the ramp about zero. |
| Sphere Mask | Fill the sphere and fade across an outer shell of thickness one minus Hardness. |
| Projection, Rejection | Keep the component parallel to B or its orthogonal remainder, taking a zero axis to have no parallel component. |
| Fresnel Effect | Raise the complement of the clamped facing cosine to Power. |
| Rotate About Axis | Preserve the parallel component and rotate the perpendicular plane by the right-hand rule. |
| Refract | Scale the tangent component by the ratio of indices and choose the inward normal component that restores unit length. |
| Checkerboard | Average the parity of the two periodic half-cells over the pixel's UV box. |
| Rectangle | Intersect two centred strips, by the smaller coverage for speed or by their product for a box filter. |
| Rounded Rectangle | Offset a smaller box outward by Radius so its outside dimensions stay fixed. |
| Ellipse | Draw the unit disk in coordinates scaled by Width and Height. |
| Polygon | Draw a regular polygon with circumradius one in those same coordinates. |
| Rounded Polygon | Roll a disk inside each side and join its arcs with the remaining straight edges. |
| Polar Coordinates | Return radius in half-widths and signed clockwise turns from positive Y, scaled by the two controls. |
| Rotate | Rotate UV clockwise about Center so the sampled picture turns counterclockwise. |
| Twirl | Rotate UV counterclockwise by Strength radians per unit of radius, then translate. |
| Radial Shear | Add the clockwise perpendicular displacement weighted by squared radius, then translate. |
| Spherize | Add a radial displacement weighted by the fourth power of radius, then translate. |
| Flipbook | Count whole tiles in row order, wrapping both ways and reversing the selected axes. |
| Parallax Mapping | Use the runtime's single centred height step with the selected channel and bias. |
| Parallax Occlusion Mapping | Intersect a view ray with sampled height segments and report both shifted UV and depth along the ray. |
| Triplanar | Blend the three plane projections with powers of absolute normal components and align detail normals with their planes. |
| Transform | Convert via the render frame, applying translation only to positions and normalising at the destination when requested. |

#### Colour controls

Use the [CSS Color 4 sRGB curve and matrices](https://www.w3.org/TR/css-color-4/#color-conversion-code).
The contrast pivot is `((0.5 + 0.055) / 1.055)^2.4`, the point midway along an encoded ramp.
The second row of the RGB to XYZ matrix gives the saturation pivot for each colour.
For HSV, the largest channel fixes the centre of one of three sectors at 0, 2 or 4 sixths of
a turn. Divide the difference of the other channels in cyclic order by the span from smallest to
largest to get the signed offset within that sector. Grey has zero offset and zero span.
Saturation is span divided by maximum, zero at black. In the reverse direction each primary is
full within one sixth of its centre, falls linearly over the next sixth and is absent beyond it.
Scale this profile by the span and add the minimum. Hue uses the span directly, avoiding a
division by the maximum followed by the inverse multiplication.

White Balance uses the chord between the daylight whites D65 (0.3127, 0.3290) and D50
(0.3457, 0.3585) in CSS Color 4. A straight line through these two anchors gives a uniform
control and avoids a fitted colour temperature curve. The signed controls are percentages
clamped to one interval in either direction, so the white stays inside the chromaticity triangle.
Write `t = Temperature / 100`, `u = Tint / 100`. The white is D65 plus
`t (0.033, 0.0295) + u (0.0295, -0.033)`. The second vector is the first turned a quarter
turn, giving tint equal travel towards magenta without moving along the temperature axis.

Use the linear Bradford matrix B from [ICC.1:2022, Annex E.3](https://www.color.org/specifications/ICC.1-2022-05.pdf)
and the CSS linear sRGB to XYZ matrix M. With `W(x,y) = (x,y,1-x-y) / y`, adapt by multiplying
each component of `B M In` by `B W(x,y) / B W(D65)` and transforming back by the inverse of
`B M`. For an exact identity at neutral, add only the change in response to In. The shader's
two shift vectors are the changes in the numerator of that gain minus one, with denominator y.
For either step (a,b) compute `B (a,b,-a-b) / (B W(D65)) - b`. This leaves a single varying
reciprocal. The number test works with the two full XYZ whites and computes the inverse in double.

Blackbody uses the 98 lamp filters from 1000 to 30 mired in steps of ten. To reproduce them,
sum [Planck radiance](https://cie.co.at/eilvterm/17-24-005) times each
[CIE 1931 two-degree colour-matching function](https://cie.co.at/datatable/cie-1931-colour-matching-functions-2-degree-observer)
(CIE 018:2019 Table 6, DOI 10.25039/CIE.DS.xvudnb9b, CIE, Vienna, 2019,
[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)).
For each integer wavelength L in nm from 360 to 830 the weight is
`1 / (L^5 (exp(14388000 / (L T)) - 1))` at T kelvin. The common multiplier cancels.
Transform XYZ to linear sRGB, set negatives to zero, divide by the largest channel and round
to eight decimal places. The shader blends adjacent entries at row
`(1000 - 1000000 / T) / 10`, clamped to [0,97]. Use the last interval at its right endpoint.
Scale the first colour by the fraction of 1000 K reached for a continuous fade to black.
The number test starts with integrated chromaticities before clipping and checks a midpoint too.

Sample Gradient finds the first key at or after Time on each track, or the last if Time
exceeds all keys. Interpolate from the preceding key by the fraction of the interval covered,
clamping at the ends. For Fixed take the right key throughout the open interval and the key
itself at its time. Version 0 decodes sRGB before mixing. Version 1 uses linear colours,
going through the runtime's [Oklab](https://bottosson.github.io/posts/oklab/) conversions
for perceptual mixing. Alpha stays linear in both versions.

The material colours for iron, copper, gold, aluminium and silver are the linear F0 values in
[Hoffman, Physics and Math of Shading, Table 1](https://blog.selfshadow.com/publications/s2013-shading-course/hoffman/s2013_pbs_physics_math_notes.pdf).
JAGE's other five are artist swatches. Specify them as a grey value plus a red offset and
the opposite blue offset in percentage points. Titanium (50,+2) is dark and slightly warm,
chromium (56,0) neutral at the low iron channel, cobalt (62,-2) cool and nickel (62,+4)
warm at the same brightness in green, platinum (68,+2) lighter and less saturated than nickel.
Six percentage points separate adjacent grey steps, and the smaller two-point tints keep them
recognisably grey. For Common use the table's low to high plastic interval of 3 to 5 percent.
Glass takes its middle, rust the low setting as a matte coating, and ice uses the water setting
of 2 percent. A custom index n gives the squared normal-incidence amplitude
`((n - 1) / (n + 1))^2` relative to air. Negative indices stop at zero.

#### Blending and masks

For base b and layer l use [Compositing and Blending Level 1, section 10](https://www.w3.org/TR/2024/CRD-compositing-1-20240321/#blending)
for Multiply, Screen, Overlay, Hard Light, Darken, Lighten, Difference and Exclusion.
The other settings use the following arithmetic before interpolation by opacity.

- Overwrite returns l. Linear Dodge adds, Subtract subtracts l, Linear Burn subtracts one from the sum.
- Hard Mix thresholds the sum at one. Negation folds the sum back down after one.
- Linear Light adds twice the layer's signed departure from half and clips to the unit interval.
  Add Sub exchanges the two inputs and preserves the extended range.
- Soft Light blends b towards its square or square root by twice the distance of l from half.
  The two curves respectively darken and lighten while preserving black and white.
- Divide takes b over l. Dodge takes b over the complement of l. Burn complements the ratio
  of the complement of l to b. Vivid Light uses Burn below half base and Dodge above,
  stretching each half to the full divisor range. Floor divisors at the reciprocal of 65504,
  the largest finite half, so a unit numerator stays in range.
- Pin Light keeps the smaller of l and twice b below half layer. Above it, keep the larger
  of l and twice b minus one. This splits a two-unit ramp into two one-unit clamps.

Dither ranks the four pixel parities in diagonal pairs. For each bit of x and y the rank is
`2 (x XOR y) + x` on those bits. The low bits choose the group of four and the high bits
choose the rank inside it, spreading successive thresholds across the tile. The sixteen
interior points of seventeen equal intervals leave both endpoints clear.

For Fade Transition take unit noise n and unit fade f. A displacement that vanishes at both
endpoints has the simplest polynomial factor `f (1 - f)`. Give it opposite signs and equal magnitudes
around mid noise by multiplying by `(2 n - 1) max(0, FadeContrast)`. Add to f and clamp.
For either sign the quadratic is monotone wherever the result lies strictly between zero and one.
With a zero width the colour and sphere masks test inclusion directly. A zero width cannot
turn an exact hit into a division by zero.

#### Geometry and sampling

For the checker, a cycle on an axis is `Frequency (UV + 0.5)`, preserving the phase at the
centre of the tile. The two half cycles have values -1 and +1. A continuous primitive is
`abs(frac(x) - 0.5)`: it falls at unit speed then rises at unit speed. Its difference at the
ends of a pixel divided by the span is the mean. Use the sum of absolute screen derivatives
for each box width and reduce the centre modulo one before adding the half widths.
A minimum span of 2^-12 cycles retains roughly twelve bits of precision in the subtraction
with single precision near one. The two axis means multiply because the box is separable.
Equal signs select B, opposite signs A. Whole periods contribute zero to the signed mean.

For a strip, edge coverage is one half at the boundary, increasing by one per pixel inward.
Limit it by the strip width divided by pixel width in the area version, which accounts for
both edges of a thin strip. For the box of half extent e, inset by the clamped corner radius r.
The excesses are `d = abs(UV - 0.5) - (e - r)`. Outside, the positive parts form the vector
from the nearest point. Inside, the larger component is the negative distance to the nearest
face. Add these mutually exclusive terms and subtract r. The same centred coverage ramp
applies to signed distances with a pixel width given by the sum of their absolute derivatives.

Map the ellipse and polygons into a unit disk with each axis divided by its half extent.
Floor full extents at one single-precision step at one before division. For a polygon the
angle from an edge normal to a vertex is `a = pi / max(Sides, 3)`. Fold the angle from
negative Y into the nearest sector using the reflection symmetry around the Y axis. In that
sector a unit circumradius gives perpendicular support cos(a) and half edge length sin(a).
Subtract the support from the normal projection for an ordinary side. For rounded corners
shrink both lengths by one minus the unit Roundness. Use the perpendicular distance within
the remaining segment, the Euclidean distance to its end beyond it, then subtract the lost
support as disk radius. The outer support stays unchanged even at full rounding.

Write p for UV minus Center. The clockwise perpendicular is (p.y,-p.x). Its sine-weighted
sum with the cosine-weighted p gives Rotate, and reversing the sine gives Twirl. A full
turn is 360 degrees, so polar angle is atan2(p.x,p.y) divided by that angle in radians.
Choose zero angle at the origin. Squared radius is the first smooth even weight that vanishes
there for shear. Squaring it again moves the spherical stretch further towards the rim.
For an axis n of unit length, `n cross p` gives the perpendicular and crossing once more
gives the negative radial component, so add the first times sine and the second times one
minus cosine to the original point. A zero axis leaves it unchanged.

Noise Sine Wave linearly interpolates the grid values at the two integers around each
component, using row zero and the fast hash for version 0 or the folded hash for version 1.
The bounds choose the offset range. Random Range uses the two seed bit patterns as grid
coordinates so fractional seeds remain distinct. The high 24 bits give a unit fraction
as in "Noise hashes". The signed saw is twice the fractional part after a half-period
shift minus one. The triangle is one minus four times the distance from mid period.

Normal From Height uses [Mikkelsen 2010, equations 3 and 4](https://mmikk.github.io/papers3d/mm_sfgrad_bump.pdf#page=2).
Multiply the perturbed normal by the absolute projected area before normalising to cancel
the division. A collapsed patch keeps its normal. On the orthogonal sample grid of Normal
From Texture the two dual axes are the axes themselves. One step along each gives the
difference from the centre. Strength is height per sample step. Twice Offset in texels makes
the default half select one immediate neighbour on each axis, including rectangular maps.
Normal Blend follows [Blending in Detail](https://blog.selfshadow.com/publications/blending-in-detail/).
For reorientation expand the shortest rotation from +Z to A into its XY and Z parts. At -Z
select a half turn about X. Reconstruct Z solves the unit sphere and normalises at the rim.

Refract uses the projection of the incident ray onto the tangent plane, multiplied by the
source to medium index ratio. The remaining squared length is one minus the squared ratio
times the squared sine of incidence. Indices below air use one. Past the critical angle,
Safe keeps the tangent with zero intensity and Critical Angle reflects with unit intensity.
Otherwise return transmission using the runtime's dielectric reflectance when leaving
the denser medium and the [Schlick approximation](https://cseweb.ucsd.edu/~tzli/cse272/wi2022/homework1.pdf)
when entering it.

Parallax uses centimetres, converted to metres. For occlusion, divide by the mean absolute
repeat count above one to preserve relief proportions on smaller tiles. Convert the ray's
lateral travel to UV by the inverse object X and Z scales and primitive dimensions. Limit
the grazing path to one metre for unit geometry. Use one to 256 layers, from a single
segment to one layer per code of an eight-bit map. Following
[Tatarchuk 2005, slides 14 to 16](https://cgg.mff.cuni.cz/~pepca/lectures/pdf/Tatarchuk-ParallaxOcclusionMapping-Sketch-print.pdf),
interpolate the first pair whose ray-minus-surface heights bracket zero. A single fraction
gives both UV travel and ray depth. Fade both over one mip from the threshold. Triplanar
divides axis magnitudes by their maximum before raising to Blend. The common factor cancels
when normalising and at least one weight remains one even with large exponents. A zero normal
selects XY. For detail maps add weighted lateral slopes in each plane and multiply that
plane's normal component by the unsigned height before summing.

View Vector projects the vector to the camera onto its backward axis for a parallel
projection. The tangent frame stores the tangent, bitangent and normal in rows. Transform
uses the position of the fragment as its tangent origin. Screen XY maps clip coordinates
to the unit interval. The inverse undoes this map and uses the inverse view projection.
Version 0 and 1 graphs keep their saved conventions. Tangent conversions use normals,
absolute world offsets act on positions, view inputs on the way to tangent or absolute world
take translation, and the object and view legs respectively request and omit normalisation
for directions. Version 2 uses the quantity selected in the node.

### Graph runtime inputs

The vertex and fragment entries set up the same camera and draw values so a node can change stage
without changing its inputs. An indirect draw shares one instance record and selects a separate
element of the draw buffer per instance. The typed readers use consecutive words and return zero
past the element's stride, so a short record cannot supply values from the next instance.

The camera supplies the non-reversed depth coefficients, screen size and projection parameters of
the built-in shader variables. The graph keeps its own render origin beside those values so bounds,
object positions and view vectors agree far from the origin. A gradient carries separate colour
and alpha counts so keys need not coincide.

### Graph arithmetic

Positions include translation, directions omit it and normals take the inverse transpose.
An interpolated tangent frame can stretch or skew, so the inverse uses its cofactors and preserves
the sign of a small determinant. A rigid view only needs the transposed rotation and the opposite
translation in that frame. A screen position keeps its homogeneous divisor until projection.

The sRGB curves apply per colour channel and leave alpha alone. Below the positive knee the graph
extends the linear segment to negative inputs. For a power that must stay defined at zero even with
a negative exponent, the base magnitude has a floor of `2^-23`. HDR decode blends the stored alpha
with one before applying that power, so the same operation can ignore an unused alpha channel.

Two-channel normals recover Z from the unit sphere before scaling X and Y, preserving the original
Z when a graph changes the bump strength. An unused red or alpha channel equal to one lets their
product select the stored X in either layout. A texture in the engine's RGB layout uses all three
components directly.

The Schlick helpers return the transmitted fraction, one minus the reflected fraction. A graph may
supply the grazing reflectance in place of one, so the two endpoints have weights `1 - (1-u)^5`
and `(1-u)^5`. For exact dielectric Fresnel the normal-incidence value follows by setting `u = 1`.

### Cell coordinates and noise

The noise nodes take the floor before hashing a lattice position. At -0.25 the left sample
therefore belongs to cell -1 and the right sample to cell 0. For Noise Sine Wave the weights
are 0.25 and 0.75. Both versions use the half-open interval described in "Noise hashes".
Random Range reads the seed bits directly so nearby fractional seeds can give distinct results.

## Indirect light and the prepass

The Baked GI node reads the final gather at the fragment's pixel and checks its depth.
This includes the terrain and terrain with holes. Transparent graphs and those that
skip the prepass take the cell lighting instead (chapter 15, "Final gather").

The alpha of the prepass normal describes the opaque colour. A graph using built-in
fog writes 1. An Unlit graph with fog off writes 0.5, so the capture keeps its colour
unchanged. A graph using a Fog node or capped mesh fog writes 0, as does a legacy
surface with its own fog calculation. Rays reaching those pixels use the world field.

## Generated code

In an indexed player (chapter 28), `write_generated` returns the cache name without writing the generated source. For every shader file it leaves out, however a graph names it (below the graph's folder, from a sub-graph or by `guid:`), the build packages a `.jagefn` record with a SHA-256 digest, the node functions called, the scene, terrain, texture and time access markers, a digest of each word the file names, by which a graph knows whether the function reads one of its globals, and one line per function that a node can name with what it reads ("Shadows that rest"). The SHA-256 digest identifies the file body in the graph hash. The build compiles the full function. The player reconstructs the same hash and resource requirements from the record. A Custom Function file whose ending is no shader's ships as it is, and the player reads the file itself. Test `shadergraph.shadergraph` compares the two forms, also for a function that moves the vertex position by the time or a global.

`generate(graph, options)` returns one Slang file per keyword variant (`GeneratedShader`) in JAGE's names and layout. In order: the header naming the graph and its master stack, for a terrain domain graph the world terrain's split of the GL device's texture units (`#define JAGE_SLOTS_2D 9`, `JAGE_SLOTS_ARRAY 4`, `JAGE_SLOTS_CUBE 1`, plus 1 array unit per extra graph `Texture2DArray` property up to 3 above the 6-unit 2D floor, chapter 15, "Texture slots") and for a mesh graph that reads a texture array 10 2D, 3 array and 1 cube unit (chapter 07, "Texture slots"; 11, 2 and 1 for a mesh graph with `TerrainSurfaceAtPosition`, and 8, 5 and 1 for one with both; a graph that reads 3D textures takes 1 3D unit per distinct `Texture3D` property out of the 2D count while keeping at least 6 2D units, giving 12 2D, 1 cube and 1 3D for one volume alone, 9 2D, 3 array, 1 cube and 1 3D with arrays, 8 2D, 4 array, 1 cube and 1 3D on terrain, and 7 2D, 5 array, 1 cube and 1 3D on terrain with one extra texture array, clamping and reporting an issue beyond that cap; for WGSL a graph that reads the lighting, a lit one or one with a lighting node, adds `#define JAGE_SLOTS_2D_WGSL <n>`, the 2D units WebGPU's 16 sampled textures a stage leave beside its other units and the six pass textures it binds by name, 10 for a mesh graph without arrays, 3D textures or cubemaps, chapter 07, "Pass textures"), `import shadergraph;` (and `import shadergraph_array;` when the graph reads a texture array, `import shadergraph_volume;` when it reads 3D textures, `import shadergraph_globals;` with Global properties), then sections under `// ---- ... ----` headers: the keyword constants of the variant; the material properties (a static per value and `load_graph_properties`, which fills them from the block); the node functions (JAGE's `sg_` functions and the hand-written nodes' own); the graph: `kSGBlocks` (the master stack's blocks), `SGVertex graph_vertex(SGInputs inputs)` and `SGSurface graph_surface(SGInputs inputs)`, one variable per node output named `<title>_<id>_<port>` in snake case (`multiply_n3_out`, `sample_texture_2d_n4_rgba`; the port id is appended when two ports share a name, nodes whose output is a constant use `<title>_<id>`); then JAGE's entry points: `vsMain`, `fsMain` (the forward pass, lit or unlit), `fsMainDebug` (the forward pass with the debug views, through `sg_forward_lit_debug`; an unlit graph's makes `fsMain`'s call, chapter 15, "Debug views"), `fsDepthNormals`, `vsShadow` and `fsShadow` (the ShadowCaster pass), and for mesh-domain graphs an `#ifdef JAGE_IMPOSTOR_CAPTURE` pair (`vsImpostorCapture` and `fsImpostorCapture`, listed by `capture_entry_points` and omitted from `entry_points`, `debug_entry_points` and shipped shader packs; chapter 15, "Impostors"). Custom Function nodes can query `sg_impostor_capture()` (true only during GPU impostor capture) and call `sg_terrain_base_blend(position, normal, height, falloff, up, noise)` (returns 0 during capture while recording its parameters into the impostor header). A texture property's statics are its handle `<reference>`, `<reference>_sampler`, `<reference>_texel_size` and, for 2D textures, `<reference>_tiling_offset`; it reads as the runtime's texture object built from them (`texture_object`: `sg_texture2d(<reference>, <reference>_sampler, <reference>_texel_size, <reference>_tiling_offset, ...)`, the tiling and offset (1, 1, 0, 0) without `use_tiling_offset`, and the array, 3D, cube and sampler twins). A gradient property is the function `<reference>_gradient()`.

- Keywords are compile-time constants of the variant (`static const int _GLOW = 1;`), never preprocessor defines; each variant is its own program (`GenerateOptions::keywords`, a material's keyword values).
- Properties live in the material's property block, a storage buffer of float4 slots (`gGraphProperties`) at the draw's material (`Material::graph_properties`): one slot per scalar, vector or colour, two to four per matrix, three per 2D texture (bindless index and sampler, texel size, tiling and offset), two per array, cube or 3D texture. Texture handles, samplers, flags, texel sizes and global indices always read from the draw's material block (`sg_material_slot`), so they stay dynamically uniform per draw (the low profile's rule, chapter 07); scalars, vectors, colours, matrices and 2D `<texture>_ST` tilings read through `sg_slot`, which follows a per-instance override block (`Instance::bounds_min.w` plus `SGPush::graph_instance_base`) when a `PropertyBlock` overrides values without changing textures (chapter 15, "Material overrides"). Inline textures of unconnected texture inputs and inline sampler states become implicit properties (`_SGTexture_<node>_<port>`, `sg_sampler_<filter>_<wrap>`).
- Sub-graphs generate one function each (`sg_subgraph_<name>_<hash>`): properties in blackboard order as inputs (a `custom_binding` property adds its `bool <reference>_<id>_connected`), `SGInputs inputs`, the output node's inputs as outputs. Sub-graph keywords join the shader's keywords; dropdown choices make separate functions.
- Files a material reads: `PreparedGraphMaterial::files` names the graph, its sub-graphs and its includes below the assets folder, and a change of one of them reads the material again (chapter 15, `Entry::uses`). The names are the same when the project was opened through a link: the graph is read by its real path, which the link spells differently (`renderer.shadergraphmaterials`).
- Custom Function nodes keep their HLSL (inline body or a file through `IncludeResolver`) with the `_float` naming of the function itself, which the code defines. Their code reads files below the shader roots only (chapter 07, "Shader roots"): an `#include` in a body that is absolute outside them or climbs out with `..` fails the compile with `include "<as written>" is outside the shader roots`, and the folder resolvers take a file or sub-graph reference below the graph's folder only (the working folder for a graph named by its bare file name), refusing an absolute one or one that leaves it with `"<as written>" is outside the graph's folder`. That bound is the graph's folder, not the project (a decision that bounds the other document references by the project): a graph, its sub-graphs and its include files are copied, shipped and handed to `jage shadergraph` as one folder, and those commands have no project at all, so a reference above the folder would make a graph that resolves in one place and not after a copy; a file elsewhere in the project is reached by `guid:`. A link inside the folder that leads out of it is refused by the same rule. A `guid:` reference is looked up in the index the caller hands the resolver and taken as it maps: the index comes from the project's asset manifest (`graph_guid_map`, mapping each non-missing entry's asset id and legacy id to its path inside the assets folder). `load_graph_material`, `load_terrain_graph_material`, `prepare_graph_material`, runtime graph hashing, vegetation class baking, the material assets C# reads without a renderer (`Material.FromAsset`) and the editor's `shadergraph.*` commands populate it from the project's manifest (building the map once per scene, manifest snapshot or editor session where available). The map is one shared `GraphGuidMap` that every `GraphMaterialSource` of a project and the resolvers point at, not a copy per material; a source without one reads the `assets.manifest.json` beside its assets folder. The streamed reader and the C# material assets keep theirs in a `GraphGuidCache`, which builds the map again for another manifest snapshot or assets folder and holds the snapshot it was built from, so a later snapshot cannot take that address and be served the old map after the manifest changed twice between reads. Three paths keep an empty index because they sit outside any project manifest: standalone `jage shadergraph` CLI invocations without a project, built-in engine-library shaders checked by `ShaderUtil.ShaderHasError`, and the engine-library `shadergraph-low-profile` probe. A relative sub-graph or include reference written inside a sub-graph reached by `guid:` resolves against the master graph's folder (the resolver's root), not the sub-graph's own folder. The code uses JAGE's names; a name the runtime does not declare fails to compile, named by the compiler. The node functions the code calls are added before it ("Node functions" above).
  Inline bodies remain HLSL text inside shipped graph documents. The client build strips standalone shader source files and retains metadata for file functions (chapter 28).
- Gradients: a Gradient node, a gradient property (`<reference>_gradient()`) and an unconnected gradient slot are an `SGGradient` value built by the runtime's `sg_gradient(mode, color_count, alpha_count, color_keys, alpha_keys)`: the mode (0 blend, 1 fixed, 2 perceptual), the two key counts and the keys as two arrays of eight, `float4[8]` of colour keys (r, g, b, time) and `float2[8]` of alpha keys (alpha, time), written as array constructors with the keys past a count zero. A gradient document without keys is white from start to end and opaque. The array constructor is plain Slang, so the same text compiles for Metal, D3D12 and Vulkan.
- Custom interpolators: vertex blocks `VertexDescription.<name>` with a width carry a value to the fragment stage in four float4 varyings (`custom0` to `custom3` of `SGVertex`, `SGInputs` and `SGVaryings`, stack order); the Custom Interpolator node reads them.
- Precision: the graph's precision (`single`, `switchable`, `half`) and a node's (`precision` setting: `single`, `half`, `graph`). JAGE generates single precision (`float`) everywhere; a graph or node that asks for half is reported (`issues`), the low profile included.
- Custom function code may rely on HLSL's implicit float and bool conversions: generated files compile with Slang's warning 30081 off, and with 15205 off for `#if` on a define a JAGE target leaves undefined (`JAGE_REVERSED_Z`: depth is not reversed; nothing in the engine defines or reads such a name, `#if` reads it as zero; `generated_disabled_warnings()`, `CompileRequest::disabled_warnings`, chapter 07).
- The generation reports `errors` (cycles, a missing sub-graph), `unsupported` node kinds, `issues` (a node in a stage it cannot run in, a dropped custom interpolator, 3D textures beyond the slots-profile cap), the `properties` layout, `requirements` (time, scene depth, scene colour, screen position, ...) and the master stack's `blocks`. Equal graphs and options give equal sources (`hash`, fnv1a64).

For mesh and vegetation graphs the generator also follows the texture samples that reach Alpha.
Sample Texture 2D (including LOD), Sample Texture 2D Array and Stochastic Sample supply the coordinates
they read. A 2D sample includes its tiling and offset. An array uses the width and height of a layer.
`SGSurface.alpha_footprint` takes the largest of the steps in texels and stays zero without such a sample.
A sub-graph carries a step out beside each result that needs it, keeping a colour-only read out of a
cutout. Its vertex form has a separate name and takes no fragment derivatives. The mesh and vegetation
stages take the one-pixel edge and leave the step aside (chapter 15, "Alpha to coverage"). Test:
`shadergraph.shadergraph`, `the_textures_of_a_cutouts_alpha_are_named`.

In `requirements`, `kMovesVertices` means that the Position block has a connection.
Even a constant displacement needs the graph's vertex stage. `kSharedShadowDepth`
marks a mesh graph with no Custom Function that discards on the shadow path. Neither bit
describes the material's alpha clip or the draw's LOD fade. The renderer checks those when it picks
the caster (chapter 15, "Materials with their own shadow stages"). Vegetation and terrain keep
their own stages. The test `shadergraph.a_shadow_pass_switch_gives_the_shadow_a_cut_out_of_its_own` checks both domains.

Mesh graph generation records two shadow dependencies in `requirements`. `kNeedsShadowPositionUpdate`
tracks frame inputs reaching Vertex Position. `kNeedsShadowAlphaUpdate` tracks them reaching Alpha
or Alpha Clip Threshold. The renderer tests the second bit only for a material that clips, so two
materials can share the program and use different shadow layers (chapter 15, "Materials with their
own shadow stages").

The compiler follows the selected keyword and dropdown inputs, each sub-graph output and its
arguments, custom interpolators and the vertex normal and tangent read by the fragment stage.
Time, the camera, view and screen transforms and implicit inputs such as the view direction of
Fresnel count only on these paths. A connected input replaces its default binding. The same paths
through global properties, lighting, scene or terrain samples and a draw's instance index count as
changing because those values can change outside the caster's material record.

**Shadows that rest.** The code of a Custom Function counts as changing when one of its inputs does, or when the code reads
something that is not known to stay the same (`code_reads`, `code_reads.cpp`). The generator starts at the node's function and
follows every function, constant, struct and macro of the same code it uses; what stands beside them in the file does not count.
Its own arguments and variables, the material's properties, the shading language's functions, the node functions made of these
and the runtime functions of `still_functions()` (texture samples, packing, colour spaces, hashes, the object's matrix) rest.
Every other name counts as changing: `sg_time`, `sg_camera_position`, `sg_fragment_pixel`, a Global, `sg_light_translucency`, a
draw's data, an `#include` or an `import`, and a name the generator does not know. So does code whose parts cannot be told
apart: a condition with a branch that closes other brackets than it opens, an operator the file defines, a `static` value that
is not `const`. A function that discards cuts the shadow whatever its outputs reach, so it counts too. The generator looks at
the function as a whole: one that makes the colour from the light and the alpha from a texture keeps the shadow from resting,
and the same work in two functions lets it rest.

A shipped game holds the `.jagefn` record of a function's file and gets the same answer from it. For every function whose name ends
in `_float` the record says whether it discards, whether it moves whatever the graph is, and the digest of each name that may be one
of the graph's properties, with a mark on those that move when no property has that name (`code_reads_record`). A file whose
functions cannot be told apart gets one answer for all of them: it moves, and it discards when a discard stands anywhere in it.

`GeneratedShader::shadow_frame` says what keeps a shadow from resting, and `jage shadergraph check` and `describe`
(`generation.shadow_rests`, `generation.shadow_frame`) show it: "Alpha follows Custom Function Leaves, whose fade reads sg_time in
line 12 of leaves.slang". A material that does not clip its alpha ignores what Alpha and Alpha Clip Threshold follow.
A texture sample on these paths, a node with a texture port or a texture property, sets
`kNeedsShadowPositionTexture` or `kNeedsShadowAlphaTexture`; the renderer reads them only while the
material binds a texture it writes itself (chapter 15, "Materials with their own shadow stages").

**A shadow of its own.** The node Shadow Pass Switch (`ShadowPassSwitch`, Utility/Logic) has two inputs, `Default` (0) and
`Shadow` (1), and one output (2), a vector of the inputs' width. The shadow maps of the sun and of the lamps take `Shadow`;
every other pass takes `Default`: the picture, the camera's own depth and normals, the impostor capture. The camera's depth has to
hold the same holes as the picture. The usual case is a leaf card that fades when the camera sees it from its edge: the fade
between `Default` and Alpha, the plain texture at `Shadow`, and the shadow rests although the picture reads the camera.

The switch works on every path to a block. The generator follows `Default` for the picture and `Shadow` for the shadow, writes
each node once and puts its lines into the functions that read it: `graph_surface` and `graph_vertex` for the picture,
`graph_shadow_mask` for the shadow, and `graph_shadow_vertex` or, with a function that discards, `graph_shadow_surface` only where
the shadow's lines differ from the picture's. The flags above follow the shadow's side alone, so a discard or a clock on the
picture's side no longer counts; motion vectors and the width a texture's cut-out is drawn with follow the picture's side. A
sub-graph with a switch gets a second function whose name ends in `_shadow`. With one source at both inputs, or with equal values
at two open ones, there is one text for both and no further function. No keyword and no variant is added in any case. The terrain
domains have a shadow without a graph and take `Default`. Tests: `shadergraph.shadergraph`
(`a_shadow_pass_switch_gives_the_shadow_a_cut_out_of_its_own`, `a_shadow_pass_switch_on_the_position_moves_the_picture_alone`,
`a_shadow_pass_switch_inside_a_sub_graph_gives_it_a_second_function`).

### A Lit graph with one colour

A mesh whose only connected block is Base Color from a Color or Vector4 property
reads the value once per vertex. The vertex resolves the same override as
`sg_slot`, including for a per-material value. It passes the value, flags, layers,
ambient index and fade without interpolation. The seven locations also carry
centre and covered positions, normal and both clips for motion. The fragment
keeps constant stack values. A connected vertex, object or world normal, coat
mask or subsurface mode takes the general path. Shadow and capture keep their
own entries.

On the desktop profile the flat surface uses Lit's separate sun searches and
single reflection lobe. With probe blending off, `JAGE_GRAPH_SINGLE_PROBE` leaves
out the probe cluster search. A pack without this form can use the general
probe search. An opaque draw omits the additive fog calculation. The low
profile still reads the blend mode from the material.

The form is a constant of the program (`FLAT` in `shadergraph.slang`): the generated entries of a
one-colour graph call `sg_forward_lit_flat` and `sg_depth_normals_flat`, every other graph calls
`sg_forward_lit` and `sg_depth_normals`, and each program holds the lighting of its own form alone. A switch
read at run time costs far more than its test: with it every Lit graph carried both lighting paths. In a
large city view at 2560x1440 on an Apple M5 Pro each of the 21 forward programs then used about 23 KB of
thread memory a fragment instead of 4, and the forward pass took 150 ms instead of 10. That memory stands
in the pipelines a run stores (chapter 8). The offline translator (`xcrun metal-tt`) showed 4 KB for the same Metal text.
The test `a_lit_graphs_program_holds_the_lighting_of_its_own_form_alone` of `shadergraph.shadergraph`
reads the Metal text of both forms and needs no graphics card.

### Motion of a moving vertex

Temporal anti-aliasing and motion blur follow a surface by its motion vector. A graph that moves its vertices with a clock, such
as wind, waves or a pulse, needs nothing for it: the generated vertex stage runs a second time with the last frame's values, and
the vector is the way from there. Position, normals, shadows and depth come from the first run.

The generator writes the second run only where a clock reaches Vertex Position, through sub-graphs, keywords and dropdowns too.
Clocks are the Time node's Time, Sine and Cosine, a value of a Global property (not a texture), and a Custom Function whose code
names `sg_time`, `sg_time_parameters`, `sg_sin_time`, `sg_cos_time` or the reference of a Global. Every other graph's text is what it
was. The second run takes place only in the forward pass of a frame that writes motion and follows another one, and only where
the time, a Global or the object's place changed since then (`sg_begin_previous`): the prepass and a paused view run it nowhere.

In the second run:

- the time is the last frame's, bit for bit, so a paused game has a vector of exactly zero;
- a Global has the value the last frame drew with: while a value changes, the table `gGraphGlobals` holds the last frame's values
  behind this frame's, and its slot 0 says how many slots behind. Impostors of a graph that sways by the tree wind globals read their last wind there too. Texture
  handles and sampler states are this frame's;
- the object's matrices are the last frame's, so a wave that reads the world position is right on a moving ship.

Not followed:

- a displacement that turns to the camera: the second run sees this frame's camera;
- a material value a script changes every frame: drive it through a Global;
- a displacement by the world position alone, without a clock, on an object that moves;
- a graph's displacement on a skinned mesh, whose vectors come from its skin alone;
- the data words of an indirect draw.

For these set the material's temporal response to `surface_reactive`.
Shadow entries and impostor captures run the graph once. Tests: `shadergraph.shadergraph`
`a_position_that_follows_a_clock_runs_twice_and_every_other_vertex_stage_once` and `renderer.vertexmotion` (chapter 15, "Motion
contract").

`write_generated` stores a source in the shader cache (`shadergraph/sg_<hash>.slang`); `compile_generated` compiles every entry point and every Debug entry for a target and a platform profile and reports bytes, bindings and non-uniform resource indices per entry. `entry_points(domain)` names the entries a play frame draws, `debug_entry_points(domain)` the Debug entries (`fsMainDebug`, `fsTerrainDebug`, `fsTerrainHolesDebug` by domain), which only a frame with a debug view draws and no shipped shader pack holds; `shadergraph.shadergraph` `a_generated_file_holds_the_debug_views_in_its_debug_entries_only` pins that the play entries' Metal code has no `debug_color` and the Debug entries' has.

### Terrain domain and `TerrainSurface`

`GenerateOptions::domain` selects `ShaderDomain::Mesh` (default), `ShaderDomain::Terrain`, or `ShaderDomain::TerrainHoles` (chapter 42, "Material"; chapter 15, "Terrain"). In the terrain domains the generated Slang imports `terrain_cdlod_common` alongside `shadergraph`, compiles with `JAGE_TERRAIN_DOMAIN=1`, and emits the CDLOD entry points (`vsTerrain`, `fsTerrain` or `fsTerrainHoles` and their Debug twin `fsTerrainDebug` or `fsTerrainHolesDebug` through `sg_terrain_forward_lit_debug`, `fsTerrainDepthNormals` or `fsTerrainHolesDepthNormals`, `vsTerrainShadow`, `fsTerrainShadow` or `fsTerrainHolesShadow`). In `fsTerrainHoles`, `terrain_cut` runs first and `if (cut) discard;` runs last so screen-space derivatives remain valid across cut edges.

- Terrain domains accept both `TargetMaterial::Lit` and `TargetMaterial::Unlit`; the mesh-only `Object` node fails generation with an error, and `load_terrain_graph_material` forces opaque `render_state = 0`. For `TargetMaterial::Lit`, `fsTerrain` and `fsTerrainHoles` shade `SGSurface` through `sg_terrain_forward_lit`, matching built-in `JAGE/Terrain` lighting: directional and local shadows, screen-space contact shadows (disabled when `depth_normals` is false), GTAO, fog including mode 4 (weather medium), clipmap GI, reflection probes, `specular_off` from `TerrainSurfaceOut` (layer-blended or material flag), specular workflow and clear coat when enabled, plus graph `Emission` and `Occlusion`. World normals resolve from `NormalWS`, `NormalOS`, or `NormalTS` over the heightfield tangent frame (`tx = normalize((1, 0, 0) - n * n.x)`, `b = cross(n, tx)`). `fsTerrainDepthNormals` and `fsTerrainHolesDepthNormals` reuse `terrain_depth_normals`, writing the heightfield normal, fog mark and eye depth (ignoring graph `Normal*` and `AlphaClip`, while `fsTerrainHolesDepthNormals` discards cut quads).
- The fragment-stage input node `TerrainSurface` (category `Input/Terrain`, `kNeedsTerrainSurface`) exposes eleven outputs: `Albedo` (0, `Vector3`), `NormalWS` (1, `Vector3`), `NormalTS` (2, `Vector3`), `HeightNormal` (3, `Vector3`), `Specular` (4, `Float`), `Smoothness` (5, `Float`), `Metallic` (6, `Float`), `PlanarUV` (7, `Vector2`, `(abs_pos.x, -abs_pos.z)`), `FarBlend` (8, `Float`), `SpecularOff` (9, `Float`, the layer-blended `specular_off` factor in `[0, 1]`), and `Occlusion` (10, `Float`, the layers' mask map occlusion, 1 without masks and beyond the colour distance; chapter 42, "Mask maps and the height blend"). The surface it reads is the height-blended one when the material has a blend depth, and with the layer table's stochastic object the blend read through stochastic sampling's cells, as the built-in terrain reads it: the record's `kLitStochastic` selects the cells form of the graph's program, whose forward fragment stages (`fsTerrain`, `fsTerrainHoles`, their Debug twins and the motion, depth and LDR forms) compile with `JAGE_TERRAIN_CELLS=1` (chapter 42, "Material"; chapter 15, "Stochastic sampling"); the depth-normals and shadow stages read no layer and stay plain; a Lit graph that wants the built-in terrain's layer occlusion wires `Occlusion` into the master's `Occlusion`. Wiring `TerrainSurface` into the vertex stack fails generation. On non-terrain meshes (`ShaderDomain::Mesh`), `sg_surface_inputs` populates safe defaults (`Albedo` 0.5 grey, `NormalWS` and `HeightNormal` from `inputs.world_normal`, `NormalTS` `(0, 0, 1)`, `Specular`/`Smoothness`/`Metallic`/`FarBlend`/`SpecularOff` 0, `Occlusion` 1, `PlanarUV` `(abs_pos.x, -abs_pos.z)`).
- A terrain graph draws the terrain's relief too (chapter 42, "Relief"): the same generated file compiles once more with `JAGE_TERRAIN_RELIEF`, whose vertex stage moves the ground, and `TerrainSurface` then holds the ground patches and the relief's normal. The graph needs no node for it, and a world without depths and patches never asks for that form.
- Under `JAGE_TERRAIN_DOMAIN=1`, `common.slang` omits `gInstances` (and omits `gMaterials` on `JAGE_PROFILE_LOW`, where `terrain_cdlod_common` reads `ConstantBuffer<Material> gMaterial`), keeping low-profile Lit and Unlit terrain surface graphs at 11 parameter-block buffers (within the 12-buffer cap) with `Texture2D`, `Global`, and `CustomFunction` calls to `sg_main_light` and `sg_light_translucency`. `sg_begin_terrain_draw` carries the draw's material flags (`kFlagReceiveShadowsOff`) and rendering layers without reading `gInstances` or `gMaterials`.

### Vegetation domain and `VegetationInstance`

`ShaderDomain::Vegetation` is the domain of a vegetation class (chapter 48, "Drawing"), on the Lit target in either workflow and on Unlit. The engine owns the vertex stage: the generated file imports `shadergraph_vegetation` (and `shadergraph_terrain`, so a vegetation graph always needs the terrain sample, `kNeedsTerrainSample`, and takes the world family's split of the GL device's units, 8 2D, 5 array and 1 cube), emits no `graph_vertex` and the mesh domain's entry names: `vsMain` and `vsShadow` call `veg_vertex` (placement, slope lean, wind now and at the last frame, the tint at the root), and `fsMain`, `fsMainDebug`, `fsDepthNormals` and `fsShadow` start with `veg_begin_fragment`, which sets the plant's object matrices and the `VegetationInstance` values and hands the graph's surface the mesh domain's varyings. A graph whose vertex blocks are connected generates with the issue that the vertex stage is not used. The renderer names the shader `VegetationGraph:<source hash>` (`is_vegetation_graph_shader`) and builds it as a mesh graph program (`kGraphProgram`), so its pipelines are those of a mesh graph; the passes read no instance record for it (`sg_draw_instance` stands in: no fade, default flags, rendering layer 1) and its class's contact shadow flag reaches the forward pass as `sg_contact`.

`VegetationInstance` (Input/Vegetation, fragment stage, `kNeedsVegetation`; any other domain refuses it by name) gives `Growth` (the cell's raw growth, g / 255), `Size` (the hashed share between the plant's least and greatest height), `Tint` (the class's ground tint, evaluated at the root and passed flat), `Value` (1 plus or minus the plant's variation), `GroundNormal` (from the record's slope bytes), `Layer0` to `Layer3` (the plant's layer in each class array) and `PlantValue0` to `PlantValue7` (the plant's eight values) and `Bend` (0 upright to 1 flat on the ground, how far a gust front lays the plant down now; 0 without gust fronts), for the paler undersides and the sheen that let a front be seen from afar (chapter 48, "Wind"). `Bend` moves with the wind and `Tint` with the ground's textures as they stream, so a cut-out that follows one of them is drawn into the shadows in every frame. `jage shadergraph generate|check --domain vegetation` generate and compile the domain.

### Terrain Surface At Position

`TerrainSurfaceAtPosition` ("Terrain Surface At Position", category `Input/Terrain`, `StageMask::All`, requirement `kNeedsTerrainSample = 1u << 14`) samples the CDLOD terrain's height and blended surface at any world position from any mesh or terrain graph, in both vertex and fragment stages and inside dynamic branches (chapter 42, "Sampling the surface from a mesh graph").

- Ports and settings: setting `footprint` is `pixel` (default, analytic ray-plane footprint) or `gradient` (explicit world-xz derivatives). Inputs: `13 Position` (`Vector3`, `Binding::Position`, `Space::World`, camera-relative as every World value), `14 Reach` (`Float`, default `0`), plus `15 DDX` and `16 DDY` (`Vector2`, metres of world xz per pixel) when `footprint` is `gradient`. Outputs: `0 Height` (`Float`, World y), `1 Albedo` (`Vector3`), `2 NormalWS` (`Vector3`), `3 Smoothness` (`Float`), `4 Valid` (`Float`), `5 NormalTS` (`Vector3`), `6 HeightNormal` (`Vector3`), `7 Specular` (`Float`), `8 Metallic` (`Float`), `9 PlanarUV` (`Vector2`, `(abs_pos.x, -abs_pos.z)`), `10 FarBlend` (`Float`), `11 SpecularOff` (`Float`), `12 Terrain` (`Float`) and `17 Occlusion` (`Float`). Outputs `1..3`, `5..11` and `17` mirror `TerrainSurface` so a single sub-graph can style both the terrain graph and blending mesh graphs.
- Forms: a mesh graph with the node is compiled plain, and once more with `JAGE_TERRAIN_SAMPLE_CELLS=1` where the terrain has a stochastic layer (chapter 42, "Sampling the surface from a mesh graph"). `jage shadergraph check` compiles both and names the second "with the terrain's cells". The low profile and texture slots targets (`glsl-es`, `glsl-es-indexed` and `wgsl`) have the plain form alone. The graph reads the layer texture units through `material_at`, from record textures on OpenGL ES and from the material buffer on WebGPU.
- Semantics: `Valid` is `1` when the position lies on a resident near tile in mode `full` (also where that tile shows its colour map past `terrain_colour_distance` or with the layers off), and `0` on the far terrain, in mode `colour`, over cut quads, or with no terrain. `Terrain` is `1` whenever a near or far uncut tile covers the xz position and `0` otherwise (including over cut quads `kCutQuad`, off-grid positions, non-finite inputs, or `terrain.sample = off`), in which case `Height` is `kSGNoTerrainHeight` (`-1.0e9`), `Albedo` is `0.5` grey, `NormalWS` and `HeightNormal` are `(0, 1, 0)` in every stage, `NormalTS` is `(0, 0, 1)`, `Occlusion` is `1` and the other scalar outputs are `0`. When `Reach > 0` and `abs(Position.y - Height) > Reach`, the function skips the normal and layer blend after the four height loads, returning `Albedo = 0`, `NormalWS` and `HeightNormal` as the unit triangle face normal, `Occlusion = 1` and the other scalar surface outputs `0` while keeping `Height`, `Valid`, and `Terrain`.
- Runtime and Custom Function: when `kNeedsTerrainSample` is set, the generator emits `import shadergraph_terrain;`, one call `sg_terrain_surface_at_position(pos, reach)` or `sg_terrain_surface_at_position_gradient(pos, reach, dpdx, dpdy)` returning `SGTerrainAt`, and local variables only for connected output ports. Custom Function code (inline or file mode) may call either function directly; `custom_code` detects `sg_terrain_surface_at_position` and sets `kNeedsTerrainSample`. In `pixel` mode, orthographic cameras compute the full-span world pixel step as `2.0 * abs(sg_ortho_params.xy) / sg_screen_params.xy`.
- Bindings: `shadergraph_terrain.slang` imports `terrain_sample.slang`, which reads the per-frame block and layer records through `gBuffers` and the terrain arrays through `gTexturesArray`, adding `0` parameter buffers (a Lit mesh graph with the node stays at 10 parameter buffers without Globals and 11 with Globals, within the 12-buffer cap, and gains only the `gTexturesArray` engine table window when the graph did not already read a texture array). Graphs without the node remain byte-identical with no `shadergraph_terrain` import and no `gTexturesArray` binding. The slots profile (chapter 07, "Texture slots") reads no buffer by table index: there the node reads the record buffer `gTerrainSample` (record slot 11, one more parameter buffer: 11 of 12 without Globals, 12 with) and the terrain's layer array, colour map and image through three fields of the draw's material record, and answers as the low profile does on every other device (chapter 42, "Texture slots devices"). A mesh graph with the node declares 11 2D, 2 array and 1 cube unit, and 8, 5 and 1 when it also reads texture arrays of its own.

### Stochastic Sample

`StochasticSample` ("Stochastic Sample", category `Procedural/Texture`, fragment stage) reads a 2D texture through the Voronoi cells of stochastic sampling (chapter 15, "Stochastic sampling") against visible tiling: `sg_stochastic_sample` in `shadergraph.slang` calls `stochastic_cells`, reads the one to three cells a pixel blends with `SampleGrad` on the turned gradients of the plain uv and blends them variance-preserving around a mean. The colour output is clamped at 0 from below (`max(r, 0)`, so an HDR input keeps its range), since the blend can overshoot below 0 in the band of a high-contrast texture.

- Ports: outputs `0 RGBA`, `4 R` to `7 A`; inputs `1 Texture` (`Texture2D`), `2 UV` (`Binding::UV`, through the texture's tiling and offset), `3 Sampler`, `8 Band` (default 0.15 cell units), `9 Jitter` (0.85, clamped to 0 to 0.85), `10 Scale` (texture repeats a cell spans, 1), and with setting `mean` `input` `11 Mean` (`Vector4`, default 0.5 grey, alpha 1).
- Settings: `rotation` `free`, `quarter` or `none`; `type` `default` or `normal` (each read unpacked by `sg_unpack_normal` and turned with its cell, the sum renormalised; the default texture a flat normal); `mean` `mip` (the default: a graph's texture carries no record) or `input`. With `mip` the blend centres on the texture's last level at uv (0.5, 0.5), the mean of a full mip chain; a texture of one level (a render texture, an import without mips) has no such level, which the node sees as the last level reading what level 0 reads at that point, and then its reads mix plainly (`sum(x_i w_i)`, without the contrast the blend keeps). For such a texture set `mean` to `input` and connect its mean colour (linear, alpha 1) to `11 Mean`; a material can read it from the texture's import (`TextureStore::mean`, chapter 10). With `type` `normal` the mean is the map's own lean, which every read loses before it is turned (chapter 15, "Stochastic sampling"): `mip` takes it from the same last level, at one more texture read and up to two more for a level's check, and `input` from `11 Mean` as the map stores it (0.5, 0.5, 1 is upright; the port's default grey has no direction and takes nothing out). A varying normal map of one level with `mip` keeps its lean.
- Test: `shadergraph.shadergraph` `the_stochastic_sample_node_calls_the_library_and_compiles_for_every_target` (every rotation with both mean sources, colour and normal reads, one library call with the mode, compiled for metal, spirv, hlsl and glsl-es) and `renderer.urpshadersgpu` `lit_ground_splat_and_graph_cells_take_a_normal_maps_lean_out`.

## Master stack

For Lit mesh and vegetation graphs, `target.shadow_receiver_plane` selects the plane used by the directional and local shadow filters. The default `"geometric"` uses the triangle plane and is omitted on save. For thin grass cards, supply the ground normal through the NormalWS block and set `"shadow_receiver_plane": "shading_normal"` with `"receive_shadows": true`. The filter then uses the final world-space shading normal at the card pixel instead of projecting its steep face across the ground. This also follows normal maps, so keep the geometric default on ordinary surfaces. The option neither enables shadow casting nor changes the Unlit or terrain passes.

`shadergraph.slang` is the runtime every generated file imports (snake case functions with the `sg_` prefix, `SG` types, `kSG` constants): the texture objects (`SGTexture2D`, `SGTextureCube`, `SGSamplerState` in `shadergraph.slang`, `SGTexture2DArray` in `shadergraph_array.slang` and `SGTexture3D` in `shadergraph_volume.slang`, with `handle`, `sampler`, `texel_size`, `tiling_offset`, `hdr_decode` and `sample`, `sample_level`, `sample_bias`, `sample_grad`, `load`, `gather` and its four channels, `level_of_detail`, `transformed_uv`), their builders (`sg_texture2d`, `sg_texture_cube`, `sg_texture2d_array`, `sg_texture3d`) and the sampling functions (`sg_sample_texture2d`, `_lod`, `_bias`, `_grad`, `sg_load_texture2d`, `sg_gather_red_texture2d`, `sg_sample_texture_cube_lod`, plus `sg_sample_texture2d_array*` in `shadergraph_array.slang` and `sg_sample_texture3d`, `sg_sample_texture3d_lod` in `shadergraph_volume.slang`), the per-draw and per-camera values (`sg_matrix_object_to_world`, `sg_matrix_world_to_view`, `sg_matrix_world_to_clip` and their inverses, `sg_camera_position`, `sg_screen_params`, `sg_projection_params`, `sg_depth_params`, `sg_ortho_params`, `sg_time_parameters`, `sg_time`, `sg_sin_time`, `sg_cos_time`, `sg_delta_time`, `sg_fog_color`), the transforms between object, world, view, clip, screen and tangent space (`sg_transform_<from>_to_<to>` for positions, `_dir` and `_normal` for directions and normals) with the depth decoding (`sg_linear01_depth`, `sg_linear_eye_depth`), the colour, Oklab, HDR decode and normal unpack helpers (`sg_srgb_to_linear`, `sg_linear_to_oklab`, `sg_decode_hdr`, `sg_unpack_normal`), the graph functions bound to the renderer: scene depth and colour, baked GI, reflection probe, fog, main light direction, ambient (`sg_sample_scene_depth`, `sg_baked_gi`, `sg_ambient_sky`, ...), the hashes and BSDF helpers (`sg_hash_fold_2_1_float`, `sg_fresnel_dielectric`, ...), the graph's inputs per stage (`SGInputs`: `<space>_<value>` such as `world_position`, `tangent_view_direction`, then `screen_position`, `uv0` to `uv7`, `vertex_color`, `time_parameters`, `face_sign`), the stack's blocks (`SGVertex`, `SGSurface` with `base_color`, `normal_ts`, `metallic`, ..., `coat_smoothness`), and the passes: `sg_forward_lit` (JAGE's Lit BRDF with the clear coat, clustered lights, global illumination, fog, exposure; `sg_forward_lit_debug` the same with the debug views, the Debug entry's call, and `sg_terrain_forward_lit_debug` likewise), `sg_terrain_forward_lit` (the terrain-domain Lit forward pass matching built-in `JAGE/Terrain` lighting, `specular_off`, GTAO, contact shadows, clipmap GI, probes, and fog), `sg_forward_unlit` (unlit base colour and alpha, plus `mix_fog` when `target.fog` is true; `sg_terrain_forward_unlit` carries the same flag), `sg_depth_normals` and `sg_shadow`. The gathers (`gather` and its channels, `sg_gather_*`) stay gathers on every target (four fetches under texture slots, chapter 07): on Metal a lit fragment's shadow blocks varied with the GPU's other work while they were gathers after the light loop's divergent returns (chapter 15, "Shadow filter reads"), and a graph that gathers after a branch of its own has not been measured under that load. Under fog mode 4 (Weather medium, chapter 38), `sg_fog_color_density` (the Fog node) reads `weather_fog_terms` along the view ray including `WeatherZone` depth (`camera_zone_fog`), returning `density = 1 - T` (where `T` is the luminance transmittance) and unexposed `color = in-scatter / (1 - T)` (falling back to the sky radiance at zero density) so `lerp(color, Fog.Color, Fog.Density)` reproduces `mix_fog`'s in-scatter; tests `renderer.shadergraphrender` (`fog_node_and_unlit_fog_option_match_mix_fog_across_modes_1_to_3`) and `weather.render.fog` (`shadergraph_fog_node_and_unlit_fog_match_weather_medium_with_and_without_zone`). Blocks the stack does not have read their defaults (`sg_default_surface`). In the fragment stage the tangent frame is the interpolated one divided by the length of the interpolated normal and the tangent-space view direction is the world view direction through the frame's inverse (`sg_transform_world_to_tangent`), unnormalised, which the large-world reference pins; in the vertex stage the same transform, normalised. The vertex-stage bitangent carries the odd negative scale sign; Clip Position is the homogeneous clip xy in the vertex stage and the rasteriser position in the fragment stage; Face Sign is 1 for front faces and 0 for back faces. World space is relative to the renderer's render origin (chapter 15, "Camera-relative positions") and Absolute World adds it (`sg_absolute_world_position`, `sg_camera_relative_world_position` the inverse), a camera-relative world. Every World quantity shares that frame: the Camera node's position and `_WorldSpaceCameraPos` (`sg_camera_position`), the Object node's position and bounds, the View Vector and the view direction; `sg_absolute_camera_position` is the camera in Absolute World. Both frames are the same within 1024 m of the world origin; a pattern that has to stay on the world far from it reads Absolute World (an object's seed: its (0, 0, 0) transformed from Object to Absolute World).

Surface options (target, or the material when the graph allows overrides) map onto the renderer's material state: the blend factors of `urp_render_state` (chapter 15), `_ALPHAPREMULTIPLY_ON` for Lit transparents with preserve specular in Alpha and Additive, `_ALPHAMODULATE_ON` for Multiply, alpha clip, cull from the render face, receive shadows, cast shadows (`kShadowCastOff`: Lit and Unlit graphs have a ShadowCaster pass, transparents included, culled with the material's Cull like every ShadowCaster pass of chapter 15), ZWrite control, ZTest (`RenderState::ztest`: the depth comparison in the forward pipeline, Disabled turns the test off) and the Lit sub-target's Clear Coat (`kClearCoat`: the coat blocks, their defaults when the stack lacks them).

For mesh and vegetation shadow maps the generator follows Alpha and Alpha Clip Threshold
back through the selected variant. `fsShadow` calls `graph_shadow_mask` with the draw's
properties, so a material override can still enable clipping. A block absent from the stack
keeps its default. Nodes that feed only colour, normals or lighting stay out of the caster.
A custom fragment function that can call `clip` or `discard` is the exception. Its effect on
coverage can be independent of its outputs, so the full surface runs once at the texel centre.
The node `ShadowPassSwitch` gives the caster an input of its own ("Generated code").

For a soft sun cutout (chapter 15, "Cutouts in a soft sun shadow"), a mask that reads texture
coordinates or a position runs at four offsets. Each texture lookup and calculation on that
path costs up to four evaluations. A discard at an offset would kill the whole texel, so only
masks without a custom discard take this path. A mask independent of coordinates keeps the
single evaluation, as do the other lights, plants of the vegetation system and mesh graphs with
`subsurface: "leaf"`.
The shadow draw carries the grid phase in the unused sampler word beside the shadow view in
`SGPush`. The forward pass and the depth prepass keep their own alpha tests.

**A transparent that writes depth.** A transparent writes no depth unless its material asks for it: ZWrite control `force_enabled` (`zwrite` of the target, `_ZWriteControl` of the material when the graph allows overrides). It blends over everything drawn before it, as any transparent does, and hides a transparent behind it that is drawn after it, at one and at four samples and with temporal anti-aliasing. The scene's depth buffer ends with the transparents, so only transparents drawn later meet this depth: fog, soft particles, the water's depth colour, depth of field, the temporal resolve and the camera depth texture read what lies behind the material, as with every transparent. A mesh is one draw and its triangles come in the order of its index buffer: with render face `both` a triangle hides those triangles of its own mesh that lie behind it and come later in that order, while the ones that came earlier show through it; `front` alone keeps a closed convex mesh free of that.

`preserve_specular` is on by default: a Lit transparent keeps its highlight and its reflection of the sky at full strength where the graph's alpha is 0. That is right for glass and wrong for a card of mist, smoke or leaves, whose rectangle then shows with hard edges. Set `"preserve_specular": false` in the `target` of such a graph (`_BlendModePreserveSpecular` 0 on a material whose graph allows overrides), and the whole surface fades with alpha.

The renderer bounds (`sg_renderer_bounds_min()` and `sg_renderer_bounds_max()`, the Object node's world bounds) are each instance's world AABB (`GpuInstance::bounds_min/max`). The MirrorOnce wrap mode samples with `rhi::AddressMode::MirrorOnce` (Metal's mirror-clamp-to-edge, D3D12's MIRROR_ONCE).

### Global properties and keywords

A property declared Global is the renderer's, not the material's: its values live in the table `gGraphGlobals` (`shadergraph_globals.slang`, imported only by graphs that declare one: one more binding), the material's block holds the index of its first slot, so every read is uniform per draw. Slot 0 is the table's head ("Motion of a moving vertex"). `Renderer::set_global_float`, `set_global_vector`, `set_global_matrix` (rows) and `set_global_texture` (a bindless index of Global residency, its sampler and size) set them; a global nobody set reads the default of the graph that first used it (textures: the default texture of its type). Global properties are not in the material schema. A Global Vector4 property may carry `array_length` (1 to 1024, JAGE's own): the global table holds that many float4 slots from its first one, `MaterialStore::set_global` fills them (the ABI of the C# side writes element i at the first slot plus i), and the generated code reads the property as an `SGGlobalArray` that Custom Function code indexes as HLSL indexes a float4 array (`_SeaRipple[level]`, an index past the end reads the last element). Two graphs may declare one Global with different lengths, and a value longer than its graphs declared may be set: the global then gets a longer run behind the table, and the materials built before read its first slots at their old place, always with the same values.

Keywords of global scope and predefined keywords are the renderer's too (`Renderer::set_global_keyword` and the renderer's keywords): a graph material keeps one program per combination of their values, generated on first use, and the renderer picks the variant for the current values at the start of every frame (`MaterialStore::refresh_graph_variants`). Local keywords (shader_feature, multi_compile, dynamic_branch) take the material's values: every variant a material uses is generated, so multi_compile and shader_feature behave alike, and dynamic_branch keywords are compile-time constants as well. Global and predefined keywords are not in the material schema.

#### Global values from the project

A project gives its globals values without code in `shader-globals.json` beside `project.json` (`jage/renderer/shader_globals.hpp`):

```json
{ "format": "jage-shader-globals", "version": 1, "globals": {
  "_Wind": { "vector": [1, 0, 0.3, 12] },
  "_Wetness": { "float": 0.2 },
  "_Zones": { "vectors": [[0, 0, 0, 1], [4, 0, 0, 1]] },
  "_WorldToMap": { "matrix": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1] },
  "_Noise": { "texture": "0123456789abcdef" } } }
```

- The name is the property's reference. `vectors` is a global array of 1 to 1024 float4, `matrix` has 16 numbers by rows, `texture` a texture asset's id. A wrong entry is one warning that names it and its form, and the other entries stand.
- Order: the graph's default, then the file, then what a system sets (`ShaderGlobals.Set...`). A system's value replaces the file's of the same name, whatever kind each has, until the run ends: Edit Mode and the next run's first frame have the file's again, also in the editor, where one renderer draws both runs. A cleared entry gives the graph's default back (`Renderer::clear_global`).
- The Scene view draws with the file's values while editing, and with what the running game holds while it plays (`scripting::bindings::shader_globals`), so both views show one picture. The Game view, `jage play` and a client build read the file at their start; the build ships it (item `file:shader-globals.json`), a server build does not.
- Commands, in the palette, `jage edit` and the MCP server: `shader_globals.list`, `shader_globals.set name=_Wind value={"vector": [1, 0, 0, 5]}` and `shader_globals.clear name=_Wind`. They change their entry and keep everything else in the file as it was, refuse a file they cannot read whole, and refuse while another writer holds the project (chapter 11, "One writer"); a project edit has no undo step. A change of the file on disk is in the views within half a second.
- A texture that is not imported yet is one warning per view; both look again when the asset index changes and draw with it then.
- A build warns about a wrong entry and fails on a file it cannot read, naming it.
- Tests: `renderer.shader_globals` (every kind and its refusals), `editor.shader_globals` (the Scene view's picture with the default, the file's value, a value changed on disk and one cleared; what the commands leave as it was, the refusal beside another writer), `editor.gameview` (a script's value ends with its run, a value redraws a resting view, a texture that arrives later in both views) and `build.packs` (the file ships, a broken one fails).

World space (`world` of Position, Transform and every other node with a space) is relative to the frame's render origin, which stays at the scene's zero point until the camera is more than 1024 m away from it on one axis and then moves to the nearest point of a 1024 m grid (`Renderer::render_origin()`, chapter 15). `absolute_world` adds that origin (`sg_absolute_world_position`), and Transform takes it off again before it leaves an `absolute_world` input (`sg_camera_relative_world_position`). The object matrices of a frame are relative to the origin too, so Transform from `world` to `object` expects the position the Position node gives as `world`; with one from `absolute_world` the vertex lands the origin's distance away.

Screen Position (Default) and Pixel run from the bottom left, so Transform to and from Screen agree with Screen Position (`sg_world_position_from_ndc` and `sg_ndc_with_depth` without a y flip). JAGE's render targets store rows top down, so the camera depth and opaque copies are read at `(x, 1 - y)`. Mesh channels are float2 attributes read as float4: `(u, v, 0, 1)`. Normal maps are RGB: JAGE uploads them unchanged.

The camera block carries the time values (`CameraData::time`, `sin_time`, `cos_time`, `delta_time`): `RenderSettings::time_seconds` is the time, the delta is the difference to the last frame with a different time, and the smooth delta equals the delta (JAGE does not smooth it). `renderer::shader_time` computes all four from the double seconds and narrows each value last: the delta and its inverse, `_SinTime` and `_CosTime` keep a frame's step after 30 days (`renderer.rendersettings`), and `_Time` is the seconds wrapped at `RenderSettings::shader_time_period` (3600 s unless the project sets another), so the Time node runs continuously within the period and jumps back at its end (chapter 07, "Shader clock").

### Limits of the generated programs

- JAGE meshes carry UV0 and UV1 in the 64-byte vertex and optional UV2 and UV3 in a 16-byte second vertex stream (`GpuUv23`, `TEXCOORD2` and `TEXCOORD3`, `ExtraStreamKind::Uv23`) uploaded only when a mesh carries `uv2` or `uv3` (or read directly from a packed runtime mesh's stream when `TexCoord2`/`TexCoord3` are present, and shared across skinned instances). Graphs that read UV2 or UV3 set `kNeedsUv23` and compile with `JAGE_GRAPH_UV23=1`, packing UV2 and UV3 into the unused `.zw` lanes of the two UV varyings with no extra interpolator; meshes without UV2 or UV3 bind the zero stream and read zero on channels 2 and 3, and UV4 to UV7 read zero. Tests: `assets.export_glb_round_trip` (`uv2_and_uv3_round_trip_through_gltf_fbx_and_mesh_blob`), `shadergraph.shadergraph` (`uv2_and_uv3_request_optional_stream_and_compile_across_targets`), and `renderer.shadergraphrender` (`uv2_and_uv3_render_on_static_instanced_skinned_and_runtime_meshes`).
- Sampler states: the Sampler State node's `anisotropic` setting is ignored and reported: its inline samplers (`sg_sampler_<filter>_<wrap>`) filter without anisotropy. A texture property's import settings keep their anisotropy ("Textures" below). On texture slots (`gl31`, `gl30`) a GL unit binds one sampler, so the material store considers only texture types read with a connected Sampler State. Within those types it gives each texture property a twin index for every Sampler State slot whose sampler differs from the property's own, paired with that sampler, and the uploaded Sampler State word names the list of (texture, twin) pairs `sg_paired` reads; every sampling function of `shadergraph.slang`, `shadergraph_array.slang` and `shadergraph_volume.slang` reads through it (chapter 15, "Texture windows"; `renderer.shadergraphrender` `derivative_texture_and_parallax_nodes_match_their_closed_forms`, Mirror read as Mirror on both classes).
- Precision: single everywhere (above).
- The Reflection Probe node reads the environment reflection; Ambient's sky, equator and ground come from the ambient probe's SH.
- Graph depth and the graph's clip matrices use near 0 and far 1 on every backend (`sg_depth_params.x = 1 - far / near`). The camera depth texture holds linear eye depth, which `sg_sample_scene_depth` returns as raw depth for the depth nodes to decode. Orthographic raw depth is `(eye - near) / (far - near)`. Perspective raw depth varies with reciprocal distance. Scene Depth in eye mode gives metres along the view axis and linear01 gives eye distance divided by far. Scene Depth Difference in raw mode subtracts the fragment's depth in the same projection.
  A transparent graph reading its own pixel at several samples uses the soft particle rule
  (chapter 15, "Particles") where the nearest sample lies in front of the fragment. A read at
  another pixel keeps the depth there. Test `renderer.shadergraphrender` drives a card's alpha
  with Scene Depth in eye space minus the card's depth and checks its share beside a leaning post.
  At 1280 x 800 with four samples on Metal, the transparent pass for that full-screen card took
  75.6 microseconds with the centre depth alone and 81.0 with the edge check. The median increase
  was 4.8 microseconds across nine pairs of 61-frame runs, alternating which version ran first.

## Textures

Sample Texture 2D and Sample Texture 2D Array have a mip mode (`mip_mode`: `standard`, `lod` at a level, `bias` with levels to add, `gradient` with two uv
steps). In every mode but `lod` the read also takes the camera's mip bias, which keeps textures sharp under a render scale or the temporal
method (chapter 15, "Mip bias"); the setting `global_mip_bias` false leaves it out, for a texture that holds data and not a picture.
The shadow stages read without it. Tests: `shadergraph` `every_mip_mode_of_a_texture_sample_compiles_with_and_without_the_cameras_bias`, `renderer.mip_bias`.

2D textures are bindless handles of the material's window. A material added with the project's texture import settings (`add_graph_material` and `load_graph_material` take the `MaterialTextureImportLoader` of chapter 15) builds each 2D texture's mip chain with its mip settings and normal map role, takes the colour space of its `sRGBTexture` (unless the material entry says otherwise) and samples it through the sampler of its sampler state (filter mode, anisotropy, mip bias, wrap modes; chapter 15, "Texture samplers"); without the loader a texture uploads as one mip and is read through the engine's sampler. A sampler rule change (anisotropic filtering, the derivative-free and no-bias renders) re-makes these samplers and moves the sampler words of every graph material's property block with the other records (`MaterialStore::remap_samplers`). Texture arrays read the table's array view through `shadergraph_array.slang` (one more binding, so only graphs that read arrays import it); 3D textures read the table's 3D view (`gTextures3D`, `gSlots3D` in the slots profile) through `shadergraph_volume.slang` (imported only when a graph reads 3D textures, in `standard` and `lod` modes); cube maps read the cube view. A graph material loads `.texture` 3D and cube assets through `load_asset` (or relative to `assets_dir` in `load_graph_material`, and off-frame in `streamed_assets`), checks each bound texture's RHI type against the property type (refusing a mismatch with an issue and binding the matching default), registers non-global 3D, array and cube references for `MaterialStore::refresh_texture`, and binds `TextureStore::fallback_white_array()`, `fallback_white_cube()` and `fallback_white_volume()` (Global residency, owned by no streamed asset) for unset or mismatched slots. Texture properties that feed a normal-map sample (a node whose `type` is `normal`) or default to a normal map or linear grey upload as linear data; the others are sRGB unless the material entry says `"srgb": false`.

## low profile

Every generated program compiles for the low profile (chapter 07): property handles are read at the draw's material, so no resource index is non-uniform. Measured with `jage shadergraph check --target spirv --profile low` (S_Master): every entry point has 16 bindings, the push block, the five handle-table windows (`gTextures`, `gTexturesCube`, `gSamplers`, `gBuffers`, `gTextures3D`) and 10 parameter buffers (`gDrawBuffer`, `gCamera`, `gGraphProperties`, `gInstances`, `gMaterials`, `gLights`, `gShadows`, `gClusterLights`, `gProbes`, `gClusterProbes`): 10 of the 12 parameter buffers (chapter 07). A graph that reads texture arrays or uses `TerrainSurfaceAtPosition` adds the `gTexturesArray` window (`0` parameter buffers added), a graph that reads 3D textures adds `0` bindings and `0` parameter buffers (`gTextures3D` is already among the five handle-table windows), and one with Global properties adds `gGraphGlobals` (`11` of 12). Shader graph Scene Depth and Scene Color nodes compile real reads in this profile. A transparent graph triggers a camera depth or opaque copy when its node reads one and `requires_depth_texture` or `requires_opaque_texture` is true. With the default low quality tier both flags are false, so no graph copy runs and the invalid texture handle returns raw far-plane depth 1 or black. The built-in deck tier inherits low and sets both flags true to retain depth tint and opaque refraction on GL low profile; projects may override either flag. The low-profile particle variants still omit soft particles and distortion even when a graph requests copies in the same frame. Shader graph Scene Normal returns `(0, 0, 0)` in every tier and profile; no SceneNormal node is exposed, and `depth_normals_prepass` does not supply graph normals. `shadergraph.shadergraph` compiles all nine large-world graphs and the `TerrainSurfaceAtPosition` graphs for the low profile without a non-uniform index or a diagnostic. The generated code also compiles for the GL device's `glsl-es` target in the `slots` profile (chapter 07, "GLSL ES"): there the property block, the material records, the Global properties table and the terrain's indirect draw words are record buffers read through the record textures (`graph_property_at`, `material_at`, `sg_global_at`, `draw_word`), at the storage slots `kRecordGraphProperties` 10, `kRecordGraphGlobals` 7, `kRecordDrawBuffer` 8 and `kRecordTerrainLayers` 9. `shadergraph.shadergraph` compiles all nine large-world graphs to `glsl-es` on meshes and S_Master on both terrain domains, every entry without a non-uniform index or a diagnostic, and the texture array graph with its split.

The frame's `low_forms` selects a reduced forward fragment for mesh Lit graphs without skin.
It evaluates the main light and the cluster's additional lights separately and uses the
reduced indirect-light form, as the built-in Lit path does. The high form, unlit graphs and
skin graphs keep their existing lighting. Vertex, depth-normals and shadow stages remain shared
between the two lighting forms. `shadergraphrender.low_lit_graph_uses_its_reduced_lighting_stage`
checks that the Low frame asks for this fragment and renders its output.

## Graph materials

`renderer::graph_menu_name` combines the graph document's `path` and `name` with a slash,
or uses `name` alone for an empty path. Only shader graphs enter the table. Give each a distinct
menu name. When two have the same menu name, the first asset path in byte order wins.

A material made by menu name keeps the parsed root graph. On a frame, its first upload
queues a snapshot of the material and its keyword choices. A worker resolves subgraphs
and includes, writes the generated shader and prepares texture data. The renderer takes
the result on a frame when it is ready. A change to the record or a global keyword
discards an obsolete result. A value edit made during loading goes into the first
property block. Further value edits update that block in place.

For off-screen bounce, set `gi_albedo` through `shadergraph.set_target` or override the value
in the material Inspector (`material.set`). The clipmap uses `_BaseColor` in linear RGB when
declared and the grey `gi_albedo` otherwise. It reads `_EmissionColor` for emissive light,
default black. The corresponding `_BaseMap` and `_EmissionMap` multiply these colours by
their linear means (chapter 15, "Scene clipmap"). The clipmap reads the CPU property layout.
The graph's surface outputs and its GPU material record stay unchanged.

A graph material is a material asset with `"shader": "ShaderGraph"`, `"graph": "<graph path below the assets folder>"`, `"schema": "ShaderGraph:<graph path>"`, `properties` keyed by the graph's property references, keyword references and, when the graph allows overrides, surface option properties (`_Surface`, `_Blend`, `_AlphaClip`, `_Cull`, `_ReceiveShadows`, `_CastShadows`, `_WorkflowMode`, `_ZWriteControl`, `_ZTest`, `_BlendModePreserveSpecular`, `_AlphaToMask`), and `textures` by property reference. Every Lit graph also registers a built-in float field `fog_max` (range 0 to 1, default `Target::fog_max`, 1.0 when uncapped) regardless of `allow_material_override` so materials sharing one Lit graph can carry different fog caps in `sg_forward_lit` across all four fog modes (linear, exponential, exponential squared, Weather medium including weather zones); `"fog_max"` is reserved and refused as a property or keyword reference, `default_material` omits it when `Target::fog_max` is 1.0, `RuntimeMaterial::set_float` / `get_float` and C# `Material.FogMax` edit it at runtime, `material.set` / `material.get` edit it per material, and `shadergraph.set_target` edits the graph's default. Lit graphs with `subsurface` set to `skin` or `transmission` also register `diffusion_profile` (path to a `.diffusion.json` asset) on the material schema, and `skin` graphs register `skin_lobe_sharp`, `skin_lobe_broad` and `skin_lobe_mix` (skin combined with `clear_coat` is refused with a `renderer` Error); `sg_light_translucency` stays unchanged for custom translucent graphs. `register_material_schema` registers the graph's schema type at runtime: the inspector shows the fields, `material.get` and `material.set` read and validate them (the editor registers the schema from the graph file on first use). Colours are linear: a colour property in the default colour mode stores an sRGB default, which the material converts to linear RGB. A name that is none of these has no effect and is a warning of the material file in `jage assets scan` and the Inspector (chapter 15, "Names a shader does not know").

Write the graph path relative to `assets`, for example `graphs/water.shadergraph.json`.
A link may point to a shared folder inside the project, as in chapter 10.
An absolute name, a climb out of `assets` or a link outside the project gives the same
`cannot read` message as a missing graph. The renderer checks the path before loading
a mesh or terrain material, preparing a streamed material, reading its textures, checking
stencil use or collecting shaders for a build. A refused graph reports the missing
reference and uses the default material in the mesh loader. A C# material lookup also
checks the path when no renderer is bound.

In `jage/renderer/graph_materials.hpp`, `add_graph_material` generates the material's variant,
stores it in the shader cache and adds a material record named `ShaderGraph:<source hash>`.
The surface options and the property block supply the flags and render state.
`load_terrain_graph_material` forces opaque `render_state = 0` for `Terrain` and `TerrainHoles`.
The scene loaders call `load_graph_material` for every material asset with the shader `ShaderGraph`
to load the graph file first. The renderer builds one program per graph shader name on first use.

Solid mesh graphs that leave Position alone and have no shadow mask or sway can cast through
Lit's stages. Displacement keeps the graph's vertex stage and a mask keeps both graph stages
(chapter 15, "Materials with their own shadow stages"). Terrain graphs reuse `terrain_depth_normals`,
writing the heightfield normal only.

Transparent graph draws that read Scene Depth or Scene Color make the renderer copy the camera
depth and opaque textures when the pipeline asset requires them, as for the particle shaders.
When a renderer feature asks for rendering layers (decal layers, chapter 15), the depth-normals
prepass compiles a graph's `fsDepthNormals` with `JAGE_PREPASS_LAYERS` and writes the renderer's
layers as Lit does (`sg_depth_normals`). Graph materials do not read the DBuffer. Screen Space
decals cover them, as they cover the large-world game's shaders and the impostors.

A `guid:` reference to a graph or include resolves through the project's manifest.
`project_graph_guids(assets_dir)` builds one map for the process and rebuilds it only when the file
changes. It leaves out pictures, models, sounds, films and fonts. A caller with an open asset
database hands its own map (`graph_guid_map`, `GraphGuidCache`) to the loaders.

## Reading graph files

Every integer the reader takes from a JSON number (the `next_id` of a document, the dropdown and keyword values of a material) goes through `core::saturate_cast` (chapter 02): a value outside the range of the type is clamped, never cast, and `next_id` stays within 1 to 2^53. The harness `shadergraph_graph` (chapter 01, "Fuzz tests") reads arbitrary bytes as a graph.

## The shader graph scenes

The engine's own graphs are test fixtures, `engine/shadergraph/tests/fixtures/graphs`: `panel` (a lit surface with parallax, a normal map and an
emissive pattern), `flash` (unlit, additive, with a depth fade) and `glass` (unlit, transparent, over the Scene Color and Scene Depth nodes). The tests of
the shader graph, the renderer, the editor and the player draw with them.

`jage-dev render shadergraph --out <png> [--write-ref]` renders the larger scene of a development tree (chapter 15, "Private tests"): nine graphs converted
from bought asset packs, which are not ours to hand on, so they, their materials and their references lie in the private test folder and no delivered
engine carries them. `build_shadergraph_scene` puts the eight lit graphs on spheres in two rows and the additive one on a quad in front, with a sun with shadows,
a point light, a global volume with ACES and bloom (their emissive graphs are HDR, brightness 20 to 80) and a fixed frame time of 1.25 s. Each texture slot
reads a procedural image picked by the property's name (normal maps, masks, emissive stripes, albedo panels), the graphs' own node textures the emissive stripes.
The test `renderer.shadergraphgpu` and the probe `renderer/shadergraph-scene` render it twice (equal frames) and compare it with `shadergraph-scene.rgba` of the
private references (within 4 per channel), on D3D12 with `shadergraph-scene.d3d12.rgba` written on the Windows CI VM (`--write-ref` writes the one of the device's
backend). D3D12 has its own reference because two graphs sit on discontinuities where DXC's and Metal's float results fall on different sides (a parallax occlusion's
steps at the sphere's silhouette, a dot pattern's edges through Ceiling and Modulo); measured 2026-10-24, 10 bytes at 6 pixels differ by up to 32, the same on every run;
the test also checks the camera depth copy for the additive graph's depth fade and the graph shadow draws.

### Check a game material against a retained frame

The scene of nine graphs exercises the programs with procedural inputs. A game look check also
needs the game's texture bindings. Keep the retained frame, project copies and measurements
in the game's evidence folder outside the engine tree.

1. Identify the capture build and the graph, material and textures by asset ID and file hash.
   Verify the mesh slot that draws the material. Match the texture dimensions and import settings
   used in the capture. A source capture checks the mapping to JAGE. A native capture checks
   that the look survived an engine change.
2. Use the retained scene with its camera transform and lens, exposure, lights, environment,
   simulation time, post effects, output size and sample count. Fix the rule before rendering.
   The Game shader rule in chapter 15 requires luma SSIM of at least 0.99, mean CIEDE2000 of at
   most 0.25 and at most 2% of pixels above 2.0.
3. In a separate copy change one binding on the material. For example, on `S_Master` set
   `_AlbedoTexture` to the texture used by `_Normal_Map_Master`. Render both copies with the
   same settings. Check the diagnostics for missing meshes and textures, including textures
   referenced by graph nodes. The renderer can write a PNG even when a binding fails.
4. Only compare frames with complete bindings. Use the same retained PNG for both full frames
   without scaling, aligning or adjusting colours.

```sh
jage render changed sheet --size 1920x1080 --msaa 4 --out changed.png
jage render original sheet --size 1920x1080 --msaa 4 --out original.png
jage image compare retained.png changed.png --rule 0.99,0.25,0.02 --json --sheet changed-check.png
jage image compare retained.png original.png --rule 0.99,0.25,0.02 --json --sheet original-check.png
```

Here `changed` and `original` are project folders and `sheet` is the scene name. Check
`same_size` first. The changed material must fail on the metrics (exit 3) and the original
must pass (exit 0). If both pass, inspect the difference sheet for the visible area of the
material. A small object can disappear in the full-frame average. A separate `--region`
measurement on that object can show why.

## Lighting in a Custom Function

A Custom Function node of the fragment stage that lights its surface itself has `sg_main_light(positionWS, normalWS, out color, out shadow)` (the main light with its shadow: the direction to the main light, its colour times intensity, the sun's shadow at the position (`shadow_directional`) unless the material's Receive Shadows is off; no main light gives up, black and 1), `sg_additional_directional_light_count(positionWS)` (the count of non-main directional lights affecting the fragment's cluster and draw layers), `sg_additional_directional_light(slot, positionWS, normalWS, main_shadow, out color, out shadow)` (0-based non-main directional light returning direction, colour times intensity, and shadow: with Receive Shadows on, a light with `Light::use_main_light_shadow` reuses `main_shadow` if the main light shares the draw's layers and evaluates `shadow_directional` of the main light once when the main light is layer-masked out, and a light without the option that casts through cascades of its own returns `shadow_directional` of those cascades, as `shade_clustered` shades it, else 1; the helper has one `shadow_directional` call site; out-of-range `slot` returns up, black and 1; a 5-argument convenience overload without `main_shadow` evaluates the main light's directional shadow on demand; both read the cluster's list through `cluster_light_at`, so they compile in the slots profile, chapter 07, "Records"), `sg_sample_sh(normalWS)` (the ambient probe's spherical harmonics) and `sg_mix_fog(color, positionWS)` (the fog over the view depth), so an unlit graph can light and fog a surface as a hand-written forward pass does (chapter 15, "Game shaders").

**Passes that write no light.** The light functions give light only where a stage writes colour. The depth-normals prepass, the shadow casters and the coverage draw of a cutout (chapter 15, "Cutouts shaded once") compile the same Custom Function with `JAGE_NO_LIGHT=1`: `sg_main_light` keeps its direction and gives black and shadow 1, `sg_additional_directional_light_count` gives 0, `sg_additional_directional_light` up, black and 1, and `sg_baked_gi`, `sg_sample_sh`, `sg_ambient_sky`, `sg_ambient_equator`, `sg_ambient_ground`, `sg_reflection_probe_sample` and `sg_light_translucency` give black. So a cutout that lights itself pays for its alpha alone in those stages, and a shadow caster never reads the shadow map it draws into. An alpha, a position or a normal must not follow from these functions' light: the prepass would cut another shape than the forward pass. The fog functions are not part of this. Without the define the compiler kept the whole light in those stages, because a call that holds a loop is not removed when its result is unused: the shadow stage of a foliage cutout with a hand-written light was 22,668 bytes of native code with 4,032 bytes of thread memory on an Apple M5 Pro and is 1,704 and 320 with it, its depth-normals stage went from 13,292 and 4,096 to 1,372 and 448, its coverage stage from 13,978 and 4,160 to 1,784 and 512. `jage shadergraph check` compiles the entries in the same form. `renderer.shadergraphrender` (a_cutout_that_lights_itself_reads_no_light_where_none_is_written) pins it.

A Custom Function node of the vertex stage reads what a draw gives beyond the mesh (chapter 15, "Draws without entities" and "Packed vertex streams"): `sg_draw_has_data()` is true in an indirect draw, where `sg_draw_uint(word)`, `sg_draw_float(word)`, `sg_draw_float2`, `sg_draw_float3` and `sg_draw_float4` read the words of this instance's element of the draw's buffer (`gDrawBuffer`, the element chosen by `sg_draw_record` from `SGPush::draw_base` and `SV_InstanceID`); `sg_vertex_normal_w` is the fourth component of a packed mesh's normal (1 for a normal of three). The fragment stage gets either through a custom interpolator.

**Puddles.** The fragment block `SurfaceDescription.Puddle` of a Lit graph (a number, default -1) says how low the ground lies at the point: 1 fills first when it rains, 0 never, and -1 leaves it to the ground's relief. It is read in the wet frame alone (chapter 38, "Wetness").

**Light through leaves.** For leaves, needles and grass use the Lit target's `subsurface: "leaf"`: the light that falls on the far side of the surface shows on the near side, as a term of the lit surface itself. The fragment block `SurfaceDescription.Translucency` (a colour, default 0.5 each) is the share of the base colour's light that passes; a leaf's thickness map or a constant goes there. In the light loop each light adds `base colour * Translucency * light * shadow * max(saturate(-N . L), saturate(-V . L) ^ 4)`, N turned to the camera's side: the first part lights a leaf from behind, the second lets grass whose normals point up glow when you look towards the sun. The shadow is the one the surface has read for that light, so a leaf in shadow gets no direct part, and the indirect light the surface has is raised by the same share; no light, shadow or probe is read a second time. The reduced forms (low profile, OpenGL ES) let the main light through only. `translucency_distance` on the target (metres, default 0: everywhere) limits it to plants near the camera, fading out over the last quarter. Meshes and vegetation use it; terrain graphs ignore it. The mark also makes a soft sun's shadow read the leaf's alpha mask once instead of four times (chapter 15, "Cutouts in a soft sun shadow"), so give it to foliage only, not to a fence or a grating. `subsurface: "transmission"` is for wax, cloth and ears: thickness in millimetres with a diffusion profile, unshadowed, with a light loop of its own. The Custom Function call below stays for graphs that need its exponent and distortion; it runs the cluster's lights and the ambient light a second time for the point, so it is for single objects, not for foliage. The main light's shadow it reads at the fragment's own position is filtered against the surface's plane and kept, and the Lit pass uses it instead of reading its own (`Surface::shadow_at`); at another position, on terrain and in a graph with `shadow_receiver_plane: "shading_normal"` both read theirs. Test `renderer.shadergraphrender` `light_through_a_card_and_its_surface_share_one_shadow`. Tests `shadergraph.shadergraph` `lit_leaf_mode_generates_and_compiles_for_meshes_and_plants` and `renderer.shadergraphrender` `a_leaf_lit_from_behind_is_brighter_and_takes_the_shadow`.

`sg_light_translucency(positionWS, normalWS, distortion, scattering, direct, ambient, shadow_strength)` (`shadergraph.slang`) is the runtime's translucency term for a Custom Function node of the fragment stage: for the main light and every other light of the fragment's cluster that shares a rendering layer with the draw, the light's colour times its distance and angle attenuation and its shadow (weighted by `shadow_strength`: 0 unshadowed, 1 the shadow of the lit pass; the shadow follows the material's Receive Shadows; non-main directional lights with `Light::use_main_light_shadow` true reuse the cached main-light directional shadow factor, while those with it false stay unshadowed) times `saturate(V . -(L + N distortion)) ^ scattering * direct + the ambient probe at N * ambient`, summed. The fragment's raster position it needs for the cluster is `sg_fragment_pixel`, which `sg_surface_inputs` sets. The evaluation delegates to the shared `shade_translucency` in `lighting.slang` at full coherence (`1.0`). Under `JAGE_IMPOSTOR_CAPTURE` it records its five arguments for the impostor header and returns either `0` or `(1, 1, 1)` per capture pass so `fsImpostorCapture` extracts transmission weight and tint (chapter 15, "Impostors").

`sg_terrain_base_blend(positionWS, normalWS, height, falloff, up, noise[, height_tex])`
(`shadergraph_terrain.slang`) computes a terrain-conforming base blend weight for Custom Function nodes
using `terrain_sample_locate` and `terrain_base_blend_weight` (`terrain_sample.slang`). Referencing
`sg_terrain_base_blend` in a Custom Function body automatically sets `kNeedsTerrainSample` so the
generator imports `shadergraph_terrain` and assigns the terrain-sample texture-unit split. Under
`JAGE_IMPOSTOR_CAPTURE` it returns `0` and records `(height, falloff, up, noise)`
for the runtime impostor base blend.

## Fog helpers

A graph that sets its own fog amount, for example one that holds it at most at a cap, reads the camera's fog with
`sg_fog_amount(positionWS)` (0 none, 1 full) and `sg_fog_color_at(positionWS)` (linear, unexposed, the sun's in-scatter in it)
and mixes with `sg_fog_mix(color, fogColor, amount)`: a plain lerp, or under `Environment.fog_display_mix` in linear fog the
lerp of the exposed colours in display encoding that `mix_fog` uses (chapter 15, "Display-encoded fog"). The two readers take
fog modes 0 to 3 through `environment_fog_terms` and carry none of the Weather medium's code (mode 4 reads amount 0), which keeps
a particle's fragment small; the Fog node and `sg_mix_fog` keep mode 4. The colour reader is `sg_fog_color_at` because
`sg_fog_color` is the camera's fog colour value.

## Editor

The editor commands `shadergraph.*` (CLI twin `jage edit shadergraph.<command> --project <folder> key=value...`, MCP tools of the same names) edit graph files below the assets folder:

| Command | Does |
|---|---|
| `shadergraph.new` | a graph file with the Lit or Unlit stack |
| `shadergraph.get` | the graph with nodes, resolved ports and types, port values, edges, properties, keywords, target and generation result |
| `shadergraph.move_nodes`, `remove_nodes`, `duplicate`, `set_group`, `tidy` | a selection (`nodes`) in one edit; `tidy` without `nodes` orders the whole graph |
| `shadergraph.copy_nodes`, `paste` | a fragment with the nodes, the edges among them and the properties and keywords they read; `paste` gives new ids and uses a property or keyword the graph has under the same reference, and refuses one of another type or kind |
| `shadergraph.add_node`, `remove_node`, `move_node` | nodes (`add_node` returns the id; the ids are deterministic, so command logs replay) |
| `shadergraph.connect`, `disconnect` | edges, checked for types and cycles |
| `shadergraph.set_input`, `set_setting` | unconnected input values, node settings (checked against the kind's settings) |
| `shadergraph.set_target` | the master stack's options |
| `shadergraph.add_property`, `remove_property`, `set_property`, `add_keyword`, `add_block` | blackboard and stack (`VertexDescription.<name>#<width>` adds a custom interpolator) |
| `shadergraph.undo`, `redo` | the active scene's top undo or redo step when it edits this graph (chapter 14) |
| `shadergraph.generate` | a variant's Slang into the shader cache (and `out`); with `target`, every entry point compiled for it and `profile` |
| `shadergraph.material` | writes `out` below the assets folder with every property of `path` at its default. Set `create_only=true` to refuse an existing file. Without it a replacement checks the previous file hash. |
| `shadergraph.nodes` | the node library |

Every edit loads the file, applies one operation from `jage/shadergraph/tools.hpp`, and saves the canonical document; a refused edit leaves the file unchanged and names the reason.

**New Material** is available when the current graph generates. The panel always sends `create_only=true`. The file transaction includes new folders and the asset database. A refused save leaves the path field open for correction. The panel test `shadergraph_panel_creates_a_material_without_replacing_another` covers the default name, cancellation, an invalid path, the property schema, undo, redo and name conflicts.

The Shader Graph panel uses the shared graph canvas and per-session history (chapter 14, "Graph panels"). New Graph starts a fresh history. Undo and Redo move between saved versions of that file. Moving a node changes its saved position and leaves the generated shader unchanged.

The Shader Graph panel (panel id `shadergraph`, opened with `window.show panel=shadergraph`) is the node canvas: the graph picker, New Graph, the node picker (Add Node), Undo, Redo and Generate on the toolbar; the generation result below; the canvas with every node at its position, its ports and the edges drawn between them. Dragging a node header moves the node (`shadergraph.move_node`), dragging several selected ones moves them together (`shadergraph.move_nodes`), dragging the background pans, clicking an output port and then an input port connects them (`shadergraph.connect`). The selected node's settings (dropdowns for enums, toggles, text fields) and unconnected input values are edited below the canvas, with Disconnect for connected inputs and Remove. Every action is one of the commands above.

## CLI

- `jage shadergraph generate <graph> [--domain mesh|terrain|terrain-holes|vegetation] [--out <file.slang>] [--keyword REF=VALUE]...`: the variant's Slang; sub-graphs and include files resolve relative to the graph's folder.
- `jage shadergraph check <graph> [--domain mesh|terrain|terrain-holes|vegetation] [--target <target>] [--profile <name>]`: compiles every entry point. Target names come from the shared table (chapter 07), including `wgsl` and `glsl-es` (chapter 07). The spelling `metal-spirv` remains an alias of `metal-via-spirv`.
- `jage shadergraph describe <graph> [--domain mesh|terrain|terrain-holes|vegetation]`, `jage shadergraph nodes [--json]`.
- `jage shader-compile <generated .slang> --entry fsMain --stage fragment --target spirv --profile low --include <library>/rhi --include <library>/renderer --disable-warning 30081 --disable-warning 15205`: one entry point of a generated file through the general shader compiler (`--disable-warning` is `CompileRequest::disabled_warnings`).
- `jage-dev render shadergraph` (above).

The MCP server exposes `jage shadergraph` as `cli.shadergraph`.

## Tests

- `shadergraph.shadergraph`: the document round trip and canonical order, clamped numbers, generation determinism and reported requirements, keyword variants as constants, editing validation, the material schema, texture arrays, cube maps and 3D textures, custom interpolators, every large-world graph compiled for desktop and the low profile, its `fsDepthNormals` also with the rendering layers target. A cut-out through custom code rests until the code, a function or macro it uses or one of its inputs reads the frame, in both domains and with the message that names it (`a_cut_out_through_code_rests_until_the_code_or_an_input_reads_the_frame`), code that discards by the time moves (`code_that_discards_by_the_time_asks_for_its_shadow_every_frame`), and the SPIR-V of a shadow stage made of every function on the list reads no more of the camera, the lights and the globals than the stage of a plain cut-out (`the_functions_a_resting_cut_out_may_call_read_nothing_of_the_frame`).

  Every mip mode of every node that has a `mip_mode` setting compiles for every target this machine has a compiler for (`every_mip_mode_of_every_sample_node_compiles_for_every_target` puts them all into one graph from the node library, so a new mode or node is in it by itself, and compiles its vertex and its forward entry), and so does the forward entry of a new lit graph; a new unlit and a new terrain graph compile for the target with a translator of its own (`a_new_graph_compiles_for_every_listed_target`). An open Screen Position input gives as many channels as its port has, so Dither and the three modes of Scene Depth Difference compile with nothing connected (`a_node_with_an_open_two_channel_screen_position_compiles`).

  A sanitizer build (`jage::test::sanitized()`) compiles only the diagonal of each sweep over graphs, domains, targets, profiles and modes: combination `i` takes value `i` modulo each axis's size, so every value of every axis is still compiled once and a sweep compiles as many programs as its longest axis has values (`a_sanitizer_sweep_still_compiles_every_value_of_each_axis` pins both). The GLSL ES case compiles `S_Master` in its three domains. Without the cut the suite took about 102 minutes under `linux-asan` on the Linux test server: the night's `gpux` job was cut while it ran, and `linux-tsan` reached its timeout.
- `shadergraph.shadergraphnodes` draws each function on the native device against a CPU reference, one case per pixel or a 16 x 16 field for derivatives. Checks include HSV sectors, fixed and interpolated gradients, the two full Bradford white points in double precision, Planck chromaticities, signed distances and a checker pixel crossing a cell edge. A saved Fade Transition graph checks the endpoints and an interior value. It tests the integer and float hashes against a scalar reference, including both halves of each integer, signed coordinates and clamp limits, the corner and row batches on a 256 x 256 grid (256 bins and the horizontal and vertical neighbour products), saved hash settings and earlier Custom Function names; generated graphs for the dynamic vector rule and port defaults, mode settings, Multiply, Matrix Construction, Determinant and Split, Refract, Flipbook, Swizzle and Split, Gradient Noise, Simple Noise and Voronoi on their lattices, custom function code calling node functions and building a gradient by JAGE's names; Branch On Input Connection through a sub-graph with the input connected and unconnected.
- `renderer.shadergraphrender`: graph materials drawn by the renderer (`Renderer::render_to_float`, the RGBA16F target unclamped) against values computed from the camera and the quad: Position and Normal Vector in every space, Transform between object, world, view, tangent and screen (world to screen equals Screen Position, screen back to world returns the position), Screen Position's five modes, uv0.w, the Object node's bounds, Time, Scene Depth (eye, raw, linear01) and Scene Color with an occluder in the top half only, Normal From Height and Checkerboard (screen derivatives), Normal From Texture over a one-texel step, a normal map through a Redirect, Triplanar, Parallax Occlusion Mapping on a constant heightmap (closed form), MirrorOnce, Mirror, Clamp and Repeat, ZTest, Clear Coat, a bound 3D volume (`standard`, fragment `lod` and vertex `lod` modes), the Global unbound 3D white default surviving streamed-asset release, type-mismatch refusal on materials and `PropertyBlock`, `.texture` 3D file loading and late `refresh_texture`, a Global property, a global keyword, active partial-fog bit-identity for default `fog_max = 1.0` against Unlit `target.fog = true` across all four fog modes (opaque and additive), four-mode `fog_max = 0.85` / `0.0` / additive checks beyond full fog, and the per-backend `own` reference grid `shadergraph-fog-max` (`weather.render.fog` also checks Lit `fog_max = 0.85` under the live Weather sky-view table and fog layer). A GL device draws the low shader profile alone: with the default low quality tier its Scene Depth reads the far plane (eye 1000, raw and linear01 1) and Scene Color black without a copy; the built-in deck tier reads the opaque geometry in the same profile unless its camera-copy flags are overridden off. The shader census lists skinning's `vsSkin` (vertex capture) where compute writes no buffer instead of `csSkin`.
- `shadergraph.shadergraphcli`: the CLI on a library graph.
- `renderer.shadergraphmaterials`: graph material records from surface options, `GpuMaterial::fog_max` packing (`448` bytes) and `RuntimeMaterial` checks.
- `renderer.shadergraphgpu`: the large-world scene against its reference; a re-added material keeps its property block's slots; the painted ground (chapter 15, "Options of the Lit material").
- `editor.panels`: the editor commands, undo and redo, `shadergraph.set_target` and graph materials through `material.get` and `material.set` (including `fog_max`), the panel's canvas and node drag, a library graph copied into the project and the CLI twin.
- Probes `renderer/shadergraph-scene` (a development tree's) and `renderer/shadergraph-fog-max` run in `jage test-scene --headless`.

The automated engine checks use the references of `renderer.shadergraphgpu` and the values computed from the documented behaviour in `shadergraph.shadergraphnodes` and `renderer.shadergraphrender`.
