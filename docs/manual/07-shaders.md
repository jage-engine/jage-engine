# 07 - Shader pipeline

## Game guide - Compile a shader

A shader runs one part of a drawing operation on the GPU. Compile a single entry point when you want to check a shader edit before using it in a material.

### Compile a vertex function

1. Save the following Slang function as `basic.slang`. It passes a position to the next stage.
2. Select the function by name and compile it for Vulkan.
3. Check that the output file appears beside the source.

```slang
[shader("vertex")]
float4 vsMain(float3 position : POSITION) : SV_Position
{
    return float4(position, 1.0);
}
```

```sh
jage shader-compile basic.slang --entry vsMain --stage vertex --target spirv --out basic.spv
```

Look for `basic.spv` in the current folder. If compilation fails, check the spelling of the function name and whether the stage matches the attribute.

### Choose the output

| Target | Output |
|---|---|
| `spirv` | SPIR-V for Vulkan |
| `metal-via-spirv` | Metal source translated from SPIR-V |
| `glsl-es` | GLSL ES source |

Use `--include` for a folder of shared shader files. If you prefer to connect nodes visually, start with the [shader graph](21-shadergraph.md).

### Shader roots

A shader may include files from the engine's shader library, from its own folder and from the project. Move a shared file into the project if the compiler says that it lies outside the shader roots.

For a full-screen pass, give the path from the folder containing `project.json`. Both `shaders/tint.slang` and `assets/shaders/tint.slang` work. Keep your own includes inside the project and use relative names so they still resolve when the game moves.

### Shaders in your code editor

Double-click a `.slang` file in the Project window. It opens in your code editor together with the project.

1. In VS Code or Cursor, install the **Slang** extension when the editor offers it. It asks after you opened a shader from JAGE once.
2. Type `import ` at the top of the file and pick a part of the engine's shader library, such as `feature`.
3. Type a dot after a value to see its members. Rest the pointer on a name to read what it is. Hold Ctrl, or Cmd on a Mac, and click the name to jump to it.

```slang
import feature;

[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target
{
    float4 colour = feature_color(i.uv);
    return float4(colour.rgb * feature_param(0).rgb, colour.a);
}
```

This one tints the picture of a full-screen pass. A mistake is underlined while you type. JAGE compiles the shader itself and names a mistake in the Console.

For Rider, install the plugin **Slang Language Support** from its marketplace. For Visual Studio 2022, install the **Slang Language Extension for Visual Studio**. Open a shader from JAGE once: this puts the engine's shader library into the project's folder `cache/code/shaders`.

The plugin needs Rider 2026.2 or newer. Open **Settings > Languages & Frameworks > Slang** and add the full paths of three folders in your project as search paths: `cache/code/shaders/rhi`, `cache/code/shaders/renderer` and `cache/code/shaders`. Add the macros `JAGE_SHADOW_PENUMBRA=1` and `JAGE_VULKAN_BINDINGS=1` there.

For Visual Studio, save this as `slangdconfig.json` beside `project.json`:

```json
{
  "slang.additionalSearchPaths": ["cache/code/shaders/rhi", "cache/code/shaders/renderer", "cache/code/shaders"],
  "slang.predefinedMacros": ["JAGE_SHADOW_PENUMBRA=1", "JAGE_VULKAN_BINDINGS=1"]
}
```

### Storage textures

A compute shader can write into a texture. Name the format in front of it, for example `[format("r32f")]`. A vertex shader cannot write into a texture, and the oldest Android phones cannot do it at all. Give those phones a simpler effect.

### Texture slots

Older phones reach only 16 textures in one draw, and the engine uses some of them. If a shader asks for too many, combine textures. A material can keep ambient occlusion, roughness and metallic in the three colours of one texture.

### Records

Older phones cannot read a buffer in a vertex or pixel shader. The engine's helper `rhi/records.slang` reads the same data in a way that works on every device. Use it when a shader fails only for `glsl-es`. If the message says that a name belongs to the engine, rename your variable.

### Local ambient light

Lit and graph shaders read local ambient coefficients through the reflection probe record slot.
The first ambient record follows the camera's reflection count. A zero instance word keeps the
scene probe. Lit variants that evaluate the probe at vertices read the local record there too.
See chapter 15, "Ambient light in a moving room".

### Pass textures

On WebGPU, a texture that a pass reads by name uses one of the stage's texture bindings. Count it alongside the textures that materials select by slot. Count the samplers separately. If a shader exceeds a limit, lower the slot count for that texture type or split the work across passes. Rebuild the shader packs and check the same scene in the browser.

### Uniform blocks and loops

If your shader reads a uniform block inside a loop and again after it, read the block once at the start of the entry point, before any `if`, loop or `return`, and pass the value on. Some software Vulkan drivers stop the program otherwise.

They can also stop at a texture that you read in a short inner loop with a `break`, or in a function with an early `return` that a loop calls. Move the second read into the outer loop and return once, at the function's end.

## Engine reference

`engine/shaders` (`jage::shaders`) compiles Slang modules for every RHI backend.

- Slang is a pinned prebuilt dependency (`cmake/JageSlang.cmake`, release `2026.19`, SHA-256 per platform, downloaded once into `build/_deps`); SPIRV-Cross is fetched as source at a pinned Vulkan SDK tag and provides the second Metal path.
- Every Slang API call of a compile (session, module, entry point, composition, link, code, reflection) is in `src/slang_compile.cpp` and the SPIRV-Cross calls in `src/spirv_msl.cpp` (Metal) and `src/spirv_glsl.cpp` (GLSL ES): the three exception boundaries of the engine (chapter 02 "Errors"), compiled with exceptions in every mode. Both SPIRV-Cross files catch `spirv_cross::CompilerError` by its own type before `std::exception`: the no-exceptions presets compile these files without type information, where a handler for the base class does not match and the message would be lost (`compile.a_module_spirv_cross_refuses_names_its_reason`). An internal compiler error is the diagnostic "shader compiler internal error in <entry>: <message>", the compile fails without a cache entry, and the next compile runs normally (`shaders.compile`). An abort inside Slang is no exception and no boundary holds it; the one known, the load of the standard module `slang/numerics/differentiable`, never happens: the session file system of a compile hands no precompiled module to Slang at all ("What the key follows").
- `compile(CompileRequest)` loads the module, finds the entry point, links, emits code for the target and reflects bindings (constant buffers with size, textures, samplers, storage buffers and textures, push constants, set and slot), vertex inputs with semantics and locations, the compute threadgroup size, and for compute stages the workgroup shared-memory byte count (`shared_memory_bytes`) plus live SPIR-V storage buffer and storage image counts (`compute_storage_buffers`, `compute_storage_images`). The targets: `spirv` is SPIR-V 1.3 in the engine's Vulkan binding layout, every module validated ("Vulkan binding layout" below); `metal` is Metal shading language text; `metal-via-spirv` is SPIR-V 1.5 in Slang's own layout turned into Metal text by SPIRV-Cross, with argument buffers of tier 2 and every set that holds a table without a size in device memory, which is where Metal takes such a table; `dxil` and `hlsl` are D3D12's (DXIL needs DXC, which only the Windows build finds); `glsl` feeds the offline compilers of external platforms; `wgsl` emits WebGPU text; `glsl-es` is SPIR-V 1.3 in the `slots` profile turned into GLSL ES 3.00 text (3.10 for compute) by SPIRV-Cross, the code of the OpenGL ES device ("GLSL ES" below); `glsl-es-indexed` is the same text with the slot and record readers indexing the sampler arrays and the head `#version 310 es` with `GL_EXT_gpu_shader5`, the code of a driver with OpenGL ES 3.2 or that extension ("GLSL ES", "The indexed form"). `jage shader-compile` and `jage shader-library` refuse a target or stage name outside these with the list.
- The shader cache reader rejects a record if its code, warnings or strings exceed the remaining bytes, including on 32-bit targets.
- Every result lands in the derivation cache (`cache_directory()`, default `shaders` in the engine's cache folder), keyed by the source text, every module it imports and every file it includes (the forms and where each is looked up: "What the key follows"), directly or through another import or include (a generated shader graph imports `shadergraph`, which imports the renderer's common modules; `post_uber.slang` includes `post_uber_params.slang`, so an edit of that file alone changes its key, pinned by `shaders.compile` `a_change_inside_an_included_file_changes_the_key_and_the_result` for a leaf, a nested include, a search-path file and a module the nested include imports from its own folder), the Slang version, entry, stage, target, defines and options; a hit returns without touching Slang. The folders enter the key in one spelling: `compile()` normalizes every search path, the folder of the source, the engine library (`JAGE_SHADER_LIBRARY` included) and the platform library (no trailing slash, no `.` or `..` part, forward slashes: `platform::normalize`, chapter 04) before it reads a file, so `lib`, `lib/`, `./lib`, `a/../lib` and `lib` written with backslashes ask for one key, which a cache-only device (it spells a folder as its platform does) and `jage shader-precompile` (whose request lines are normalized) must share. The folding is lexical, and those normalized folders are what is read and what Slang gets: a `..` after a symlink names the link's parent. A debug key takes the normalized source path and search paths. Pinned by `shaders.compile` `one_folder_spelled_several_ways_gives_one_key` (with and without `debug_info`, and with the source path in backslashes on Windows), `the_platform_library_and_the_engine_library_spelled_with_a_slash_give_the_same_key`, and `rhi.external_platform`, which asks for a module chain through a search path with a trailing slash. The code of a compile without `debug_info` holds no `#line` directive and so no source path: one key is the same bytes in every checkout, worktree and process, on every machine a cache is shared with, and in a cache-only build (`shaders.compile` `the_same_source_in_another_folder_compiles_to_the_same_bytes`: Slang's default wrote the absolute path of every source into the Metal and HLSL text (GLSL got numbered directives without a path), a blob outlived the folder it named, and macOS's Metal compiler service crashed in `patchReflection` on one such blob, which the engine reports as "Compilation failed due to an interrupted connection"). A `debug_info` compile (`jage shader-compile --debug`) keeps the directives, and its key takes the source path and the search paths; a cache-only build refuses such a request without recording it, since no host could precompile it under the device's key (`rhi.external_platform`). A compile error of the device's own shader compiler (Metal's `create_shader`, DXC) so names a line of the generated code; compile with `--debug` for the Slang source line. The cache folder is never trimmed and can be deleted at any time; it refills.
- The engine library lives in `engine/shaders/library` (`engine_library_path()`, override with `JAGE_SHADER_LIBRARY`); `probe.slang` is the test-scene probe `shaders/library-compiles` and compiles to SPIR-V and both Metal paths.
- CLI: `jage shader-compile <file.slang> --entry vsMain --stage vertex --target spirv --out out.spv`; `jage shader-library` lists or builds the whole engine library (below); `jage shader-precompile <requests.txt>` fills the cache for a cache-only build (below).
- A device asks for the code it consumes through `Capabilities::shader_code` (chapter 08): `rhi::shader_target(device)` in `jage/rhi/shader_code.hpp` maps it to the `Target` of the request, so the reference set, the render graph, the UI and the renderer compile for whatever backend runs, external ones included.

Project shaders use a `platform::ResolvedRoot` (chapter 11, "Paths of a project"). `set_project_root(folder)` creates one. `project_resolved_root()` returns the shared root and `set_project_resolved_root(root)` installs it. `project_root()` returns the original spelling. A `ProjectRootScope` restores the previous shared root when the command returns, including on an error.

## Shaders in a code editor

A project with a `.slang` file gets the Slang extension's settings with its C# ones (chapter 14, "Code editors"): `engine/editor/src/ide_support.cpp` holds one row per kind of file, and the row of `.slang` is this.

| What | Value |
|---|---|
| `extensions.json`, `recommendations` | `shader-slang.slang-language-extension` |
| the link `cache/code/shaders` | `engine_library_path()` of the engine; an editor window of another engine points it at its own as the project opens |
| `slang.additionalSearchPaths` | `${workspaceFolder}/cache/code/shaders/rhi`, `.../renderer` and `.../shaders`, the folders a project's pass shader is compiled with, in that order (`library_search_paths`) |
| `slang.predefinedMacros` | `common_defines()` |

- **The path form.** The extension puts the project's folder in for `${workspaceFolder}`, so the settings are the same text on every machine and in every place, and an engine update changes the link alone. `cache/` is in no repository. The language server resolves a relative path against its own working folder, which is why the setting is not written as one. A volume without links leaves the console line "cannot make ... a link to ..." and the rest of the files in place.
- **The macros.** `common_defines()` is `effective_defines` of a request without defines for the `spirv` target under the desktop profile's rules: the defines every compile carries whatever it is for, with the values of a desktop build. The defines of a variant (`JAGE_NO_LIGHT`, a quality step) are not among them, and `JAGE_SLOT_SPLIT_*` exists in the slots form alone. A macro the person set, with whatever value, stays. `shaders.compile` `every_engine_define_is_defined_on_every_target_profile_and_stage` compiles a shader that reads each of them for every target and profile, and holds the values.
- **The server.** The extension brings a `slangd` of its own, version 2.0.10 that of Slang 2026.8. Over the 216 files of the library, imported one by one and opened one by one, it says what the pinned 2026.19 says, so the engine ships none. The files with a finding are parts that another file includes or that need the defines of a variant. The test starts the pinned one, `bin/slangd` of the pinned archive.

Tests: `editor.shader_editor` starts the pinned `slangd` over its pipes on a project of the `game` template and answers its questions from the settings `script.open` wrote, with the search in every folder of the project off: no word on a correct shader, one on a planted mistake at its line, the library's names after `import`, a struct's members after a dot, hover and definition. It also holds that the files name no folder of a machine and are the same in two projects, that a person's own paths, macros and recommendations stay and a second opening adds nothing, that a file with comments is left byte for byte and is content once it holds what the console named, that Rider gets the game's project with the shader, that the first shader of a project brings its recommendation, and that opening the project makes a link good that leads nowhere. It needs no graphics device and no network.

## Target table

`engine/core/include/jage/core/shader_targets.inc` is the single target list. Each row declares its stable cache id, RHI code kind, canonical name, file suffix, Slang target and profile, graphics name, reference suffix and compiler rules. The camera depth order belongs to the target. An external device selects it through `Capabilities::shader_code`. The renderer reads the same row as the compiler, which sets `JAGE_REVERSED_CAMERA_DEPTH` to 1 for reversed targets and 0 for the others. The target row in the cache key carries that choice. Which shader target a client build retargets its census to is not a row's: it is the exporter's census trait (chapter 28, "Exporters"). `shaders::targets()` and `target_info()` expose constexpr metadata; `parse_target()` serves request lines, the CLI and shader graph tooling. The platform descriptor validates `SHADER_TARGET` against these same rows. Adding a target adds one row, with no registration or function pointer. `JAGE_SHADER_VARIANT` reuses a code kind: Metal through SPIRV-Cross returns Metal text. Existing target ids, code ids, cache keys and reference suffixes keep their values.

| Target | File suffix | Slang target | Slang profile | RHI code | Reference suffix |
|---|---|---|---|---|---|
| `spirv` | `.spv` | SPIR-V | `spirv_1_3` | Spirv | `.vulkan` |
| `metal` | `.metal` | Metal | `sm_6_6` | Metal | empty |
| `metal-via-spirv` | `.metal` | SPIR-V, then SPIRV-Cross | `spirv_1_5` | Metal | empty |
| `dxil` | `.dxil` | DXIL | `sm_6_6` | Dxil | `.d3d12` |
| `hlsl` | `.hlsl` | HLSL | `sm_6_6` | Hlsl | none |
| `glsl` | `.glsl` | GLSL | `glsl_450` | Glsl | none |
| `wgsl` | `.wgsl` | WGSL | `sm_6_6` | Wgsl | none |
| `glsl-es` | `.glsl` | SPIR-V, then SPIRV-Cross | `spirv_1_3` | GlslEs | `.gles` |
| `glsl-es-indexed` | `.glsl` | SPIR-V, then SPIRV-Cross | `spirv_1_3` | GlslEsIndexed | `.gles` |

WGSL is a tool target; no RHI backend consumes it, and Slang 2026.19 accepts it. Slang 2026.19 has no GLSL ES output (it rejects `glsl_es_300` and `glsl_300_es` as unknown profiles), so the `glsl-es` row compiles to SPIR-V 1.3 and hands that to SPIRV-Cross's GLSL compiler ("GLSL ES" below); the row's last rule column says so (`spirv_to_glsl_es`), as the Metal variant's says SPIR-V to Metal. The row keeps its target id 7, its code kind and its cache id. The `glsl-es-indexed` row (target id 8, code kind `GlslEsIndexed` 7) sets the same rule and the last one, `indexed slots` (`TargetInfo::indexed_slots`, false in every other row): it is a row of its own and no `JAGE_SHADER_VARIANT`, because a device names the code it takes (`Capabilities::shader_code`) and `target_for_code` returns the first row of a code. It has no graphics name, and its reference suffix is `.gles`, which both GL forms share.

WGSL rejects the fragment entries `fsImpostor<V>`, `fsImpostorDepthNormals<V>` and `fsImpostorShadow<V>` in `renderer/impostor.slang`: their unconditional `SV_DepthGreaterEqual` output produces Slang error E55202 (`sv_depthgreaterequal` is not supported). `shaders.targets` pins that diagnostic on specialization `<0>` of each family. The vertex entries `vsImpostor<0>` and `vsImpostorShadow<0>` emit WGSL. Library enumeration keeps all these entries; a compile failure is reported, never filtered out.

`shaders.targets` compiles a simple vertex and fragment for both web rows into separate empty caches, releases the Slang session between compiles, and requires nonempty identical bytes and keys. It checks WGSL stage attributes, the `#version 300 es` line of the GLSL ES text without a diagnostic, and request-line round trips for the table, the ninth row's name, ids and rules among them; `the_two_glsl_es_forms_of_an_entry_have_their_own_keys` holds that the two GLSL ES forms of `probe.slang` `fsMain` have different keys and that the indexed one's key inputs name `glsl-es-indexed` with its version string and `JAGE_SLOT_INDEXED` 1. Existing fixed SPIR-V checks in the renderer, impostors, HLOD, water and shader graph scenes measure the uniformity and Vulkan rules; they remain SPIR-V checks. They are not selections of the build platform.

The table costs no work in draw, bind, barrier or frame submission. Name and code lookups happen in tooling and shader/pipeline preparation; constant selections fold at compile time. `rhi::shader_target(device)` reads the device's code kind, while selections for the configured build use `core::platform_descriptor::kShaderTarget`.

### DXC

Slang writes HLSL and hands it to Microsoft's DXC for DXIL, shader model 6.6 (`core/shader_targets.inc`). Windows, macOS and Linux
each have one, so a Windows game's shaders compile on a Mac and on Linux too:

- Windows takes `dxcompiler.dll` and `dxil.dll` of the Windows SDK, beside the program (`cmake/JageSlang.cmake`, `JAGE_DXC_DIR`).
  The SDK's list of distributable files names both, in the kit's folder `Redist\D3D\x64`
  ([Windows SDK redist lists](https://learn.microsoft.com/en-us/legal/windows-sdk/redist)); the configure takes them from its `bin` folder.
- macOS and Linux build `libdxcompiler` of DXC 1.10.2611 (`JAGE_DXC_VERSION`) from the tag's source, which is under the LLVM
  release licence. Microsoft publishes no macOS library, and the terms of its release archives allow use on Windows only. The
  target `jage_dxc` (not part of `all`; `cmake/JageDxcBuild.cmake`) builds it once per dependency folder, without DXC's own
  SPIR-V half and without its tests, into `<build tree>/share/jage/dxc` with its licence texts. It takes
  `CMAKE_BUILD_PARALLEL_LEVEL` jobs, else 4 (385 s on a Mac mini), and 24 MB of source as a download.
- `dxc_directory()` finds that library: `JAGE_DXC_DIR`, else `share/jage/dxc` of the install or build tree the program runs from. An
  installed engine on macOS and Linux holds it as its part `dxil` and fetches it when a Windows game first needs it (chapter 01, "Engine parts").
  `target_compiles(target, why)` answers whether this program compiles for a target and what it lacks otherwise.
- The built library validates and signs what it compiles itself, so it needs no `dxil.dll` and Direct3D 12 takes the result
  without Windows' developer mode.
- The key of a `dxil` request holds `JAGE_DXC_VERSION` on every host, on Windows too: a player finds a shader by its key without a
  DXC to ask, and a pack made on a Mac has to answer a player built on Windows. A new pinned DXC never answers from an older one's cache.
- The DXC that is loaded may be another than the pinned one: on Windows it is the SDK's, elsewhere `JAGE_DXC_DIR` can name one. So a
  cached `dxil` entry names, behind its own bytes, the library that made it (`dxc_identity`: name and SHA-256 of `libdxcompiler`, on
  Windows of `dxcompiler.dll` and `dxil.dll` beside the program, hashed once in a process). A program with the compiler takes an entry
  of the user's cache or of the engine's folder only from the library it loads itself; another library's is compiled again and written
  over. Where no library is found, any entry answers. An entry of a built game's pack names none, since the player has nothing to
  compare it with. Tests: `shaders.compile` `dxil_another_dxc_library_made_is_not_taken_from_the_cache` and
  `a_dxil_key_holds_the_dxc_release_and_the_shader_model_and_every_other_key_stays`.
- The bytes are the same from macOS and Linux: all 361 stages of the library, from the arm64 and the x86-64 build (2026-12-22,
  `jage shader-library --target dxil` on each), and the same as from Microsoft's own Windows library of that release. Two changes
  to the source make it so (`cmake/JageDxcBuild.cmake`). The pass `scalarrepl-param-hlsl` takes
  variables from a `std::priority_queue` by size, C++ leaves the order of equal sizes to the library, and libc++ picks
  another than Microsoft's: 45 of 360 stages came out in another order. The build gives the pass a queue with
  Microsoft's order (`cmake/dxc/size_queue.hpp`). And it writes the release's version text, which the DXIL names.
  The SDK's DXC is not pinned, so a Windows machine may write other bytes for the same shader; the two sets have not been compared.

## What the key holds

A key is 64 bits over everything below, in this order. `request_key` in `engine/shaders/src/compiler.cpp` takes each input into the key and into the
list of `key_inputs` (a pack's `key-inputs.json`, chapter 28 "Precompiled shaders") with one call, so the list names what the key holds and nothing else but
`engine` and `profile`, which are there for the reader.

| In the list | What it is | In the key of |
| --- | --- | --- |
| `compiler`, `session`, `pipeline` | the pinned Slang release, the session's conventions, the versions of the engine's own passes | every target |
| `source <name>` | the text of the source and of every file it reads ("What the key follows") | every target |
| `platform library` | the texts of the profile's platform library | a profile that has one |
| `entry`, `stage`, `target`, `debug info`, `optimize` | the request | every target |
| `profile rules` | the profile's two rules that change a result: how the handle table is read, and how severe a non-uniform index is | every target |
| `target row` | Slang's target, the shader model or profile and the compiler rules of the target's row in `shader_targets.inc` | `dxil` and reversed camera targets, any other target once its row differs from the one its keys were made with (`kUnkeyedRows`) |
| `dxc` | `JAGE_DXC_VERSION` | `dxil` |
| `vulkan`, `metal-fragment`, `metal-via-spirv`, `glsl-es`, `glsl-es-indexed`, `wgsl` | what that target's code is, a text the engine raises with it | that target, for Metal the fragment stages |
| `define <name>`, `disabled warning <number>` | the defines, the engine's own included, and the Slang warnings turned off | every target |
| `debug path` | the hash of the source's path and of each search folder | a `debug_info` compile |

So a new shader model or rule in a row makes new keys for that target without anybody raising a version, and the keys of the other targets stay. `key_versions_current` compares a pack's record with this engine for `jage patch runtime` (chapter 28): the versions, the profile rules and the row, whose absence counts too, since a `dxil` key made before the row stood in it answers no player of this engine.

## What the key follows

The key hashes the text of the files its scan finds, by the lookup rules of Slang 2026.19 (`Linkage::_findOrImportModuleWithoutPolicy`, `IncludeSystem::findFile`; `source_key` in `engine/shaders/src/compiler.cpp`). The Slang version is part of the key, and the rules below are those of the pinned release. The scan reads the text as written: it expands no macro, joins no line that ends in a backslash and takes no bare carriage return for a line end, so a module that Slang reaches only through `#define MOD tint` and `import MOD;`, through a continued line or behind a `//` comment that a bare carriage return ends is not hashed; these three are the forms the scan does not follow, and the diagnostic of the check below names them. It skips the blanks and the comments between a keyword and its path and inside an `import` declaration (`import /* c */ tint;`, a `//` comment and a line break between `import` and the name, `import tint /* c */;`, `__include /* c */ "part";`, `#include /* c */ "part.slang"`, and inside the brackets of `#include <part.slang /* c */>`, where Slang joins the tokens up to the `>` and its lexer drops the comments; a `/* */` comment inside a directive may span lines, a `//` comment ends it, as in Slang's preprocessor, which makes `#include <part.slang // c` an error of Slang's own). The scan takes the word `import` for a declaration wherever it stands, in a comment, a string or behind `#if 0` too: a file it names enters the key though Slang does not read it, a name that no file has is ignored, and a comment that never closes after the word ends no search for the next declaration. A precompiled module is refused with a diagnostic, never keyed half.

A file the scan missed never reaches the cache. After each stage's code of a miss, from a session of its own or a shared one, in the main compile and in the two of the uniformity pass (which compile the SPIR-V form with the defines of that target, so they can read a file the main compile skips, for example behind `#if !JAGE_BINDLESS_NATIVE_HANDLES`), `compile()` compares the files Slang read with the files the scan hashed: the files its session file system loaded from disk, and the dependency files of every module Slang loaded (`IModule::getDependencyFilePath`). Not reported are the main module's own file and the identities the file system handed out for hashed files. A file in either list that no hashed text holds fails the compile with an error that names it and the forms that hide a file from the scan, and nothing is cached. The error says what the scan follows and what hides a file, not which of them happened, since a file that appeared after the key was computed is reported the same way. The check runs on a miss only, so an entry that an earlier build stored from such a shader stays until the cache folder is deleted, and a cache-only build, which has no Slang, relies on the host that precompiled. `shaders.compile` pins the macro and the continued line, `an_import_named_through_a_macro_fails_the_compile_naming_the_file` and `an_include_continued_with_a_backslash_fails_the_compile_naming_the_file`, each compiled twice (the second would be a hit if the first had stored its result), the uniformity compiles with `a_file_only_the_uniformity_compile_reads_fails_the_compile_naming_the_file` (a Metal request in the low profile whose uniformity recompile reads a module through a macro: the first compile used to pass and store its finding, the second to come from the cache) and the standard modules with `a_standard_module_does_not_load_and_is_no_file_the_key_missed`.

The source that is keyed is the source that is compiled: `compile()` reads `source_path` once, hashes that text, checks the entry against it (`declares_entry` below) and hands the same bytes and the normalized path to Slang (`loadModuleFromSource`, the module named after that path's file; its imports and includes are looked up beside that path as before). Loading the main module by its name would make Slang look in the working directory first and then in the search folders in order, the request's before the source's own folder, so a `main.slang` there would be compiled in place of the keyed file and cached under its key. A debug compile's `#line` directives name the normalized `source_path`. `shaders.compile` `the_source_that_is_keyed_is_the_source_that_is_compiled` pins it with a same-named file in an earlier search folder and one in the working directory. The fix keeps every key, so an entry that was compiled from such a decoy before it stays under the real key: a project that had two files of one name deletes its cache folder.

Slang reads the imports and includes through a file system of its session (`KeyedFileSystem`, `engine/shaders/src/slang_compile.cpp`): a file the scan hashed is served from the text the scan hashed, never read from disk again, so an edit of a module between the key and the compile cannot put text into the code that the key did not hash and cache it under the key of the old text. A file the scan did not hash comes from disk, only below the shader roots, and is listed for the check above. The scan keys its texts by the normalized spelling of a path (`platform::normalize`) and the file system looks them up that way, so the bytes Slang gets do not depend on how a path is written. The identity it hands Slang for an existing file is the OS's own spelling, `platform::canonical_path`: Slang names the main module by that spelling, and `#pragma once`, the module table and the source table compare identities, so a main file that an include includes again, a relative source path next to an absolute search path and a source reached through a symlink all stay one file (a file that is gone keeps its normalized spelling as identity). `shaders.compile` `a_file_edited_between_the_key_and_the_compile_is_compiled_as_the_key_hashed_it` pins the bytes for an import and an include, with an edit that a test hook (`run_before_next_compile_for_test`) makes between the key and the compile, and `a_main_file_that_is_included_again_is_one_file_whatever_the_spelling_of_its_path` the identity with a relative source path.

- `import a_b;`, `import a.b;` and `import "dir/a_b.slang";`. A dotted name is a folder path (`a/b`), a quoted path stays as written, a name that ends in `.slang` or `.md` is the file and any other gets `.slang` appended. Slang reads `a_b.slang-module` and `a-b.slang-module` first, then `a_b.slang`, `a-b.slang`, `a_b.slang.md` and `a-b.slang.md` (`_` written as `-` is the second spelling, and only for a name that Slang appends `.slang` to; the literate `.slang.md` file is Markdown whose `slang` code blocks are the module), beside the importing file and in each of the search folders; a path import written absolute is read as written when it lies below the shader roots ("Shader roots" below). The scan takes every `import` followed by a blank or a quote, comments and `#if` branches included (a name that resolves to no file changes no key), each occurrence on its own, so the word in a comment never hides the declaration after it; a tab or a line break after `import` is a blank. The key hashes every one of the four source files that exists in any of those folders, also those Slang would not read because an earlier one loads first: Slang goes on to the next file when one fails to load, so an edit of a later file can change the result, and the price of the rule is one cache miss when an unread file of the same name changes, never a stale hit. A module is looked up once per name, and once more for the folder of an importing file that is no search entry, since Slang resolves an import beside the file that holds it (`a_module_beside_an_included_file_enters_the_key_although_another_one_of_that_name_was_imported`).
- A precompiled module, `a_b.slang-module` or `a-b.slang-module` in any of those folders: refused, by the scan and by the session file system, which is one rule. Slang reads it before any source, and the modules it imports are invisible to the key, so `compile()` fails with a diagnostic naming the file ("delete the file or ship the .slang source"; the tree has none). The check is part of the key computation, so the cache-only builds refuse the same files as a host. The scan reads text and expands no macro, so a module named through `#define MOD blob` and `import MOD;` reaches Slang's lookup; there the session file system of the compile (`KeyedFileSystem::loadFile`, `src/slang_compile.cpp`) hands no file whose name ends in `.slang-module` to Slang: it answers "not found", and a compile that asked for an existing one fails without a cache entry with Slang's own "cannot open file" and the sentence "the precompiled module <file> is not handed to Slang". Slang deserialises a module file in two places only, the search loop (the name with its extension replaced by `slang-module`) and the lookup in its standard module folder (the module name and `.slang-module`), both through that file system, and writes the suffix itself in both, so no spelling of a path, no letter case, link, short name or volume and no copy under another name gets a precompiled module past it. `shaders.compile` `a_precompiled_module_named_through_a_macro_is_not_handed_to_slang` pins it, compiled twice.
- `__include "part";` and `__include part;` in a module (a file of the module, which starts with `implementing <module>;`): the same four source spellings in the same folders, with no precompiled form, hashed like an import. An entry point declared in such a file counts as declared (`declares_entry`).
- `#include "file"`: beside the including file, then in each search folder in order; `#include <file>`: the search folders only, never beside the including file (the tokens between the brackets are joined, so blanks and comments in the name do not count); a path written absolute is read as written when it lies below the shader roots. Slang reads the first file it finds and stops, and so does the key: only that file enters, and an edit of a same-named file Slang does not read leaves the key alone. Slang does not expand a macro in an include, so neither does the key. `declares_entry` follows both forms.
- A standard module: when no file of an imported name exists in the folders above, Slang falls back to its own standard module folder (`slang-standard-module-<version>` beside the library it runs from) and asks the session file system for `<name>.slang-module` there. That is a precompiled module, so none is handed to Slang and no standard module (`slang.numerics.*`, `slang.neural`, `slang.functional`, `experimental.workgraph`) loads, anywhere: the import is Slang's own "cannot open file" at the line of the import, in a development tree as in a built game. A laid out player never had the folder on any platform (`jage_player_layout` copies Slang's libraries only, `engine/player/CMakeLists.txt`), so a shader compiles the same in the editor and in the game. Where the folder is beside the library, which the build's rpath gives every program on macOS (measured) and on Linux (the archive layout is not measured), the file system sees the request; the folder lies outside the shader roots (below), so the answer is "not found" before the precompiled rule looks and the diagnostic is Slang's alone, as it is on Windows; the Windows build copies the DLLs next to each program and not the folder, so Slang finds no folder, never asks, and the diagnostic is Slang's alone (measured with a trace of every call into the session file system on windows-clangcl: no path of the folder). The reason is one of the seven modules of the pinned release: `slang/numerics/differentiable` ends the process with `std::terminate` in Slang's module deserialiser (measured with the pinned release on macOS, for the plain, the quoted, the blank-separated and the other-case spelling, for a name Slang builds from a macro, for a path through the folder's name in other letter case and, in the review, for a `/.vol/<device>/<inode>/` path, and on Windows with clang-cl, where the exit code is 0xC0000409, with the folder placed beside the DLLs by hand, for the folder's name in other letter case and for a trailing dot in a part or in the folder's name), and a refusal of that one file by its name or by the name the volume gives it is a deny list that a spelling, a link or a copy under another name gets past. `slang/neural`, `slang/functional`, `slang/numerics` and `experimental/workgraph` are refused by Slang as experimental, and `slang/numerics/__builtin` and `slang/numerics/__builtin_differentiable`, which loaded in a development tree earlier, are internal parts of the experimental module that no shader of the tree imports. A file of the name in one of the folders above is loaded instead (`slang/numerics/differentiable.slang` of a project), and a line that is no import (a comment, a string, a `#if 0` branch) is no refusal. The rule is `precompiled_module` in `src/slang_compile.cpp`; changing it is a decision of its own. `shaders.compile` `a_standard_module_that_ends_the_process_fails_the_compile_with_a_diagnostic` pins the three spellings, the macro, the commented line and the project file, and `a_standard_module_does_not_load_and_is_no_file_the_key_missed` that `slang.numerics.__builtin` is Slang's "cannot open file".
- File names are looked up by the file system, as Slang does: a volume that ignores case (the Windows and macOS default) finds a file whatever the case of its name, one that keeps case (Linux, a case-sensitive macOS volume) only by its exact spelling, and the key hashes the text of the file found, never its spelling.

`shaders.compile` `a_comment_between_a_directive_and_its_path_does_not_hide_the_file` pins the comment forms above for an import, a path import, an `__include`, an `#include` and an angle include with a comment inside the brackets, and the word `import` or `__include` in a comment before a block comment that never closes (an edit of the file changes the key and the code; the scan once followed `#include /* c */ "file"`, then for a time it did not and a later edit returned the stale entry). `shaders.compile` `a_module_file_slang_reads_in_another_form_enters_the_key_or_is_refused` pins the hyphenated and the literate form (an edit of either changes the key and the code), the refusal of both precompiled spellings, and that deleting the file restores the earlier key. `an_angle_include_a_path_import_and_a_module_include_enter_the_key` pins an angle include of a search folder file with a same-named decoy beside the including file, a path import beside the importing file and one through a search folder, an `__include` of a module file, an `import` after the word in a comment, one written with a tab and one split over two lines (each changed alone), and an entry declared behind an angle include and behind an `__include`.

The scan runs in every `compile()` call that derives its key from the sources, cache hits included (a shipping player looks its keys up instead, "The request index"), and an import name is looked up in up to two precompiled and four source spellings per folder, where it was one source spelling: `source_key` of the 66 engine library shaders takes 64 us for the median file and 7.6 ms for all of them earlier us and 10.0 ms with them (+42 % and +32 %; the scan now also keeps the text of every file it hashed, for the session file system; measured on the development Mac at a load of 12 to 18, five interleaved runs, best of 2000 per file; the keys of all 66 shaders are unchanged).

### Shader roots

A compile reads files below its roots only: the request's search folders, the folder of `source_path`, the engine library (`engine_library_path`), the platform library of the profile and the project (`set_project_root`) while one is set. The editor sets the root for the open project and clears only its own root when it closes. `jage play` and a built game set the root for the run. `jage render` (including both bind commands), the probe, HLOD and impostor bakes, `occlusion check`, `annotate capture`, `annotate recapture`, `splash play`, `quality matrix`, `quality change` and the shader census of `jage build` use the project they open. For `jage-dev render test-scene --renderer <file>` the file's folder serves as the project. `shader-compile` and `shader-precompile` take `--project <dir>`. The shader graph commands alone open no project. A graph's generated file lives in `<cache>/shadergraph`, so a shader graph compiles below that folder, the engine library and, in the editor and the player, the project. With the project a root, a Custom Function body may include any text file of the project (a `.env` or `.git/config` of it too): the boundary is the project folder, not its shader folders. One rule (`ShaderRoots`, `engine/shaders/src/roots.hpp`, its folders built by one helper for `compile` and `declares_entry`) serves the scan of the key (`find_include` for `#include`, the module lookup for `import` and `__include`, and `declares_entry`) and the session file system of the Slang compile (`KeyedFileSystem::loadFile`, `getPathType` and `getFileUniqueIdentity`), so a name the scan cannot see, built by a macro, meets the same rule inside Slang. A path lies below the roots when its normalized absolute spelling lies below one, and its existing part, every symbolic link and Windows junction or symlink reparse point resolved (`platform::resolved_path`: `realpath` on POSIX, `GetFinalPathNameByHandleW` on Windows), lies below the resolved root; a link that dangles is outside, and so is a path whose existing part cannot be resolved. A read-only mount (a built game's packs) holds no links, so its paths count as written. Letter case is ignored on Windows only.

The source itself is checked first, against roots that leave out its own folder: `source_path` must lie below the engine library, the platform library, `<cache>/shadergraph`, `<cache>/vfx` (a VFX graph's generated programs, chapter 49), one of the request's search folders or the project, else the compile fails with `error: shader "<file name>" is outside the shader roots`, which names the file and no folder and reads the same whether the file exists. `jage shader-compile` adds the folder of the source named on the command line. The renderer adds a non-library source's folder only for a file inside the open project or the editor's shader directory. The viewport and renderer find that directory from the executable in a checkout or under `share/jage/engine/editor/shaders` in an installation. The data path to such a file is the `FullScreenPass` feature of a project's renderer settings: `make_fullscreen` takes its `shader` only below the project folder (the working folder for a renderer file named by its bare name) and otherwise fails the feature with `FullScreenPass shader "<as written>" is outside the project`, the same text for a file that exists and one that does not. The other sources of the tree are engine library files, a graph's generated file (`write_generated`, also the renderer's graph materials: `MaterialStore::GraphShader::source_path`) and the editor's own `engine/editor/shaders` named by the viewport.

An absolute include or import outside the roots, a `..` that leaves them and a link inside a root that points out are refused before Slang runs: the compile fails without a cache entry with `error: include "<as written>" is outside the shader roots` (`import` and `__include` for those forms; the text names the project among the roots only while one is set), the reference as the shader wrote it and no other path. The message does not depend on whether the file exists, so no answer tells whether a path outside exists, and no byte of such a file reaches a diagnostic. A file outside that Slang asks for through a macro is not found, which is Slang's own "cannot open" with the name as written. A candidate outside the roots is skipped while another one inside still answers: `#include "../rhi/x.slang"` from `renderer/` finds the file of the engine library. Every compile goes through `shaders::compile`, so the rule covers the renderer's and the editor viewport's compiles, `shadergraph.generate` with a target (`compile_generated`), the renderer's graph materials, `jage shader-compile`, the census and `jage shader-precompile`. `inside_shader_roots(path, folders)` is the same rule for callers outside the pipeline: the shader graph's `folder_include_resolver` and `folder_subgraph_resolver` resolve a reference only below the graph's folder (the working folder for a graph named by its bare file name) and refuse an absolute one or one that leaves it with `"<as written>" is outside the graph's folder` (chapter 21).

Three limits of the rule. A link swapped between the check and the read (both by name) is read where it then points: closing that needs a read that opens first and checks the opened file's path, and it takes a process that writes the project while a compile runs, which a project's files alone are not. A hard link below a root to a file outside is inside, since nothing tells it from the file it is; no archive or checkout makes one to a file outside itself. An engine library or project whose files are links into another folder (an install that links its files into a store) is outside at every such file: install the library as files (manual 01, "Installing the engine").

`shaders.compile` `an_include_outside_the_shader_roots_is_refused_and_no_byte_of_it_comes_back` pins an absolute include, a `../` include in both forms, a path import, an `__include`, a missing file outside, a macro include, a folder link (a junction on Windows) to an existing and to a missing file, a file link and a dangling link (POSIX) and an include inside that still compiles; `a_source_outside_the_shader_roots_is_refused_by_its_name_alone` the source check with an existing and a missing file; `the_project_is_a_shader_root_only_while_it_is_set` a sibling folder below the project and a file above it, with and without the project, the same request twice; `named_volume_shader_roots_accept_inside_and_refuse_cross_volume_and_climbing` volume-qualified roots (`<name>:/...`) when the platform declares named volumes, compiling an in-root volume include while refusing cross-volume and climbing paths; `a_folder_beside_a_shader_root_with_a_backslash_in_its_name_is_outside` a link to a folder named `<root>\x` on macOS and Linux, where the backslash is a letter of the name. `shadergraph.custom_function_code_reads_no_file_outside_the_shader_roots` pins a Custom Function body's absolute and climbing include, a file and a sub-graph reference outside the graph's folder, a missing sub-graph inside and a `guid:` reference; `shadergraph.shadergraphcli` a graph named by its bare file name; `renderer.rendersettings` `a_full_screen_pass_shader_outside_the_project_is_refused` the feature.

### Dependency root

Third-party shader sources that stay out of the source tree (the FSR 3.1 headers of the AMD FidelityFX SDK, MIT) live in a folder of their own, the dependency root, which `dependency_library_path()` names: `JAGE_SHADER_DEPENDENCIES` when it is set; else `shader-dependencies` beside the folder of the engine library (`<prefix>/share/jage/shader-dependencies` of an installed engine, `<exe>/shader-dependencies` of a player, whose library is `<exe>/shaders`); else the first `share/jage/shader-dependencies` that exists one to four folders above the executable (the build tree, for `build/<preset>/cli/jage` and the test executables below it); else empty. The configure fetches the files into `JAGE_DEPS_DIR` at a pinned commit with their SHA-256 (`cmake/JageFidelityFx.cmake`, chapter 01, "Dependency downloads") and places regular copies in `<build>/share/jage/shader-dependencies/fidelityfx`, keeping the SDK's relative layout, which `ffx_fsr3upscaler_rcas.h` needs for its `../../../../../api/internal/gpu/ffx_core.h`; the install, every player folder and every built game carry the folder beside `shaders/` (chapter 28, "The runtime").

`library_search_paths(source_path)` is the search folders of a library request: the library's `rhi` and `renderer`, and for a file of the library's `renderer` folder whose name starts with `fsr3_` (and a dependency root that exists) also `fidelityfx/upscalers/fsr3/include/gpu` and `fidelityfx/api/internal/gpu` of the root, in that order, so `#include "fsr3upscaler/ffx_fsr3upscaler_common.h"` and `#include "ffx_core.h"` resolve. `library_requests` calls it, and a request for such a file made anywhere else takes its search folders from it too, so the key and the request line are the same. The key scan reads a quoted include beside the including file first, as Slang does, so the rcas header's climb to `ffx_core.h` is found and hashed.

A file below the root is named `dep:<path>` wherever a path is recorded: the source lines of `key-inputs.json`, the request lines of `missing.txt` and of the census, so no absolute path of the dependency folder lands in a key input, a request line or a pack (the order of the prefixes is `lib:`, `dep:`, `project:`). `parse_request_line` reads `dep:` back through the root of the program that parses it, and a line with `dep:` where the program has no dependency root does not parse. The root is a search folder of the request, so the compile reads below it by the rules of "Shader roots". A shipping player asks its request index by the names below the root ("The request index") and holds none of the texts; a development build computes every key from them, so they ship with it, are listed in its manifest and are read through a checked mount like `shaders/`. A built player, the web page's too, sets `JAGE_SHADER_DEPENDENCIES` to its `shader-dependencies/` so the environment cannot name another. `shaders.platform` `dependency_files_are_named_dep_and_only_fsr3_renderer_files_search_their_folders` pins the `dep:` names, their way back and the two extra search folders of a `renderer/fsr3_` file only.

### Remembered answers

When deriving keys from source, `compile` remembers each answer it reads from the pack or the user's cache. The memo is keyed by
everything the key derives from: the profile, the request's fields, the effective defines, the
search folders, the pack and cache folders, and whether the compiler is present. With the memo
it also keeps a probe of every path the key scan read or looked for: found or not, directory or
not, size and modification time, each taken before the read.

The scan keeps the probe for a missing import or include candidate and for a directory, then skips
the file open. The next folder can supply the source. A file appearing at an earlier path still
invalidates a remembered answer. In `shaders.compile`, `missing_shader_candidates_are_probed_without_read_attempts`
checks that one source plus one include needs at most two file reads and that an earlier file changes the key.

Within one source walk, a repeated candidate path uses its first file stamp and any text already
read for it. The scan still hashes each import in search order, including repeated positions of
the same folder. It checks each new path against the shader roots before recording it. The path
table belongs to that walk. The next walk sees edits and newly present precompiled modules.
`repeated_import_and_include_paths_are_read_once_per_key_walk` checks the read count, the key
with a repeated search folder, a source edit and the refusal of a new binary module.

A repeated request whose probes all stat the same returns the remembered result and applies the
profile's rule again, so its warnings repeat. An edit, a same-size edit or a file that appears
earlier on the search path changes a probe, and the request is derived anew (test
`shaders.compile` `a_remembered_answer_follows_an_edit_of_the_same_size_and_a_new_shadowing_file`).
A request with a platform library or debug information is always derived. At most 4096 answers
are kept, and the memo empties when full. A hit is still logged for the census (`--shader-requests`),
and `remembered_answers()` counts the hits.

The renderer asks for a material variant's stages together. `compile_stages` answers them in
order and compiles those one compiler session serves one behind the other ("One session for a source's stages"). A successful `shader-source-scan` supplies the main text, imports, includes, probes and
base hash for the same source, ordered search folders and project root within that call. Only
one scan is held at a time. Each stage still has its own entry, defines, target, key, diagnostics
and cache lookup. A failed scan is never shared. The next group rechecks the remembered answers
or scans again. Separate materials and worker threads hold no shared mutable scan.

A probe whose file modification time lies more than 2 s in the past is settled and checked by size
and modification time alone. An unsettled probe (written within 2 s or stamped ahead of the wall
clock) also stores the SHA-256 of the text it read and re-reads and compares content on lookup
(test `shaders.compile` `a_remembered_answer_sees_a_same_size_same_stamp_edit_before_it_settles`).
That covers back-to-back saves within one clock tick on NTFS and ext4 (1 to 16 ms) and on coarse
file systems (FAT 2 s, HFS+ 1 s). A copy that restores an older settled timestamp (`cp -p`,
`rsync -t`) still needs a restart of the process.

The scan also keeps the text of every file it read whose modification time lies more than 2 s back,
by path, size and modification time (32 MiB of text at most, emptied when full): a later request of
the process that probes the same stamp takes the kept text instead of reading the file, so the modules
every entry of a start imports are read once. A file written within those 2 s is read each time, since
a second write in the same tick can keep its stamp.

The scan is what a first use of a shader variant costs on the main thread. On the M5 Pro Mac mini, before the scan kept
file texts (b0405e7ef), a request read and hashed 8 files in 0.5 ms, plus 0.35 ms for the rest of the request; a tier change to
high asks 18 of them in `test-scene` (chapter 15, "Changing the tier without a restart").

### Parallel batch compilation

`compile_batch(requests)` compiles a span of `CompileRequest` items in parallel across `jage::jobs` workers
and returns results, warnings, cache files, `missing_entry_requests()` counts and `--shader-requests` log
entries byte-identical to serial `compile()` calls in input order. Requests are deduplicated by
exact key and handed out in groups one compiler session serves (the section below), at most 16 requests each and never more than
a worker's even share, by descending source size so the largest shaders start first; warnings and request-log
lines are replayed in deterministic input order after the parallel phase completes. With one worker the calling thread takes the
groups itself; a cache-only build looks its requests up serially in input order. `AskedOnce` asks each different request
of a check once over all its batches and gives a repeat the kept answer, without the code. The shader census asks through it: it
names the same few hundred stages for every material and form of a project, and a program without the compiler has no batch that
merges them, so each repeat looked up all files of its shader again. With a report every request is told its answer. A batch takes
`go_on`, asked while it runs with how many of its requests ended, one at a time on any thread: false leaves out what nobody began
(`CompileResult::left_out`), so a person's cancel ends a batch without rounds in it. `precompile_batch(requests)`
fills the cache and in-memory memo in parallel without returning results or logging requests, and is a no-op
in cache-only builds or with a single worker. `jage shader-library --build` and `jage shader-precompile` start
`jage::jobs` and compile through `compile_batch`.

Background batches: `BackgroundBatch(requests, title, then, checks_later)` fills the cache on threads of its own while its caller goes on, the largest
sources first, in the same groups and as many at once as a batch on the jobs would. With `checks_later` its uniformity checks wait
for `run_later_checks` ("The check after the result"). It is never on `jage::jobs`: a thread that waits there runs other jobs,
and a main thread that picked up a compile would stand for seconds. It shows as `core::Work` (chapter 02, "Long work") with the number
of requests done. `then`, which may be empty, runs on the same thread for a request that compiled, before it counts: a start's shader object. `stop()` begins no further request; the destructor stops and waits for the request each thread is in. The editor's
first frame uses it (chapter 14, "First frame"); `shaders.compile` pins the fill and the stop.

Each compile worker owns a thread-affine `slang::IGlobalSession` in `engine/shaders/src/slang_compile.cpp`
(capped at 8 workers, or 2 under AddressSanitizer and ThreadSanitizer), created under a dedicated creation
lock and never shared across threads. Thread affinity is required because Slang 2026.19 retains a thread-local
`ASTBuilder` pointer inside its library that would dangle if a thread reused a session created elsewhere after
its previous session was destroyed; removing a thread's entry forces that thread to create a fresh session on
its next compile. A thread that compiled releases its session itself before it ends (`release_thread`, as a background batch's
threads do); for any other a thread-local cleaner puts the session on a list, and the next acquire of a new session, batch end or
shutdown releases it. The cleaner calls no Slang function and never waits for the creation lock: Windows runs it under the loader
lock, which `createGlobalSession` takes too while it holds the creation lock. LRU eviction enforces the
worker cap, and `BatchScope` trims idle sessions back to at most one on scope exit so cold-batch memory stays
bounded (~208 MiB per active session) while warm runs allocate zero sessions. Concurrent misses for the same
key and profile limits deduplicate behind a per-key in-flight entry (`g_inflight_mutex`) rather than holding
one global compiler lock; SPIR-V validation (`glslang_validateSPIRV`) keeps its own mutex (`g_validator_mutex`).

Tests: `shaders.compile` `parallel_compile_batch_is_byte_identical_to_serial_and_runs_concurrently` (15
requests across SPIR-V and Metal including generic `lit.slang` variants, duplicate keys, non-uniform-indexing
warnings, undeclared entries and an expected compile error; pins `peak_concurrency > 1`, exact `CompileResult`
parity, warning-replay order, byte-identical cache files and identical request-log order) and `concurrent_identical_key_compiles_deduplicate_without_race` (four
workers compiling the same uncached key concurrently), and `a_thread_that_compiled_ends_while_session_creation_is_held` (a thread
with a session of its own ends while the creation lock is held).

### One session for a source's stages

Loading a source, which parses and checks its modules, costs a stage more than its code does, and the stages of one material load the same source. So
they share it: `slang_boundary::Sessions` holds one open `ISession` with the module loaded, and each stage finds its entry point there, composes, links and takes its code.
A session serves a stage when everything but the entry is equal: the source text and the texts the key hashed, the target, defines, search folders and
shader roots, optimisation, debug information, disabled warnings and whether floats are precise. The last one differs between a D3D12 vertex stage,
which is always precise ("Precise floats"), and its fragment stage. The uniformity check reads the SPIR-V form, which has defines of its own, so
it has a second session, open beside the first; on Vulkan it reads the code itself and needs none. Three stages of one source open two sessions on
Metal and D3D12 and one on Vulkan, where each stage opened one or two for itself. The recompile that locates a finding still opens its own.

`compile_stages` holds one such pair for its call, a batch's worker one for each group. Both sessions live on the thread's one global session, so a worker
still takes one place of the pool. The group belongs to one thread, which releases it before the next one.

- Every entry is the entry of its compile alone, byte for byte, and no key or version changed. `every_library_entry_of_a_group_equals_its_compile_alone` compares
  the cache files of the whole library for the target the machine draws with; under a sanitizer it takes every twelfth file.
- A stage that fails closes the session, and the next one opens a new one, so a failure stays the stage's own
  (`a_stage_that_fails_does_not_fail_the_others_of_its_source`). A source that does not load gives each stage the same text without loading again. An
  exception inside the compiler takes both sessions and the global session along, as it did for one compile.
- A stage that made the session read another file or module closes it too: what the next one reads is again what it reads alone, and each stage's list of
  files the key missed is its own (`a_file_the_key_missed_fails_every_stage_of_the_group_that_reads_it`).
- `sessions_opened_for_test` counts the opened sessions (`the_stages_of_a_source_open_one_slang_session`, `stages_with_other_defines_or_precise_floats_take_a_session_of_their_own`).

### The check after the result

Somebody who plays or edits waits for the picture, and the uniformity check ("Non-uniform resource indexing") only warns there. So a running program gets
a stage first and its check afterwards. The thread that asks opens a `ChecksFollow`; within it `compile` and `compile_stages` answer as soon as the code is there, and what the check
needs is put on one list of the process. `run_later_checks(stop)` takes one source from the list and makes its checks from one session, and `stop` ends it
between two of them. Several threads may call it: each takes another source.

- The entry is written with its check, whole and as one that was checked first, to the user's cache and to the shared one. Until then the code stands in the
  user's cache under another name ("The unchecked file"), so a person who closes a new game early does not wait for the same compiles twice.
- What draws a frame waits for no check. The renderer and the splash, terrain, UI, effects, water, weather and editor stages build their programs inside an
  `UncheckedAnswers`: there `compile` and `compile_stages` take a stage a start prepared before its check as it stands. What such a caller compiles
  itself is checked first.
- `shutdown` drops the waiting checks and those that a compile still under way leaves behind it, and ends when no compile is left.
- Whoever plays or edits sees the picture stay as it is: a finding is a warning in the log and the editor's console, a moment after the picture, with its
  location, and the stage is stored with it, so the next start takes it from the cache and repeats the warning. A check that fails, because the SPIR-V form
  does not compile or it read a file the key missed, is an error there, once for all stages and sources that fail with the same text: the stage stays in
  use for this run, nothing of it is kept, the next start compiles it again, and `jage build` refuses it.
- The check still comes before the result where it decides about it: in a compute stage, whose limits it reads, in a profile whose rule is an error, and for
  the `spirv` target, whose code it reads.
- Whoever needs checked results gets them. Outside the two scopes every compile checks first, and it makes the waiting check of a stage it is asked for
  itself. `compile_batch` and `AskedOnce`, through which a build, its census and the graph and effect checks of the tools compile, do so inside a scope too.
  `jage build`, the census, `shader-set`, `shader-compile` and the tests open none. `precompile_batch` checks what it compiles; it answers nobody, so a check
  that waits stays with whoever makes it.

The renderer's pipeline worker works this way once `Renderer::set_checks_follow` is on. A person's window sets it, in the player and in the editor's views; the census, a measured run and a run
that renders its frames for pictures do not (`detail::exact_run`). Its first thread makes the checks, and only while no pipeline is asked for or in the making: a new ask waits for the
one check in progress at most, on a second thread not even that. The programs a start prepares behind its splash leave their checks to the same thread.

How long a new material's stages take until all are there, and the processor time for it in brackets. "Before" is each stage from a session of its own with
its check first; which of the two columns applied depended on whether threads were free, so a gain is told against both:

| Stages | Before, one thread | Before, a thread per stage | One session, checks behind |
|---|---|---|---|
| A large graph's three, Metal | 2.84 s (2.66 s) | 1.56 s (3.04 s) | 0.57 s (0.54 s), then 1.1 s of checks |
| Lit's two, Metal | 2.43 s (2.25 s) | 1.76 s (2.44 s) | 0.59 s (0.55 s), then 1.1 s of checks |
| A large graph's three, Vulkan | 1.75 s (1.69 s) | 1.15 s (1.96 s) | 1.13 s (1.12 s) |
| Lit's two, Vulkan | 1.14 s (1.07 s) | 0.92 s (1.21 s) | 0.91 s (0.85 s) |

(M5 Pro Mac mini, 2026-12-27, median of 7 with an empty cache, about six of its 15 processors busy with other work.) A thread per stage beside this has the
graph's three on Metal after 0.62 s where the threads open their compiler first and after 0.52 s where they have one, for more than twice the processor
time, so a request stays on one thread.

### The unchecked file

A stage that is handed out before its check is written at once, as `<key>.unchecked` beside where its entry `<key>.bin` will stand: the form's magic, a
SHA-256 over the key's name and what follows, and the entry without the check's findings. A program that ends first (`drop_later_checks`, which `shutdown`
calls, or a crash) leaves it there. The next game or editor takes the code from it, compiles nothing and puts the check back on its list.

- Only an ask inside a `ChecksFollow` whose check may follow reads it, and only where neither the pack, the cache nor the shared cache has the entry. A
  build, its census, a batch, a tool, the shared cache and a game's or the engine's shipped set never do: they compile and check the stage, whatever stands
  in the file. A stage taken from one goes into the user's cache alone once it is checked, never to the shared one.
- A source player's list replay reads by key inside `ChecksFollow` on each worker. When the checked entry is missing, `read_entry` accepts a sealed
  unchecked file under a warning profile and applies the same binding limits. If the file went away as the check finished, it looks once more for the
  checked entry. A key alone cannot start the check. The replay leaves the file in place for the source request, which queues the check as usual.
- A file that is cut off, changed, of another form, or of another key is none. An engine with another compiler, library or key version has other keys, as
  for the entries, and one of another DXC library is none either.
- The entry's write removes it, and so does a check that fails. What stays because nobody asks for the stage again counts in the cache's bound like an entry
  and goes by the same order ("shader-cache").

Tests: `shaders.compile` `a_stage_is_there_before_its_check_and_stored_with_it`, `a_check_that_decides_about_the_result_comes_before_it`,
`a_stage_whose_check_is_dropped_is_taken_by_the_next_start_and_checked_there`, `an_unchecked_file_never_reaches_a_build_and_a_damaged_one_is_none`,
`later_checks_run_beside_threads_that_compile_and_a_batch_that_needs_them`, `a_check_that_fails_behind_its_result_is_told_once_and_stores_nothing`,
`a_stage_handed_out_before_its_check_is_checked_for_whoever_asks_without_a_scope`, `a_shutdown_ends_behind_a_compile_that_leaves_its_check` and
`a_background_batch_may_leave_its_checks_for_after_it`; `shaders.sharedcache` `a_stage_goes_to_the_store_with_its_check_and_one_left_unchecked_never`;
`renderer.shadergraphrender` `a_graph_drawn_in_play_is_there_before_its_checks`; `player.cold_start`, whose second start compiles nothing; `build.shader_census`
`a_build_checks_every_shader_it_ships_before_it_goes_on`; `player.quality_settings` `a_census_and_a_measured_run_finish_what_they_make_before_they_go_on`.

## shader-compile

`jage shader-compile <file> --entry <name> --stage <stage> --target <target> [--profile <name>] [--platform-library <dir>] [--out <file>] [--include <dir>] [--define N=V] [--disable-warning <number>] [--debug] [--no-opt]`
compiles one stage and prints its bindings and the number of non-uniform resource indices;
`--include` adds a module search path (the renderer shaders import `rhi/bindless.slang`, so pass
`engine/shaders/library/rhi`), `--profile` picks the platform profile whose rules apply and
`--platform-library <dir>` sets that profile's platform shader library (below) for the call.
`--out` writes the code, `--define` and `--disable-warning` add a define and turn a Slang warning off
(both part of the key), `--debug` sets `debug_info` (the `#line` directives, above) and `--no-opt`
compiles without optimisation (`CompileRequest::optimize` false). For `dxil` the line ends with the local arrays
the stage keeps in indexable storage, `, 13 indexable arrays [2 x float] ... [8 x float]`, when it keeps any
("Indexable storage" below).

## shader-library

`jage shader-library [--target <target>] [--profile <name>] [--build] [--cache <dir>]` takes every entry point of
the engine library (`library_requests`: every `.slang` file of every folder in name order, each `[shader("stage")]`
function, a generic entry with every bit of its argument set, the terrain relief's kernels with the define that fills
them, which the low forms leave out, the search paths `rhi` and `renderer`). Without
`--build` it prints one request line per entry, the lines `jage shader-precompile` reads, so a host can fill a
cache for the whole library; with `--build` it compiles each through the cache (`--cache` names another folder)
and prints `<key> lib:<file> <entry> <stage> <bytes> bytes` per entry, `FAIL` with the diagnostics for an entry that
did not compile, and a summary line with the counts, the code bytes, the seconds and the cache folder; it exits
non-zero when an entry failed. The default target is `spirv`, so `jage shader-library --build` is the Vulkan
acceptance of the library in one command; with `--target dxil` (on Windows) each line also names the arrays its
stage keeps in indexable storage, the audit of "Indexable storage" below in one command. `declared_entries(text)` is the scan of one file, a comment behind or below an attribute hides no entry; `shaders.uniformity` and
`shaders.vulkan` use the same scan.

## shader-cache

The user shader derivation cache (`<user cache>/JAGE/shaders`, overridden by `JAGE_SHADER_CACHE`) is size-bounded by least recent use so key changes, Slang updates and shader-graph edits do not leave unbounded `<key>.bin` and `<key>.unchecked` blobs on disk ("The unchecked file"). An entry the folder does not take (a full disk, no write access) costs a compile at every start: the console names the folder once, `cache_write_failures` counts the entries, and `jage assets derive` fails with them (chapter 10, "Deriving ahead"). The default limit is 2 GiB (`kDefaultCacheMaxBytes`), overridden by `JAGE_SHADER_CACHE_MAX_BYTES` (bytes or a number with `K`, `M`, `G` or `T`; `0` disables automatic eviction) or `set_cache_max_bytes`. Measured on the M5 Pro Mac mini (2026-12-20, fresh cache): compiling the full engine shader library across five targets, one after the other (the cache after each target, in entries and size: `spirv` 357 / 12.9 MiB, `metal` 714 / 22.7 MiB, `metal-via-spirv` 876 / 24.8 MiB, `glsl-es` 1207 / 33.1 MiB, `glsl-es-indexed` 1538 / 40.6 MiB) occupies 40.6 MiB; shared dev hosts with parallel checkouts at different keys accumulate ~840 MiB over 3 days, so 2 GiB keeps parallel trees warm without thrashing. Automatic eviction applies only to the user cache unless a caller explicitly sets `set_cache_max_bytes`: project build caches (`cache/build/shaders-<platform>`) and `jage shader-precompile --cache <dir>` are not automatically trimmed so cache-only build flows never lose precompiled entries before reading them.

Each user-cache hit refreshes the blob's modification time (in-process memo hits touch each key at most once per process; precompiled packs are never touched), and each write is atomic (temp file plus rename). When a write pushes a process's tracked cache total over the limit (or on the first write to a folder and every 256 writes thereafter), the writer takes a non-blocking `.trim.lock` in the cache folder, removes stale `.bin.tmp-*` and `.unchecked.tmp-*` files older than 1 hour, and removes the oldest `<16-hex>.bin` and `<16-hex>.unchecked` blobs down to a 7/8 low-water mark (1.75 GiB at the 2 GiB default) while keeping the blob just written and leaving non-blob files (`missing.txt`, `key-inputs.json`) untouched, so steady-state writes do not re-scan the folder on every write. When another process holds `.trim.lock`, automatic eviction skips without blocking so concurrent compilers never contend; an explicit trim waits up to 5 seconds for `.trim.lock` and fails with an error (`another process holds .trim.lock`) if still contended.

`jage shader-cache [--cache <dir>] [--trim] [--max-size <size>] [--json]` prints the cache directory, entry count, byte size and active limit (or JSON with `--json`); `--trim` evicts least-recently-used blobs down to `--max-size` (or the active limit when omitted; `--max-size 0` empties all `.bin` and `.unchecked` blobs, and `--max-size` requires `--trim`; lock contention exits 1). The editor command `shader.cache` (category Shaders, with `cache`, `trim` and `max_size`) is its structured MCP twin (classified full surface, beside `cli.shader-cache`). Tests: `shaders.compile` `shader_cache_lru_bound_evicts_oldest_and_keeps_newest` and `shader_cache_concurrent_writers_and_trimmers_stay_consistent`; `editor.commands` `shader_cache_cli_and_mcp_twin_report_and_trim`.

### The shaders an engine brings

To compare a project's shader requests against a captured device, run the same scene, tier and frame count with `play --shader-census --list-only --shader-requests <file>` twice. Give the second run `--device-table device.json` (chapter 08). Compare the keys and requests without their cache status and first call site.

Every build and every install of the engine holds the programs a start asks for, compiled, in `share/jage/compiled-shaders` beside the engine's `bin`: cache blobs named by their keys, so the first start of a new project waits for no shader compiler. On a Mac their Metal libraries lie in `share/jage/metal` (chapter 28, "Metal libraries"). An engine package holds what a template game and the editor compile beyond them. A key follows the shader's whole text, its includes, the entry, the target, the defines and the compiler's version ("What the key follows"), so an edited shader, another define or another compiler never finds a blob there; it compiles as before.

The order of a lookup is the built game's pack, the user's cache, the engine's folder, then the shared cache below. A blob from the engine's folder is copied into the user's cache, so the cache stays the one place `jage build` and the trimming look at, and nothing is written below the engine. A program without the compiler, a built game, never reads the folder. `set_shipped_directory` names another folder for a test; `shipped_hits` counts the answers.

What a project's own materials need beyond that set, `jage assets derive <project> --shaders` makes before the editor opens (chapter 10, "Deriving ahead").

For each project the engine's set and `assets derive` use `renderer::census_every_scene`. If the sun belongs to another scene, the first
view of a world can draw its meshes and terrain before that scene loads. The set includes the fragments with and without the sun's shadow
(chapter 15, "The light forms"). An exported game follows the forms recorded in its build's pipeline list. Test `editor.derive_ahead`
compares the two sets of fragments for a world whose sun belongs to the boot scene.

Beside the blobs lies `pipelines.made` (`kMadePipelinesFile`): the graphics pipelines the drivers of the package job took: the head `jage made pipelines 1`, one line with their owner (graphics backend, engine commit and, for `d3d12`, the hash of the DXC library, `-` otherwise), then one hash of a pipeline record a line, sorted (`write_made_pipelines`, `read_made_pipelines`). A file of another owner proves nothing: it is left out as a whole, and the log says whose it is. A build's shader census makes none of those again (chapter 28, "Precompiled shaders"). `jage build` writes the same file beside its own shader cache.

**The programs of a start.** The list is the renderer's own and stands nowhere else. `jage start-shaders --out <compiled-shaders> --cache <dir> [--project <dir>]... [--metal-out <dir>] [--metal-set <dir>] [--devices <file>] [--list]` runs a start on a null device that answers as a real one does (chapter 08, "Device tables"), once for each device of the tables and each quality tier, and compiles what it asks: `Renderer::view_requests` with the views the program registers (`player::programs_of_views`), `stand_in_requests`, `Renderer::init`, the stand-in surfaces, the last passes and the splash's stages, then for each `--project` a renderer with the project's settings, renderer features and materials and its shader census. The request log of the shader pipeline gives the keys. A pass that asks for another program is in the list by asking. `--list` prints each key and its request.

The build runs it as the target `jage_start_shaders`, a part of `all`, with the public templates as projects (`jage_start_shaders` in `cmake/JageToolShaders.cmake`), for Metal on macOS, SPIR-V on Linux and DXIL on Windows. It is a target of its own, after the link of `jage`: one that fails leaves a `jage` that works, and the build's error names the program, the tier and the device. It runs again when `jage`, a shader file or a file of a template changed, not otherwise; its cache lies in the build tree, so a run compiles what changed, and it writes an entry only where its bytes differ and removes one no start asks for any more: a file named by 16 lower-case hex digits and `.bin`, never a link or another file. A Metal set stays as it is only while its store is whole (`build::is_whole_metal_set`); one with a short, damaged or missing store is written again. It refuses `--out` and `--cache` (or `--metal-out` and `--metal-set`) that are one folder, and a folder whose `start.json` or `set.json` somebody else wrote. `--target jage` alone builds `jage` without it.

`start.json` (`build::kStartSetFile`) lies beside the entries: the target, how many programs, how many of them have a Metal library and by which compiler, the devices, what is missing and what cures it, and `line`, the sentence that says so. The install prints that line, `jage doctor` and `jage engine module list` add it to `metal-toolchain`, and a start names it in its log.

- `JAGE_START_SHADERS=OFF` leaves the step out. That is the default where `jage` does not run on the build host (a cross build), without the shader compiler, in the server profile and under a sanitizer. The folder then holds `start.json` alone, which gives the reason, and a first start compiles, no frame of it waiting: the splash shows its background colour until its own stages are there (chapter 16, "The player's start").
- A Windows build without DXC brings none either and names DXC as the reason.

**What a start says.** A start that compiled a program itself, one is enough, says in its log how many and why (`player::log_own_shaders`): the capabilities in which its device is another than the closest device of the engine's tables ("7 shaders of this start were compiled on this machine: this device is another than <device>, whose shaders the engine brings (without draw_count)"), or that the project's materials, its shader settings or the engine's shader files are others. `shaders::compiled_here` counts them. On Metal a second line counts the shaders the system compiled from text because no library lies beside them, with the line of `start.json`. The editor's Scene view says the same at its start. Both are written on a loading thread.

Tests: `player.start_set` (a new game of the templates `game` and `coop` with an empty store compiles no program; on Metal none comes from text where the engine has every library, and the log names the cure where it has not), `player.cold_start` (the engine's shader files changed, so every program is compiled: the frames wait for none and the log counts them), `player.start_shaders` (the log's words, what a run removes and which folders it refuses), `editor.stand_ins` and `splash.loading` (each stage of the stand-in surfaces and of the splash comes from the folder), `rhi.device_table`.

`jage shader-set --out <dir> --cache <dir>...` writes such a folder from the caches of finished runs, the made pipelines of their builds in one file, and refuses a blob or a pipeline file that is not whole; `--check` instead of `--out` ends with exit 1 and the missing names when those runs used a shader or made a graphics pipeline the folder lacks, by default this engine's own folder. The package jobs add to the build's folder before `jage engine pack`: a test build of each installed template, whose shader census plays every quality tier, and on macOS and Windows a start of each game and of the editor with and without a project. After the install the same runs of the first game are checked against it, so a package whose first start would compile a shader fails there (`tools/ci/engine-packages.sh`, `tools/ci/windows-packages.ps1`).

Tests: `shaders.compile` `the_engines_compiled_shaders_answer_after_the_cache_and_never_for_a_changed_text` and `the_engines_set_holds_the_made_pipelines_of_every_build_and_its_check_misses_none`; ctest `tools.engine_packages`.

### The shared cache

A compile that finds no blob on this machine asks the machine's cache server before the compiler runs, and hands the server what it had to compile. A second machine with a clean cache so takes the first one's blob, byte for byte, into its own cache.

The machine's server is the one of `JAGE_CACHE_SERVER`, else of `<user data>/JAGE/cache-server.txt` (chapter 10, "Which server a project uses"), read when `jage` starts. A project's own `cache-server.txt` is never asked for shaders. The shader cache on this machine is one folder for all projects and for the engine's own shaders, so what one project's server answers would run in every other one, also after that server is gone. Derivations differ: they stay in the project's `cache/derived`.

**Whoever may write to that server can put a shader into your editor and your builds.** The key and the hash below tell a damaged answer from a whole one, not a friend's from a stranger's: both travel in the answer. The same holds for whoever sits on the way to a server that is asked over plain http. Name a server only when you trust everybody who holds its write token (chapter 10, "Open mode"), and use https outside your own network.

The key on the server is a SHA-256 and holds more than the name of a blob does (`shared_key`, `engine/shaders/src/compiler.cpp`):

- every source text in full, in the order the scan of "What the key follows" reads them, with the reference that found it and its name below the search folder, so the folder a machine keeps its files in does not count;
- entry, stage, target, optimisation, the defines, the disabled warnings, the profile's two rules that change a result, and for a Metal fragment stage whether it guards its derivatives;
- the pipeline itself (`shaders::pipeline_inputs()`): the versions of Slang, SPIRV-Cross and DXC, and the hash of every source file of `engine/shaders/src` and `include` and of the target table `jage/core/shader_targets.inc`, which holds each target's shader model (`cmake/JageShaderPipelineDigest.cmake` writes them into `pipeline_digest.hpp` in the build). A changed pass or shader model never takes the answer of the one before it, also when nobody raised a version;
- for DXIL the hash of the DXC library this machine loads: Windows takes the one of its SDK, macOS and Linux the pinned one, and nobody has compared their bytes. A machine that does not know which library it loads neither asks for DXIL nor sends any.

An entry on the server names its key and the SHA-256 of the blob in front of the blob (`shared_entry`); that proves the blob whole, not where it came from. An answer that is cut, changed or another key's is refused: this machine compiles, a warning names the entry once in a run, and nothing is written over it, so somebody has to delete the file on the server (`<dir>/<2 hex>/<64 hex>`).

- Only what this machine compiled and may use goes to the server: no failed compile and no blob from a cache or an engine's folder. A server on another machine takes writes with a token alone, so a machine without one (`JAGE_CACHE_TOKEN`) reads and does not try to write.
- `debug_info` code names this machine's folders, and the code of a platform shader library belongs to whoever holds the library: neither is asked for or sent.
- One request takes at most 3 s, connecting included (`shader-timeout <ms>` in the lines that name the server), and an answer at most 64 MiB. A server that is not reached, stays silent, sends too slowly or too much, answers an error or takes over a second to say that it has nothing is left alone for 30 s, and the machine compiles meanwhile. A failed upload ends the uploads of the process. So a bad server costs a run 3 s at once and 3 s each half minute, never the 30 s a derivation may wait.
- Whoever stops a batch of compiles, a closed Scene view for one, does not wait for the server: the wait ends within a tenth of a second, over https at the latest with the 3 s. A frame thread that waits for it is counted and named like every wait for loading work (chapter 05).
- `JAGE_CACHE_SERVER=off` turns it off. The scripts that build the engine's packages and every `jage build` of the release workflow set it, so nothing another machine compiled ships; `jage build --release` by itself does not. For derivations a project's own `cache-server.txt` counts before `off`, for shaders `off` is the last word.
- A program without the compiler, a built game, never asks. A server profile has no store.

`shader-compile`, `shader-library` and `shader-precompile` mark a stage that came from the server with `(shared cache)`, and the last two end with `shared cache: <n> taken, <n> not there, <n> damaged, <n> stored` where a server was asked. The editor command `shader.cache` answers the four counts of its process as `shared` (`hits`, `misses`, `refused`, `stored`; `shaders::shared_stats()`), and the profiler has the counters `shared-shader-hits` and `shared-shader-misses` with the zones `shared-shader-read` and `shared-shader-write`.

The store is an interface (`shaders::SharedStore`, `jage/shaders/shared_cache.hpp`), because the shader library knows no network: `build::share_compiled_shaders()` installs the one on the machine's cache server when `jage` starts and one is named. Tests: `shaders.sharedcache` with a store in memory (a second machine, a changed import, include, target and define, the target table and the loaded DXC in the key, damaged, cut and foreign answers, a store that is away, private code, a frame that waits), `build.shared_shaders` with a running server, one that is silent, slow, huge or failing, a stopped wait, a project's own server and `off`, and two runs of `jage`; `tools.engine_packages` and `tools.ci_coverage` hold the scripts to `off`.

## Generic entry points

A shader's variants are generics, never define matrices: an entry point with a
value parameter, `[shader("fragment")] FSOut fsLit<let V : uint>(...)`, is compiled per argument by
naming it with the argument, `--entry "fsLit<3158144>"`. `compile` checks and specialises such an
entry through Slang (`findAndCheckEntryPoint` with the full name), so the variant's constants fold
and the paths it cannot take compile to no code; every argument is its own derivation (the entry
text is part of the key) and its own request line. The emitted function carries the plain name
(`entry_function_name("fsLit<5>")` is `fsLit`), which is what a backend looks the function up by
(Metal's library); the renderer passes that name to `ShaderDesc::entry`. The library audit
(`shaders.uniformity`) checks a generic entry with every bit of its argument set. Lit's specialised
variants are the first user (chapter 15, "Low-profile lit path"). SPIR-V targets carry the
`spvImageGatherExtended` capability in their profile, for the gathers of the shadow blocks, the ambient
occlusion, the water surface and the shader graph (chapter 15, "Shadow filter reads").

Client builds count each shipped material's distinct shader variants from its graph and `build.shader_census.keywords` and enforce `build.max_variants_per_material` when set by the project before packaging, exposing the totals and limit through `jage build --json` and `jage build variants <project> [--json]` (chapter 28, "Material variants").

### Lighting flags

`light_direction` and `light_direction_on` take an optional cutoff after the attenuation output.
Pass the fourth component of `cluster_blend` when shading a light from the cluster list. The
first three components hold the diffuse fold. The default cutoff of zero gives the whole direct
light for a call outside the cluster loop (chapter 15, "Light fold").

What a variant fixes reaches the lighting library as a generic argument, never as a function argument. Slang keeps a
function's parameter a parameter in every target's text, so a flag handed over as one left both halves in each program,
and a GL driver, which inlines every call, compiled them both: `fsLit<36712576>` blends no probes and held the probe
loop, and a variant without `kLitShadows` held every shadow function. A flag that also has a half decided per draw keeps
that half as an argument behind the constant (`Shadowed && shadows`), so each function has one body. The kernel is the
variant's shadow filter 0 or 1, -1 for the light's own filter in a specialised variant and -2 elsewhere.

The functions of `renderer/lighting.slang` and `renderer/skin.slang` that take such arguments, for a shader outside the
engine that calls them. The arguments between the brackets are compile-time constants; every other argument stands as it did:

| Earlier call | Call |
|---|---|
| `shade_main_light<KEPT>(s, pixel, depth, layers, shadows, kernel, have, main)` | `shade_main_light<KEPT, Shadowed, Kernel>(s, pixel, depth, layers, shadows, have, main)` |
| `shade_additional_lights(s, pixel, depth, layers, shadows, kernel, have, main)` | `shade_additional_lights<Shadowed, Kernel>(s, pixel, depth, layers, shadows, have, main)` |
| `global_illumination_reduced(s, flags, pixel, depth, probe, baked, reflections, clear_coat, blending)` | `global_illumination_reduced<Reflections, ClearCoat, Blending>(s, flags, pixel, depth, probe, baked)` |
| `glossy_environment_reflection_selected(r, position, roughness, pixel, depth, probe, blending, sky)` | `glossy_environment_reflection_selected<Blending>(r, position, roughness, pixel, depth, probe, sky, beside)`, `beside` in and out: the light of an unknown surface near the point, then with the probes' light on the share they cover |
| `glossy_reflections(s, r, sky, pixel, depth, probe, blending, coat, base, over)` | `glossy_reflections<Blending, Coat>(s, irradiance, r, sky, pixel, depth, probe, coat, occluded, base, over)`, both reflections under the screen's occlusion already where `occluded` |
| `directional_shadow(light, s, kernel)` | `directional_shadow<Kernel>(light, s)` |
| `shadow_directional(light, position, normal, kernel)` | `shadow_directional<Kernel>(light, position, normal)` |
| `shadow_directional_on(light, position, normal, plane, kernel)` | `shadow_directional_on<Kernel>(light, position, normal, plane)` |
| `shadow_punctual(light, position, normal, kernel)` | `shadow_punctual<Kernel>(light, position, normal)` |
| `shadow_punctual_on(light, position, normal, plane, kernel)` | `shadow_punctual_on<Kernel>(light, position, normal, plane)` |
| `shade_translucency(..., coherence, main_only, have, main)` | `shade_translucency<Shadowed, MainOnly>(..., coherence, have, main)` |
| `skin_shade_main_light<SPLIT>`, `skin_shade_additional_lights<SPLIT>`, each with `shadows, kernel` | `<SPLIT, Shadowed, Kernel>`, with `shadows` |
| `skin_global_illumination_reduced<SPLIT>` with `reflections, blending` | `<SPLIT, Reflections, Blending>` |

A shader that decides nothing at compile time passes `true` for `Shadowed`, `Reflections`, `ClearCoat`, `Coat` and
`Blending`, `false` for `MainOnly` and -2 for `Kernel`. The `sg_` functions of a shader graph's Custom Function nodes (chapter 21) take no such argument, and a stored
graph compiles as it is.

After inlining, GLSL ES, `glsl_shape.hpp`, 2026-12-24:

| Fragment | Lines before | Lines | Texture reads before | Texture reads |
|---|---|---|---|---|
| Lit, every path (`fsMain`) | 10,129 | 8,451 | 970 | 762 |
| Lit, plain low tier (`fsLit<36712576>`) | 8,086 | 7,507 | 779 | 727 |
| the same without shadows (`fsLit<36708480>`) | 8,078 | 2,653 | 779 | 169 |
| the same without reflections (`fsLit<36704384>`) | 8,086 | 6,781 | 779 | 640 |
| skin without shadows (`fsLit<36741248>`) | 8,596 | 3,195 | 818 | 208 |
| far proxy without shadows (`fsHlod<36708352>`) | 7,784 | 2,359 | 766 | 156 |
| impostor without shadows (`fsImpostor<34611200>`) | 17,314 | 3,302 | 1,411 | 157 |
| decal, filter 1 (`fsScreenSpace<2>`) | 10,160 | 9,581 | 1,013 | 961 |

The SPIR-V of the library is the same size but for two decal entries of the low profile, 24 bytes each: its optimiser had
folded the flags, so this shortens the program link of a GL device and not a Vulkan pipeline.

`shaders.gles` `a_fragment_holds_only_the_lighting_its_variant_names` pins it for Lit, skin, far
proxies, impostors and decals: the text of a variant names no function of the lighting its bits leave out.

## Cache-only builds

A build with `-DJAGE_SHADER_COMPILER=OFF` carries neither Slang nor SPIRV-Cross (console targets,
which cannot run them; chapter 01, "External platforms"). The choice is also made per executable: `jage_shaders` holds
the cache, the key and the request bookkeeping (`src/compiler.cpp`), and a miss goes to one of two backends behind
`src/backend.hpp`, `jage_shaders_slang` (Slang, SPIRV-Cross, the uniformity pass) or `jage_shaders_none`. An
executable with the target property `JAGE_SHADER_CACHE_ONLY` set links the second and so no compiler library at
all; the runtime player that `jage build` ships is one (chapter 28, "Precompiled shaders"), and so is
`jage_shaders_precompiled_tests`. A shipping player looks the derivation key up in
its signed request index ("The request index"); a development build computes it from the sources it ships. Both read entries a host
with Slang wrote; `slang_version()` is then the pinned release from CMake, which is part of the key.
A miss fails with a diagnostic naming the key and records the request as one line in
`missing.txt` in the cache directory (`missing_requests_file()`, `request_line()`). The file
accumulates across processes: every new miss merges the lines on disk (earlier runs and processes
recording at the same time) before the whole file is swapped in, and each request appears once. Paths under the engine library are written as `lib:<path>`, paths under the dependency root ("Dependency root") as `dep:<path>` and paths
under the project root (`set_project_root`, a game's own shaders and renderer features) as
`project:<path>`, so a request recorded on a device resolves against the host's library and the
host's checkout of the project. Opening the project as `.` also writes `project:` for relative sources
and search folders. For a path outside both trees, supply a mapping such as
`--map /device/shared=/work/shared`. The prefix must match a whole path component.
A linked library still records `lib:` when a request uses its resolved path.
For generated files outside both trees, map the cache folders even on the recording machine.
For example, with the same cache at `/work/cache`, pass
`--map /work/cache/shadergraph=/work/cache/shadergraph --map /work/cache/vfx=/work/cache/vfx`.
The build counts a missing request once across call sites, even before mapping its paths.

`parse_request_line` checks the source and every search folder before compilation. Each needs
`lib:`, `project:` with a project open, or a registered mapping. The part under that root goes
through `ResolvedRoot::inside` (chapter 04). A search folder can name the root itself with `.`.
An absolute suffix, a link out, a climb above the root or an unmapped path makes the whole
line fail with `FAIL unreadable request`. A command's `--map` entries expire when it returns.
`shaders.compile` and `shaders.platform` cover these rules and the working-directory round trip.

On the host, `jage shader-precompile <missing.txt> --cache <dir>
[--platform-library <profile>=<dir>] [--project <dir>] [--map <recorded prefix>=<host dir>]`
compiles every line into that cache directory and prints the keys (the key hashes source texts, not
paths, so the host's copies of the files produce the device's keys; a `debug_info` request is the
exception and is refused on the device, above); a platform's own offline step
then turns the entries into its binaries under the same keys.
`shaders::answers` tells whether this program can answer a request: it links Slang, or its pack holds
the entry. A start asks it before programs made ahead that not every game needs. It reads no conclusion
from a missing request index, which a development build never has. Asking records no miss and calls no
handler (`shaders.precompiled`).

A request for an undeclared entry has its own diagnostic. With sources, `compile` checks the file and
its `#include` and `__include` files. In an indexed player, `declares_entry` consults the signed
declaration digests made at build time. For a known source both paths answer
`entry point 'vsMain' (vertex) does not exist in scene_copy.slang, requested by material_passes.cpp:136`
in both builds. `CompileRequest::site` carries the requesting call site (`site_of(std::source_location)`;
the renderer, UI, splash and RHI build helpers fill it), the request is never written to `missing.txt`,
and `missing_entry_requests()` counts the refusals, so a test pins that a code path asks only for entries
that exist (`renderer.shaderentries`). The site is the eleventh field of a request line and the Slang warning
numbers the request turns off the twelfth (`disabled_warnings`, `;` between them: the generated shader graphs'
30081 and 15205, which the key hashes, so a line without them compiled under another key; older lines without
either field still read), so `jage shader-precompile` names the site too: a line whose entry does not exist is reported as
`FAIL <file> <entry>: entry point ... does not exist in <file>, requested by <site>` and the command exits
non-zero while the other lines are still compiled (`shaders.precompile_missing_entry`). A file that pastes
tokens with `##` may build entry names the scan cannot see and counts as declaring every entry.
Full-screen programs (`Renderer::fullscreen_program`) use the file's own `vsMain` only when it declares one
and the shared `fullscreen_vs.slang` otherwise.
The uniformity pass and `spirv_to_metal` are not part of a cache-only build (`ok` false, a
diagnostic); cache entries carry their findings, so the profile's rule still applies on a hit.
An entry also keeps the compiler's warnings of its compile (`CompileResult::compiler_warnings`, in the entry after its
four counts), and a hit gives them back as its `diagnostics`, followed by the profile's findings as on the miss, so a
probe or test that checks diagnostics sees the same text whether the cache held the entry or not (test
`compile.a_cached_entry_gives_the_warnings_of_its_compile`). Before, a hit carried no warning: E15205 of an undefined
`#if` name showed only on a miss, and `water/water_shaders_low_profile` failed with an empty cache and passed with a
filled one. The warnings name each file the key read below its deepest search folder (`ocean.slang:40:5`,
not the machine's path), on the miss as on the hit, so an entry's bytes do not depend on where the tree lies. The
entry's magic changed with that field: an entry of the form before is no entry and is compiled again, never read
without its warnings.
`compiler_available()` tells the two builds apart. A program that links Slang answers as one without it after
`withhold_compiler()`: `jage-dev play-built` calls it before the player starts, because a built game ships no shader
source and a compiler works out each key from the source.

### The request index

`make_request_index` writes a drawing client's request table. The `SFRQ0002` header precedes a little-endian 64-bit row count, then sorted pairs of a request digest (the first 16 bytes of its SHA-256) and a little-endian 64-bit compiled key. Another little-endian 64-bit count and sorted 64-bit FNV-1a digests of the source and base entry name follow for `declares_entry`. The player reads the table before its first picture, so its rows are short: 24 bytes a request and 8 bytes a name. The build refuses source and search paths outside the library, dependency, cache and project roots. A malformed index fails lookup and reports the file and cause once per mount. Changing the precompiled directory drops the table, including when a new game mounts at the same path.

The build records the possible entry names in each indexed source and its included files, including names with no compiled variant: the word before a `(` or `<` that stands behind a type, so a function that is only called is none. A source marker distinguishes an unknown file from a known file with an absent entry. Token pasting allows any name for that source. An unknown file or a declared entry with an unbuilt variant reports a pack miss. A name absent from a known source increments `missing_entry_requests()` and reports the site without writing to `missing.txt`.

The digest covers the source relative to the engine library, dependency root, generated cache or project, the specialised entry, stage, target, resolved profile, debug and optimisation flags, Metal fragment quad guard, defines, ordered search paths and disabled warnings. The call site is diagnostic. Two requests that compile to one key share its binary. The same request mapping to two different keys fails the build. Test `shaders.precompiled` moves the library and generated cache, varies the request fields, removes an indexed binary and truncates the table.

Four hooks serve a build's shader pack (chapter 28):

- `set_precompiled_directory(dir)`: a folder of entries under the same `<key>.bin` names; the player points it at
  `cache/shaders` of the mounted content, which the pack fills. A program with the compiler reads it before the
  cache; a program without the compiler reads it alone: an entry of the cache folder never answers for the pack, so
  no file of a user-writable folder decides what a signed game draws, and a cache that `jage play` filled hides no
  gap of the pack. `missing.txt` keeps its place in the cache folder. An entry may also be a failed one
  (`failed_entry`, a magic of its own and the diagnostics): the request then fails with them and is no miss. On macOS the code of
  a pack's Metal entry is a compiled Metal library, which the device loads without compiling (chapter 28, "Metal libraries").

The Metal shading language version is pinned to 3.2, in a development run as in a built game: `MetalDevice::create_shader` compiles text with `MTLLanguageVersion3_2` and `jage build` compiles libraries with `-std=metal3.2` (chapter 08, "Shader objects"). 3.2 is the newest version macOS 15.0 has, the minimum system a built player names in its `Info.plist`, and a library compiled for a newer version does not load there; before the pin a development run compiled with the newest version of the machine it ran on (4.1 on macOS 27), so a shader could use what no shipped game can. A shader that needs a newer version (a feature of Metal 4, or Slang emitting one) fails in `jage play` at its first use with "create_shader: Metal compile of the shader <name> <entry> (key ...) failed: <Metal's message>", which names the line and the feature, and the same text fails `jage build` at the library compile with the compiler's first lines ("the Metal library of <file> <entry>: the Metal compiler failed ..."). Raising the pin goes with raising the engine's minimum macOS.
- `JAGE_SHADER_CACHE`: an environment variable naming the cache folder instead of the user cache: `jage build`
  points its census at the build's own cache, and its check gives the built player an empty one for `missing.txt`.
- `set_request_log(file)`: every request `compile` answers is appended once as `<key>\t<ok|failed|missing>\t<request line>`;
  `jage play --shader-requests <file>` sets it for the census.
- `set_miss_handler(fn, user)` and `cache_misses()`: every miss counts and sets `CompileResult::missing`; the first
  miss of a key writes the Error, the `missing.txt` line and calls the handler with the request line, a repeated
  one does none of the three. A development player ends in the handler (chapter 26).

`shaders.precompiled` pins them in an executable without the compiler: a miss names the file, the entry and the key,
calls the handler and lands in `missing.txt` and the log; an entry in the cache folder does not answer and the
second miss of the key is counted without another report; the pack's entry answers; a failed entry is no miss.

## Compiled canvas sets

A program that draws nothing but the UI toolkit's canvas ships without the shader compiler: it sets
`JAGE_SHADER_CACHE_ONLY` and reads its canvas shaders from a compiled canvas set that the engine's build tool wrote at build time.

- `jage-shaderc` (`engine/shaders/tool/shaderc.cpp`) links `jage_ui_canvas_requests`, the canvas's request table
  (`ui::canvas_requests`, chapter 13 "Canvas shaders"), which brings `jage::shaders` with the Slang backend, and nothing else of the
  engine; a build with `JAGE_SHADER_COMPILER` whose programs run on the build host has it, a cross build has none.
  `jage-shaderc canvas --target <target>... --library <dir> --out <dir> [--cache <dir>]` compiles every request of the table for
  each target through the cache, writes each as `<dir>/<key>.bin` (`compiled_entry`, the form of a game's pack) and copies the
  `.slang` files of the folders the requests read (the source's folder, the search folders and the library's top folder) into
  `<dir>/library/` under the same folder names. `--library` names the shader library the keys and the copy come from and is
  required: the tool lies in none of the layouts `engine_library_path` resolves from an executable, and `jage_precompiled_canvas`
  always passes the engine's `engine/shaders/library`. The copy takes whole folders and `.slang` files only, so a key that read a
  file of another suffix would miss in the program, which `ui.canvas_precompiled` reports. The tool first removes the entries and
  the library copy of an earlier run and nothing else of the folder, prints one line per entry (`<key> <target> <entry> <stage>`)
  and the totals, and a failed compile ends it with `FAIL <file> <entry> <target>: <diagnostics>` and exit 1.
- `jage_precompiled_canvas(<target> <out dir> [TARGETS <target>...])` (`cmake/JageToolShaders.cmake`, included by
  `engine/shaders`, so a project with the engine as its subproject has it) runs the tool into `<out dir>` before `<target>` builds,
  again whenever the tool or a `.slang` file of the library changes and when the set's `library/ui/canvas.slang` is gone (a set
  folder removed by hand), with its cache in `<target>_canvas_cache` of the calling folder's build tree; a relative `<out dir>`
  lies in that build tree too. The targets default to the graphics devices of the build's system: `metal` on Apple, `dxil` on
  Windows, `spirv`, `glsl-es` and `glsl-es-indexed` on Linux; the target property `JAGE_CANVAS_TARGETS` names them. Shipping the folder is the
  program's install rule.
- `dxil` needs DXC (section "DXC"). On macOS and Linux `jage_precompiled_canvas` with the `dxil` target makes the set depend on
  the target `jage_dxc`, which builds it first. On a Windows host whose configure found none (no Windows SDK) it stops configure
  with that reason and the fix: install
  the Windows SDK or set `JAGE_DXC_DIR`. A program that draws on D3D12 cannot start without the set, so it fails when it is
  configured, not when it starts. The engine's own tree keeps the configure warning of `cmake/JageSlang.cmake` there and does
  not register `ui.canvas_precompiled`, with a status line that says why.
- The program calls `shaders::set_engine_library_path("<set>/library")` and `shaders::set_precompiled_directory("<set>")` before
  its first `ui::CanvasRenderer`. The key hashes source texts (section "What the key follows"), so the library copy gives the keys
  the build wrote; the path set in code wins over `JAGE_SHADER_LIBRARY` and the executable's layout, and an empty one returns to
  them. A request the set lacks is a miss as in a game's player (section "Cache-only builds"): an Error naming the key and a line in
  `missing.txt`.
- Checking a set at start. The renderer's constructor alone proves only part of the set: it builds `vsFull` and `fsResolve` only
  for a target format that stores linear colour (`CanvasRenderer::stores_linear`). The complete check needs no device: `compile`
  of every request of `ui::canvas_requests(target)` for each of the set's targets answers with `ok` and `from_cache`. A miss writes
  `missing.txt` into `cache_directory()`, by default `shaders` in the engine's cache folder, with a line that ends "for jage
  shader-precompile", which is no advice for a tool program: the program sets `set_cache_directory` to a folder of its own and
  prints its own sentence with the set's path. A set whose folder is absent shows as "cannot read <set>/library/ui/canvas.slang",
  which names the library file, not the set, so the program checks that the set's folder and its `library/` exist first.
- An entry holds the code `compile` makes for its target: on Metal the shading language text, which the device compiles at its
  first create; the set has no Metal library step as a game's `jage build` has (chapter 28, "Metal libraries"), so the build host
  needs no Metal toolchain. The cost lies at the program's start: Metal compiles text in `create_shader`, cold for a copy at a new
  path (chapter 28, "Metal libraries": 92 game sources cost 18.2 s on one thread), and a program installed into a new folder per
  version can start cold after every update. The four canvas stages are not measured here; the tool's design names the
  measurement and the Metal library step that replaces the text where the cold start misses its target.
- The set is for the desktop rules (an empty `default_profile()`); a program that sets a profile asks under other keys.
- Determinism: an entry is named by its key and holds no path and no time, the library copy holds the sources' bytes, so the set is
  a function of the engine's shader sources. On macOS it is 4 entries and 25 library files; two builds from two source folders
  wrote the same bytes. The tool compiles the same table for `spirv` and `glsl-es` on a Mac, and `shaders.vulkan` and
  `shaders.gles` compile every library entry for those targets.

`ui.canvas_precompiled` pins it. Its `JAGE_SHADER_LIBRARY` names a folder that does not exist and only its `jage ui render` child
gets the real library, so the program's keys and those of its own tool run come from the paths set in code alone. Without a
device: the tool run a second time into another folder with an empty cache writes the same files with the same bytes as the
build, and the program, which reads only the set, compiles every request of the table for every target of the set from it,
without a miss and without `missing.txt`. With a native device it then draws `controls.uxml` from the set, and its pixels equal
those `jage ui render` draws with the compiler, byte for byte.

## Platform shader libraries

An external platform can bring its own Slang modules for one profile:
`set_platform_library(profile, dir)` adds the directory to the search path of every compile in that
profile and defines `JAGE_BINDLESS_PLATFORM_FETCH=1` (0 otherwise), and `rhi/bindless.slang` then
imports the platform's module `platform_bindless`. That module exports Slang's
`getDescriptorFromHandle` (the user-supplied descriptor fetch of Slang's `DescriptorHandle`, Slang
user guide, "Custom Descriptor Fetch") for the platform's handle format under a `__target_switch`
case of the target the platform's compiler takes, and it must keep a `default:` case that returns
`defaultGetDescriptorFromHandle(handle)`: the library is active for every compile of the profile,
and the uniformity check compiles each entry once more to SPIR-V with it, so the module has to
compile for SPIR-V as well. The handle tables, windows and
indices of the sections below stay exactly the same; only how one 8-byte table entry becomes a
texture, sampler or buffer changes. The texts of the directory's `.slang` files are part of the
derivation key. A console port's library lives in its NDA repository; the engine's test library
`engine/shaders/tests/platform_library` (Slang's custom-fetch example on the GLSL target) is what
`shaders.platform` checks: the emitted code changes, the key changes with the module text, and
removing the library restores the default code and key.

## Platform profiles

`CompileRequest::disabled_warnings` turns Slang warnings off by number for one compile (part of the derivation key); the generated shader graphs compile with 30081 off, the implicit float and bool conversions that custom function code relies on, and 15205 off, `#if` on a platform define a JAGE target leaves undefined (`JAGE_REVERSED_Z`), which reads zero (chapter 21).

`CompileRequest::profile` names the platform profile a shader compiles for; an empty name takes the
process default, which starts as the build's descriptor `SHADER_PROFILE` (chapter 01, so a port's build
compiles for its profile without a call; empty in the in-tree platforms) and which `set_default_profile`
changes, and an empty default means the desktop rules. Tests that override `set_default_profile` restore
the previous `default_profile()` on exit (never an empty string) so a build whose descriptor starts on
a non-empty profile keeps it for every later test in the process (`renderer.lit` and
`renderer.urpshadersgpu` `low_profile_tests_restore_the_previous_default_profile`). `profile_rules(profile)` returns what the profile changes:

| Profile | Bindless table | Non-uniform resource index |
|---|---|---|
| `low` | constant buffer, 64 KiB windows | error |
| `slots` | none: texture units by sampler type, records in textures ("Texture slots", "Records") | error |
| every other (`desktop`, `mobile`, empty) | storage buffer | warning |

The `slots` profile is the GL device's and pairs with the two GLSL ES targets only: a `glsl-es` or `glsl-es-indexed` request without a profile takes it, and either with another partner fails with "the target <target> compiles in the profile 'slots' and the profile 'slots' for the targets glsl-es and glsl-es-indexed only". It compiles the low-profile variants (`JAGE_PROFILE_LOW=1`) and limits every constant buffer and the push block to 16384 bytes (`ProfileRules::max_constant_buffer_bytes`, OpenGL ES's guaranteed `MAX_UNIFORM_BLOCK_SIZE`; checked on every compile and in `read_entry` like `max_constant_buffers`, the error names each buffer and its size).

Buffer limits: every profile allows 12 parameter-block buffers (constant and storage buffers
besides the push block and the bindless tables, `kMaxParameterBuffers`). A profile may add a limit
of constant buffers per stage (`ProfileRules::max_constant_buffers`, 0 for none; the engine's
profiles set none, a port sets its platform's in its platform data, `shader_limits`, chapter 04, which a compile reads; not part of the key and checked on every compile, a cache hit included, so an entry cached without the limit fails with it; `read_entry`, which a pipeline list's replay at startup uses, checks the same limits of the running profile and refuses such an entry before it reaches the device); a malformed limit fails every compile of the profile with an error naming it (`max_constant_buffers` not a whole number from 1 to 4294967295, `storage_textures` not `true` or `false`), never read as no limit (test `shaders.uniformity`), counting the push block and the
handle-table windows the stage declares (`bindless.slang`'s four: `gTextures`, `gTexturesCube`,
`gSamplers`, `gBuffers`; `bindless_array.slang` adds `gTexturesArray`, `bindless_volume.slang`
adds `gTextures3D`, `bindless_ms.slang` adds `gTexturesMS`); storage buffers do not count against it (`constant_buffer_excess`, an error
naming the buffers). Every profile also holds D3D12's
root signature budget per stage (`kRootSignatureDwords`, 64): the push block's DWORDs plus two per
parameter buffer and two per table view, an error naming the counts.

The rules are part of the derivation key (as the defines `JAGE_BINDLESS_CONSTANT_TABLE`,
`JAGE_BINDLESS_NATIVE_HANDLES`, `JAGE_PROFILE_LOW`, `JAGE_SHADOW_PENUMBRA`, `JAGE_BINDLESS_SLOTS` and `JAGE_RECORD_TEXTURES` the pipeline adds to every compile), so a
profile switch never returns another profile's artefact. `JAGE_PROFILE_LOW=1` in the low
profile selects the shaders' low-profile variants (chapter 15, "Low-profile variants"). `JAGE_SHADOW_PENUMBRA` is `ProfileRules::shadow_penumbra`, 0 in `low` and `slots`: the variable shadow penumbra compiles only where it is 1, and the renderer reads the same rule (chapter 15, "Shadow penumbra"). `JAGE_GLSL_ES_COMPUTE` is defined on every compile, 1 for a compute entry of either GLSL ES target and 0 elsewhere, and `JAGE_SLOT_INDEXED` likewise, 1 for every compile of `glsl-es-indexed` ("The indexed form"), so a shader's `#if` on either never meets an undefined name. The key also
carries the version of the reflection and of the uniformity pass. For the DXIL and HLSL targets a read-write storage buffer reflects as its `u` register plus `kDxilUavSlotOffset` (64), because D3D12 numbers `t` and `u` registers apart and the RHI names a buffer parameter by kind and slot; the D3D12 root signature subtracts it again (`shaders.compile` pins it with `vfx_particles.slang`, whose `csSimulate` has `t0` and `u0`).

## Shader arithmetic

The small coordinate, colour and index operations in the library use the units of the caller.
For example, a full-screen triangle takes the two low bits of the vertex index to put its corners
at (0, 0), (2, 0) and (0, 2) in texture space. This covers the unit square with one triangle and
leaves no shared edge across the picture. A box reduction gives each texel in the block the same
weight so a constant colour survives every level.

## Binding checks

The split-stage check binds two textures at register zero and combines a different texel from
each stage. A binding that leaks across stages changes the result. The textured quad reads the
texture through a material, while the storage read copies individual samples to a buffer so the
test can compare the handle, parameter and sampler paths one texel at a time.

## Bindless table

Shaders reach bindless resources only through `rhi/bindless.slang`: `bindless_texture(i)`,
`bindless_texture_cube(i)`, `bindless_sampler(i)`, `bindless_buffer(i)`, `sample_bindless`,
`sample_bindless_level` and `sample_bindless_grad` (the mip level and the anisotropy of a footprint
the caller computes: a read that takes no derivative of the rasteriser, manual 37, "The cascades'
mip level"), and for 2D texture arrays through `rhi/bindless_array.slang`:
`bindless_texture_array(i)`, `sample_bindless_array`, `sample_bindless_array_grad` and
`sample_bindless_array_level` (the third view of the texture table, `gTexturesArray`, in its own
module because every view a shader declares is a binding), and for 3D textures through
`rhi/bindless_volume.slang`: `bindless_texture_3d(i)`, `sample_bindless_3d`,
`sample_bindless_3d_grad` and `sample_bindless_3d_level` (the fourth view, `gTextures3D`, likewise its own module), and for
multisampled single-channel textures through `rhi/bindless_ms.slang`: `bindless_texture_ms(i)`, a
`Texture2DMS<float>` read with `Load(texel, sample)` (the fifth view, `gTexturesMS`, its own module;
the depth pyramid's `csFromSamples` reads the occlusion prepass through it, chapter 15); nothing indexes `gTextures` and the
other tables directly. Behind that API
the module reads the handle table in one of two ways:

- storage-buffer path: `gTextures` and the others are structured buffers of 8-byte handles, the
  whole table at once. The index is masked into the table's fixed size (`index & 65535` for the
  texture and buffer tables, `index & 8191` for the samplers; `kBindlessTableTextures`,
  `kBindlessTableBuffers` and `kBindlessTableSamplers`), so no read a shader can form leaves the
  buffer, also one the GPU's compiler hoists above the caller's test for an absent handle
  (chapter 08, "Vulkan capabilities and faults"). `vulkan`
  `every_handle_table_read_of_an_engine_entry_is_masked_into_its_table` compiles every engine entry
  for SPIR-V and checks every access chain into set 1 for the `OpBitwiseAnd` with its table's mask.
- constant-buffer path (the low profile): each table is a `ConstantBuffer` of 64 KiB holding a
  window of `kBindlessWindowHandles` (8192) handles; the index is masked to the window
  (`index & 8191`) and the RHI binds the window the command list selected (chapter 08). On Metal the
  window is a parameter block (an argument buffer in the constant address space) of resource-id
  structs, one buffer index per table (a `ConstantBuffer` window would make Slang give each of its
  8192 handles a buffer index of its own); on the heap targets
  (D3D12, Vulkan, a console backend) it is 4096 `uint4` elements, two handles each, so the window
  holds 8192 handles under the 16-byte array stride of HLSL and std140 constant buffers, and the
  shader builds the `DescriptorHandle` from the `uint2`.

Why a constant buffer: the design assumes that a handle read at a uniform index from a constant buffer goes through
the GPU's constant path, where a storage buffer read is a general memory load (no bench in the tree measures it). The tests compile the same shaders for both paths on Metal, SPIR-V and HLSL and render
the RHI reference set and the renderer test scene through the constant-buffer path on Metal against
the unchanged reference images.

## GLSL ES

The `glsl-es` target is the code of the OpenGL ES device (chapter 08, "OpenGL ES device"):

1. `compile` compiles the entry to SPIR-V 1.3 with the `slots` profile's defines (`JAGE_BINDLESS_SLOTS=1`, `JAGE_RECORD_TEXTURES=1`, `JAGE_VULKAN_BINDINGS=0`, `JAGE_PROFILE_LOW=1`) and the family's split (`JAGE_SLOT_SPLIT_2D` and its kin, "Texture slots"), at Slang's optimization level none: the optimising levels inline every ladder and record read into each entry, `lit.slang` `fsMain` grew to 1.9 MB of GLSL (2.8 MB at the default level), and with its 151 functions kept it is 146 KB, which the GL driver optimises itself.
2. `src/spirv_glsl.cpp`, the second SPIRV-Cross boundary, runs SPIRV-Cross's GLSL compiler with `es` true, version 300 (310 for compute, which also defines `JAGE_GLSL_ES_COMPUTE=1`), high float and int precision, zero for every variable and temporary the SPIR-V leaves without an initializer (`force_zero_initialized_variables`: an `out` argument or a local that a branch may leave unset is otherwise a driver's "used uninitialized" warning, which the GL device counts as a validation message; Mesa reports the water surface's `s`, `fs`, `punctual`, `fog_col` and `visible` and the ocean's `rest`; `floor` `the_programs_of_a_gl_frame_with_an_ocean_and_a_wake_compile_without_a_driver_warning`), `flip_vert_y`, `fixup_clipspace`, the push block as a uniform block and no `binding` layouts for graphics stages (OpenGL ES 3.00 has none; the device binds by name). For compute stages (`#version 310 es`), storage buffers and storage images receive dense 0-based `layout(binding = ...)` qualifiers per resource class (matching `glBindBufferRange` and `glBindImageTexture`, with mandatory ESSL 3.10 image format layout qualifiers on storage images), uniform blocks keep their Slang names for `glGetUniformBlockIndex`, and reflected bindings stay synchronized with the emitted declarations. The engine tables (`JageSlotMap`, `JageRecordMap` and the slot arrays) keep no `binding` layout and are reflected in set 1 at the device's slots, as in a graphics stage (item 4), so a dispatch reads its bindless textures through the slot map (`shaders.gles` `a_compute_entry_reads_its_bindless_textures_through_the_engine_tables`); a family's own sampler array is a parameter texture after the combined samplers. It builds a combined sampler from every image and sampler pair the module uses, a dummy sampler for a texture read with `Load`, and names it after the texture (a second pair of the same texture is `<texture>_<sampler>`). A uniform block's block name, the name GL sees, is the Slang variable's (`gCamera`, `gPush`, `JageSlotMap`), its instance name that plus `_v`. Varyings are named `jage_var_<location>` in both stages, since OpenGL ES 3.00 matches them by name. Slang's `SV_VertexID` and `SV_InstanceID` are `VertexIndex - BaseVertex` and `InstanceIndex - BaseInstance`, which OpenGL ES does not have; the GL device draws with a base vertex and a first instance of 0, so the boundary replaces the loads of both bases with the constant 0 before SPIRV-Cross and removes their variables, and `SV_JageInstance` is `SV_VulkanInstanceID` there (`gl_InstanceID`; chapter "Instance index"). A fragment stage's conservative depth mode (`SV_DepthGreaterEqual` and its kin) leaves the module, since OpenGL ES has no `GL_EXT_conservative_depth`, and a name GLSL ES 3.00 reserves that SPIRV-Cross lets through (`input`, `output`, `filter` and the rest of the specification's section 3.7) takes the suffix `_es`.
3. A graphics stage that still declares a storage block or an image fails here, naming them: a draw on GL reads records through textures ("Records").
4. The reflection gives the device what it needs without parsing text, every name as the text spells it (after the `_es` renames): per stage the uniform blocks with set, slot and size, one texture binding per combined sampler with the texture's slot and the sampler's slot (`Binding::sampler_slot`, `kNoSamplerSlot` for a fetch-only texture; the first pair of a texture keeps its name, every further one is `<texture>_<sampler>` or `<texture>_fetch`), the samplers, the vertex inputs and the fragment outputs (`CompileResult::outputs`: name, location, components). The engine tables carry the device's slots in set 1: `JageSlotMap` constant buffer 0, `JageRecordMap` constant buffer 1, `gSlots2D`, `gSlotsCube`, `gSlotsArray` and `gSlots3D` textures 0 to 3 with their array lengths as counts and as sizes, `gRecords` texture 4; `gPush` is the push block. The engine tables own their names: a resource outside set 1 that takes one (a family's storage buffer `gRecords`) fails with "the resource <name> of set <n> takes the name of an engine table", so its slot never turns into the table's; `vfx_particles.slang` names its record buffers `gParticleRecords` and `gParticleRecordsOut`. A record buffer is a storage buffer of set 0 at its record slot (0 to 10, `common.slang`), and set 0's buffers share one slot space on GL: a constant buffer takes the lowest slot no storage or record buffer holds, counted over every constant buffer the file and its imports declare, read by the entry or not, because the two stages of a GL program share the slots: `vsTerrain`, which reads no `gMaterial`, and `fsTerrain`, which does, both find `gCamera` at the same slot (`shaders.gles` `both_stages_of_a_program_find_a_constant_buffer_at_one_slot`; numbered among the read ones alone, the world terrain, the projected decals and the skybox read another block as their camera on every GL class, with no error). Two buffers at one slot fail with "the parameter buffers <a> and <b> share the slot <n> of set 0", and a buffer past slot 11 with "the parameter buffer <a> takes the slot <n> of set 0; a GL program has 12". A storage buffer of a compute probe that shares a file with record readers takes a slot past the records (`terrain_cdlod.slang`'s `gNormalsOut` at 11, `vfx_particles.slang`'s `gVertices` and `gWords` at 10 and 11). The cache keeps the sampler slots and the outputs in a section after the entry's other fields, written only where a binding takes a sampler slot or the stage has outputs, so every other target's entries keep their bytes; the key's `glsl-es:310 slots:9` retires the entries written before it (`slots:8` those whose constant buffers were numbered among the ones the entry reads, `slots:7` those written before a compute stage reflected the engine tables in set 1, so a dispatch read every bindless texture as white, `slots:6` those written before a record read chose its record texture once a record, "Records", `slots:5` those written before every local started at zero, `slots:4` those written before the windows of 16 handles, `slots:3` those written before the engine tables owned their names).
5. The derivation key hashes `glsl-es:310 slots:9`, as the Spirv target's hashes its layout version. A change of that string changes every GLSL ES derivation key, so a GL pipeline list (`cache/pipelines-gles.list`, which stores the shaders' derivation keys, chapter 08) and every stored program binary of an older build name entries that no longer exist: a build makes its list anew, and a device's first start after the update links every program from text once, as after any shader change.

A GL driver inlines every call of a program before its back end works on it, so the cost of a link follows the text after inlining, not its size. `engine/shaders/tests/glsl_shape.hpp` folds a text's function table from `main` (SPIRV-Cross prints a function as a line at column 0, `{`, its body and `}`; every call counts as one inlined copy of its callee, a loop once) and counts statement lines without brace-only lines, texture reads (`texture*` without `textureSize` and `textureQuery*`, `texelFetch*`), slot ladder copies (each `switch (slot_of(`) and record choices (each conditional on `JageRecordMap`). Counted on 2026-12-09 (the counts follow the text alone, not the machine) for the engine library's every-path entries, before and after the record form of "Records":

| Entry | Text bytes | Lines after inlining | Record choices | Slot ladder copies | Texture reads |
|---|---|---|---|---|---|
| `ground_splat.slang` `fsGroundSplat`, `slots:6` | 158,792 | 33,499 | 498 | 218 | 3,830 |
| `ground_splat.slang` `fsGroundSplat`, `slots:7` | 165,175 | 33,113 | 116 | 218 | 3,830 |
| `lit.slang` `fsMain`, `slots:6` | 154,377 | 32,198 | 471 | 202 | 3,568 |
| `lit.slang` `fsMain`, `slots:7` | 160,730 | 31,837 | 89 | 202 | 3,568 |
| `lit.slang` `vsMain`, `slots:6` | 17,566 | 562 | 16 | 0 | 32 |
| `lit.slang` `vsMain`, `slots:7` | 17,687 | 546 | 16 | 0 | 32 |

The bytes of the `slots:7` rows here and of the `glsl-es` rows below are those of 2026-12-11: the camera block's four light shafts fields and the fog sites' branch the slot form never takes add 838, 841 and 100 bytes; the slot form carries no read of the volume (chapter 38, "Light shafts"), and the other columns are the dated counts. The texel fetches stay; what goes is the map read and the two-way choice per 16-byte word. `vsMain` reads its instance words through `record_load4` and keeps its count. The ladders stay as well: GLSL ES 3.00 indexes a sampler array with a constant only ("Texture slots"); the indexed form below keeps the 2D gradient read's alone.

Counted again on 2026-12-10, before and after a probe record is read once per probe (`ProbeRef`, "Records") and `shade_lit`'s model test is written on the variant in place (below), with `fsLit<36712576>`, the plain Lit material in the low tier (Lit, shadows, reflections, the reduced path, the ambient probe per vertex, shadow filter 1), the fragment a GL device links for it:

| Entry | Text bytes | Lines after inlining | Record choices | Slot ladder copies | Texture reads |
|---|---|---|---|---|---|
| `ground_splat.slang` `fsGroundSplat`, before | 164,463 | 33,113 | 116 | 218 | 3,830 |
| `ground_splat.slang` `fsGroundSplat`, after | 163,812 | 33,062 | 116 | 218 | 3,830 |
| `lit.slang` `fsMain`, before | 160,015 | 31,839 | 89 | 202 | 3,568 |
| `lit.slang` `fsMain`, after | 159,402 | 31,788 | 89 | 202 | 3,568 |
| `lit.slang` `fsLit<36712576>`, before | 125,425 | 20,606 | 52 | 112 | 2,218 |
| `lit.slang` `fsLit<36712576>`, after | 123,166 | 16,672 | 38 | 108 | 1,858 |
| `lit.slang` `fsLit<36701184>` (an Unlit material, low tier), before | 125,211 | 20,598 | 52 | 112 | 2,218 |
| `lit.slang` `fsLit<36701184>`, after | 37,039 | 747 | 0 | 3 | 39 |

A test of a variant's bits is written on `V` in place, as `(V & kLitDebug) != 0u` is: Slang folds a test on the entry's constant at every optimization level, but not the answer of a function that takes the bit as an argument, which it does not inline. `shade_lit` asked `lit_model<V>(bit, ...)` for its four lighting models, so every `fsLit<V>` held the Unlit, Baked Lit, Simple Lit and Lit paths and three fog tails, in the slots form and in the Metal text alike; with the test as the macro `LIT_MODEL(V, bit, following, flags, flag)` a variant holds its own model's paths and one fog tail.

Counted again on 2026-12-10 once a shadow-view record is read once per level and a level's two shadow views are one body (manual 15, "Shadow levels"):

| Entry | Text bytes | Lines after inlining | Record choices | Slot ladder copies | Texture reads |
|---|---|---|---|---|---|
| `ground_splat.slang` `fsGroundSplat` | 165,126 | 25,100 | 95 | 170 | 2,870 |
| `ground_splat.slang` `fsGroundSplatLit<34615424>` (the ground, low tier) | 131,442 | 12,935 | 68 | 92 | 1,528 |
| `lit.slang` `fsMain` | 160,681 | 23,826 | 68 | 154 | 2,608 |
| `lit.slang` `fsLit<36712576>` | 124,334 | 11,489 | 25 | 76 | 1,234 |

Counted again on 2026-12-10 once the base lobe's and the clear coat's glossy reflection are one body (`glossy_reflections`, manual 15, "Low-profile lit path"):

| Entry | Text bytes | Lines after inlining | Record choices | Slot ladder copies | Texture reads |
|---|---|---|---|---|---|
| `ground_splat.slang` `fsGroundSplat` | 165,092 | 23,708 | 91 | 160 | 2,692 |
| `ground_splat.slang` `fsGroundSplatLit<34615424>` (the ground, low tier) | 132,111 | 11,559 | 64 | 82 | 1,350 |
| `lit.slang` `fsMain` | 160,679 | 22,434 | 64 | 144 | 2,430 |
| `lit.slang` `fsLit<36712576>` | 125,003 | 10,113 | 21 | 66 | 1,056 |

Counted again on 2026-12-10 once no play entry holds a debug view (`kLitEveryPath` without `kLitDebug`, the views in Debug entries and variants of their own, chapter 15, "Debug views"); the specialised entries a play frame draws (`fsLit<36712576>`, its Pixel form with `JAGE_SHADOW_PACKED=1`, the Unlit and Baked Lit variants, `fsGroundSplatLit<34615424>`) are the bytes of the table above. The rows below are the count of 2026-12-12, with the light shafts fields, the scene clipmap's direct light and plain terrain masks of main 17d66bcdd:

| Entry | Text bytes | Lines after inlining | Record choices | Slot ladder copies | Texture reads |
|---|---|---|---|---|---|
| `ground_splat.slang` `fsGroundSplat` | 143,858 | 11,256 | 60 | 81 | 1,281 |
| `lit.slang` `fsMain` | 139,471 | 9,982 | 33 | 65 | 1,019 |
| `particles.slang` `fsMain` (23,160 lines, 65, 143 with the views) | 153,001 | 10,724 | 34 | 64 | 1,062 |
| `terrain_cdlod.slang` `fsTerrain` (18,714 lines, 71, 145 with the views) | 139,330 | 7,826 | 40 | 66 | 686 |

The bytes of this table and of the table of "The indexed form" are counted again with `glsl_shape.hpp` on 2026-12-12: the shadow filter's block read `shadow_block4` (chapter 15, "Shadow filter reads") is 3 bytes shorter in each entry than the name it replaced; the other columns are unchanged.

`shaders.compile` `no_play_entry_carries_a_debug_view` compiles every fragment entry of the library for Metal once more (a generic entry with every bit but `kLitDebug`) and the Debug entries and the four generic entries with every bit: 179 play entries and 9 debug forms, about 42 s on the M5 Pro Mac mini (the suite 54 s, 12 s before the case).

`shaders.gles` `the_lit_fragment_stays_within_its_shape_budget` holds `fsMain`, `fsLit<36712576>` and the low-tier skin variant `fsLit<36745344>` (`kLitSkin = 1 << 15`, outside `kLitEveryPath`) at most 5 percent above these counts (`fsMain` 8,873 lines, 34 record choices, 50 ladder copies; `fsLit<36712576>` 7,882, 14 and 49; `fsLit<36745344>` 8,452, 14 and 52; indexed `fsLit<36745344>` 5,684 lines and 113 texture reads; 5 percent above the counts of 2026-12-24, after the flags of a variant fold, "Lighting flags": 8,451 lines, 33 and 48; 7,507, 14 and 47; 8,050, 14 and 50; 5,414 and 108), and a version of SPIRV-Cross that prints another layout fails it by name. `the_lit_fragment_holds_each_reader_once` counts inlined copies with the helper's `glsl_copies(text, function, arguments, entry)`: the copies, in the fold from the entry, of every function of that name (or SPIRV-Cross's `<name>_<digits>` for a second function of a name) with that argument count, so the overloads of `mix_fog` stay apart. In `fsLit<36712576>` `mix_fog` with 3 arguments is inlined once (3 times before), `probe_record` once (18 before), `glossy_environment_reflection_selected` once (twice before), `shadow_record` 4 times (20, then 7 before the fills took the main light's one shadow read), `shadow_view` with 8 arguments twice (5, then 3) and `shadow_directional_on`, the main light's directional shadow, once (twice while the fills read it a second time); `fsLit<36745344>` keeps the same counts (`mix_fog` 1, `probe_record` 1, `glossy_environment_reflection_selected` 1, `shadow_record` 4, `shadow_view` 2, `shadow_directional_on` 1); in the Unlit variant `mix_fog` once and `shade_main_light`, `shade_additional_lights`, `global_illumination_reduced` and `shadow_directional_on` not at all. A function the case expects that the text lacks fails it with "the text has no function <name> with <n> arguments", so a renamed reader cannot pass.

`shaders.gles` holds it: every entry of the engine library compiles in the profile or stands in the suite's table of entries without a GL form with its reason (a row names a whole file, its compute entries or one entry) (the compute families that write buffers or have a fragment form, the storage texture and compute tests of the RHI, the occlusion, scene clipmap and light shafts passes the GL classes turn off); a row that names no entry, or a graphics entry that compiles although its row says it cannot, fails too; a listed compute entry may compile, and its text is not held to the rules below, which no GL class runs. On 2026-12-04, before the vertex-capture forms of the skinning and particle expansion (e050d44a0, 6d686b08f), 227 of the 276 entries compiled, 5.8 MB of GLSL ES (4.9 MB of desktop GLSL for all 276), and 49 stood in the table. Each text starts with `#version 300 es` (`310 es` for compute), declares no storage block or image in a graphics stage, calls none of the functions ES 3.10 added there (`textureGather`, `bitCount`, `findMSB`, `findLSB`, the bit-field ones), keeps the push block size of the low profile's SPIR-V (a compute text whose entry never reads the push block declares none and reflects none, as `renderer.floor` holds every compute reflection to its text; the GL device then pushes nothing: `terrain_cdlod.slang`'s `csTerrainNormals`, 48 bytes in SPIR-V) and reads at most 14 slot units; where `glslangValidator` is on the path (the nightly's Linux matrix installs `glslang-tools`: a test tool, never shipped) every text passes it as GLSL ES, and on a host without it the suite says so; the Linux night also sets `JAGE_REQUIRE_GLSLANG=1`, under which a missing validator fails the suite instead. The uniformity fixture `uniformity/per_pixel.slang` fails for `glsl-es`, and the suite pins the split, the pairing of target and profile, the 16384-byte limit and the names of the interface.

The three compute entries of `renderer/light_shafts.slang`, `csJageCloudVisibility`, `csShafts` and `csShaftsSmooth`, share a 128-byte push block and 8 x 8 groups. `shaders.vulkan` checks them, and that the cloud march's `CloudParams` has the CPU's 1792 bytes, on the SPIR-V, Metal, HLSL and GLSL targets. The slot form of `renderer/jage_shafts.slang` omits the atlas lookup in the cloud march and the fog.

### The indexed form

`glsl-es-indexed` is the GL device's second form, for a driver whose language indexes a sampler array with a dynamically uniform expression: The OpenGL ES Shading Language 3.20, section 4.1.7 "Opaque Types" (aggregated into arrays, opaque types "can only be indexed with a dynamically uniform integral expression"; dynamically uniform is defined in its section 3.9.2), and the Khronos extension `EXT_gpu_shader5`, which makes the same change to GLSL ES 3.10. GLSL ES 3.00 allows a constant integral expression only. Which form a device takes, and which head it hands its driver, is the GL device's (chapter 08, "OpenGL ES device").

1. The pipeline is the one above: the same SPIR-V 1.3 in the `slots` profile, the same split, the same uniformity pass on the table form, the same SPIRV-Cross options at version 300 (310 for compute). Only the define `JAGE_SLOT_INDEXED=1` differs (0 on every other compile), which selects the indexed bodies of `rhi/slot_ladder.slang` and `rhi/records.slang` ("Texture slots", "Records").
2. After SPIRV-Cross, `spirv_to_glsl_es` with `indexed_slots` replaces the text's first line, `#version 300 es` or `#version 310 es`, with the stored head `kIndexedHead310`, `#version 310 es` and `#extension GL_EXT_gpu_shader5 : require` (`jage/shaders/compiler.hpp`); a text that starts with another line fails the compile with "the GLSL ES text does not start with its version line". `kIndexedHead320`, `#version 320 es`, is the head a device of OpenGL ES 3.2 hands the driver in place of those two lines, the body unchanged. The body is made at 300 and not at 310 because SPIRV-Cross 1.4.363.0 changes a 310 body beyond the readers (binding and location layouts, `mix` on a boolean vector, control-flow hints, interface blocks); a 300 body is valid GLSL ES 3.10 and 3.20, so the two forms' texts differ in the slot and record readers and the head only. SPIRV-Cross prints an access chain into a sampler array with a variable index as `texture(gSlots2D[jage_o], uv)` at version 300 and raises nothing, which `shaders.gles` pins. Its own keyword list, which it applies at every version, already renames `precise` and `atomic_uint`.
3. The reflection, the varyings, the declarations, `slot_of`, the gather and every other line are those of the `glsl-es` text: the device binds a program of either form with the same code.
4. The key hashes `glsl-es:310 slots:9` as the `glsl-es` key does and, for the indexed form, `indexed:4 head:310+gpu_shader5` (`key_inputs` lists it as `glsl-es-indexed`); the target id and the define already separate an entry from its twin, and the string is what a change of the indexed readers or of the head bumps. A cache entry stores no target, so its format is the same.
5. The form has no ladder: every slot and record read indexes its array. Mesa's llvmpipe (25.2.8 with LLVM 20.1.2, the Linux GL container of chapter 08) compiles a read of a sampler array at a variable unit as a switch over the stage's units, and each case calls a per-unit function it caches under a name without the texture type, so the first read of a program fixes the function every later read of another type at that unit takes. On `gl32` that crashed llvmpipe's compiler on a 2D `textureGrad` beside a cube or 3D read (`environment_bake.slang` `fsSkyRaster`), read layer 0 for a 2D-array fetch after 2D fetches (the terrain's layers, `terrain.render.sample_at`) and quieted a signalling NaN pattern of a record word read in a vertex stage (`vfx.floor`), each found on 2026-12-10. The engine's driver list caps llvmpipe at `gl31` (chapter 08, "Driver list"), so the form is not drawn there and its `gl32` cases skip by name. Keeping the ladder in the form for every read llvmpipe fails, a 2D `texelFetch`, a 2D `textureGrad` and the record reads, was measured and not taken: the mixed form of the table below keeps 85 percent of the ladder form's texture reads. On the Pixel 8a (Mali-G715 MC7, OpenGL ES 3.2, the head `#version 320 es`) the form with no ladder drew the bytes of the ladder form on 2026-12-10 (a release build of the form at `d2ccd1f80`, on `gl32` and on `gl31`): GlProof's scene, 300 frames at a fixed 60 Hz at 1080 x 2400, the last frame's screenshots equal byte for byte, and the renderer's test scene at 320 x 180, fnv1a64 `080a975d08325a7c` on both classes, then 60 frames; that round is the proof of `gl32`. `each_indexed_read_draws_alone_on_gl32` (`rhi.gles`) draws each read of the form as a program of its own on `gl32` (`texture`, `textureLod`, `textureGrad` and `texture` with a bias on the 2D array, `textureSize`, `texelFetch` and a gather on it, a window texture, the cube, 2D-array and 3D arrays by `texture` and `textureLod`, the record textures' `texelFetch` from the own and the packed texture), each equal to the CPU's texel, and prints each read before its draw, so a driver that fails inside its compiler names the read. The form has no `textureGather`: a gather is four fetches here as in the `glsl-es` text.

Counted with `glsl_shape.hpp` on 2026-12-10 (the library of this commit; the bytes include the stored head, 40 more than the `#version 300 es` line):

| Entry | Form | Text bytes | Lines after inlining | Record choices | Slot ladder copies | Texture reads |
|---|---|---|---|---|---|---|
| `lit.slang` `fsMain` | `glsl-es` | 160,730 | 31,837 | 89 | 202 | 3,568 |
| `lit.slang` `fsMain` | `glsl-es-indexed` | 149,351 | 19,986 | 0 | 0 | 673 |
| `lit.slang` `fsMain` | mixed: `glsl-es-indexed` with the ladder for the 2D `textureGrad`, the 2D `texelFetch` and the record reads, not taken (item 5) | 154,746 | 27,861 | 89 | 157 | 3,028 |
| `ground_splat.slang` `fsGroundSplat` | `glsl-es` | 165,175 | 33,113 | 116 | 218 | 3,830 |
| `ground_splat.slang` `fsGroundSplat` | `glsl-es-indexed` | 153,921 | 20,573 | 0 | 0 | 716 |
| `lit.slang` `vsMain` | `glsl-es` | 17,687 | 546 | 16 | 0 | 32 |
| `lit.slang` `vsMain` | `glsl-es-indexed` | 17,527 | 498 | 0 | 0 | 16 |

The two `lit.slang` `fsMain` rows and the bytes of `fsGroundSplat` in `glsl-es` (in both tables) are the count of 2026-12-11, with the
scene clipmap's debug view 17 out of the lookup (126 and 129 bytes, two lines of `fsMain`); the other figures are the count of 2026-12-10.

Texture reads fall to 19 percent, lines to 63 and 62 percent; the mixed form keeps 85 percent of the reads and 88 percent of the lines of `fsMain` (measured on 2026-12-10 at `43ac57dae`, which was not taken). The compile of every other target is byte for byte what it was before the form: the library compiled for `metal`, `spirv`, `hlsl`, `glsl` and `glsl-es` into empty caches before and after gives the same bytes for every entry under new keys. In the library's 292 `glsl-es-indexed` texts every slot and record read indexes its array: no `switch` on `slot_of` and no slot read at a constant unit.

Counted again on 2026-12-10 once the lit library reads each probe and shadow-view record once, a Lit variant holds its own model's paths and no play entry holds a debug view (the tables of "GLSL ES" above), counted on 2026-12-12 on main 17d66bcdd; `vsMain` is the same bytes:

| Entry | Form | Text bytes | Lines after inlining | Record choices | Slot ladder copies | Texture reads |
|---|---|---|---|---|---|---|
| `lit.slang` `fsMain` | `glsl-es` | 139,471 | 9,982 | 33 | 65 | 1,019 |
| `lit.slang` `fsMain` | `glsl-es-indexed` | 129,042 | 6,677 | 0 | 0 | 152 |
| `ground_splat.slang` `fsGroundSplat` | `glsl-es` | 143,858 | 11,256 | 60 | 81 | 1,281 |
| `ground_splat.slang` `fsGroundSplat` | `glsl-es-indexed` | 133,410 | 7,262 | 0 | 0 | 195 |
| `lit.slang` `fsLit<36712576>` | `glsl-es` | 125,834 | 10,131 | 21 | 66 | 1,056 |
| `lit.slang` `fsLit<36712576>` | `glsl-es-indexed` | 115,409 | 6,468 | 0 | 0 | 165 |
| `lit.slang` `fsLit<36745344>` (skin Lit, low tier) | `glsl-es` | 137,657 | 10,664 | 21 | 69 | 1,095 |
| `lit.slang` `fsLit<36745344>` (skin Lit, low tier) | `glsl-es-indexed` | 127,235 | 6,887 | 0 | 0 | 168 |

`shaders.gles` holds the form: `an_indexed_slot_read_is_one_read_under_a_bound_test` (a 2D sample, fetch and size, a cube, an array and a 3D read, each one call at a variable index behind a test against its split's count, no `switch`), `every_engine_entry_with_a_glsl_es_form_has_an_indexed_form` (the same reflection for every entry with a GL form, the stored head and no other `#extension`, no `binding =` in a graphics stage, no ladder, and with `glslangValidator` every text valid under the stored head and under `kIndexedHead320`; `JAGE_REQUIRE_GLSLANG=1` makes a missing validator a failure), `the_ladder_form_keeps_its_text` (the `glsl-es` text starts with `#version 300 es` and measures 147,866 bytes for `fsMain`, 29,102 for `vsMain` and 152,179 for `fsGroundSplat`), `the_indexed_lit_fragment_stays_within_its_shape_budget` (at most 5 percent above 6,152 lines and 135 texture reads of 2026-12-24: 6,459 and 141, no ladder copy and no record choice), `an_indexed_record_is_read_from_one_indexed_texture`, `every_record_read_of_the_library_names_a_constant_slot` ("Records") and `a_per_pixel_index_fails_the_indexed_compile` (the uniformity fixture fails for `glsl-es-indexed` too, and both targets refuse another profile with their own name).

## Texture slots

GLSL ES 3.00 indexes a sampler array with a constant only, so the `slots` profile has no handle table: a draw reaches 16 texture units, 2 of them the record textures ("Records") and 14 split by sampler type, because one unit cannot serve two sampler types in a draw. A family states its split before its imports with up to four lines `#define JAGE_SLOTS_2D <n>`, `JAGE_SLOTS_CUBE`, `JAGE_SLOTS_ARRAY`, `JAGE_SLOTS_3D` (defaults 13, 1, 0, 0); the pipeline reads them from the entry's source text (`slot_split`), as it reads `JAGE_PRECISE_FLOAT`, and hands them to every module as `JAGE_SLOT_SPLIT_2D` and its kin (a module does not see the importing file's macros, and a define of the same name would be redefined). A split above 14 fails with "<file> <entry> declares <n> texture slots (2D, cube, array, 3D counts), the slots profile has 14 beside the 2 record textures". `rhi/bindless.slang` then declares `Sampler2D gSlots2D[n]` and `SamplerCube gSlotsCube[n]`, `bindless_array.slang` `gSlotsArray`, `bindless_volume.slang` `gSlots3D`, each with its ladder functions only with a count above 0, so a read of a type the split gives no units fails the compile instead of reading white: "<file> <entry> reads a texture array without units: declare #define JAGE_SLOTS_ARRAY <n> in the family's source" (and the same for 3D, cube and 2D textures). The families that read arrays or 3D textures declare them: `lit.slang` and `ground_splat.slang` 2D 13, array 1, cube 0 (the decal buffers, one 2D array on this profile, chapter 15, "The two techniques"; the family reads no cube); `impostor.slang` 2D 9, cube 1, array 4 (its normal, splat, mask and control arrays); `clouds.slang` 2D 12, cube 0, 3D 2 (the volumetric clouds' shape and detail noises, chapter 38, "The cloud model"); a volume needs `JAGE_SLOTS_3D 1` (`terrain_sample_probe.slang` 2D 6, array 6, cube 1, 3D 1); the world terrain 2D 9, array 4, cube 1 (`terrain_cdlod.slang` and the terrain-domain graphs: the slots' height and surface arrays, the layers' albedo array and the colour map are its four arrays, since the slots profile compiles the layer normals and masks out and the terrain builds neither array there, chapter 42, "Tiers"; a terrain-domain graph with one 3D texture takes 2D 8, array 4, cube 1, 3D 1, chapter 15, "Texture slots"; Terrain Lit, `terrain_lit.slang`, keeps 2D 8, array 5, cube 1: its four arrays are the layers' splat, normal and mask arrays and the control maps, its fifth the decal buffers in a DBuffer frame, and its 2D units hold the base map, its metallic map and the holes beside the forward pass's reads, 8 in all on the material layers scene; the sample's probe keeps 2D 6, array 6, cube 1, 3D 1); the vegetation GPU stage (`vegetation_stage.slang`) 2D 8, array 6, cube 0, the terrain surface's arrays its cells read. With its eight 2D units full and 14 units in all, the terrain has none for the clouds' shadow map, so `main_light_through` (`common.slang`) holds no read of it in this form and `cloud_shadow.slang` no reader: the main light keeps the weather's even dimming (chapter 38, "Cloud shadows"). The scene clipmap is off in the slots form (`clipmap_on()` false, the open sky's visibility): its three 3D textures would leave 10 2D units beside them, and the large-world game's largest material needs 9 2D units beside 4 pass reads, so the lit families keep 13 2D units (`lit.slang` gives its cube unit to the decal buffers' array).

The ordinal: `JageSlotMap` (272 entries of 4 bytes, `uint4 entries[68]`) holds per texture its ordinal within its own sampler type plus one: entries 0 to 255 for the global handles, entries 256 to 271 for the textures of the selected window (`slot_of`: a handle `h` below 256 reads entry `h`, a handle from 256 below `kBindlessTableTextures` entry `256 + (h & 15)`, and every larger one, `kInvalidBindless` among them, entry 272, which lies past the map and reads 0; a window of the GL device is 16 handles wide from 256, so it holds up to 16 material textures of any type, chapter 08, "OpenGL ES device"; every other profile keeps `h & 8191`). 0 means not given and reads white, `float4(1, 1, 1, 1)`, without a unit, so a type with one unit still has that unit to give. The device gives a type's units first to the pass's declared reads in declaration order (`use_resources`), then to the window's textures in entry order (the renderer keeps window 0 empty for the draws that read no window texture, chapter 15, "Texture windows"), and a type that runs out refuses the draw with an `rhi` error naming the pipeline, the pass or the material, the type and both counts, on the GL and the WebGPU device alike: a material is never read white silently (the large-world game's largest material has 9 textures, which the default split's 13 2D units hold beside 4 pass reads). The device derives each type's unit count from the reflected array length alone (chapter 08, "OpenGL ES device").

The ladders: `sample_bindless`, `sample_bindless_level`, `sample_bindless_grad` and the other readers of the modules are, in this profile, a `switch` over the ordinal with one case a unit (`rhi/slot_ladder.slang`, `JAGE_SLOT_LADDER` and its statement form `JAGE_SLOT_CALL`, macros that expand to exactly `n` cases for `n` units). The index is uniform per draw by the engine's rule, so the switch is uniform control flow and derivatives are defined. Under `JAGE_SLOT_INDEXED` (the `glsl-es-indexed` target, "The indexed form") the same two macros keep their names and arguments and read the array once: `o = v - 1` in unsigned arithmetic, the read of unit `o` when `o < n`, white otherwise. The results are equal: the ladder reads unit `v - 1` for `v` from 1 to `n` and white for every other `v`, and the indexed body reads unit `v - 1` exactly when `v - 1 < n` (an ordinal of 0 wraps to 4294967295 and reads white), with the same sampler, coordinates and read function, both in control flow on a per-draw uniform value; the bound test keeps an ordinal past the array from indexing out of range. `slot_size_2d` takes `JAGE_SLOT_CALL` in both forms. WGSL's form of both macros is an if chain instead of the switch ("WGSL on the software adapter" below). The sampler argument stays and is not read: a unit's sampler is set on the CPU (`Device::set_table_sampler`, chapter 08), and a texture read with a second sampler is read through a second index of it, which takes a unit of its own (`Device::bindless_alias_again`; Terrain Lit's layers carry that index in their sampler words, chapter 15, "Texture samplers", and a graph's Sampler State word names its list of (texture, twin) pairs, which `sg_paired` reads, chapter 21). The generator gives the material store the same split by type that the shader declares. A twin needs space in its texture's type, even if other types still have free units. A gather is four `texelFetch` of the bilinear footprint, clamped to the edge (GLSL ES 3.00 has no `textureGather`), and `bindless_lod` computes the level from the footprint's derivatives. The multisampled view has no form here.

WGSL (`wgsl`, WebGPU's form, chapter 08, "WebGPU device") compiles in the slots profile and in no other (`slots_only`; a request without a profile takes it): no browser takes an array of textures or samplers, so `JAGE_SLOT_SEPARATE` declares each unit as a texture and a sampler of their own, `gSlots2D0` and `gSlots2D0S` to `gSlots3D13S`, and the ladders read `JAGE_SLOT_UNIT(A, k)`, which is `A[k]` for the GL forms and here a `SlotUnit2D`, `SlotUnitCube`, `SlotUnitArray` or `SlotUnit3D` of the two whose methods are the combined sampler's (`Sample`, `SampleLevel`, `SampleGrad`, `SampleBias`, `Load`, `GetDimensions`; Slang 2026.19's WGSL reads a combined sampler's `Load` with the sampler as its coordinates). In group 1 the 2D units take bindings 16 + 2k (texture) and 17 + 2k (sampler), the cube units 48 + 2k, the array units 80 + 2k, the 3D units 112 + 2k, beside `JageSlotMap` at binding 0. The WGSL text is then repaired where Slang writes IO attributes WGSL refuses (`repair_wgsl_io`): a struct whose members repeat a `@location` (one Slang copies an entry's output into gets `@location(0)` on every member) loses its locations, and a member without `@location` (a builtin such as the position, a struct of copied inputs) loses its `@interpolate`; a vertex entry's inputs take their reflected locations, the parameter order the renderer's vertex layouts bind (`number_wgsl_vertex_inputs`; Slang 2026.19 numbers them apart, `TEXCOORD1` at location 1 and the inputs before it moved up one, so the test scene's page read the tangent as its normal and `uv1` as `uv0`; a count that differs from the reflection fails the compile; `shaders.gles`, `wgsl_vertex_inputs_sit_at_their_reflected_locations`); a fragment stage's text starts with `diagnostic(off, derivative_uniformity);`, so derivatives and implicit-level samples in non-uniform control flow compile as on the other targets (`lit.slang` `fsMain` samples inside a branch on a material flag); `kWgslVersion` names the form, the repair, the input locations and the directive in the target's key. Measured 2026-12-18 (Slang 2026.19, Chrome 159 with Tint on Linux x86-64): of the library's 353 entries Slang emits 338 in this form and Chrome took 329 of them before the directive, all 9 refusals being two classes the directive and the bound push block of the two external-image modules remove; the 15 entries Slang refused then read a texture array, a 3D texture or a multisampled texture through a family without units of that type or name an entry the module lacks. Since 2026-12-19 three of those families have a WGSL form: the vegetation stage declares its split (above); `terrain_sample.slang` reads its block, layer records and texels from `gTerrainSample` itself where `JAGE_RECORD_TEXTURES` is 0 (`terrain_sample_word`); and `depth_pyramid_build.slang` `csFromSamples` reads the multisampled depth from `gDepthSamples`, a texture the family declares in the slots profile, since no unit type is multisampled (the renderer binds it by name, `set_parameter_texture`, where the table profiles pass its bindless index). The four entries without one are rows of `kNoWgslForm` in `engine/shaders/tests/test_gles.cpp` with their reasons: `scene_clipmap_gather`, `scene_clipmap_probe` and `scene_clipmap_view` read the scene clipmap's 3D textures, and the clipmap is off on every slot device (`scene_clipmap_capable` asks for a binding other than `TextureSlots`), and `terrain_cdlod` `csTerrainSampleAt` stays out of the slots profile because a slot device answers the sample probe by its fragment form, `terrain_sample_probe.slang` (`read_sample_at`). WebGPU reads storage buffers in every stage, so `JAGE_RECORD_TEXTURES` is 0 and records stay structured buffers of group 0, and the push block is a uniform buffer there too (Slang gives `gPush` a binding of its own). The engine's tables count the units as engine bindings, not parameter textures (`engine_binding`). `textured.slang` `fsMain` comes out with 13 2D units and no array (`shaders.gles`, `wgsl_compiles_the_slots_form_with_each_unit_a_binding_and_storage_buffers`). WGSL has no conservative depth: under `JAGE_TARGET_WGSL` the impostor entries write `SV_Depth` where the other targets write `SV_DepthGreaterEqual` (the same value, without the early depth test it allows; `shaders.targets`, `wgsl_impostor_entries_write_plain_depth`), and a constant buffer may hold 65536 bytes there (`kWgslConstantBufferBytes`, WebGPU's guaranteed `maxUniformBufferBindingSize`) where the GL forms keep 16384. WGSL takes a workgroup barrier only in uniform control flow, where a value read from a read-write storage buffer or workgroup memory is never uniform: `scene_clipmap_trace.slang` `csTrace` runs all eight rounds with their barriers and does no work after the last, and `vfx_particles.slang` `csSortDistance` lets an idle group meet the barrier before it returns; both compute what they computed on every target.

On 2026-12-22, `jage shader-library --target wgsl --profile slots --build` compiled 356 of 362 entries; the resolve of the multisampled linear depth (`depth_resolve.slang`, `fsResolveLinearDepth`) has a WGSL form since: its pass binds the samples by name as `gDepthSamples`, as `depth_pyramid_build.slang` does, and the GL forms, which resolve in hardware, still have none. Four scene clipmap entries require a device with the clipmap enabled. The terrain sample probe uses its fragment form on slots in place of `csTerrainSampleAt`. All 38 requests of the WebGPU test scene compiled. The 3D slot wrapper passes both three-component derivatives to `SampleGrad`, with the sampler paired to that texture.

A build's census plays on the build host's device, which can draw passes the game's device never does. `library_source_for_target`
(`library_filter.hpp`) names the library files that have no form for a target: the engine library's list for that target
(`library_requests`) and the census's retargeting (chapter 28, "Precompiled shaders") both leave them out, so no build is refused for a
shader its game never asks for. For every slots target that is `weather/mist.slang`, which is empty in the slots profile, and
`weather/clouds_march.slang`, whose march these devices draw (chapter 38, "The march"). For WGSL it is
also the final gather (`renderer/jage_gi_capture.slang`, `renderer/jage_gi_trace.slang`), the traced reflections (`renderer/lit_history.slang`,
`renderer/reflections.slang`, `renderer/reflections_filter.slang`, `renderer/reflections_surface.slang`) and the native upscaler kernels in
`renderer/fsr3_*` and `renderer/upscaler_xess_inputs.slang`. A file added to a pass that slot devices skip is added there too;
`build.shader_census` `a_slots_pack_omits_the_mist_and_a_web_pack_the_traced_reflections` pins it.
The FSR input pass uses an atomic minimum that the shader compiler cannot translate for this target. Inlining the two
pyramid passes would also cost 416 and 624 texture reads per invocation against the browser budget of 350.
XeSS needs D3D12. The browser keeps the temporal AA resolve. Chapter 15 describes the fallback.

**WGSL on the software adapter.** A browser on a blocklisted GPU, and every Linux host without one, runs WebGPU on Chrome's software adapter (SwiftShader, chapter 08, "WebGPU device"), and its pipeline creation walks every loop of a stage with `Function::ExistsPath`, which queues a block once for each arrival before the block is first expanded: a merge that several paths reach in the same wave of that walk multiplies the walk by their number, and the multiplication carries through every merge after it in the loop's body. A switch ladder is such a merge with 14 paths, and so is every if/else whose two arms have the same length, which is how Slang writes a `?:` in WGSL; a loop with six ladder reads walks about 1.6e9 blocks and is not finished. So the WGSL form keeps every loop's walk short in three ways, all of them in WGSL alone (the other targets' code is byte for byte what it was): `JAGE_SLOT_LADDER` and `JAGE_SLOT_CALL` are a nested if chain under `JAGE_SLOT_SEPARATE` (`if (v == 1) ... else if (v == 2) ...`), whose merges are reached first from their own unit, a wave before the rest of the chain arrives, so a ladder adds to the walk instead of multiplying it; the pipeline folds each if/else that assigns one variable from two pure arms (no call of a function of the text, no texture read, atomic or barrier) into one `select`, innermost first (`fold_wgsl_selects` after `repair_wgsl_io`, each argument in parentheses because WGSL reads `a < b, c > d` as a template list); and code that a loop repeats keeps no branch of its own where a select says the same (`octahedral_repeat` under `JAGE_TARGET_WGSL`). Two further WGSL forms shorten what the adapter compiles: a gather reads its unit with the unit's sampler (`SlotUnit2D::GatherRed` and its kin, one read a unit instead of four fetches and a size, as the table targets gather; the four texels are the same at the texel corners the shadow filter asks for), and the shadow view inlines one filter (`shadow_view`). `kWgslVersion` names the chain and the fold. The rule for a loop of a shader that WebGPU compiles: a branch whose two arms both read a texture or call a function with branches doubles the walk; write the choice as a select or take it out of the loop. `shaders.gles` pins it: `every_wgsl_entry_compiles_or_is_listed_and_stays_within_the_walk_and_read_budgets` compiles every library entry and the test scene's lit variants for WGSL and runs SwiftShader's walk on each text (`engine/shaders/tests/wgsl_walk.hpp`: the blocks with every call inlined, both orders of a block's successors, the larger count), and no loop may walk more than 2e7 blocks; `the_wgsl_loop_walk_multiplies_with_switch_ladders_and_adds_with_if_chains` pins the walk itself on a loop of 4 and 6 switch ladders against 8 if chains, and `wgsl_writes_a_pure_conditional_as_a_select_and_keeps_a_read_in_its_branch` the fold. The walk was calibrated on Chrome 158's software adapter on a Mac mini (`tools/ci/wgsl_adapter_census.mjs`, 20 s an entry): over the 338 texts of 2026-12-18 every entry that hung walks 1.5e9 blocks or more and every entry that finished 8.5e7 or fewer, but for one whose branch a constant removes after inlining (`water/ocean.slang` `fsFrontDepthNormalLow`) and one that compiled for longer than 20 s (`ground_splat.slang` `fsGroundSplatLit<2147483647>`); the same loop with eight ladder reads hangs as switches and finishes in 3.1 s as if chains. Measured 2026-12-19 on the same adapter (Chrome 158 on a Mac mini, four entries at once, 20 s each): before, 39 of the 338 library entries and 5 of the test scene's 16 lit variants hung; with these forms no loop of any entry walks more than 5.6e5 blocks (`terrain_lit.slang` `fsMainDBuffer`, the sky loop), all 22 requests of the test scene finish, and of the 348 library texts 322 finish within 20 s, one is outside the runner (`light_shafts` `csShafts`, a read-write RGBA32F storage texture) and 25 compile for longer: the every-path entries of the lit families (`lit` `fsMain`, `decal` `fsScreenSpace` and `fsScreenSpaceMesh`, `ground_splat` `fsGroundSplat` and `fsGroundSplatLit`, `particles` `fsMain`, `terrain_lit` `fsMain` and `fsMainDBuffer`), `water` `fsMain0` to `fsMain15` and `water/ocean` `fsFrontDepthNormal`, which all finish when given 150 s (25 to 100 s each, four at once). Their time grows with the units a ladder reads, not with the walk: `decal` `fsScreenSpace<2147483647>` compiles in 5.5 s with one unit a ladder, 8.3 s with four and 18.8 s with thirteen, and a switch ladder compiles 20 to 35 percent faster than the if chain but multiplies the walk (`water` `fsMain0`: 2.4e10 blocks as switches, 5.3e4 as chains). The section "Pass textures" below takes those 25 under 20 s.

A function that keeps a 2D texture or a sampler in a local or takes one as a parameter declares it `BindlessTexture2D` or `BindlessSampler` and gets it with `bindless_texture_ref(t)` or `bindless_sampler_ref(s)`: in the table profiles `bindless_ops.slang` makes these `Texture2D`, `SamplerState` and the accessors, so the source is the code it was; in the slots profile they are structs holding the index (`rhi/bindless.slang`) with the object's methods `Load`, `Sample`, `SampleLevel`, `GatherRed` and `GetDimensions` running the ladders.

No reader returns a texture object, since a ladder cannot: every texture read of the library goes through the function-like macros of `rhi/bindless_ops.slang` (`bindless_load`, `bindless_sample_level`, `bindless_gather_red`, `bindless_size`, `bindless_cube_sample_level`, `bindless_array_sample_grad`, `bindless_3d_load` and their kin, included after a file's imports; macros do not cross an import). In every other profile each expands to the object expression it replaced (`bindless_load(t, at)` is `bindless_texture(t).Load(at)`), so the code of every other target is byte for byte what it was; in the slots profile it is the ladder function. The uniformity rule is checked on the table form: for both GLSL ES targets the pipeline compiles the entry once more to SPIR-V in the low profile's table form, as it does for every target but SPIR-V, and a finding is an error.

### Pass texture bindings

On WGSL a slot ladder reads once for every unit it chooses from, and Chrome's software adapter (chapter 08, "WebGPU device") compiles each of those reads with every call inlined: its pipeline creation grows with the texture reads of an entry, not with the loop walk above (`decal.slang` `fsScreenSpace<2147483647>` compiled in 5.5 s with one unit a ladder, 8.3 s with four and 18.8 s with thirteen). So in the WGSL form a texture the pass binds by itself is not a unit: the camera's textures are declared textures of the entries that read them, `gPassShadowAtlas` and `gPassLocalShadows` (the shadow atlases), `gPassEnvReflection` and `gPassEnvSH` (the environment reflection and the bake's SH texels), `gPassProbeAtlas` (the reflection probes) and `gPassFogSky` (the fog's sky-view table), each with its sampler `<name>S` where it is sampled (`renderer/common.slang`, under `JAGE_SLOT_SEPARATE`). The clouds' march and sky deck (`weather/clouds.slang`) declare theirs beside them and the weather's feature binds them the same way: `gPassCloudMap`, `gPassCloudMean`, `gPassCloudCells` (2D) and `gPassCloudNoise`, `gPassCloudDetail` (3D); read through the table, `fsMarch` held 656 texture reads with every call inlined and `fsSkyDeck` 620. Their readers read them without a ladder (`fog_sky_radiance`, `environment_reflection`, `probe_texels`; `shadow_load` and `shadow_block4` read both atlases and keep the one the index names, a select and no read in each arm), the renderer binds them by name (`Renderer::bind_pass_textures`, beside every binding of a material program's stages, the decal passes and the sky), and the WebGPU device gives a texture bound under a `gPass` name no unit and its sampler the one `set_table_sampler` gave the texture, as its unit had (chapter 08, "WebGPU device"). Every other target reads them through the table as before: their code is byte for byte what it was.

The units then hold the material's textures and the passes' reads not bound by name, and a family states the WGSL split it needs with `#define JAGE_SLOTS_2D_WGSL <n>` and its kin, which `slot_split` reads for the `wgsl` target over the family's other lines (the key is the GL line's name with `_WGSL`). The rule for every family: on WGSL it keeps its GL split's 2D units but those its fullest text needs for its other sampled textures under WebGPU's 16 (the pass textures and the units of the other types), so the browser drops only units the GL forms spend on the pass textures it binds by name, and a material the GL split carries (the largest fixture has 9 textures beside 4 pass reads) keeps its units. A family's fullest text is a generic entry without its debug view (bit 17, `kLitDebug`, which leaves the lighting out): `impostor.slang` `fsImpostor<2147483647>`, the library's variant, binds 9 textures, `fsImpostor<2147352575>` and the renderer's variants 15. The six pass textures and the decal buffer array leave nine 2D units for `lit.slang` and `ground_splat.slang`. Without that array, `particles.slang`, `water.slang`, `decal.slang`, `world_text.slang` and `hlod.slang` take ten 2D units beside the six pass textures. `terrain_lit.slang` takes five 2D units beside its five arrays and the six pass textures, `terrain_cdlod.slang` six beside its four arrays. `impostor.slang` takes six beside its four arrays and the six pass textures. `clouds.slang` takes nine beside its seven pass textures. The legacy families, `sprite.slang` and every other family keep their GL split (the amber shader `fsForward<n>` binds 13 2D units, its cube and the two shadow atlases), and a generated shader graph carries `JAGE_SLOTS_2D_WGSL` when it reads the lighting (chapter 21, `kWgslPassTextures`). `shaders.gles` `every_wgsl_entry_compiles_or_is_listed_and_stays_within_the_walk_and_read_budgets` checks the rule on every library entry and each generic entry's variant without the debug view, and `shadergraph.shadergraph` `every_fixture_graph_compiles_to_wgsl_in_its_domains` the graphs (before: the legacy families 8 and 9, `hlod.slang` and `decal.slang` 9, `impostor.slang` and `sprite.slang` 5, and every lit graph bound 19 sampled textures). A WGSL text that binds more than WebGPU's guaranteed 16 sampled textures or 16 samplers a stage, units and pass textures together, fails its compile: "<file> <entry> binds <n> sampled textures and <m> samplers, WebGPU guarantees 16 of each a stage; lower the family's JAGE_SLOTS_<type>_WGSL" (`kWgslStageTextures`).

The temporal resolve has seven 2D units on both GL and WebGPU. The pass reads the current colour, depth and motion,
the history colour and count, the previous motion and, at High, the previous depth. The debug view adds an output only.
With the default 13 units, the 45 inlined read sites at Low and 46 at High produced 585 and 598 reads respectively
in each of `fsResolve` and `fsResolveView`. Seven units bring those counts down to 315 and 322 while keeping all
the samples for moving outlines and newly exposed edges. The library sweep checks Low.
`the_high_temporal_resolve_fits_its_seven_inputs_and_the_wgsl_read_budget` checks both High entries with
the depth gather and requires room for all seven inputs.

Code that reads one texture several times reads it in a loop on WGSL, so its ladder is one read site: the water's three cascades (`ocean_slopes`), its two small cascades and the fine band (`ripple_slopes`, `fine_ripples`), the flow's two phases and its ripple reads (`ripple_sums`), a particle's two flipbook frames (`blend_texture`), the ground splat's four layers, a layer's two scales and two sides and the stochastic cells, the sky's table in its three places (`physical_parts`), the sky's two layers of clouds (`sky_layer_pixel`) and a place of the weather map with the two squares of the land's map under it (`map_reads`). A sky of six faces chooses the pixel's texture first and reads once, since the gradients are given (`faces_sky`). `skybox.slang` `fsSky` reads 329 from 13 units, 303 without the rain's veils and then unrolled 888. The sums keep the order the other targets add in. Particles draw both of their kinds through one light loop there (`shade_clustered_loop` takes the six-way choice at run time on WGSL). `kWgslVersion` names the pass textures and the split. `shaders.gles` pins it: `every_wgsl_entry_compiles_or_is_listed_and_stays_within_the_walk_and_read_budgets` counts each text's texture reads with every call inlined (`WgslLoopWalk::reads`) and allows 350 (`kWgslReadBudget`; the environment's sky bake, `fsSkyRaster`, holds the physical sky in the bake's form alone and reads 196 from 13 units, 170 without the rain; a pass over a sky of six faces declares eleven 2D textures on OpenGL ES, the camera's among them, so the sky keeps the default split), and `wgsl_reads_the_camera_textures_by_name_and_fails_over_sixteen_sampled_textures` checks Lit's declarations and the 16.

Measured 2026-12-19 on Chrome 158's software adapter on a Mac mini (`tools/ci/wgsl_adapter_census.mjs --sw --jobs 4`): before, 25 of the 348 library texts took longer than 20 s, all of which finished given 150 s (`decal` `fsScreenSpace<2147483647>` 22.9 s, `lit` `fsMain` 26.1 s, `particles` `fsMain` 45.6 s, `ground_splat` `fsGroundSplat` 47.0 s, `terrain_lit` `fsMainDBuffer` 34.4 s, `water` `fsMain3` 87.7 s, `water/ocean` `fsFrontDepthNormal` 27.4 s), and their texture reads reached 1248 a text (26 texts over 350); with every ladder at one unit the same texts took 2.1 to 15.3 s, so the reads were the lever. After, all 347 texts the census can run finish within 20 s (the 348th, `light_shafts` `csShafts`, binds a read-write RGBA32F storage texture the runner refuses), the slowest of the changed families `lit` `fsMain` in 14.3 s (`decal` 11.2 s, `particles` 14.1 s, `ground_splat` 11.8 s, `terrain_lit` 6.8 s, `water` `fsMain3` 14.2 s, `water/ocean` 3.7 s) and the slowest of all `exposure.slang` `csHistogram` in 15.9 s, as before (15.8 s); no text reads more than 322 textures (`ground_splat` `fsGroundSplatLit<2147483647>`), all 38 requests of the test scene finish, and on Metal all 348 texts and the 38 requests make their pipelines without an error. With the splits of the rule above (Chrome for Testing 159 on the same Mac mini, four at once, 20 s each): the 348 library texts, the 38 requests of the test scene and 297 variants no library listing holds finish on the software adapter (the slowest library text `exposure.slang` `csHistogram` in 14.0 s alone and 19.7 s beside the census, the amber shader `fsForward7` with its 13 units in 5.5 s, `decal` `fsScreenSpace<2147483647>` with 10 in 9.2 s; the slowest variant a shader graph's `fsMain` in 14.5 s) and make their pipelines on Metal without an error; `light_shafts` `csShafts` still binds the read-write RGBA32F storage texture the software adapter refuses. The 297 variants are the requests of `jage render` (chapter 15, `--shader-requests`) on the test scene, the URP shader, legacy shader (both skies), legacy materials, impostor, decal (each technique), shader graph, sprite, sprite mask, render-to-texture and stencil-queue scenes, each in the default and the low profile and rewritten to `wgsl` and `slots`, with the page requests of the renderer and the rhi, less the library's lines: 171 lit feature variants, 20 impostor, 6 temporal resolve, 4 decal, 7 legacy and 1 terrain variant and 88 of twelve shader graph materials; before the graphs' WGSL split 27 of the graphs' fragment entries bound 19 sampled textures.

## Records

OpenGL ES 3.0 and WebGL2 have no storage buffers, and OpenGL ES 3.1 guarantees none in the vertex and fragment stages. In the `slots` profile a storage buffer a graphics stage reads is a record buffer: the GL device writes it into one of two `RGBA32UI` record textures 2048 texels wide (16 bytes a texel) and gives the shader, per storage slot, its texture and first texel in `JageRecordMap` (`uint4 slots[12]`: x the record texture, 0 or 1, y the first texel as a linear index). `rhi/records.slang` reads them: `record_load4(slot, byte_offset)` fetches texel `t = y + byte_offset / 16` at `(t % 2048, t / 2048)`, `record_load` and `record_load2` pick words of it, and `record_at<T, N>(slot, index)` reads record `index` of a structured buffer of `T`, `N` texels a record, by `reinterpret` (the record structs have no padding of their own, so their natural layout is their std430 layout: `Material` 28 texels, which `renderer.floor` holds against the size of `GpuMaterial`, `ProbeData` 11, `ShadowData` 8, `LightData` 4). `N` is the record's size in 16-byte texels, `(sizeof(T) + 15) / 16`, written at every reader. `shaders.gles` (`every_record_read_passes_its_record_size_and_a_wrong_texel_count_fails`) holds every `record_at<Type, N>` of the library against Slang's own size of `Type`: per file that reads records it compiles for `glsl-es` an entry that `static_assert`s each `N` (a module is imported with units of every texture type, a family's source is taken whole), so a record struct that grows without its readers' `N` fails the test with "record_at<Type, N>: N is not the record's size in 16-byte texels" instead of reading every record after the first shifted on GL. The check lives in the test and not in `record_at`: a `static_assert` in the reader's body changes the GLSL ES Slang writes for the entries that read lights and shadows.

`record_at` reads the slot's map entry once and chooses the record texture once a record: its first texel is `t0 = y + index * N`, and one branch per record texture fetches the `N` texels `t0` to `t0 + N - 1` in order. A read through `record_load4` per word would read the map and choose the texture `N` times, which the driver inlines into every copy ("GLSL ES": `lit.slang` `fsMain` 471 record choices with a choice per word, 89 with one per record). Under `JAGE_SLOT_INDEXED` there is no choice: `record_load4` reads `gRecords[min(x, 1)]` and `record_at` computes `u = min(x, 1)` once and fetches its `N` texels from `gRecords[u]`, the texture the branches pick (`x` is 0 or 1), with the same texels, order and `reinterpret`; `shaders.gles` `an_indexed_record_is_read_from_one_indexed_texture` holds one read of the map entry's first texel and one of its texture, no conditional and 8 fetches at one index for a record of 8 texels. That index is outside the uniformity pass, whose table form reads its buffers directly, and it is uniform exactly when the slot is: the slot of a record read is a constant, a `kRecord` name of `common.slang` or an unsigned literal, in the library (`every_record_read_of_the_library_names_a_constant_slot` reads every `record_load`, `record_load2`, `record_load4` and `record_at` call outside `rhi/records.slang`) and in a project's shaders, where a slot that varies within a draw is undefined on the indexed form and checked by nothing. The results are bit-equal to the read per word: word `k` read through `record_load4` is texel `y + ((index * N + k) * 16 >> 4)`, the same number as `y + index * N + k` while `index * N + k` is below 2^28, and a record texture holds at most 2048 rows of 2048 texels, 2^22; the map entry, the texture, the texel, the order of the words, the integer fetch and the `reinterpret` are the same. `shaders.gles` `a_record_is_read_with_one_map_read_and_one_texture_choice` holds the form in the text (one read of the map entry's first texel and one of its texture, one conditional and 16 fetches for a record of 8 texels), and `rhi.gles` `a_record_reads_its_words_from_the_own_and_the_packed_texture_across_a_row` reads all 28 words of a 448-byte record whose texels cross from texel 2047 of a row into the next, from the own record texture and from the pack, equal to the CPU's bytes.

A record buffer keeps its declaration in the slots form, at a storage slot written in the source (`[vk::binding(slot, 2)]`, set 2 so no parameter of set 0 takes the number), so the reflection still names it and the renderer binds it by name as on every backend; the boundary reports it as a storage buffer of set 0 at that slot, and no code reads it. `renderer/common.slang` places the forward stages' buffers at slots 0 to 6 (`kRecordInstances` to `kRecordClusterProbes`), and its readers (`instance_at`, `light_record`, `caster_view`, `shadow_record`, `cluster_light_count`, `cluster_fold`, `material_record`, `probe_record`, `cluster_probe_word`) take the records form; `renderer/records_ops.slang` gives the files that index a buffer directly the macros `material_at`, `cluster_light_at`, `probe_at` and `cluster_probe_at`, the buffer expression in every other profile, and `draw_word(b, i)` for the terrain's indirect draw words, which the table profiles pass down as the buffer `b`. A function that reads several fields of one probe record takes a `ProbeRef`, made by `probe_ref(i)` and read by `probe_of(p).field`: in the slots profile the record itself (`probe_record(i)`, 11 texel fetches once per probe, not once per field read), in the table profiles the index with `probe_of(p)` as `gProbes[p]`, so the table targets' code is byte for byte what it was with an index. The families' own record buffers take slots from 7, unique within each entry that reads them together (`kRecordMaterialExtensions` and `kRecordGraphGlobals` 7, `kRecordDrawBuffer` 8, `kRecordTerrainLayers` 9, `kRecordGraphProperties` 10 in `common.slang`, `kRecordTerrainSample` 11 for the terrain sample's `gTerrainSample` in `renderer/terrain_sample.slang`, chapter 42, "Texture slots devices"; the decals, the grading curves, the skinned velocity records and the depth pyramid of the ambient occlusion at 7 to 9 in their own files), each read by a macro of its file that is the buffer expression elsewhere. A record with a matrix reads right through `reinterpret`: Slang packs a `float4x4` column by column, the order of its column-major buffer layout (`VelocityDraw`, `ShadowData`). The low profile's 64 KiB `LightTable` constant buffer is not used here: the lights are a record buffer. An entry that imports the declarations and reads no record (`skybox.slang`'s `vsSky`, `fsSky` and `fsSkyMap` import `common.slang` for the camera block) still reports the record buffers and the two tables, while its GLSL text declares neither `JageRecordMap` nor `gRecords`; the GL device reads from the linked program that it reads no record and gives it no storage slot (chapter 08, "OpenGL ES device").

## Vulkan binding layout

The `spirv` target is what a Vulkan device consumes (the null device asks for it too, chapter 08). Its layout is
decided here and the Vulkan device builds its pipeline layouts against exactly this; the constants are in
`jage/shaders/compiler.hpp` (`kVulkan*`, `VulkanTable`, `VulkanHeap`).

| Where | What | Descriptor type |
|---|---|---|
| push constants, offset 0 | the push block `gPush`, at most 128 bytes, every stage of the pipeline | push constant range |
| set 0, Slang's bindings | the shader's own parameters: constant buffers, storage buffers, textures, samplers, storage textures | by kind, read-write buffers and textures as storage |
| set 1, binding 0 to 6 | the handle tables `gTextures`, `gTexturesCube`, `gTexturesArray`, `gTextures3D`, `gSamplers`, `gBuffers`, `gTexturesMS` | storage buffer (uniform buffer in the low profile's window path) |
| set 2, binding 0 | samplers the handles index | `SAMPLER` array |
| set 2, binding 2 | 2D, cube, 2D array and 3D texture views, aliased at one binding | `SAMPLED_IMAGE` array |
| set 2, binding 3 | read-write textures | `STORAGE_IMAGE` array |
| set 2, binding 7 | buffers (`ByteAddressBuffer` handles), read and read-write | `STORAGE_BUFFER` array |
| set 2, bindings 1, 4, 5, 6, 8 | combined image samplers, texel buffers, uniform buffers, other: Slang's slots, unused by the engine | as named |

- SPIR-V 1.3: the Slang user guide, "SPIR-V-Specific Functionalities", calls its SPIR-V backend stable from 1.3 and
  experimental below; Vulkan 1.1 consumes 1.3 and the Android test device runs Vulkan 1.3. Every module's
  version word is `kVulkanSpirvVersion`.
- JAGE leaves `shaderIntegerDotProduct` disabled. A module can pass SPIR-V validation and still
  require this optional device feature at pipeline creation. The `shaders.vulkan` test
  `clipmap_bounce_needs_no_integer_dot_product_feature` compiles the scene clipmap's gather and
  bounce filter and checks that neither module declares the `DotProduct` capability.
- Push constants: `gPush` is the engine's push block on every backend (D3D12 root constants, Metal `setBytes`), so on
  Vulkan it is the stage's push constant block. 128 bytes is the `maxPushConstantsSize` every Vulkan 1.3 device
  guarantees (Vulkan specification, "Required Limits"; 1.4 raised it to 256) and the RHI's `kMaxPushConstantBytes`; a larger block fails the
  compile on this target. The block keeps the offsets Slang gave it as a constant buffer, which also satisfy the
  push constant layout rules, and `shaders.vulkan` requires its size to equal the Metal size for every engine entry,
  so the CPU writes one block for every backend. Reflection names it `BindingKind::PushConstant`, set 0, slot 0, with
  its size; `CommandList::push_constants` is `vkCmdPushConstants` over that range.
- One push block size on every target: SPIR-V and HLSL round a constant buffer's size up to whole 16-byte rows and
  Metal does not, so a block of ten words is 48 bytes on Vulkan and D3D12 and 40 on Metal. Every push block is whole
  rows (pad words at its end, as `ShadowPush` and `DrawPush` do), and its CPU struct has the same size with a
  `static_assert` on size and offsets (`GpuDrawPush` in `jage/renderer/gpu.hpp` for the mesh passes: `DrawPush`,
  `WaterPush` and `ImpostorPush` are its first 32 bytes, `SGPush` and the terrain's `TerrainPush` all 48).
  `shaders.vulkan` `every_push_block_has_one_size_on_every_target` compiles every engine entry for the targets whose
  devices take the CPU's block (Metal, SPIR-V, HLSL for D3D12, whose DXIL has its layout, and GLSL for the external
  platforms; the block is `gPush` or any binding reflected as push constants) and fails a block that is not whole
  rows, differs on a target or does not compile there (every entry with a block is compared on all three);
  `shadergraph` checks a generated graph's `SGPush` on SPIR-V, Metal and HLSL, `terrain.render.low_profile` the
  terrain's block against `GpuDrawPush` on every target. At run time every backend (null, Metal, Vulkan, D3D12)
  refuses a `push_constants` shorter than the bound pipeline's reflected block (`rhi::push_block_bytes`), and the test
  harness and `jage test-scene` fail any test or probe in which that happens (chapter 08, "Push blocks"), so a CPU struct that falls behind its
  shader fails on the backend whose target grew it. Found when ten-word `TerrainPush` and `SGPush` left the last two
  Vulkan words unwritten (the Vulkan layout's 128-byte range hid it from the device).
- Set 0 is per pipeline and keeps Slang's numbering, which follows the declaration order of the module's globals, so
  the vertex and fragment stage of one file agree; a pipeline joins its stages' set 0 by binding number, and two
  stages that give one binding two descriptor types are an error of the pipeline. The shared full-screen vertex stage
  (`fullscreen_vs.slang`) declares nothing in set 0. `CommandList::set_parameter_buffer(kind, slot, ...)` names the
  binding of set 0. A command list keeps the lists of its descriptor writes and barriers, so a warmed one records
  draws and barriers without a heap allocation of its own (`services.ui`, `images_resolve_and_draw_without_allocating`).
- Set 1 holds the tables at fixed bindings (`[vk::binding(n, 1)]` in `rhi/bindless*.slang`, active under
  `JAGE_VULKAN_BINDINGS=1`, which the pipeline defines for this target only): the tables are the same for every
  pipeline, so the device binds set 1 once; left to Slang they would follow each file's own globals at a different
  number per file. A table entry is 8 bytes, `{element, 0}`: the array element of the descriptor in its set-2
  binding, the form D3D12's `write_table` writes with its heap index. The four texture views read one texture table,
  so one buffer is bound at bindings 0 to 3.
- Set 2 is the descriptor heap of Slang's `DescriptorHandle` (Slang user guide, "DescriptorHandle for Bindless
  Descriptor Access"), fetched with `BindlessDescriptorOptions.None`: one runtime array per descriptor type. Slang's
  default, `VkMutable`, puts every resource at one binding and needs `VK_EXT_mutable_descriptor_type`, which Vulkan 1.3
  core lacks and the device dump of the Android test phone does not list; `None` needs descriptor indexing only (core since Vulkan
  1.2: runtime descriptor arrays, partially bound bindings, update after bind; the device has 500 000 sampled images).
  The engine's shaders use bindings 0, 2 and 7 (measured by `shaders.vulkan`); a read-only `ByteAddressBuffer` lands
  at 7, not at the 6 the guide's table lists for read buffers. The heap has a set of its own because Slang does not
  put its arrays into a set that holds explicit bindings (warning E39012, measured); the session pins it with
  `BindlessSpaceIndex` 2. A handle the shader does not mark `NonUniformResourceIndex` is uniform (the uniformity rule
  above), so the marked-index features are not needed by the engine's shaders.
- A profile with a platform shader library uses that library's descriptor fetch in place of set 2, and its sets are
  not checked.
- A device without descriptor indexing gives set 2's arrays a fixed size when it takes the module (chapter 08, "Vulkan
  without descriptor indexing"); the compiled module and its key are the same for every Vulkan device.
- `metal-via-spirv` keeps SPIR-V 1.5 and Slang's own fetch: `JAGE_VULKAN_BINDINGS` is 0 there and on every other
  target, and none of these outputs changed with the Vulkan layout (every engine entry compared byte for byte on
  `metal`, `metal-via-spirv`, `hlsl` and `glsl`).

After Slang's code, the Vulkan pass (`engine/shaders/src/spirv_vulkan.cpp`) rewrites the module and checks it:
it turns the `Uniform` block of `gPush` and every pointer derived from it into the `PushConstant` storage class (a
use it cannot retype, a pointer handed to a function or merged in a phi, fails the compile with "read its fields
directly"); it splats the condition of a vector `OpSelect` that Slang writes with one `bool`, which SPIR-V allows only
from 1.4 (`select(c, a, b)` with a scalar `c`, `water.slang`'s `fsMain<N>`); it refuses a resource outside sets 0 to 2,
a parameter of the shader in set 1 or 2 and a table elsewhere than its binding (a `ParameterBlock` opens a set of its
own on this target: use a `ConstantBuffer`); and it refuses a second push constant block. Then every module goes
through SPIRV-Tools' validator as the pinned Slang release ships it (`glslang_validateSPIRV` of `slang-glslang`,
`validate_spirv`): an invalid module fails the compile and nothing is cached. That validator checks against the
Vulkan 1.4 environment with scalar block layout allowed and prints its finding to the standard error stream (its
source at the release tag, `source/slang-glslang/slang-glslang.cpp`); the library exports nothing else of
SPIRV-Tools, so a check against Vulkan 1.3 with the standard layouts would need SPIRV-Tools as a dependency of its
own. Slang's own validation (`SLANG_RUN_SPIRV_VALIDATION`) checks the module before its optimiser runs, not the code
that ships. CMake finds the library beside Slang's at configure time (`slang-glslang.dll` on Windows,
`libslang-glslang-<version>` on macOS and Linux) and fails the configure without it.

**A value nobody set.** A field of a struct that the shader never writes is no error for Slang, for the validator, for Metal or for Vulkan; D3D12's compiler (dxc) refuses the
arithmetic that reads it ("Instructions should not read uninitialized value"), and only a Windows build runs it. So `shaders.vulkan` reads each engine entry's optimised SPIR-V
(`no_engine_entry_computes_with_a_value_nobody_set`): an arithmetic or extended instruction with an `OpUndef` operand fails on every host and names the entry. A struct that is
passed on with a field unset, or a value that only one of two paths needs, counts for nothing.

The key of a `spirv` request also hashes `spirv:1.3 vulkan-layout:2 validated` (`kVulkanVersion` in `compiler.cpp`; layout 2 since write-only storage textures name no format),
so no cache entry of the earlier SPIR-V 1.5 output answers; a change of the Vulkan pass raises that version.
`shaders.vulkan` pins the layout on `textured.slang`, the refusals (a set beyond 2, a parameter in set 1, a push block
of 144 bytes, a broken module, bytes that are no SPIR-V), the select, and the acceptance: every engine entry
compiles, validates, has the version word, at most one push constant block, no descriptor outside the layout and the
Metal push block size, and every push block has that size on every target. `shaders.uniformity` compiles the same entries in the low profile, where the tables are
uniform buffer windows. `shaders.targets` `every_engine_entry_compiles_for_metal_and_d3d12` compiles every engine entry
for `metal` and `hlsl` (and `dxil` on Windows), so a program variant or a new entry that one backend's target refuses fails in the suite, not on that
backend's machine: on the dev Mac 216 of 216 for each. The Metal target's text is compiled by the Metal driver when a
pipeline is made (the renderer's tests); `xcrun metal -c` compiles it offline too.

## Storage textures

A shader writes a texture through a parameter texture the pass binds with `set_parameter_texture` (chapter 08, "Storage textures"). The declarations and what each target makes of them:

| Slang | Reflected as | Metal | HLSL / DXIL | SPIR-V |
|---|---|---|---|---|
| `Texture2D<T>`, `Texture2DArray<T>`, `Texture3D<T>` (read, `Load`) | `BindingKind::Texture` | `access::sample` texture | SRV, `t` register | `SAMPLED_IMAGE`, set 0 |
| `WTexture2D<T>`, `WTexture2DArray<T>`, `WTexture3D<T>` (write only, `Store(coord, value)`) | `BindingKind::StorageTexture`, writable | `access::write` texture | UAV, `u` register plus `kDxilUavSlotOffset` (64) | `STORAGE_IMAGE`, Image Format Unknown, `StorageImageWriteWithoutFormat` |
| `[format("r32f")] RWTexture2D<T>` and the other `RWTexture` types (read and write, subscript) | `BindingKind::StorageTexture`, writable | `access::read_write` texture | UAV | `STORAGE_IMAGE` with the declared format |

A write-only texture takes `Store` only (a subscript write is Slang's error E30013); its SPIR-V names no format (`DefaultImageFormatUnknown`), so one shader writes any format the device answers for `Storage`. A read-write texture must declare its format: `shaders::compile` fails one without, naming it (`gAcc is a read-write texture without a format`), because a read without a format needs `shaderStorageImageReadWithoutFormat` on Vulkan, which not every phone has; the format's channel count and type must match the texture's (`r32f` for `R32Float`). Storage textures are written in compute and fragment stages; a vertex stage whose code writes one fails on every target (`the vertex stage writes the storage texture gWrite0`; Slang's entry-point metadata tells a used global from one the module only declares, so a vertex stage beside a writing fragment stage compiles), and the Vulkan device refuses such a pipeline too (chapter 08).

Every shader holds the engine's caps, on every target and profile: 8 parameter textures (`kMaxParameterTextures`), 4 of them storage textures (`kMaxStorageTextures`), an error naming them (`declares 9 parameter textures (...), 4 of them storage textures; the engine allows 8 and 4`); each counts one root DWORD in D3D12's budget. Every engine profile, `low` included, has storage textures (`ProfileRules::storage_textures`); a port whose platform has none sets `"shader_limits": {"<profile>": {"storage_textures": false}}` in its platform data (chapter 04), and a shader that declares one then fails for that profile, after a compile and after a cache hit alike (the rule is not in the key, so `apply_rule` checks the cached reflection): `<file> <entry> writes the storage textures <names>, which the shader profile '<profile>' does not have`. The reflection version is part of the key (`kPipelineVersion` `reflection:9`). `Binding::texture` is the kind the shader declares for a texture its entry's code reads or writes: the shape (2D, 2D array, 3D, cube, cube array, multisampled 2D and 2D array) and the value type (float, signed or unsigned integer); the cache entry holds it, and a texture the entry never touches has none, since a module's other entries may share its slot. A device refuses a bound texture of another kind by it (chapter 08, "The kind of a bound texture"), so code that makes `rhi::ShaderBinding`s from the reflection passes it on. Non-engine buffer parameters (`ConstantBuffer` and `StorageBuffer`, excluding GLSL ES set-2 record buffers read through `JageRecordMap`) that an entry point's code does not read are omitted from `CompileResult::bindings` through Slang's entry-point metadata, so multi-entry modules and modules importing `common.slang` (`environment_bake.slang`, `skybox.slang`, `shadow.slang`, `ambient_occlusion.slang`) declare only the buffer parameters each stage uses (test `shaders.compile` `unused_parameter_buffers_are_omitted_from_reflection`). Test `shaders.compile` (`storage_textures_reflect_by_kind_and_target_and_their_caps_hold`): the kinds and slots on the three targets, the shape and value type a shader declares from a cold and a warm cache, the SPIR-V capability and unknown format, the caps, the read-write rule, the vertex-stage rule, the low profile and a port profile without storage textures, also from a warm cache.

## Non-uniform resource indexing

A resource index must be dynamically uniform per draw: the same for every pixel, vertex or thread of
a draw or dispatch. Push constants, constant buffers and data read at such an index (a material
fetched with the draw's material index) are uniform; varyings, system values (pixel position,
vertex, instance and thread ids), atomic results and anything a branch on those selects are not.
An index that varies inside a draw breaks the engine's rule that every handle a draw reads is
the same for the whole draw, on which the constant-buffer table of the low profile rests. The rule is
therefore checked at compile time: an error in the low profile, a warning in every other profile
(on D3D12 and Vulkan an unmarked non-uniform index is undefined behaviour as well).

The check is JAGE's uniformity pass over the SPIR-V that Slang emits for the entry point
(`find_non_uniform_resource_indexing`, `engine/shaders/src/uniformity.cpp`), run on every compile
for every target and every profile: a Metal, DXIL, HLSL, GLSL or GLSL ES compile also compiles the entry to
SPIR-V (both GLSL ES forms in the table form, "Texture slots", so the indexed form's sampler array index is held to the rule its language needs), and a shader whose SPIR-V form fails to compile fails on every target ("the uniformity rule
needs the SPIR-V form of ..."), since every engine technique has to run on Vulkan too. The cost
lands on a cache miss only: two Slang compiles per stage (one for a SPIR-V target), whose sources the stages of a group load once
("One session for a source's stages"), plus one more
with debug lines when the pass finds something, to locate it. A running program takes it after the result ("The check after the result"); a cache hit compiles nothing and repeats the finding with the file names of the compile that wrote the blob (base names only; a source with the same text under another name shares the blob and so the name). It is a taint analysis
to a fixed point over values, memory (stores and loads through variables and pointer parameters),
function calls and control flow (a branch or switch on a non-uniform value taints the merge and the
stores inside it; a lane-dependent loop exit taints the loop). Subgroup broadcasts, votes, ballots
and reductions (`WaveActiveMax`) are uniform, so an index scalarised with `WaveReadLaneFirst`
passes; per-lane subgroup results are sources like atomics, even of uniform operands
(`WaveIsFirstLane`, the lane's own ballot bit, prefix sums). The thread and workgroup ids of a
dispatch (`SV_DispatchThreadID`, `SV_GroupID`) count as non-uniform: they vary within the dispatch.
Per-draw indices come from the push block or from a buffer read at a uniform address, never through
a varying: a flat (`nointerpolation`) varying the vertex stage filled from the push block is still a
varying to the fragment stage and is flagged by design. A finding is the
access into a descriptor array (the bindless heap of Slang's `DescriptorHandle` lowering, or an array
of resources) whose index is non-uniform, or a resource chosen by a non-uniform select; the result
lists each in `CompileResult::non_uniform` with its resource kind, whether the index carries
`NonUniformResourceIndex`, and its location, innermost first with the inlined call sites:
`bindless.slang:60 <- common.slang:110 <- lit.slang:84 <- lit.slang:145`. A marked access is
still non-uniform: a warning outside the low profile, an error in it. The findings travel with the
cached result, so the warning repeats on a cache hit.

Why not Slang's own facility: Slang 2026.19 has `dynamic_uniform` parameters and
`-validate-uniformity`, but it only warns (E41201, exit code 0), and it reports a call's
`dynamic_uniform` index parameters as non-uniform whenever another argument of the call varies per
pixel. A prototype `sample_bindless` with `dynamic_uniform` index parameters got
`sample_bindless(gPush.tex, gPush.smp, i.uv)` flagged although both indices are push constants;
only calls whose `dynamic_uniform` functions take the index alone passed. The prototype, the exact
slangc output and the cause in Slang's source (the call handling records the work-list index where
the argument index is meant) are in `engine/shaders/tests/uniformity/slang_validation`. The SPIR-V
pass sees the optimised, inlined code instead.

How to fix a finding: pick the resource per draw (put the index in the push block or the draw's
data, as the lit and shadow passes do with the bucket's material), sample each candidate in its own
branch with its own per-draw index (the six-sided skybox picks the face per pixel and samples each
face in a `switch` case), or move the per-pixel choice into a texture array layer or an atlas region
(the reflection probes already sample one atlas).

Audit: the pass found three engine shaders indexing per instance or per pixel. `lit.slang`
(forward and depth-normals stages) and `shadow.slang` read the material through the per-instance
index, which varies inside an instanced draw; every bucket shares one material, so the material
index now travels in the push block (`DrawPush::material`, `ShadowPush::material`) and the texture
indices are per draw. `sky.slang`'s six-sided skybox chose the face texture per pixel; it now samples
each face in its own branch. The rendered output is unchanged (the reference images did not move).
The test `shaders.uniformity` compiles every entry point of the engine library for Metal and SPIR-V
in the low profile, through the user's shader cache (a hit carries its findings, and the key covers the entry's imports and `#include`d files, so an entry whose text and
files are unchanged is audited by its cached result, and an edit of an included file such as `post_uber_params.slang` is audited by a new compile), and requires all of them clean, so a new shader that indexes per pixel fails
CI; `engine/shaders/tests/uniformity` holds the per-pixel, per-draw, marked, parameter-cap and
constant-buffer test shaders and `tricky.slang`, the paths that are easy to get wrong: an index
through an `inout` parameter or a local array, a loop-carried index with a per-pixel break, a switch
on a per-pixel selector, an atomic result, a flat varying and per-lane subgroup results (flagged), an
early return, a discard and a warp reduction before a uniform sample (clean). A resource value
selected per pixel (`Texture2D t = c ? a : b`) has no SPIR-V form in Slang (error E56004), so the
check refuses it in every profile. It also requires every Metal buffer index below 24, where the RHI places the vertex
streams. The test-scene probe `shaders/low-profile-clean` compiles the forward shader in the
low profile and checks it is clean and reads the 64 KiB table window.

## Indexable storage

A local array, or a vector, that a stage indexes with a value the compiler cannot fold to a constant stays in
indexable storage: on D3D12 an `alloca` in the DXIL, which the driver keeps in memory instead of registers. On the
Radeon of a Ryzen 5 7430U (the Windows mini PC, D3D12, driver 31.0.21923.11000) a fragment stage that holds such arrays runs
slower even where the code that indexes them never runs: the scene clipmap's lookup, skipped behind `clipmap_on()`
in every frame without dynamic GI, made every lit stage cost 124.5 ms of forward pass where it cost 72.2 ms without
the lookup (the large-world game's island flight at the low tier). So no fragment stage of
the library keeps one, with the listed exceptions below, each with its reason:

- A loop that indexes a local array or a vector by its counter has a constant trip count and `[unroll]`, so every
  index is a constant and the values live in registers.
- An `[unroll]` loop holds no `continue`. Slang writes such a loop as `for(;;)` that adds one to the counter at each
  `continue` as well as at the end, DXC finds no trip count in that form and leaves the loop rolled without a
  warning, and the arrays stay. The skip is a condition around the body (`scene_clipmap_lookup.slang`'s second loop,
  `contact_shadows.slang`'s `fsMarchLocal`). The fixture pair `engine/shaders/tests/dxil/indexed.slang` and
  `unrolled.slang` is that difference: five arrays against none.
- A loop that stays rolled because its body is large (a texture read each pass: the terrain's four corners, the
  coat's second glossy reflection, the river's second ripple read) keeps what it carries in scalars, picked by the
  counter with selects (`corner(w, k)` in `terrain_surface_core.slang`) or kept as the first pass's value, never
  indexed.
- A vector's component picked by a variable is picked by selects on D3D12 alone, inside `__target_switch`
  (`shape_quantile` in `clouds.slang`). Metal and SPIR-V keep the index: on an Apple M5 Pro (macOS 27.3.1) the selects
  let the clouds of an unchanged world differ by up to 0.006 from one drawing to the next, and the index does not.
  Why the selects do that on Metal is not known. `weather.render.features` compares the two drawings.
- Arrays with constant indices only, or a constant array (a `static const` table) are fine: DXC splits the first into
  registers and keeps the second as a constant table.

`dxil_metrics(code, out, error)` reads a DXIL container: its byte size, the bitcode size of its `DXIL` part (the
LLVM 3.7 bitstream), its total LLVM 3.7 instruction count across all function blocks (matching `dxc -dumpbin`:
238 instructions for `indexed.dxil`, 244 for `unrolled.dxil`) and its `alloca` records as `[8 x float]`.
`dxil_indexable_arrays(code, arrays, error)` returns the array list from the same scan. On the
library's 273 fragment and compute stages it finds the allocas `dxc -dumpbin` prints, stage for stage (2026-12-14).
`jage shader-compile --target dxil` and `jage shader-library --build --target dxil` print them.
A bitcode it cannot read to the end of its module block (a record or block cut off, an abbreviation that reads no
bits or more than 64) is an error with the reason, never a stage read in part.
`shaders.indexable` holds the rule: `the_dxil_reader_finds_the_arrays_a_stage_keeps_in_indexable_storage` reads the
two fixtures' stored DXIL on every host (and where DXC is compiles their sources and finds the same), and refuses
`indexed.dxil` with its bitcode cut at every word before its end;
`no_fragment_stage_of_the_library_keeps_a_local_array_in_indexable_storage_unless_listed` compiles every fragment
stage of the library to DXIL where the program finds DXC (section "DXC": on Windows the SDK's, on macOS and Linux once
`jage_dxc` built it; elsewhere the test says so), and fails a stage whose count of arrays differs from `engine/shaders/tests/dxil/allowed.txt`, the
listed exceptions as `<file> <entry> <count> <why>`, a malformed line of it, and a listed stage the library no
longer compiles. It compiles in the default profile, the one every in-tree D3D12 platform builds for (`windows`
declares no `SHADER_PROFILE` and the renderer takes the `slots` profile for the GL device only, so a D3D12 quality
tier never compiles in `low`).
Generic entries are checked with every bit of their argument set, as `library_requests` gives them, so the debug
views count too. When Slang or DXC changes and the fixtures' compare fails, a machine with DXC writes them
again: `jage shader-compile engine/shaders/tests/dxil/indexed.slang --entry fsMain --stage fragment --target dxil
--out engine/shaders/tests/dxil/indexed.dxil`, and the same for `unrolled`. Compute stages are
not checked: their arrays (`cluster_cull`'s per-thread light list, the clipmap's passes) hold per-thread lists the
indices of which are the data, and each pass's time is in the table below.

The library on 2026-12-14, every fragment and compute stage compiled to DXIL on the Windows mini PC (DXC of the Windows SDK
10.0.26100, generic entries with every bit set): 58 of 273 stages kept arrays before the fixes, 11 after, one of them a
fragment stage.

| Stage | Arrays before | Where they were | After |
|---|---|---|---|
| `lit.slang` `fsMain`, every lit stage that includes `lighting.slang` (graphs, particles, decals, HLOD, impostors) | 13 | the clipmap lookup's second loop (`continue` in `[unroll]`, ten `[8 x float]`), the glossy lobes (`float3 lobe[2]`) | 0 |
| `terrain_cdlod.slang` `fsTerrain`, `fsTerrainHoles` | 16 | the clipmap lookup's ten, the four corners' weights, layers and masks indexed by the layer loop | 0 |
| `terrain_lit.slang` `fsMain`, `fsMainDBuffer` | 34 | the clipmap lookup's ten twice, a splat group's four layers (`colour[4]`, `normal[4]` and eight `float4` lanes) | 0 |
| `water.slang` `fsMain0` to `fsMain23` | 17 | the clipmap lookup's ten, the zones' sea shares (`weight[16]`, `set[16]`), the river's two ripple reads (`read_slope[2]`, `read_variance[2]`) | 0 |
| `ocean.slang` `fsFrontDepthNormal`, `fsFrontDepthNormalLow` | 7 | the sea shares, the river's two ripple reads | 0 |
| `post_uber.slang`, `post_lut.slang` `fsMain` | 2 | AgX's loop over the three channels | 0 |
| `ambient_occlusion.slang` `fsHorizon` | 2 | the two sides' horizons | 0 |
| `contact_shadows.slang` `fsMarchLocal` | 1 | the four local lights' results (`continue` in `[unroll]`) | 0 |
| `water_shore.slang` `fsShoreHeight` | 2 | a frustum plane per pass (`continue` in `[unroll]`) | 0 |
| `terrain_sample_probe.slang` `fsTerrainSampleAt` | 9 | the corners, the twelve answer words | 0 |
| the debug views (`fsLit<all>` and the `*Debug` entries) | up to 55 | the above, the first three lights' shadow terms | 0 |
| `environment_bake.slang` `fsProjectSH` | 7 | nine SH bands and seven texels | 7, listed: the bake runs once |
| `portals_view.slang` `fsPortalsView` (2026-12-22) | 6 | a matrix row per pass, the slab test's and the edge test's three axes | 0, whole vectors |
| `clouds.slang` `fsMarch`, `fsSkyDeck` (2026-12-26), `clouds_march.slang` `csMarch` (2026-12-27) | 32 | the noise's quantile picked by a variable (10), the three octaves' phases (6), the points a ray notes before it lights them (16) | 16, listed: the notes, which save light marches (manual 38, "The light is taken after the march") |
| `clouds.slang` `fsShadowMap` (2026-12-26) | 2 | the noise's quantile picked by a variable | 0 |
| compute: `cluster_cull` `csMain` and `csFold` 5, `light_shafts` `csShafts` 11, `ocean` `csEvolve` 2, `cull_stage` `csGather`, `skinning` `csSkin`, `vegetation_stage` `csVegCount`, the clipmap's `csDistance`, `csFilter`, `csTrace` 1 each | | per-thread lists and tables | unchanged, not checked |

Timed on the Windows mini PC on 2026-12-14 (22:39 to 00:15 UTC, under `gpu.lock`, no build running): the large-world game's island flight of
the package at the low tier at Deck size (scene 1024x640), medians from frame 60, the arm's shader files laid over a copy
of the game's package (engine 7cb349d1b, its clipmap lookup main's). Forward pass and frame GPU in ms, each arm adding to the one above:

| Arm | Forward pass | Frame GPU |
|---|---|---|
| main (the lookup's first loop unrolled) | 44.9, 42.6 | 51.3, 49.4 |
| the lookup's second loop without `continue` | 43.1 | 49.3 |
| the glossy lobes | 43.2 | 49.4 |
| the terrain's corners | 46.3 | 52.9 (FXAA and post, which this arm leaves alone, 6 % slower in the same run as well) |
| the sea shares, AgX, AO and `terrain_lit` | 44.7 | 50.9 |
| the ripple reads, contact shadows and debug view: this change | 43.7, 43.1 | 49.6, 49.1 |

So after the first loop's fix nothing left in this flight costs beyond the runs' spread of about 2 ms: the arrays
read only by the second loop did not repeat the 40 percent the first loop's indexed writes cost (the arm
without any array was 74.4 ms against 73.8 ms with the first loop unrolled at 1536x864), and the removal
cost nothing either (post-uber 0.336 to 0.339 ms in every arm, cluster-cull 0.011 ms; AO, contact shadows, the
shore and `terrain_lit` do not run in the flight). The rule holds the library at none because one such stage was
enough for 40 percent and a new one shows only on a measured machine.

## DXIL debug budget

D3D12 WARP (`d3d10warp.dll` 10.0.26100.10248, DXC 10.0.26100.0) miscompiles or crashes (`0xC0000005`) in its
LLVM JIT when a single DXIL fragment stage grows too large (measured with `dxil_metrics` on the Windows mini PC on
2026-12-15: `fsLit<143488>` passed at 171,332 bytes and 20,433 LLVM 3.7 instruction records, miscompiled at
232,980 bytes and 28,509 instruction records, and `terrain_lit.slang` `fsMainDebug` crashed at 349,176 bytes
and 43,026 instruction records). Before debug specialisation, every `*Debug` fragment entry kept its dead play
lighting path behind a runtime `gCamera.debug_view != 0` guard and compiled all 28 shader debug views (27 in
`debug_color` plus stochastic view 27 in `lit.slang`) into one monolith (270,300 to 568,332 bytes and 33,720 to
69,613 LLVM 3.7 instruction records across the 9 debug entries).

Every debug fragment entry therefore returns unconditionally from `debug_color` with no dead play lighting path,
and `debug_color` (`lighting.slang`) compiles one of seven disjoint groups selected by `JAGE_DEBUG_GROUP` (0 to 6,
chapter 15 "Debug views"). `shaders.indexable` `no_debug_entry_exceeds_the_dxil_budget` compiles all 9 debug
fragment entries across all 7 groups (63 DXIL stages, each with the straight shadow edges' search, the larger of its two shadow forms) where DXC is and fails if any stage exceeds 163,840 bytes
(160 KiB, below WARP's proven-good 171,332 bytes), exceeds 19,500 LLVM 3.7 instruction records (below proven-good
20,433), or keeps any local array in indexable storage. Measured on the Windows mini PC on 2026-12-15: all 63 stages pass
with 0 indexable arrays. On 2026-12-23 the largest is `lit.slang` `fsLit<2147483647>` group 6 at 110,576 bytes and
13,242 instruction records. It held 162,272 bytes and 20,237 records, over the budget, while Lit called `debug_color` at two
places, once for unlit materials and once for lit ones: a stage calls it once, and `unlit_surface` gives that call an unlit
material's surface. A lookup that a stage inlines has one call site: `clipmap_sky`
calls `sample_level` once in its level loop, for the finer level first and the coarser one it blends into on the next
pass, where a second call site held 20,266 records. The search for the ground's stochastic cells stands once ahead of the loops that
read through it (chapter 42, "Measured: the cells' search in a stage"). `shaders.compile` `every_debug_view_group_compiles_clean`
compiles all 9 debug fragment entries across all 7 groups on Metal, SPIR-V and GLSL on every host.

## Low-profile Lit budget

The low profile's compilers inline a fragment whole, so a feature behind a runtime test costs its size
in every Lit program of the low tier (chapter 15, "Low-profile lit path", "Program size", with the
commits that grew it). `shaders.compile` `the_low_profile_lit_fragments_stay_within_their_size_budget`
compiles the nine Lit fragments the low tier draws most (the frame bits `kLitReduced | kLitShVertex |
kLitPcf1 | kLitProbeBlend` with Lit, Lit with normal and mask maps, with alpha clip, with emission, Simple Lit, Unlit,
skin Lit, Lit with maps while the camera has a shore field, and Lit with maps while `gi.bounce` is on) in the profile `low` for SPIR-V, Metal and HLSL and fails when one exceeds its row:
SPIR-V instructions counted from the module's words, Metal and HLSL as text bytes. The rows give
the measured sizes with the hue-preserving light limit (chapter 15, "The most light a target holds").
A bound from 2026-12-31 stays where the new size fits. The highest increase over a bound
is 251 bytes of Metal text and 195 bytes of HLSL. Every SPIR-V form fits its old bound. Lit held 7,605 instructions before the light of the
clipmap's cells and 7,821 with it; the lookup's rule for room edges (chapter 15, "Scene clipmap") adds 162,
the covered receiver's flatter plane (chapter 15, "Receiver bias") 288, placed mirrors with blended probes (chapter 15,
"Planar reflection probes") 1,103 on the library it came to,
and the clouds' shadow over the main light (chapter 38, "Cloud shadows") 137 with 2,290 Metal bytes and 1,637 HLSL bytes. The hemisphere under a
clipmap that comes in adds 104, the first part of its coarsest level 55 (chapter 15, "Scene clipmap"), the fade of the clouds' shadow map around
a new middle 95 (chapter 38), and the haze's table takes 135 away. A field in the camera block stands as text in every program, so new frame
constants alone make the Metal and HLSL text of each row longer, as the gusts' did by 242 and 230 bytes:

| Entry | SPIR-V instructions (bound) | Metal bytes (bound) | HLSL bytes (bound) | Before (SPIR-V, Metal, HLSL) |
|---|---|---|---|---|
| `fsLit<36974720>` Lit | 9,866 (9,896) | 161,695 (161,695) | 135,011 (135,011) | 16,905, 171,495, 144,518 |
| `fsLit<36976769>` with maps | 10,125 (10,155) | 163,139 (163,139) | 136,013 (136,013) | 17,151, 172,995, 145,524 |
| `fsLit<36976801>` with alpha clip | 10,236 (10,266) | 165,095 (165,095) | 137,730 (137,730) | 17,171, 173,195, 145,709 |
| `fsLit<36976785>` with emission | 10,193 (10,223) | 163,387 (163,387) | 136,197 (136,197) | 17,215, 173,241, 145,708 |
| `fsLit<36974848>` Simple Lit | 8,242 (8,259) | 161,472 (161,472) | 134,787 (134,787) | 15,851, 171,330, 144,352 |
| `fsLit<36701184>` Unlit | 2,336 (2,336) | 39,748 (39,748) | 34,439 (34,439) | 2,440, 39,407, 32,962 |
| `fsLit<37007488>` skin Lit | 12,292 (12,292) | 179,983 (179,983) | 151,451 (151,451) | 19,104, 188,279, 159,643 |
| `fsLit<305412225>` with maps and the shore surf | 12,317 (12,347) | 199,010 (199,010) | 167,859 (167,859) | - |
| `fsLit<36976769>` with maps and `JAGE_GI_BOUNCE` | 10,554 (10,584) | 169,552 (169,552) | 141,776 (141,776) | - |

The moving sun tile (chapter 15, "The moving tile") adds 42 SPIR-V instructions to Lit and 102 to skin Lit. Skin reads both projections in one loop and compares the distances in metres.
Unlit stays the same. The plain terrain program uses 13,858 instructions, 225,759 Metal bytes and 181,471 HLSL bytes.

The shore surf's swash has its own form (`kLitShore`, chapter 37). It adds 2,192 SPIR-V instructions,
35,871 Metal bytes and 31,846 HLSL bytes to Lit with maps. The other forms hold no text of it.

The clouds' heights over land and under a second layer (chapter 38, "Clouds and the land") add 82 SPIR-V instructions, 363 Metal bytes and
402 HLSL bytes to every row that takes the clouds' shadow, all but Unlit. The shore surf's row grows by 431 HLSL bytes, skin Lit by 355 Metal and 406 HLSL bytes.
The clipmap lookup in which every cell weighs in and none decides (chapter 15, "Scene clipmap")
adds 127 to 132 SPIR-V instructions, 2,684 to 2,704 Metal bytes and 2,436 to 2,448 HLSL bytes to every row that reads the sky visibility, all but Unlit, and with
gi.bounce 212 instructions, 4,478 and 4,290 bytes.
The lookup's answers of their own where no solid voxel stands round the point, for a surface in no voxel and for a wall or floor with nothing on it (chapter 15, "Scene clipmap", from "No solid voxel round the point" on)
add 397 to 399 SPIR-V instructions, 8,920 to 8,958 Metal bytes and 8,155 to 8,187 HLSL bytes to the same rows, with gi.bounce 492 instructions, 9,897 and 9,049 bytes, and 408 to 410 instructions to Terrain Lit's.
One text of the ways for both kinds of surface (chapter 15, "Scene clipmap", from "Solid voxels near" on) takes 44 or 45 SPIR-V instructions, 576 to 585 Metal bytes and 595 to 599 HLSL bytes out of
the same rows again, with gi.bounce 18 instructions, 85 and 13 bytes, and 44 or 45 instructions, 543 to 555 and 565 to 574 bytes out of Terrain Lit's. With gi.bounce it is less, as the light of four cells is read together, and Metal's text
calls that twice: its compiler keeps a loop round it as one, so `written_out` tells the targets apart.
A card runs less of it: the native code of a leaf's whole fragment for Apple's M1 family went from 18,786 to 17,240 arithmetic cycles, all branches counted, and from 440 to 307 stack loads and stores,
that of a wall's in the low profile with the one text from 14,932 to 13,771 and from 243 to 204.

"Before" is main at `f5f5d2782`, where the test fails on every row but Unlit. A feature that the low
tier needs and that takes a row over its bound raises that row in the same commit, with its cost in
chapter 15's table; one that it does not run compiles out by a profile rule, as the penumbra does
(`ProfileRules::shadow_penumbra`) and the final gather's read (`JAGE_PROFILE_LOW`), or by a form of its own, as the read of the cells' light does (`JAGE_GI_BOUNCE`, chapter 15). The case also holds that rule on the shader side: no Metal text of
the low profile holds `shadow_directional_penumbra`, and the default profile's `fsLit<36714625>` does. The case takes
about 22 s on the M5 Pro Mac mini.

## Precise floats

A source that defines `JAGE_PRECISE_FLOAT` to 1 (`#define JAGE_PRECISE_FLOAT 1`, found by `shaders::precise_float` in the source text) compiles without fused or reordered float operations on every target: the Slang session takes `FloatingPointMode` precise, and the Metal code of the Metal and SPIR-V-to-Metal targets starts with `#pragma METAL fp math_mode(safe)` and `#pragma METAL fp contract(off)`, which hold against the fast math Metal's runtime compile takes for every other library (chapter 08). `renderer/cull_stage.slang` is the one source that declares it: its decisions must match the CPU stage's bit for bit (chapter 15, "Cull stage"). It also wraps every product and sum in an opaque XOR with a zero word from its frame, so no backend compiler can fuse or reorder across them whatever its own defaults. What remains outside both is the handling of subnormal floats: D3D12 and Vulkan may flush them to zero in a shader where the CPU keeps them; a record whose values are that small (below 1.2e-38) can decide apart, and no scene of the tests has one.

## Centroid inputs

An input declared `centroid` is read inside the part of the pixel its triangle covers, on every target. Slang writes it as
`[[center_perspective]]` in Metal, which is the pixel's centre; `src/backend_slang.cpp` turns it into `[[centroid_perspective]]`, and
the key of a source that names a centroid input holds `metal-centroid`. The position keeps Metal's own rule. Test:
`compile.a_centroid_input_is_read_at_the_covered_part_on_metal_too`.

Where inside the covered part it is read differs by target. Direct3D takes the pixel's centre when the triangle covers every sample and
else the first covered sample, in the order of the samples; Metal and Vulkan promise a place inside both the pixel and the triangle and
leave it to the device. So the values of two devices differ a little at an edge, and no value leaves the range of the triangle's corners
on any of them. A test of such a value takes that range as its bound, never one device's picture.

Mesa's software device takes the covered part after the early depth test (`generate_fs_loop` of its `lp_state_fs.c` stores the mask, and
`calc_centroid_offsets` reads it), so there a border pixel's inputs also follow what was drawn before. Two frames of one scene whose draws
come in another order differ in single border pixels at several samples; a card and Metal draw them equal. Tests that change the order ask
for an equal picture everywhere else and allow this device few values and small steps: `memory.the_scene_stays_while_its_form_for_other_targets_is_made`,
`memory.a_kept_glass_loads_no_target_the_skys_pass_dropped` and `vegetation.render`, `camera_blocks_follow_a_door_turns_cuts_and_wind_with_matching_pixels`.

A centroid input's derivatives jump at a partly covered pixel, since its neighbours are read at other places of their pixels. A stage
that takes derivatives of such a value carries it twice.

`library/renderer/covered_inputs.slang` holds the words the lit programs write for it (`COVERED_INPUT`, `IF_COVERED`, `WORLD_CENTRE`,
`COVERED_POSITION`). They mean something under the define `JAGE_COVERED_INPUTS` alone, which the renderer sets where the target has
several samples a pixel (chapter 15, "Specular anti-aliasing"). Without it the same source has no centroid input and no second position:
at one sample every pixel's centre is covered, and an input more costs time in every fragment. With the define Lit's `world_position` is
centroid for the lookups of shadow and indirect light, and `world_centre` holds the same value at the pixel's centre for the triangle's
plane (`geometric_normal_of`), the flat normal, the wet surface's footprint, the shore's shift and the depth the stage compares or
writes; the skin's curvature divides the change of the normal by the change of the position and takes both at the covered part. Shader
graphs, their plants and the far-field meshes keep `world_position` at the centre, so a graph's Position node and its derivatives stay as
they were, and look light and shadow up at `covered_position`. The vertex colour, the light a tier computes at the vertices and what a
far-field vertex holds of its material are centroid in all of them. `SGVaryings` then holds the position and the view depth in one input
(`world_position_depth`), so that it stays at the fifteen inputs GLES 3.0 grants. Tests:
`compile.lit_reads_the_world_position_at_the_covered_part_and_its_derivatives_at_the_centre`,
`compile.programs_without_covered_inputs_hold_no_centroid_and_no_second_position` (Metal, HLSL and SPIR-V of Lit, the far-field meshes,
the ground splat, the plants and a graph).

## Invariant positions

Every vertex stage marks its position output invariant, so pipelines that share a vertex function and its inputs place each
vertex at the same position to the bit, whatever fragment stage, variant or render state they pair it with: the depth-normals
prepass and the forward pass, the occlusion prepass's `fsOccluder` and the forward pass (chapter 15, "Occlusion culling"), a
second draw with depth test Equal. At several samples a pixel the forward pass has a vertex function of its own ("Centroid inputs") that
computes the position by the same expressions and is held to the same rule. A shader source writes nothing for it: `src/backend_slang.cpp` adds it to the compiled code of a vertex stage:
- Metal (`metal` and `metal-via-spirv`): `[[position]]` becomes `[[position, invariant]]`, and the device compiles text with
  `MTLCompileOptions.preserveInvariance` and `jage build` libraries with `-fpreserve-invariance` (chapter 08, "Shader objects");
  without the option Metal ignores the qualifier. Under `MTLMathModeFast` the backend compiler otherwise schedules a vertex
  function's position math per pipeline: the same `vsLit` paired with a fragment stage without a discard and with
  `fsOccluder` placed occluder edges apart by up to two pixels.
- SPIR-V (`spirv`, and the SPIR-V that `metal-via-spirv` and both GLSL ES forms convert): an `OpDecorate <id> Invariant` (or
  `OpMemberDecorate` on a block member) beside the `BuiltIn Position` decoration, before validation; SPIRV-Cross turns it
  into `invariant gl_Position;` in GLSL ES text.
- D3D12 (`dxil`, `hlsl`): HLSL has no invariant position, so a vertex stage compiles in Slang's precise floating-point mode,
  which DXC takes as `-Gis` (IEEE strictness): no fused or reordered float operation in the vertex stage, so the driver
  computes each position from one sequence of operations in every pipeline.

The derivation key carries `invariance:1` in `kPipelineVersion`, so no cached vertex stage from before is taken.
`renderer.occlusiongpu` `the_prepasses_and_the_forward_pass_of_every_variant_write_byte_equal_depth` draws 24 turned and
scaled spheres in seven Lit variants (opaque, unlit, simple, clear coat, detail, alpha clip, fade) and compares the depth of
the depth-normals prepass, of the occlusion prepass and of the forward pass bit by bit, also from variant to variant.
`shaders.vulkan` `a_vertex_stage_declares_its_position_invariant` reads the declaration in the SPIR-V, the GLSL ES text and
the Metal text of Lit's vertex stage.

The invariance costs no measurable GPU time (`jage bench run renderer/hlod`, one library, the jage
built without the four changes against the one with them, five alternating runs, forward pass p50): the city layout with 20 000 props
without proxies 1.877 to 2.207 ms without against 1.866 to 3.385 ms with on an Apple M5 Pro (fastest runs 1.877 and
1.866 ms; its runs fall in two groups 0.3 ms apart either way, 1-minute load 5.4 to 6.0), 3.692 to 3.796 against
3.534 to 3.557 ms on an Apple M1 Max (load 3.2 to 6.0); the chapter layout's forest view with 3 000 props 1.311 against 1.305 ms
(fastest) on the M5 Pro and 2.313 to 2.953 against 2.226 to 2.930 ms on the M1 Max.

## Uniform blocks behind a loop

A shader that reads a uniform block inside a loop and again behind it reads that block once before the entry point's first branch or loop, and passes the value on. Software Vulkan (Mesa 25.2.8) otherwise ends the program with a read of a null pointer: it goes on where no pixel of a group is left, and a block's address first taken inside a loop is null for a pixel that was not in it. An early `return` counts as a loop here, because its function is compiled as one that runs once. `renderer/reflections.slang` does it with `march_steps`, the sky (`fsSky` in `renderer/skybox.slang`) with the camera's place; Metal draws the same picture to the bit and takes the same time.

Textures meet the same fault: the driver hands their descriptor on from block to block, and where no pixel of a group is left it is null. Two forms ended the program in `weather/clouds.slang`, and both have a plain way round:

- A short inner loop around the reads that ends with `break`: the march looked at the lower layer and then at the upper one. The second look is a turn of the march's own loop now.
- An early `return` in a function that is compiled into a loop: `column_of` left as soon as no cloud was in reach. It sets a flag now, skips the reads by it and returns once, at its end.

## Derivatives

`rhi/derivatives.slang` provides `fine_ddx`, `fine_ddy` and `fine_width`. HLSL's `ddx`, `ddy` and
`fwidth` are coarse on D3D12 (one value per 2x2 quad) while Metal and Vulkan return per-pixel
values; the module asks D3D12 for the fine variants so anti-aliased edges and reconstructed normals
match the shared reference images on every backend. Shaders use these instead of the built-ins.

On Metal (`Target::Metal` and `Target::MetalViaSpirv`), a fragment stage that reads screen-space
derivatives (`dfdx`, `dfdy`, `fwidth`, `calculate_clamped_lod`, `calculate_unclamped_lod`, or an
implicit-LOD `sample` or `sample_compare`, nested inside explicit-LOD calls included) and contains
no `discard_fragment` is rewritten by the compiler (`backend_slang.cpp`) when the Metal quad guard
is requested (`CompileRequest::metal_quad_guard` or `shaders::set_metal_quad_guard`, or inside
`core::in_test_scene()`) and `ProfileRules::metal_barycentrics` is on to accept
`float3 _jage_bary [[barycentric_coord]]` and start its body with the guard
`if (as_type<uint>(_jage_bary.x) == 0x7F800001u) return T{};` where `T` is the stage's return type.
The guard is the first statement and never wraps the returned value: with the test around the return value, Apple's
compiler service dies on large stages (`fsTerrain`, shader graphs with fog and the scene clipmap) as soon as the pipeline
has more than one sample and Metal's shader validation is on ("Compilation failed due to an interrupted connection:
XPC_ERROR_CONNECTION_INTERRUPTED"), with and without a pipeline archive (measured on the M5 Pro, macOS 27).
The guard is off by default in players, shipped shader census builds, benchmarks and the editor
(saving +1.0% to +5.1% forward GPU time on dense meshes on the Mac mini M5 Pro; chapter 15, "Opaque
graph stages without a discard") and turned on by `RenderSettings::metal_quad_guard` (`scene.metal_quad_guard`)
in reference, test, compare, recording and replay runs (chapter 08, "Flat values"). The derivation
key records the choice under key input `metal-fragment` (`metal-quad:2` when guarded,
`metal-quad:off` when unguarded), and `request_line` / `parse_request_line` carries the opt-in as
an optional thirteenth field so both variants coexist in the cache and a build's shader census asks
for the form the game uses. `MetalDevice::init()` reports
`MTLDevice.supportsShaderBarycentricCoordinates` (`rhi::Capabilities::shader_barycentrics`) through
`shaders::set_metal_barycentrics`, and profile `metal-no-barycentrics` (`kMetalNoBarycentricsProfile`)
or `shader_limits.<profile>.metal_barycentrics` turns hardware support off explicitly: Apple6 devices
(A13: iPhone 11, iPhone SE 2, iPad 9) lack barycentric coordinates and compile without the guard even
when requested, keeping shared quads and run-to-run drift (chapter 08, "The Metal floor", "Flat
values"). When the guard is active and a qualifying stage has a `void` return type or no fragment
entry, the compile fails with a `Metal quad guard` error instead of shipping
an unguarded stage. The live integer bit check cannot be folded away under fast math and stops the
Mac mini M5 Pro GPU (M1 Max and A-series not measured) from merging a 2 x 2 quad across an edge of
two indexed triangles, without emitting a `discard_fragment` that would turn off tile hidden-surface
removal. Tests `shaders.compile`
`metal_fragment_stages_with_quad_derivatives_and_no_discard_read_barycentrics`, `rhi.reference`
`a_flat_value_comes_from_the_first_vertex`, `renderer.shadergraphrender`
`opaque_graph_derivatives_match_between_indexed_and_unindexed_meshes` and `player.frame_host`
`default_player_compiles_without_metal_quad_guard_and_reference_run_with_it` pin the rewrite, the
default-off vs reference-on policy, the capability rule, the error path and the GPU result.

## Shader clock

No shader multiplies unwrapped float seconds by a rate. The CPU keeps the presentation time in
double (`RenderSettings::time_seconds`) and hands a shader either a phase it reduced itself or the
time split into whole periods: `renderer::shader_clock_split` writes the count of whole 256 s
periods in three bytes (wrapping after 2^32 s, 136 years) and the seconds within the period, zero
below zero and for a value that is not finite. The camera block carries it as `CameraData::clock`,
the water pass as `PassFrame::clock`, the GPU particles as `SimParams::clock`.
`rhi/shader_clock.slang`'s `clock_cycles(clock, rate)` returns the rate times those seconds as whole
cycles (modulo 2^32) and a fraction: the whole periods enter exactly (the rate's 256 s product is
split into parts whose products with a byte need no rounding) and the seconds within the period as
precisely as a float clock below 256 s, about rate x 1.5e-5 cycles; `|rate|` stays below 2^24.
`clock_phase` is the fraction, `frame_cycles` and `frame_phase` of common.slang read the camera
block's clock, and `renderer::clock_cycles` is the same computation on the CPU, operation for
operation in the source (Metal compiles with `MTLMathModeFast`, which may reassociate the last sum
of a byte's part, within 8e-6 cycles a byte).

A loop takes the phase: a repeating texture's scroll as `2 * frame_phase(rate / 2)`, the same
picture under Repeat and Mirror addressing, the water's flow phases, a sine. A lattice that does not
repeat takes the whole cycles into its integer cell and the fraction into the cell's coordinate, and
hashes the cell as an integer: the shore foams, the GPU particles' noise
scroll.

`_Time` wraps at `RenderSettings::shader_time_period`, the renderer settings key
`shader_time_period` (`kShaderTimePeriod`, 3600 s, when unset or not a positive number): `_Time.y`
is the seconds modulo the period and `x`, `z`, `w` its twentieth, double and triple, so a ported
`_Time.y * k` and a shader graph's Time node run continuously within the period and jump back once
at its end, invisibly for a loop whose period divides the project's (3600 s holds loops of 1 to 6,
8, 9, 10, 12, 15 and 16 s), as one step per period for any other; a project picks a period that is a
multiple of its loops. `_SinTime`, `_CosTime` and `unity_DeltaTime` come from the double seconds and
never wrap.

A quantity whose rate changes, like a drift along the wind, is integrated on the CPU by
`renderer::PhaseClock`: `advance(seconds, rate, period, max_step = 1)` adds rate times each step of
at most `max_step` seconds either way, places the value at rate times the seconds on its first call
and after a larger jump, keeps it modulo `period` and returns it as a float; `step` is what the last
call added (0 after a placement, for a history's reprojection) and `cells(cell)` hands the value as
whole cells modulo 2^32 and their fraction, for which a lattice that does not repeat advances with
the period `cell * 2^32`. The ocean's spectrum evolve multiplies its frequencies by the seconds
since its 64 s epoch, to which the CPU turned the spectrum in double (chapter 37), so that product
stays below 64 s.

Tests: `renderer.rendersettings` (`_Time` 30 days on equals the first hour's: 1000.3 against
2593000.25 before; the split clock's cycles at 30 days 2.7e-5 off the exact value where float
seconds were 0.18 off; PhaseClock's step back, jump and cells), `vfx.gpu` (a looping arc 30 days on spawns where it
did in its first hour, 0 pixels where 274 did; a noise scroll of -256 cells a second 2^24 s on, a
whole lattice wrap, is the field of its first hour). The water's own passes have no such test: their
ripples sample the ocean's cascades, whose spectrum turns on the presentation time without a period,
so no two frames 30 days apart are the same water; their flow phases are `clock_phase`, pinned by
the cases above.

## Cell hashes

`rhi/cell_hash.slang` holds `pcg_hash` and `hash_cell(cell, seed)`, integer hashes of a lattice
cell, bit-identical on every GPU and the same at any cell; `post_common.slang` re-exports them for
the post passes. JAGE/Water's shore foam (`water_surface.slang`) hashes its integer cell with them, the drift's whole cells
added to the cell (section "Shader clock"). A float hash of the kind `frac(p * (123.34, 456.21))` fails far out: from 1,150 cells
it keeps 16 values per axis, and as a float has 24 significant bits the fraction is zero from 2^23 / 456.21 = 18,388 cells, a constant
noise there (measured on a game's foam 100 km out and after 30 days of drift). A project's shader graph that needs a lattice hash takes
`pcg_hash` in its Custom Function. Gradient Noise, Simple Noise and Voronoi share integer lattice hashes
in `renderer/shadergraph_noise.slang` (chapter 21, "Noise hashes"). Float hashes remain in the bounded
screen-pixel noises (interleaved gradient noise), the terrain base blend and the flow foam.
The two overloads of `foam_noise` differ here. The shore passes the whole-cell shift separately
so the integer hash can apply it without losing the fractional part of the sample position.
The lattice coordinate is still the float sum of the camera-relative position and the render
origin: 7.8 mm at 100 km, 6.25 cm at 1,000 km.

## Instance index

A vertex stage that indexes the instance store reads `SV_JageInstance` (`renderer/instance_id.slang`,
included after the imports; the shader graph's code generator emits the same block): the instance
index including the draw's first instance. Slang's `SV_InstanceID` subtracts the base instance on Metal
(`[[instance_id]] - [[base_instance]]`) and on SPIR-V (`InstanceIndex - BaseInstance`), so a draw whose
records carry the instance base as first instance (chapter 08, "Draws with a count") would read
instance 0 there. Under `JAGE_VULKAN_BINDINGS`, `JAGE_BINDLESS_NATIVE_HANDLES` or `JAGE_BINDLESS_SLOTS` the macro is
`SV_VulkanInstanceID` (`InstanceIndex` on SPIR-V, `[[instance_id]]` on Metal, both with the base; `gl_InstanceID` in GLSL ES, where
the GL device draws with a first instance of 0 and carries a draw's base in the push block, as D3D12 does);
on D3D12, whose HLSL output keeps that semantic literally, it is `SV_InstanceID`, and the command
signature writes the base into push word 0 instead. A draw whose first instance is 0 reads the
same index either way. A source may define `SV_JageInstance` itself before the include.

## Matrix layout

The Slang session compiles every shader with column-major matrix layout, matching the engine's
`Mat4` (`engine/renderer/include/jage/renderer/math.hpp`): a matrix uploads as stored, `mul(M, v)`
in shader code is the same product as `M.transform(v)` on the CPU. The layout is part of the
shader cache key.

## Tests under a sanitizer

A sanitizer build (`jage::test::sanitized()`: `linux-asan`, `linux-ubsan`, `linux-tsan` and the Mac's sanitizer presets) runs the shader suites on a cut of their sweeps (`engine/shaders/tests/library_sample.hpp`); every other build compiles all of them as the sections above describe. A sweep over the engine library (`library_requests`, and `shaders.uniformity`'s own walk of the library) compiles one entry of each file, the one its file name picks (`swept_entry`, a hash of the name modulo the file's entry count), so every file of the library is compiled once per target and profile and the picks hold every stage; the tables of forward fragments (`the_forward_fragments_write_velocity_and_depth_only_with_the_motion_targets`) keep one row of each file the same way. A sweep over targets and variants (stochastic sampling, skin shading, the terrain masks) compiles its diagonal (`on_diagonal`, combination `i` takes value `i` modulo each axis, as chapter 21's shader graph sweeps do) and keeps each pair a fold-out check compares. The counts a check holds for the whole library (more than 100 push blocks, 9 debug forms, more than 150 entries with both GLSL ES forms) hold in the full builds; under a sanitizer the check holds its share of the sample. `compile` `a_sanitizer_library_sweep_compiles_one_entry_of_each_file_and_every_stage` pins the sample: every file, every stage, as many entries as files, and the uniformity walk's pick equal to the sweeps'.

In `shaders.gles` the sampled WGSL entries put an upper bound on the family's 2D units. Each additional entry can only leave less room or the same amount. The test requires the exact split once it has swept every entry of that file, including the extra variants. The walk and read budgets apply to each compiled entry.

What the sanitizer run still proves: the whole path of a compile under the sanitizer (key scan, shader roots, the Slang boundary, reflection, the uniformity pass, the SPIR-V layout and validator, SPIRV-Cross's Metal and GLSL ES forms, the indexed form, the cache's write and read) on every file of the library for every target and profile the suites name, and every test of the suites that compiles its own small shaders in full. That every entry compiles on every target is proven by the builds without a sanitizer: `linux-clang`'s `library` and `linux-noexcept`'s `shaders` every night, and `macos-clang` wherever it runs the suites.

Measured: before the cut the night's `linux (shaders, linux-asan)` ran out of its 240 minutes in runs 16545, 16652 and 17025 (2026-12-14: `shaders.compile` 3020 s, `shaders.uniformity` 2072, `shaders.platform` 2, `shaders.vulkan` 6272, `shaders.targets` 76, and `shaders.gles` cut after 2531 s), because each Slang compile takes about 15 to 25 times its time on a Mac in the instrumented debug process (cold, one case at a time: `no_play_entry_carries_a_debug_view` 44 s on the M5 Pro Mac mini, 925 s under `linux-asan` on the Linux test server). With the cut, the same suites, one case at a time on a cold shader cache in a `linux-asan` container on the Linux test server (2026-12-14, load 12 to 27), took 738 s for `shaders.compile` (2273 s without it), 400 for `shaders.uniformity` (2316), 3 for `shaders.platform` (1), 1187 for `shaders.vulkan` (5684), 73 for `shaders.targets` (79) and 659 for `shaders.gles` (3623): 3060 s against 13976, 51 minutes of tests where the night took more than its 240. The full sweeps under `macos-clang` on the M5 Pro Mac mini took 121, 107, 1, 239, 7 and 120 s through ctest, cold.
