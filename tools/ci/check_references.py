#!/usr/bin/env python3
"""Reference files and the backends CI runs them on (manual chapter 15, "Reference images"). It reads the tree, no GPU, so every job runs it.

A reference file is `<stem><ext>` for Metal, `<stem>.d3d12<ext>` for Direct3D 12, `<stem>.vulkan<ext>` for Vulkan, `<stem>.gles<ext>` for the
OpenGL ES device (both GL classes, gl31 and gl30, read the one file) and `<stem>.webgpu<ext>` for the WebGPU device, an own stem's file that `webgpu` names. GROUPS names, per `ref` folder and stem, one of
  own        a file per backend of the three of every night (Metal, D3D12, Vulkan), except a Vulkan file that `no_vulkan` gives a reason for
             and a D3D12 file that `no_d3d12` gives a reason for;
             an own stem that `gles` names has a GL file besides, its value the job and the tests that compare it; every other own stem
             has a reason in `no_gles` (NO_GLES), and a case of it under a forced GL class skips with that reason (jage/test/reference.hpp);
             the D3D12 file is WARP's, and an own stem that `hardware_d3d12` names is compared by a hardware D3D12 adapter within the hardware
             rule (jage::test::compare_with_reference: 8 levels a pixel, 0.01 percent of the pixels farther, none beyond 32), its value the test;
  shared     one file, Metal's, which D3D12 and Vulkan compare with inside a bound; the value is the reason; a stem that
             `vulkan_own` names has a Vulkan file of its own besides, its value the reason;
  metal_only one file that only Metal reads; the value is the reason;
  d3d12_only one file, `<stem>.d3d12<ext>`, that only Direct3D 12 reads (WARP's, and a hardware adapter within the hardware rule); the
             value is the reason and the test;
  vulkan_only one file, `<stem>.vulkan<ext>`, that only Vulkan reads, with the reason and the test;
  cpu        one file of computed values (`.f32`, `.f64`, `.u32`, `.u16`, `.u8`, little-endian) that every platform and backend compares within
             the test's bounds (jage/test/tolerance.hpp); the value is the reason.
A group of named files outside a `ref` folder, `{"files": [...], "tests": [...], "metal_only": <reason>}`, holds pictures that only Metal
compares (the templates' gallery pictures, `templates/<id>/template.png`, which cli.templates compares on macOS).
The folders and files come from the tree: every directory named `ref`, its subfolders and every file in them. One line per finding, exit 1:
  - a backend without its file;
  - a `ref` folder, a file type in a folder, or a file that no group names;
  - a D3D12-only or Vulkan-only stem without its file or its reason, or with a file of another backend;
  - a shared or Metal-only stem that has a D3D12 file, or a Vulkan file that `vulkan_own` does not name, or one without a reason;
  - a `vulkan_own` stem without its Vulkan file or its reason;
  - a `no_vulkan` stem with a Vulkan file, or one without a reason; the same for `no_d3d12` and the D3D12 file;
  - a `hardware_d3d12` stem that is not own, or one without the test that compares it;
  - a GL file of a stem that `gles` does not name, a `gles` stem without its GL file or its reason, or one that is not own;
  - an own stem that neither `gles` nor `no_gles` names (in the engine's table), a `no_gles` stem with a GL file, without a reason, also in
    `gles` or not own;
  - a CPU stem with a backend's file, or one without a reason; a `.f32`, `.f64`, `.u32`, `.u16` or `.u8` file that a group does not name as cpu;
  - an `.actual.` file (the frames of a run belong beside the build) in a `ref` folder;
  - a test source under engine/*/tests that writes into a reference folder;
  - a named file that does not exist, has a backend's file beside it, or whose group has no reason or no test; a template folder
    (`templates/<id>/` with template.json) whose template.png no group names or that has none;
  - a workflow under .github/workflows, or a script in .github, that writes references (`--write-ref`, `--write-reference` or `JAGE_WRITE_REFERENCES`).
Usage: check_references.py [--backend <name>]... [--groups <file>] [repository root]; --list-tests prints the reference test suites;
--self-test proves each finding on a tree of its own. --backend adds an external backend suffix (enforcing `<stem>.<name><ext>` for
every own stem unless named in `no_<name>`, and `<name>_own` on shared stems). --groups reads the table of another program's tree from
a JSON file (a list of the objects GROUPS holds, the same keys); the root then defaults to the current directory and the test sources
checked are those below any `tests` folder of that tree."""
import json
import os
import pathlib
import re
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

# Metal in the macOS jobs, Direct3D 12 in the Windows jobs, Vulkan on Mesa's lavapipe in the Linux job linux-clang, the OpenGL ES device on
# Mesa's llvmpipe in the job linux-gl (gl31 and gl30); the other Linux runs (the sanitizer presets, linux-noexcept) have no Vulkan driver and skip every comparison.
BACKENDS = ("metal", "d3d12", "vulkan", "gles", "webgpu")
# the backends every own stem has a file for; a GL file is there for the stems a group's `gles` names
OWN_BACKENDS = BACKENDS[:3]
SINGLE_BACKENDS = {"d3d12": "D3D12", "vulkan": "Vulkan"}
STEM_KEYS = ("own", "shared", "metal_only", "cpu", *(f"{backend}_only" for backend in SINGLE_BACKENDS))

# data that belongs to a declared stem and is not a reference image
AUXILIARY_SUFFIXES = (".layer-pixels.txt",)
# computed values that one file holds for every platform and backend
CPU_SUFFIXES = (".f32", ".f64", ".u32", ".u16", ".u8")
CULL_SCENES = ("test-scene", "hlod-600", "hs20-off", "hs20-on", "city-off", "open-off", "turn-on", "lod-group", "animate", "leaving", "orthographic", "views-23")
VFX_STATES = ("fire", "smoke", "sparks", "splash", "wake", "fountain", "gpu-storm", "dust", "burst", "confetti", "scene", "scene-null")

IMPOSTOR_BOUND = "D3D12 and Vulkan compare with Metal's image inside the bound of impostor_scene_matches_reference (renderer/impostor.cpp), the Metal one exactly"
# the low profile's shaders read constant-buffer handle tables, which the Vulkan device does not bind (manual 08, "Vulkan descriptors")
LOW_ONLY = "the low profile's constant-buffer tables are the low profile's path; the Vulkan device binds the storage tables only and its tests skip the profile"

# a Radeon draws one penumbra pixel of the sun 8 levels beside WARP's file: the shadow atlas of the two adapters differs in 7 texels
LOW_HARDWARE = "renderer.scene the_low_profile_renders_the_references_through_the_constant_buffer_table compares a hardware D3D12 adapter within the hardware rule"

# one GL file serves both classes: gl31 wrote it and reads it byte for byte, gl30 reads it within the tests' four levels (3 or 4 bytes apart)
GL_JOB = "the nightly job linux-gl compares it under JAGE_RHI_DEVICE_CLASS gl31 and gl30 in renderer.scene and renderer.postgpu, within the tests' four levels"
SPRITES_GL = "the nightly job linux-gl compares it under JAGE_RHI_DEVICE_CLASS gl31 (byte for byte) and gl30 (within the test's four levels) in renderer.spritesgpu"
RUNTIME_GL = "full-test runs renderer.runtime on Mesa under JAGE_RHI_DEVICE_CLASS gl31 and gl30"
STOCHASTIC_GL = "renderer.urpshadersgpu compares it under JAGE_RHI_DEVICE_CLASS gl31 (byte for byte) and gl30 (within the test's four levels)"
RHI_GL = "rhi.reference compares it under JAGE_RHI_DEVICE_CLASS gl31 (it wrote the file) and gl30, within one level"
# an own stem without a GL file; its case skips under a forced GL class with this reason (jage::test::kNoGlesReason)
NO_GLES = "the suite runs on the heap class only; `renderer.floor` covers the GL forms"


def no_gles(*stems):
    return {name: NO_GLES for name in stems}


GROUPS = [
    {"dir": "engine/vegetation/tests/ref", "ext": ".rgba", "tests": ["vegetation.render"], "own": ["legacy-meadow"], "no_gles": no_gles("legacy-meadow"),
     "vulkan_only": {"legacy-meadow-hardware": "vegetation.render compares the old table byte for byte on hardware, which rounds the frame differently from lavapipe"},
     "no_d3d12": {"legacy-meadow": "WARP drew the first of the case's two frames and lost the device in the second (one submit without progress for 600 s), so it wrote "
                                   "no file; vegetation.render compares the two frames with each other on a hardware adapter"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.world_text"], "own": ["ticket-office"],
     "gles": {"ticket-office": "renderer.world_text on gl31 and gl30 compares the managed game's ticket office"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.camera_rig"],
     "metal_only": {"camera-rig-wall": "Metal pins the composed wall view; character.camera checks geometry on every platform",
                    "camera-rig-confiner": "Metal pins the confined view; character.camera checks geometry on every platform",
                    "camera-rig-group": "Metal pins the group view; character.camera checks projection on every platform"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba",
     "tests": ["renderer.scene", "renderer.postgpu", "renderer.decalsgpu", "cli.test_scene_headless", "renderer.test_scene_webgpu"],
     "own": ["test-scene", "test-scene-low", "test-scene-evening", "test-scene-evening-low"],
     "webgpu": {"test-scene": "renderer.test_scene_webgpu compares the first frame with the ambient probe in, in Chrome on a Mac's GPU (manual 15, \"The test scene on WebGPU\")"},
     "no_vulkan": {"test-scene-low": LOW_ONLY, "test-scene-evening-low": LOW_ONLY},
     "hardware_d3d12": {"test-scene-low": LOW_HARDWARE, "test-scene-evening-low": LOW_HARDWARE},
     "gles": {name: GL_JOB for name in ("test-scene", "test-scene-low", "test-scene-evening", "test-scene-evening-low")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.postgpu"], "own": ["post-effects"], "gles": {"post-effects": GL_JOB}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.shadows"], "own": ["shadow-directional-fill"], "no_gles": no_gles("shadow-directional-fill")},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.taa_history"], "own": ["aa-temporal-still", "aa-temporal-edge"],
     "no_gles": no_gles("aa-temporal-still", "aa-temporal-edge")},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.upscaler_gpu"], "own": ["upscaler-fsr"],
     "no_gles": {"upscaler-fsr": "FSR has no form on the GL path; the case checks the fallback's reason there"},
     "hardware_d3d12": {"upscaler-fsr": "renderer.upscaler_gpu fsr_upscales_a_scaled_frame_against_its_reference compares a hardware D3D12 adapter with at most 0.05 percent of the pixels beyond 8 levels and none beyond 32"},
     "d3d12_only": {"upscaler-xess": "XeSS runs on D3D12 only: renderer.upscaler_gpu xess_upscales_where_it_runs_and_names_its_reason_elsewhere compares WARP within "
                                     "four levels, a hardware adapter with at most 0.05 percent of the pixels beyond 8 levels and none beyond 32, an Intel one not"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.decalsgpu", "cli.test_scene_headless"],
     "own": ["decals-dbuffer", "decals-dbuffer-low", "decals-screen-space", "decals-screen-space-low"],
     "no_vulkan": {"decals-dbuffer-low": LOW_ONLY, "decals-screen-space-low": LOW_ONLY},
     "no_gles": no_gles("decals-dbuffer", "decals-dbuffer-low", "decals-screen-space", "decals-screen-space-low")},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.runtime"],
    # The unit morph uses the static runtime-material-override target. renderer.floor checks sparse deltas through GL capture.
     "own": ["runtime-dynamic-mesh", "runtime-dynamic-mesh-updated", "runtime-material-override", "runtime-readback", "runtime-render-texture"],
     "gles": {name: RUNTIME_GL for name in ("runtime-dynamic-mesh", "runtime-dynamic-mesh-updated", "runtime-material-override", "runtime-readback", "runtime-render-texture")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["services.video"],
     "shared": {name: "services.video compares the decoded luma bands with Metal within eight levels on each backend"
                for name in ("video-image", "video-material")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.runtime", "services.render"],
     "shared": {"texture-draw-brush": "renderer.runtime and services.render compare Metal within one level and D3D12, Vulkan and in renderer.runtime the GL device with Metal's file: at most one pixel in 200 beyond four levels"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.runtime"],
     "shared": {name: "renderer.runtime compares Metal within one level and D3D12, Vulkan and the GL device with Metal's file: at most one pixel in 200 beyond four levels"
                for name in ("texture-draw-max", "texture-draw-min", "texture-draw-mask", "texture-draw-stamp", "texture-draw-clip")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.runtime"],
     "shared": {name: "renderer.runtime compares Metal within one level and D3D12, Vulkan and the GL device with Metal's file: at most one pixel in 200 beyond four levels"
                for name in ("material-draw-blit", "material-draw-graph", "material-draw-procedural", "material-draw-ping-pong", "material-draw-mesh")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.shadergraphrender", "cli.test_scene_headless"], "own": ["shadergraph-fog-max"],
     "no_gles": no_gles("shadergraph-fog-max")},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.shadergraphrender"],
     "metal_only": {"shadergraph-deck-copies": "the graph depth and colour are checked by numeric pixels on every backend; Metal also pins the whole frame"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.urpshadersgpu", "cli.test_scene_headless"],
     "own": ["material-layers", "stencil-queue-1x", "stencil-queue-4x"], "no_gles": no_gles("material-layers", "stencil-queue-1x", "stencil-queue-4x")},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.spritesgpu"], "own": ["sprites-10k", "sprite-masks"],
     "shared": {"sprite-lighting": "renderer.spritesgpu compares Metal within one level and other backends within four, allowing 80 outlying bytes at soft shadow boundaries"},
     "gles": {name: SPRITES_GL for name in ("sprites-10k", "sprite-masks")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.gigpu"],
     "own": ["gi-bleed", "gi-box", "gi-emissive", "gi-box-low"],
     "no_gles": no_gles("gi-bleed", "gi-box", "gi-emissive", "gi-box-low"),
     "metal_only": {"gi-box-high": "D3D12 and Vulkan run the medium gather at one sample to keep the nightly render budget"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.clipmapgpu"],
     "metal_only": {name: "renderer.clipmapgpu checks every backend's sky visibility in this scene by number; only Metal compares the image"
                    for name in ("clipmap-closed-room", "clipmap-window", "clipmap-overhang")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.impostorgpu", "cli.test_scene_headless"],
     "shared": {"impostors": IMPOSTOR_BOUND, "impostors-low": IMPOSTOR_BOUND + "; only Metal compares it"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.environment"],
     "shared": {"environment-singleton": "renderer.environment compares D3D12 and Vulkan with Metal's file: at most one pixel in 200 beyond four levels"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.urpshadersgpu"],
     "shared": {"wind-sway": "renderer.urpshadersgpu compares Metal within one level and D3D12 and Vulkan with Metal's file: at most one pixel in 200 beyond four levels (the sway is relaxed arithmetic, compared within a bound across machines)"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.urpshadersgpu"],
     "own": ["stochastic-ground-15m", "stochastic-ground-80m", "stochastic-cells"],
     "gles": {name: STOCHASTIC_GL for name in ("stochastic-ground-15m", "stochastic-ground-80m", "stochastic-cells")}},
    {"dir": "engine/renderer/tests/ref", "ext": ".rgba", "tests": ["renderer.scene"],
     "shared": {"affine-transforms": "renderer.scene compares Metal within one level and D3D12 and Vulkan with Metal's file: at most one pixel in 200 beyond four levels"}},
    {"dir": "engine/ar/tests/ref", "ext": ".rgba", "tests": ["ar.render.background"],
     "own": ["background-r0", "background-r1", "background-r2", "background-r3"],
     "no_gles": no_gles("background-r0", "background-r1", "background-r2", "background-r3")},
    {"dir": "engine/editor/tests/ref", "ext": ".rgba", "tests": ["editor.scene_gizmos"],
     "own": ["scene-gizmos"], "no_gles": no_gles("scene-gizmos")},
    {"dir": "engine/editor/tests/ref", "ext": ".rgba", "tests": ["editor.shell", "editor.viewport"], "own": ["shell", "viewport", "viewport-clip"],
     "no_gles": no_gles("shell", "viewport", "viewport-clip"),
     "metal_only": {"profiler": "the recorded timeline uses a fixed trace in editor.shell. Every backend checks its layout and the shell chrome has backend references"}},
    {"dir": "engine/editor/tests/ref", "ext": ".rgba", "tests": ["editor.terrain_tool"],
     "metal_only": {"terrain-tool": "the terrain tool's bars and its outline over the ground; editor.shell compares the editor's chrome on every backend, and every backend runs the drags"}},
    {"dir": "engine/editor/tests/ref", "ext": ".rgba", "tests": ["editor.inspector_attributes"],
     "metal_only": {"inspector-attributes": "the inspector of a component with every inspector attribute; editor.shell compares the editor's chrome on every backend, and every backend runs the layout and its conditions through the panel and inspector.layout"}},
    {"dir": "engine/editor/tests/ref", "ext": ".rgba", "tests": ["editor.gameview_reference"], "own": ["gameview", "gameview-portrait"],
     "no_gles": no_gles("gameview", "gameview-portrait")},
    {"dir": "engine/editor/tests/ref", "ext": ".rgba", "tests": ["editor.gameview_reference"],
     "shared": {name: "Relay compares all paths byte for byte on one backend, Metal within three levels of the file and other GPUs within the hardware rule"
                for name in ("relay0", "relay1", "relay2")}},
    {"dir": "engine/ui/tests/ref", "ext": ".rgba", "tests": ["ui.render"],
     "shared": {**{name: "ui.render compares D3D12 with this file inside two levels unless <name>.d3d12.rgba exists (`jage ui reference --write` makes it on D3D12)"
                   for name in ("controls", "layout", "text")},
                "pen-pressure-stroke": "ui.render draws integer-corner even-height opaque quads at scale 1 with no glyphs, compared against Metal's image within one level on every backend",
                "corner-radii": "ui.render draws rounded fills, borders and clips without glyphs and compares D3D12 and Vulkan with Metal's image within two levels",
                "background-radius": "ui.render draws a plain and a nine-sliced one-colour background image cut to rounded corners, without glyphs, and compares D3D12 and Vulkan with Metal's image within two levels",
                "layout-depth": "ui.render draws grid, aspect-ratio, gap, z-index, box-shadow and linear/radial gradients with no glyphs, compared against Metal's image within two levels on every backend"},
     "vulkan_own": {name: "lavapipe's glyph edges land more than two levels off Metal's image (controls 42, layout 7, text 102 bytes on 2026-11-16)"
                    for name in ("controls", "layout", "text")},
     "own": ["cjk", "number-pad", "vector"], "no_gles": no_gles("cjk", "number-pad", "vector"),
     "metal_only": {"bold": "ui.render's bold reference is drawn on Metal; every backend checks the bold face and the synthesised edge through the layout",
                    "picture-edges": "drawn on Metal only (no D3D12 or Vulkan machine made a file); every backend checks each pixel of both boxes against the file's texels under it in ui.render"}},
    {"dir": "engine/rendergraph/tests/ref", "ext": ".rgba", "tests": ["rendergraph.execute", "cli.test_scene_headless"],
     "shared": {"graph": "rendergraph.execute compares every backend with this file inside one level"}},
    {"dir": "engine/rhi/tests/ref", "ext": ".rgba",
     "tests": ["rhi.reference", "rhi.reference_webgpu", "rhi.external", "rhi.external_platform", "rhi.pipelinecache", "rhi.archive", "cli.test_scene_headless"],
     "shared": {name: "rhi.reference compares every backend with this file inside one level; rhi.reference_webgpu holds WebGPU on headless Chrome's software adapter "
                "to it inside one level on all but 0.25 % of the pixels, the tips of triangles its rasteriser covers otherwise" for name in ("blend", "clear", "depth", "textured", "triangle")}},
    {"dir": "engine/rhi/tests/ref", "ext": ".rgba", "tests": ["rhi.reference"], "own": ["alpha-to-coverage"], "gles": {"alpha-to-coverage": RHI_GL},
     "metal_only": {
         **{name: "only Metal compares its GPU decode with this file; D3D12 samples no ASTC, a Vulkan device that does compares with JAGE's software decoder inside one level"
            for name in ("astc-4x4-unorm", "astc-4x4-srgb", "astc-5x5-unorm", "astc-5x5-srgb", "astc-6x6-unorm", "astc-6x6-srgb", "astc-8x8-unorm", "astc-8x8-srgb")},
         **{name: "only Metal compares its GPU decode with this file; D3D12 samples no ETC2 or EAC, a Vulkan device that does compares with JAGE's software decoder inside one level"
            for name in ("etc2-rgb8-srgb", "etc2-rgb8-unorm", "etc2-rgba8-srgb", "etc2-rgba8-unorm", "eac-r11-unorm", "eac-rg11-unorm")}}},
    {"dir": "engine/rhi/tests/ref", "ext": ".bin", "tests": ["rhi.reference", "rhi.reference_webgpu", "rhi.pipelinecache", "rhi.archive", "cli.test_scene_headless"],
     "shared": {"compute": "rhi.reference and rhi.reference_webgpu compare every backend with this file inside one level"}},
    {"dir": "engine/terrain/tests/ref", "ext": ".rgba", "tests": ["terrain.render.reference", "terrain.render.surface_hook", "terrain.render.sample_at"],
     "shared": {
         "terrain-twin": "terrain.render.reference compares D3D12 and Vulkan with Metal's image inside two levels on at most 0.5 % of the pixels",
         "terrain-twin-painted-low": "terrain.render.reference holds the GL classes (gl31, gl30) against the image of Metal's low profile: at most 1 % of the pixels more than eight levels off, mean difference at most 0.5",
         "terrain-combined-unorm-hook": "terrain.render.surface_hook compares D3D12 and Vulkan with Metal's image inside two levels on at most 0.5 % of the pixels",
         "terrain-surface-3d-low": "terrain.render.surface_hook holds the GL classes (gl31, gl30) against the image of Metal's low profile for a Lit terrain-domain graph with a 3D texture: at most 1 % of the pixels more than eight levels off, mean difference at most 0.5",
         "terrain-sample-at": "terrain.render.sample_at compares D3D12 and Vulkan with Metal's image without anisotropy inside two levels on at most 0.5 % of the pixels",
     }},
    {"dir": "engine/terrain/tests/ref", "ext": ".f32", "tests": ["terrain.render.sample_at"],
     "cpu": {"terrain-sample-values": "terrain.render.sample_at compares the sample's albedo, normal and smoothness at 64 points within 1/64",
             "terrain-sample-values-low": "terrain.render.sample_at compares the low profile's sample at the same 64 points within 1/64, the GL classes too",
             "terrain-sample-colour": "terrain.render.sample_at compares the mesh's levels in mode colour at the same 64 points within 2, the GL classes too"}},
    {"dir": "engine/audio/tests/ref", "ext": ".f32", "tests": ["audio.zones"],
     "cpu": {"reverb_zone_migration": "audio.zones compares a format-2 ReverbZone scene's samples at three listener distances within 1e-4"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".f32", "tests": ["renderer.taa"],
     "cpu": {"taa_jitter": "renderer.taa compares the jitter sequence within one ulp"}},
    {"dir": "engine/renderer/tests/ref", "ext": ".f64", "tests": ["renderer.gi"],
     "cpu": {"gi_bleed": "renderer.gi compares the 512-path bleed values within relative 1e-9"}},
    {"dir": "engine/renderer/tests/ref/cull", "ext": ".u32", "tests": ["renderer.cullgpu"],
     "cpu": {name: "renderer.cullgpu compares the CPU stage's lists under the conservative-bounds rule" for name in CULL_SCENES}},
    {"dir": "engine/renderer/tests/ref/impostor", "ext": ".u8", "tests": ["renderer.impostor"],
     "cpu": {"tree_atlas": "renderer.impostor compares the tree's atlas within two levels on all but 0.1 percent of the texels"}},
    {"dir": "engine/terrain/tests/ref/terrain", "ext": ".f32", "tests": ["terrain.render.model"],
     "cpu": {"generated_world": "terrain.render.model compares the tiles' heights within relative 1e-5 (absolute 1e-5 m near zero)"}},
    {"dir": "engine/terrain/tests/ref/terrain", "ext": ".u16", "tests": ["terrain.render.model"],
     "cpu": {"generated_world": "terrain.render.model compares the tiles' world codes within one step"}},
    {"dir": "engine/terrain/tests/ref/terrain", "ext": ".u8", "tests": ["terrain.render.model"],
     "cpu": {"generated_world": "terrain.render.model compares layers and cuts within one step, the colour map within one level"}},
    {"dir": "engine/vfx/tests/ref/vfx", "ext": ".f32", "tests": ["vfx.determinism"],
     "cpu": {name: "vfx.determinism compares kinematics, sizes and clocks within relative 1e-4, colours within one level" for name in VFX_STATES}},
    {"dir": "engine/vfx/tests/ref/vfx", "ext": ".u32", "tests": ["vfx.determinism"],
     "cpu": {name: "vfx.determinism compares counts within one per emitter and trail, every other word exactly" for name in VFX_STATES}},
    {"dir": "engine/vfx/tests/ref/vfx", "ext": ".rgba", "tests": ["vfx.gpu"],
     "own": ["multi-emitter"], "no_gles": no_gles("multi-emitter")},
    {"dir": "engine/vfx/tests/ref/vfx", "ext": ".rgba", "tests": ["vfx.graph_output"],
     "shared": {name: "vfx.graph_output compares Metal within four levels at one pixel in 500, and D3D12 and Vulkan with Metal's file beyond eight levels in at most one in 50 of the pixels the effect changes against the bare scene the device draws"
                for name in ("graph-unlit-alpha", "graph-additive", "graph-premultiplied", "graph-opaque", "graph-lit", "graph-six-way", "graph-flipbook", "graph-soft", "graph-axes", "graph-mesh", "graph-shadergraph")}},
    {"dir": "engine/water/tests/scenes/ref", "ext": ".f32", "tests": ["water.render.world_stage"],
     "cpu": {"world_stage": "water.render.world_stage compares placements within 1e-4 m"}},
    {"dir": "engine/water/tests/scenes/ref", "ext": ".u32", "tests": ["water.render.world_stage"],
     "cpu": {"world_stage": "water.render.world_stage compares counts and kinds exactly"}},
    {"dir": "engine/water/tests/ref", "ext": ".rgba", "tests": ["water.tiers.cloud_deck"],
     "shared": {"cloud-deck": "water.tiers.cloud_deck compares Metal and Vulkan within four levels in at most one byte in 200 (lavapipe: 2 bytes beyond 4, none beyond 5 on 2026-12-21), and D3D12 with Metal's file within eight levels in at most one byte in 50",
                "cloud-deck-clear": "water.tiers.cloud_deck: the cloudless deck as main drew it before the clouds drew over the water, Metal byte for byte, Vulkan within four levels in one byte in 200, D3D12 within eight levels in one byte in 50"}},
    {"dir": "engine/water/tests/ref", "ext": ".rgba", "tests": ["water.render.river_current"],
     "shared": {"river-current": "water.render.river_current compares the same river and rock to Metal within eight levels in at least 98 percent of channels"}},
    {"dir": "engine/water/tests/ref", "ext": ".rgba", "tests": ["water.render.under"],
     "shared": {"underwater": "water.render.under compares Metal and Vulkan within four levels in at most one byte in 200, and D3D12 with Metal's file within eight levels in at most one byte in 50"}},
    {"dir": "engine/player/tests/ref", "ext": ".png", "tests": ["player.testgame", "player.photo"],
     "shared": {"testgame": "player.testgame and player.photo compare with mean 1.5 levels; `jage play --compare` takes testgame.d3d12.png instead when it exists"}},
    {"files": ["templates/game/template.png", "templates/2d/template.png", "templates/coop/template.png"], "tests": ["cli.templates"],
     "metal_only": "a gallery picture, compared on the system that made it: cli.templates draws it again on macOS, from the commands of cli/template_picture_<id>.jsonl or by playing the start scene with mean 1.5 levels"},
]

SKIP_DIRS = {"build", ".git", "node_modules", "cache", ".claude", "_deps"}
# a test source writes a reference when it writes through a reference folder's macro or variable
TEST_WRITES = re.compile(r"(write_file|write_text|create_directories)\(.*(_REFS|REFERENCE_DIR)|write_file\(\s*(ref_file|ref_path|reference_file|reference)\s*,")
# reference writing is by hand only and never from a workflow
WORKFLOW_WRITES = re.compile(r"--write-ref(?:erence)?\b|\bJAGE_WRITE_REFERENCES\b")


def tree_files(root):
    """Relative paths of every file in a directory named `ref`: git's view (tracked and untracked, ignored left out) where root is the top of a
    work tree, else a walk (a tree inside an ignored folder of another work tree gets no answer from git)."""
    try:
        top = subprocess.run(["git", "-C", root, "rev-parse", "--show-toplevel"], capture_output=True, check=True).stdout.decode("utf-8").strip()
        if os.path.normcase(os.path.realpath(top)) != os.path.normcase(os.path.realpath(root)):
            return walk_files(root)
        out = subprocess.run(["git", "-C", root, "-c", "core.quotePath=false", "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", "*/ref/*"],
                             capture_output=True, check=True).stdout.decode("utf-8")
        return sorted(p for p in out.split("\0") if p and os.path.isfile(os.path.join(root, p)))
    except (OSError, subprocess.CalledProcessError):
        return walk_files(root)


def walk_files(root):
    found = []
    for base, dirs, names in os.walk(root):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS and not os.path.exists(os.path.join(base, d, ".git"))]
        if "ref" in pathlib.PurePath(os.path.relpath(base, root)).parts:
            found.extend(os.path.relpath(os.path.join(base, n), root).replace(os.sep, "/") for n in names)
    return sorted(found)


def parse(name, extra_backends=(), _sorted_backends=None):
    """(stem, backend, ext) of a reference file name; auxiliary data files carry their own suffix as ext."""
    for aux in AUXILIARY_SUFFIXES:
        if name.endswith(aux):
            return name[:-len(aux)], "metal", aux
    stem, ext = os.path.splitext(name)
    if ext in CPU_SUFFIXES:
        return stem, "metal", ext
    ordered = _sorted_backends if _sorted_backends is not None else tuple(sorted(BACKENDS[1:] + tuple(extra_backends), key=len, reverse=True))
    for backend in ordered:
        if stem.endswith("." + backend):
            return stem[:-len(backend) - 1], backend, ext
    return stem, "metal", ext


def check_named(root, groups, extra_backends=()):
    """The findings for the groups of named files: each file exists without a backend's file beside it, each group has its tests and its
    reason, and every template folder's gallery picture exists and is named."""
    findings, named = [], set()
    extra_backends = tuple(extra_backends)
    for g in groups:
        if "files" not in g:
            continue
        if not g.get("tests"):
            findings.append(f"the named files {g['files']}: a group without the tests that compare them")
        if not str(g.get("metal_only", "")).strip():
            findings.append(f"the named files {g['files']}: a group without the reason only Metal compares them")
        for f in g["files"]:
            named.add(f)
            if not os.path.isfile(os.path.join(root, f)):
                findings.append(f"{f}: a named file that does not exist; tests {' '.join(g.get('tests', []))}")
            stem, ext = os.path.splitext(f)
            for backend in BACKENDS[1:] + extra_backends:
                if os.path.exists(os.path.join(root, f"{stem}.{backend}{ext}")):
                    findings.append(f"{stem}.{backend}{ext}: a {backend} file beside the Metal-only named file {f}")
    templates = os.path.join(root, "templates")
    for name in sorted(os.listdir(templates)) if os.path.isdir(templates) else []:
        if os.path.isfile(os.path.join(templates, name, "template.json")):
            picture = f"templates/{name}/template.png"
            if not os.path.isfile(os.path.join(root, picture)):
                findings.append(f"{picture}: the template {name} has no gallery picture (896 x 320, written with jage play --write-reference)")
            elif picture not in named:
                findings.append(f"{picture}: no group of named files names this template's gallery picture; add it to the group of cli.templates")
    return findings


def check(files, groups, table="tools/ci/check_references.py", every_own_on_gl=True, extra_backends=()):
    """The findings for the reference files `files` (relative paths) against `groups`, read from `table`, one string each; `every_own_on_gl`
    holds each own stem to a GL file or a `no_gles` reason (the engine's table; another program's table names GL files where it has them)."""
    findings = []
    extra_backends = tuple(extra_backends)
    all_backends = BACKENDS + extra_backends
    own_backends = OWN_BACKENDS + extra_backends
    sorted_suffixes = tuple(sorted(BACKENDS[1:] + extra_backends, key=len, reverse=True))
    groups = [g for g in groups if "files" not in g]
    declared = {}  # (folder, ext) -> stems
    for g in groups:
        stems = declared.setdefault((g["dir"], g["ext"]), set())
        for key in STEM_KEYS:
            stems.update(g.get(key, ()))
    folders = {d for d, _ in declared}
    present = {}  # (folder, ext) -> stem -> backends
    for path in files:
        folder, name = path.rsplit("/", 1)
        if ".actual." in name:
            findings.append(f"{path}: the frames of a run in a reference folder: delete it, a test keeps them beside the build")
            continue
        if folder not in folders:
            findings.append(f"{folder}: a reference folder that no group of {table} names; add its tests and say per backend where each file is")
            continue
        stem, backend, ext = parse(name, extra_backends, sorted_suffixes)
        if ext in AUXILIARY_SUFFIXES:
            if not any(stem in stems for (d, _), stems in declared.items() if d == folder):
                findings.append(f"{path}: data of a stem that no group of this folder names")
            continue
        if (folder, ext) not in declared:
            findings.append(f"{path}: the file type {ext} is named by no group of {folder}")
            continue
        if ext in CPU_SUFFIXES and not any(g["dir"] == folder and g["ext"] == ext and stem in g.get("cpu", {}) for g in groups):
            findings.append(f"{path}: computed values are one file for every backend: name {stem} under cpu")
            continue
        if stem not in declared[(folder, ext)]:
            findings.append(f"{folder}: {name} is in no group of {table}: name its tests and say per backend where its file is")
        present.setdefault((folder, ext), {}).setdefault(stem, set()).add(backend)
    for g in groups:
        tests = " ".join(g["tests"])
        have = present.get((g["dir"], g["ext"]), {})
        if g.get("cpu") and g["ext"] not in CPU_SUFFIXES:
            findings.append(f"{g['dir']}: a cpu group of {g['ext']} files: computed values are {', '.join(CPU_SUFFIXES)}")
        for stem, reason in g.get("cpu", {}).items():
            if not reason.strip():
                findings.append(f"{g['dir']}: \"{stem}\" is cpu without a reason")
            if "metal" not in have.get(stem, set()):
                findings.append(f"{g['dir']}: no file for \"{stem}\" ({stem}{g['ext']}); tests {tests}")
        for owner, label in SINGLE_BACKENDS.items():
            for stem, reason in g.get(f"{owner}_only", {}).items():
                if not reason.strip():
                    findings.append(f"{g['dir']}: \"{stem}\" is {label}-only without a reason")
                if owner not in have.get(stem, set()):
                    findings.append(f"{g['dir']}: no {owner} file for \"{stem}\" ({stem}.{owner}{g['ext']}); tests {tests}")
                for backend in sorted(have.get(stem, set()) - {owner}):
                    file = stem + g["ext"] if backend == "metal" else f"{stem}.{backend}{g['ext']}"
                    findings.append(f"{g['dir']}: \"{stem}\" is {label}-only but {file} exists")
        no_file = {"vulkan": g.get("no_vulkan", {}), "d3d12": g.get("no_d3d12", {})}
        for backend, label in (("vulkan", "Vulkan"), ("d3d12", "D3D12")):
            for stem, reason in no_file[backend].items():
                if stem not in g.get("own", []):
                    findings.append(f"{g['dir']}: \"{stem}\" has a reason for no {label} file but is not an own stem of its group")
                if not reason.strip():
                    findings.append(f"{g['dir']}: \"{stem}\" is without a {label} file and without a reason")
                if backend in have.get(stem, set()):
                    findings.append(f"{g['dir']}: \"{stem}\" says why it has no {label} file but {stem}.{backend}{g['ext']} exists: drop the reason")
        no_extra = {}
        for extra in extra_backends:
            ne = g.get(f"no_{extra}", {})
            no_extra[extra] = ne
            for stem, reason in ne.items():
                if stem not in g.get("own", []):
                    findings.append(f"{g['dir']}: \"{stem}\" has a reason for no {extra} file but is not an own stem of its group")
                if not reason.strip():
                    findings.append(f"{g['dir']}: \"{stem}\" is without a {extra} file and without a reason")
                if extra in have.get(stem, set()):
                    findings.append(f"{g['dir']}: \"{stem}\" says why it has no {extra} file but {stem}.{extra}{g['ext']} exists: drop the reason")
        for stem in g.get("own", []):
            for backend in own_backends:
                if stem in no_file.get(backend, {}):
                    continue
                if backend in no_extra and stem in no_extra[backend]:
                    continue
                if backend not in have.get(stem, set()):
                    file = stem + g["ext"] if backend == "metal" else f"{stem}.{backend}{g['ext']}"
                    findings.append(f"{g['dir']}: no {backend} file for \"{stem}\" ({file}); tests {tests}")
        for stem, reason in g.get("hardware_d3d12", {}).items():
            if stem not in g.get("own", []):
                findings.append(f"{g['dir']}: \"{stem}\" is compared by a hardware D3D12 adapter within the hardware rule but is not an own stem of its group")
            if not reason.strip():
                findings.append(f"{g['dir']}: \"{stem}\" is under the hardware rule without the test that compares it")
        gles = g.get("gles", {})
        for stem, reason in gles.items():
            if stem not in g.get("own", []):
                findings.append(f"{g['dir']}: \"{stem}\" has a GL file but is not an own stem of its group")
            if not reason.strip():
                findings.append(f"{g['dir']}: \"{stem}\" has a GL file without the job and tests that compare it")
            if "gles" not in have.get(stem, set()):
                findings.append(f"{g['dir']}: no gles file for \"{stem}\" ({stem}.gles{g['ext']}); tests {tests}")
        # WebGPU's own file of an own stem (headless Chrome's software adapter, manual 15): named in `webgpu` with its test, else none
        webgpu = g.get("webgpu", {})
        for stem, reason in webgpu.items():
            if stem not in g.get("own", []):
                findings.append(f"{g['dir']}: \"{stem}\" has a WebGPU file but is not an own stem of its group")
            if not reason.strip():
                findings.append(f"{g['dir']}: \"{stem}\" has a WebGPU file without the test that compares it")
            if "webgpu" not in have.get(stem, set()):
                findings.append(f"{g['dir']}: no webgpu file for \"{stem}\" ({stem}.webgpu{g['ext']}); tests {tests}")
        for stem, backends in have.items():
            if "webgpu" in backends and stem in g.get("own", []) and stem not in webgpu:
                findings.append(f"{g['dir']}: {stem}.webgpu{g['ext']} exists but `webgpu` does not name \"{stem}\": name the test that compares it")
        no_gl = g.get("no_gles", {})
        for stem, reason in no_gl.items():
            if stem not in g.get("own", []):
                findings.append(f"{g['dir']}: \"{stem}\" has a reason for no GL file but is not an own stem of its group")
            if not reason.strip():
                findings.append(f"{g['dir']}: \"{stem}\" is without a GL file and without a reason")
            if stem in gles:
                findings.append(f"{g['dir']}: \"{stem}\" is named by both `gles` and `no_gles`")
        for stem in g.get("own", []):
            if stem not in gles and "gles" in have.get(stem, set()):
                if stem in no_gl:
                    findings.append(f"{g['dir']}: \"{stem}\" says why it has no GL file but {stem}.gles{g['ext']} exists: name it in `gles` and drop the reason")
                else:
                    findings.append(f"{g['dir']}: {stem}.gles{g['ext']} exists but `gles` does not name \"{stem}\": name the job and the tests that compare it")
            elif every_own_on_gl and stem not in gles and stem not in no_gl:
                findings.append(f"{g['dir']}: \"{stem}\" has neither a GL file named in `gles` nor a reason in `no_gles`; tests {tests}")
        vulkan_own = g.get("vulkan_own", {})
        for stem, reason in vulkan_own.items():
            if stem not in g.get("shared", {}):
                findings.append(f"{g['dir']}: \"{stem}\" has its own Vulkan file but is not a shared stem of its group")
            if not reason.strip():
                findings.append(f"{g['dir']}: \"{stem}\" has its own Vulkan file without a reason")
            if "vulkan" not in have.get(stem, set()):
                findings.append(f"{g['dir']}: no vulkan file for \"{stem}\" ({stem}.vulkan{g['ext']}); tests {tests}")
        extra_own = {}
        for extra in extra_backends:
            eo = g.get(f"{extra}_own", {})
            extra_own[extra] = eo
            for stem, reason in eo.items():
                if stem not in g.get("shared", {}):
                    findings.append(f"{g['dir']}: \"{stem}\" has its own {extra} file but is not a shared stem of its group")
                if not reason.strip():
                    findings.append(f"{g['dir']}: \"{stem}\" has its own {extra} file without a reason")
                if extra not in have.get(stem, set()):
                    findings.append(f"{g['dir']}: no {extra} file for \"{stem}\" ({stem}.{extra}{g['ext']}); tests {tests}")
        for kind in ("shared", "metal_only"):
            for stem, reason in g.get(kind, {}).items():
                if not reason.strip():
                    findings.append(f"{g['dir']}: \"{stem}\" is {kind} without a reason")
                if "metal" not in have.get(stem, set()):
                    findings.append(f"{g['dir']}: no file for \"{stem}\" ({stem}{g['ext']}); tests {tests}")
                for backend in all_backends[1:]:
                    if backend == "vulkan" and kind == "shared" and stem in vulkan_own:
                        continue
                    if backend in extra_own and kind == "shared" and stem in extra_own[backend]:
                        continue
                    if backend in have.get(stem, set()):
                        findings.append(f"{g['dir']}: \"{stem}\" is declared {kind} but {stem}.{backend}{g['ext']} exists: declare it own")
    return findings


def check_sources(root, top="engine"):
    """Test sources below `top` (the whole tree when empty) in a `tests` folder that write into a reference folder."""
    findings = []
    for base, dirs, names in os.walk(os.path.join(root, top) if top else root):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS and not os.path.exists(os.path.join(base, d, ".git"))]
        rel = os.path.relpath(base, root).replace(os.sep, "/")
        if "/tests/" not in "/" + rel + "/":
            continue
        for name in sorted(names):
            if not name.endswith((".cpp", ".hpp", ".h")):
                continue
            with open(os.path.join(base, name), encoding="utf-8", errors="replace") as f:
                for number, line in enumerate(f, 1):
                    if TEST_WRITES.search(line):
                        findings.append(f"{rel}/{name}:{number}: a test writes into a reference folder; jage::test::load_reference with JAGE_WRITE_REFERENCES is the only way")
    return findings


def check_workflows(root):
    """Workflows under .github/workflows, and the scripts in .github they call, that write references."""
    findings = []
    for folder, ends in ((".github/workflows", (".yml", ".yaml")), (".github", (".sh",))):
        wf_dir = os.path.join(root, *folder.split("/"))
        if not os.path.isdir(wf_dir):
            continue
        for name in sorted(os.listdir(wf_dir)):
            full = os.path.join(wf_dir, name)
            if not name.endswith(ends) or not os.path.isfile(full):
                continue
            with open(full, encoding="utf-8", errors="replace") as f:
                for number, line in enumerate(f, 1):
                    if WORKFLOW_WRITES.search(line):
                        findings.append(f"{folder}/{name}:{number}: a workflow writes references (--write-ref, --write-reference or JAGE_WRITE_REFERENCES); reference writing is by hand only")
    return findings


def write(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def self_test():
    with temp_dir("check-references") as tmp:
        folder = os.path.join(tmp, "ref")
        for name in ("a.rgba", "a.d3d12.rgba", "b.rgba", "c.rgba", "c.d3d12.rgba", "d.rgba", "a.layer-pixels.txt"):
            write(os.path.join(folder, name))
        groups = [{"dir": "ref", "ext": ".rgba", "tests": ["t.one"], "own": ["a", "c"], "shared": {"b": "bound", "d": ""},
                   "no_gles": {"a": "heap only", "c": "heap only"}}]

        for name in ("a.vulkan.rgba", "c.vulkan.rgba"):
            write(os.path.join(folder, name))

        def findings():
            return check(walk_files(tmp), groups)

        got = findings()
        wants = {
            "a clean own stem passes": not any('"a"' in f for f in got),
            "a shared stem with a reason passes": not any('"b"' in f for f in got),
            "a shared stem without a reason is a finding": any(f.startswith('ref: "d" is shared without a reason') for f in got),
            "a clean second own stem passes": not any('"c"' in f for f in got),
            "data of a declared stem passes": not any("layer-pixels" in f for f in got),
        }
        os.remove(os.path.join(folder, "c.vulkan.rgba"))
        wants["a missing Vulkan file is a finding that names the file"] = any('no vulkan file for "c" (c.vulkan.rgba); tests t.one' in f for f in findings())
        groups[0]["no_vulkan"] = {"c": "the test does not run on Vulkan"}
        wants["an own stem with a reason for no Vulkan file passes"] = not any('"c"' in f for f in findings())
        groups[0]["no_vulkan"] = {"a": "the test does not run on Vulkan"}
        wants["a reason for no Vulkan file beside a Vulkan file is a finding"] = any('"a" says why it has no Vulkan file but a.vulkan.rgba exists' in f for f in findings())
        groups[0]["no_vulkan"] = {"c": " "}
        wants["no Vulkan file without a reason is a finding"] = any('"c" is without a Vulkan file and without a reason' in f for f in findings())
        groups[0]["no_vulkan"] = {"c": "the test does not run on Vulkan"}
        os.remove(os.path.join(folder, "c.d3d12.rgba"))
        wants["a missing D3D12 file is a finding"] = any('no d3d12 file for "c" (c.d3d12.rgba); tests t.one' in f for f in findings())
        groups[0]["no_d3d12"] = {"c": "the software device draws no file"}
        wants["an own stem with a reason for no D3D12 file passes"] = not any('"c"' in f for f in findings())
        groups[0]["no_d3d12"] = {"a": "the software device draws no file", "c": " "}
        got = findings()
        wants["a reason for no D3D12 file beside a D3D12 file is a finding"] = any('"a" says why it has no D3D12 file but a.d3d12.rgba exists' in f for f in got)
        wants["no D3D12 file without a reason is a finding"] = any('"c" is without a D3D12 file and without a reason' in f for f in got)
        del groups[0]["no_d3d12"]
        write(os.path.join(folder, "c.d3d12.rgba"))
        write(os.path.join(folder, "a.webgpu.rgba"))
        wants["a WebGPU file that `webgpu` does not name is a finding"] = any("a.webgpu.rgba exists but `webgpu` does not name" in f for f in findings())
        groups[0]["webgpu"] = {"a": "t.web compares it"}
        wants["a named WebGPU file passes"] = not any("webgpu" in f for f in findings())
        groups[0]["webgpu"] = {"a": "t.web compares it", "c": "t.web compares it", "b": " "}
        got = findings()
        wants["a named WebGPU stem without its file is a finding"] = any('no webgpu file for "c" (c.webgpu.rgba)' in f for f in got)
        wants["a WebGPU stem that is not own is a finding"] = any('"b" has a WebGPU file but is not an own stem' in f for f in got)
        wants["a WebGPU stem without its test is a finding"] = any('"b" has a WebGPU file without the test that compares it' in f for f in got)
        os.remove(os.path.join(folder, "a.webgpu.rgba"))
        del groups[0]["webgpu"]
        groups[0]["hardware_d3d12"] = {"a": "t.one compares a hardware adapter within the hardware rule"}
        wants["an own stem under the hardware rule with its test passes"] = not any("hardware" in f for f in findings())
        groups[0]["hardware_d3d12"] = {"d": "t.one compares a hardware adapter within the hardware rule", "a": " "}
        wants["a stem under the hardware rule that is not own is a finding"] = any('"d" is compared by a hardware D3D12 adapter within the hardware rule but is not an own stem' in f for f in findings())
        wants["a stem under the hardware rule without its test is a finding"] = any('"a" is under the hardware rule without the test that compares it' in f for f in findings())
        del groups[0]["hardware_d3d12"]
        write(os.path.join(folder, "x.d3d12.rgba"))
        groups[0]["d3d12_only"] = {"x": "t.one compares it where XeSS runs"}
        wants["a D3D12-only stem with its file and reason passes"] = not any('"x"' in f for f in findings())
        write(os.path.join(folder, "x.rgba"))
        wants["a D3D12-only stem with a Metal file is a finding"] = any('"x" is D3D12-only but x.rgba exists' in f for f in findings())
        os.remove(os.path.join(folder, "x.rgba"))
        os.remove(os.path.join(folder, "x.d3d12.rgba"))
        groups[0]["d3d12_only"] = {"x": " "}
        got = findings()
        wants["a D3D12-only stem without its file is a finding"] = any('no d3d12 file for "x" (x.d3d12.rgba); tests t.one' in f for f in got)
        wants["a D3D12-only stem without a reason is a finding"] = any('"x" is D3D12-only without a reason' in f for f in got)
        del groups[0]["d3d12_only"]
        vk = [{"dir": "ref", "ext": ".rgba", "tests": ["t.one"], "vulkan_only": {"meadow": "t.one compares a hardware frame"}}]
        frame = "ref/meadow.vulkan.rgba"
        wants["a Vulkan-only stem with its file and reason passes"] = check([frame], vk) == []
        wants["a Vulkan-only stem with a Metal file is a finding"] = any('"meadow" is Vulkan-only but meadow.rgba exists' in f for f in check([frame, "ref/meadow.rgba"], vk))
        vk[0]["vulkan_only"]["meadow"] = " "
        got = check([], vk)
        wants["a Vulkan-only stem without its file is a finding"] = any('no vulkan file for "meadow" (meadow.vulkan.rgba); tests t.one' in f for f in got)
        wants["a Vulkan-only stem without a reason is a finding"] = any('"meadow" is Vulkan-only without a reason' in f for f in got)
        write(os.path.join(folder, "d.vulkan.rgba"))
        wants["a Vulkan file beside a shared stem is a finding"] = any('"d" is declared shared but d.vulkan.rgba exists' in f for f in findings())
        groups[0]["vulkan_own"] = {"d": "the Vulkan device draws it apart"}
        wants["a Vulkan file of a shared stem that vulkan_own names passes"] = not any('"d" is declared shared but' in f for f in findings())
        os.remove(os.path.join(folder, "d.vulkan.rgba"))
        wants["a vulkan_own stem without its file is a finding"] = any('no vulkan file for "d" (d.vulkan.rgba)' in f for f in findings())
        del groups[0]["vulkan_own"]
        groups[0]["no_gles"] = {"c": "heap only"}
        wants["an own stem without a GL file and without a no_gles reason is a finding"] = \
            any('"a" has neither a GL file named in `gles` nor a reason in `no_gles`; tests t.one' in f for f in findings())
        groups[0]["no_gles"] = {"a": "heap only", "c": " ", "b": "heap only"}
        got = findings()
        wants["a no_gles stem without a reason is a finding"] = any('"c" is without a GL file and without a reason' in f for f in got)
        wants["a no_gles stem that is not own is a finding"] = any('"b" has a reason for no GL file but is not an own stem' in f for f in got)
        groups[0]["no_gles"] = {"a": "heap only", "c": "heap only"}
        write(os.path.join(folder, "a.gles.rgba"))
        wants["a no_gles stem with a GL file is a finding"] = any('"a" says why it has no GL file but a.gles.rgba exists' in f for f in findings())
        groups[0]["no_gles"] = {"c": "heap only"}
        wants["a GL file of an own stem that gles does not name is a finding"] = any('a.gles.rgba exists but `gles` does not name "a"' in f for f in findings())
        groups[0]["gles"] = {"a": "linux-gl compares it in t.one"}
        wants["a GL file of an own stem that gles names passes"] = not any("gles" in f for f in findings())
        groups[0]["no_gles"] = {"a": "heap only", "c": "heap only"}
        wants["a stem in both gles and no_gles is a finding"] = any('"a" is named by both `gles` and `no_gles`' in f for f in findings())
        groups[0]["no_gles"] = {"c": "heap only"}
        groups[0]["gles"] = {"a": "linux-gl compares it in t.one", "c": "linux-gl compares it in t.one"}
        wants["a gles stem without its GL file is a finding"] = any('no gles file for "c" (c.gles.rgba); tests t.one' in f for f in findings())
        groups[0]["gles"] = {"a": " "}
        wants["a gles stem without a reason is a finding"] = any('"a" has a GL file without the job and tests' in f for f in findings())
        groups[0]["gles"] = {"a": "linux-gl compares it in t.one"}
        write(os.path.join(folder, "b.gles.rgba"))
        wants["a GL file beside a shared stem is a finding"] = any('"b" is declared shared but b.gles.rgba exists' in f for f in findings())
        os.remove(os.path.join(folder, "b.gles.rgba"))
        os.remove(os.path.join(folder, "a.d3d12.rgba"))
        wants["a missing D3D12 file is a finding that names the file and the test"] = any('no d3d12 file for "a" (a.d3d12.rgba); tests t.one' in f for f in findings())
        write(os.path.join(folder, "b.d3d12.rgba"))
        wants["a D3D12 file beside a shared stem is a finding"] = any('"b" is declared shared but b.d3d12.rgba exists' in f for f in findings())
        write(os.path.join(folder, "new.rgba"))
        wants["a file no group names is a finding"] = any(f.startswith("ref: new.rgba is in no group") for f in findings())
        os.remove(os.path.join(folder, "c.rgba"))
        wants["a missing Metal file is a finding"] = any('no metal file for "c" (c.rgba)' in f for f in findings())
        write(os.path.join(folder, "c.actual.rgba"))
        wants["an .actual file in a reference folder is a finding"] = any(f.startswith("ref/c.actual.rgba: the frames of a run") for f in findings())
        write(os.path.join(folder, "e.bin"))
        wants["a file type no group of the folder names is a finding"] = any("ref/e.bin: the file type .bin is named by no group" in f for f in findings())
        write(os.path.join(tmp, "engine", "terrain", "tests", "ref", "terrain.rgba"))
        wants["a reference folder no group names is a finding"] = any(f.startswith("engine/terrain/tests/ref: a reference folder that no group") for f in findings())
        write(os.path.join(tmp, "engine", "terrain", "tests", "test_terrain.cpp"),
              b'if (!p::read_file(f, ref)) (void)p::write_file(ref_file, pixels);\n(void)p::write_file(std::string(JAGE_TERRAIN_REFS) + "/x.rgba", pixels);\n'
              b'(void)p::write_file(p::join(dir, "frames.rgba"), pixels);\n')
        sources = check_sources(tmp)
        wants["a test that writes through a reference variable or macro is a finding"] = len(sources) == 2 and sources[0].endswith(":1: a test writes into a reference folder; jage::test::load_reference with JAGE_WRITE_REFERENCES is the only way")
        write(os.path.join(tmp, ".github", "workflows", "clean.yml"),
              b"jobs:\n  windows:\n    steps:\n      - run: ctest --preset windows-clangcl\n")
        wants["a clean workflow without reference-writing mode passes"] = check_workflows(tmp) == []
        write(os.path.join(tmp, ".github", "workflows", "bad-flag.yml"),
              b"jobs:\n  windows:\n    steps:\n      - run: jage render urp-shaders --write-ref\n")
        write(os.path.join(tmp, ".github", "workflows", "bad-env.yml"),
              b"jobs:\n  windows:\n    env:\n      JAGE_WRITE_REFERENCES: '1'\n")
        write(os.path.join(tmp, ".github", "bad-script.sh"), b"set -e\njage play --compare frame.rgba --write-reference\n")
        wf_findings = check_workflows(tmp)
        wants["a workflow using --write-ref is a finding"] = any(".github/workflows/bad-flag.yml:4: a workflow writes references" in f for f in wf_findings)
        wants["a workflow naming JAGE_WRITE_REFERENCES is a finding"] = any(".github/workflows/bad-env.yml:4: a workflow writes references" in f for f in wf_findings)
        wants["a script of the workflows using --write-reference is a finding"] = any(".github/bad-script.sh:2: a workflow writes references" in f for f in wf_findings)
        wants["only the three offending lines are reported"] = len(wf_findings) == 3
        cpu_dir = os.path.join(tmp, "values", "ref", "sub")
        write(os.path.join(cpu_dir, "v.f32"))
        cpu_groups = [{"dir": "values/ref/sub", "ext": ".f32", "tests": ["t.values"], "cpu": {"v": "t.values compares within its bound"}}]
        cpu_files = [f for f in walk_files(tmp) if f.startswith("values/")]
        wants["a computed-values file in a subfolder of a reference folder is found"] = cpu_files == ["values/ref/sub/v.f32"]
        wants["a cpu stem with its file and a reason passes"] = check(cpu_files, cpu_groups) == []
        write(os.path.join(cpu_dir, "v.d3d12.f32"))
        wants["a backend's file beside a cpu stem is a finding"] = any("v.d3d12.f32: computed values are one file for every backend" in f for f in check(walk_files(tmp), cpu_groups))
        os.remove(os.path.join(cpu_dir, "v.d3d12.f32"))
        cpu_groups[0]["cpu"] = {"v": " "}
        wants["a cpu stem without a reason is a finding"] = any('"v" is cpu without a reason' in f for f in check(cpu_files, cpu_groups))
        cpu_groups[0]["cpu"] = {"v": "reason", "w": "reason"}
        wants["a cpu stem without its file is a finding"] = any('no file for "w" (w.f32); tests t.values' in f for f in check(cpu_files, cpu_groups))
        wants["a values file named as an own stem is a finding"] = any("computed values are one file for every backend: name v under cpu" in f
                                                                       for f in check(cpu_files, [{"dir": "values/ref/sub", "ext": ".f32", "tests": ["t.values"], "own": ["v"]}]))
        named_root = os.path.join(tmp, "named")
        write(os.path.join(named_root, "templates", "game", "template.json"))
        write(os.path.join(named_root, "templates", "game", "template.png"))
        write(os.path.join(named_root, "templates", "racing", "template.json"))
        named_groups = [{"files": ["templates/game/template.png"], "tests": ["t.templates"], "metal_only": "a gallery picture"}]
        named = check_named(named_root, named_groups)
        wants["a named file that exists passes and a template without its picture is a finding"] = \
            named == ["templates/racing/template.png: the template racing has no gallery picture (896 x 320, written with jage play --write-reference)"]
        write(os.path.join(named_root, "templates", "racing", "template.png"))
        write(os.path.join(named_root, "templates", "game", "template.d3d12.png"))
        named = check_named(named_root, named_groups)
        wants["a picture no group names and a backend's file beside a named one are findings"] = len(named) == 2 and any("racing/template.png: no group" in f for f in named) and \
            any("template.d3d12.png: a d3d12 file beside" in f for f in named)
        missing = [{"files": ["templates/game/template.png"], "tests": ["t.templates"], "metal_only": "a gallery picture"}]
        wants["a named picture that is missing is a finding"] = check_named(tmp, missing) == [
            "templates/game/template.png: a named file that does not exist; tests t.templates"]
        # External backend coverage (--backend fixture)
        ext_root = os.path.join(tmp, "ext")
        ext_ref = os.path.join(ext_root, "ref")
        for name in ("a.rgba", "a.d3d12.rgba", "a.vulkan.rgba", "a.fixture.rgba", "b.rgba", "c.rgba", "c.d3d12.rgba", "c.vulkan.rgba"):
            write(os.path.join(ext_ref, name))
        ext_groups = [{"dir": "ref", "ext": ".rgba", "tests": ["t.ext"], "own": ["a", "c"], "shared": {"b": "bound"}, "no_gles": {"a": "heap only", "c": "heap only"}}]
        ext_files = lambda: [f for f in walk_files(ext_root)]
        wants["an external backend missing file is a finding"] = any('no fixture file for "c" (c.fixture.rgba); tests t.ext' in f for f in check(ext_files(), ext_groups, extra_backends=("fixture",)))
        ext_groups[0]["no_fixture"] = {"c": "not run on fixture"}
        wants["an external backend no_<name> reason passes"] = check(ext_files(), ext_groups, extra_backends=("fixture",)) == []
        ext_groups[0]["no_fixture"] = {"a": "not run on fixture", "c": " "}
        ext_got = check(ext_files(), ext_groups, extra_backends=("fixture",))
        wants["an external backend no_<name> beside file and empty reason are findings"] = any('"a" says why it has no fixture file but a.fixture.rgba exists' in f for f in ext_got) and \
            any('"c" is without a fixture file and without a reason' in f for f in ext_got)
        ext_groups[0]["no_fixture"] = {"c": "not run on fixture"}
        write(os.path.join(ext_ref, "b.fixture.rgba"))
        wants["an external backend file beside a shared stem without <name>_own is a finding"] = any('"b" is declared shared but b.fixture.rgba exists' in f for f in check(ext_files(), ext_groups, extra_backends=("fixture",)))
        ext_groups[0]["fixture_own"] = {"b": "fixture rounds apart"}
        wants["an external backend <name>_own file beside a shared stem passes"] = check(ext_files(), ext_groups, extra_backends=("fixture",)) == []
        write(os.path.join(named_root, "templates", "game", "template.fixture.png"))
        wants["an external backend file beside a named file is a finding"] = any("template.fixture.png: a fixture file beside" in f for f in check_named(named_root, named_groups, extra_backends=("fixture",)))
        ext_json = os.path.join(tmp, "ext-groups.json")
        write(ext_json, json.dumps(ext_groups).encode("utf-8"))
        _, ok_probs = load_groups(ext_json, extra_backends=("fixture",))
        _, bad_probs = load_groups(ext_json)
        wants["load_groups accepts external backend keys when declared and rejects them otherwise"] = not ok_probs and any("unknown key no_fixture" in f for f in bad_probs)
    problems = [name for name, ok in wants.items() if not ok]
    for p in problems:
        print(f"self-test failed: {p}")
    if not problems:
        print("check_references.py self-test: every finding is found")
    return 1 if problems else 0


GROUP_KEYS = {"dir": str, "ext": str, "tests": list, "own": list, "shared": dict, "metal_only": dict, "cpu": dict, "no_vulkan": dict, "no_d3d12": dict, "vulkan_own": dict, "gles": dict,
              "no_gles": dict, "hardware_d3d12": dict, **{f"{backend}_only": dict for backend in SINGLE_BACKENDS}}


def load_groups(path, extra_backends=()):
    """(groups, problems) of a --groups file: a JSON list of group objects with the keys and kinds of GROUP_KEYS."""
    allowed_keys = dict(GROUP_KEYS)
    for extra in extra_backends:
        allowed_keys[f"no_{extra}"] = dict
        allowed_keys[f"{extra}_own"] = dict
    try:
        with open(path, encoding="utf-8") as f:
            groups = json.load(f)
    except (OSError, ValueError) as e:
        return [], [f"{path}: not a readable JSON file ({e})"]
    if not isinstance(groups, list) or not groups:
        return [], [f"{path}: not a non-empty list of groups"]
    problems = []
    for i, g in enumerate(groups):
        where = f"{path}: group {i}"
        if not isinstance(g, dict):
            problems.append(f"{where} is not an object")
            continue
        for key in ("dir", "ext", "tests"):
            if key not in g:
                problems.append(f"{where} has no {key}")
        for key, value in g.items():
            kind = allowed_keys.get(key)
            if kind is None:
                problems.append(f"{where}: unknown key {key}")
            elif not isinstance(value, kind) or (kind is list and not all(isinstance(x, str) for x in value)) \
                    or (kind is dict and not all(isinstance(k, str) and isinstance(v, str) for k, v in value.items())):
                problems.append(f"{where}: {key} is not a {kind.__name__} of text")
        if not any(k in g for k in STEM_KEYS):
            problems.append(f"{where} names no stem ({', '.join(STEM_KEYS)})")
    return groups, problems


def private_groups():
    """The groups of the private tests' references (manual 15, "Private tests"); none in a tree without that folder."""
    path = pathlib.Path(__file__).resolve().parents[2] / "engine/renderer/tests/private/references.json"
    if not path.exists():
        return []
    groups, problems = load_groups(path)
    if problems:
        raise SystemExit("\n".join(problems))
    return groups


def main():
    args = sys.argv[1:]
    extra_backends = []
    while "--backend" in args:
        at = args.index("--backend")
        if at + 1 >= len(args):
            print("references: --backend needs a backend name", file=sys.stderr)
            return 2
        raw = args[at + 1]
        del args[at:at + 2]
        name = raw[1:] if raw.startswith(".") else raw
        if not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", name) or name in BACKENDS:
            print(f"references: invalid external backend name {raw!r}", file=sys.stderr)
            return 2
        if name not in extra_backends:
            extra_backends.append(name)
    extra_backends = tuple(extra_backends)
    groups, groups_file = GROUPS + private_groups(), None
    if "--groups" in args:
        at = args.index("--groups")
        if at + 1 >= len(args):
            print("references: --groups needs a file", file=sys.stderr)
            return 2
        groups_file = args[at + 1]
        del args[at:at + 2]
        groups, problems = load_groups(groups_file, extra_backends)
        for p in problems:
            print(f"references: {p}", file=sys.stderr)
        if problems:
            return 2
    if args and args[0] == "--list-tests":
        for test_name in sorted({t for g in groups for t in g["tests"]}):
            print(test_name)
        return 0
    if args and args[0] == "--self-test":
        return self_test()
    root = args[0] if args else (os.getcwd() if groups_file else str(pathlib.Path(__file__).resolve().parents[2]))
    findings = check(tree_files(root), groups, groups_file or "tools/ci/check_references.py", groups_file is None, extra_backends) + check_named(root, groups, extra_backends) + check_sources(root, "" if groups_file else "engine") + check_workflows(root)
    for f in findings:
        print(f"references: {f}")
    if findings:
        return 1
    folder_groups = [g for g in groups if "files" not in g]
    named = sum(len(g["files"]) for g in groups if "files" in g)
    sets = sum(len(g.get(key, ())) for g in folder_groups for key in STEM_KEYS)
    files = sets + sum((len(OWN_BACKENDS) + len(extra_backends) - 1) * len(g.get("own", []))
                       - sum(len(g.get(f"no_{b}", {})) for b in ("vulkan", "d3d12") + tuple(extra_backends))
                       + len(g.get("gles", {})) + len(g.get("vulkan_own", {})) + sum(len(g.get(f"{b}_own", {})) for b in extra_backends)
                       for g in folder_groups)
    print(f"references: {sets} reference sets in {len({g['dir'] for g in folder_groups})} folders ({files} files) and {named} named files, backends {', '.join(BACKENDS + extra_backends)}: none without a file")
    return 0


if __name__ == "__main__":
    sys.exit(main())
