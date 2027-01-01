# What a build downloads

Start with the preset and platform you intend to build. CMake fetches the applicable rows below into `build/_deps` by default. [JageDownload.cmake](../../cmake/JageDownload.cmake) checks the pinned hashes. Each recipe names the precise archive, tag or commit and digest. A local SDK or a populated dependency folder can satisfy a recipe without a download.

The source licence for JAGE does not change the terms of a download. For an engine package, read `THIRD_PARTY_NOTICES.txt`. For a player, check the selected entries in `runtime-notices.json` and the notices in the finished game. [JageThirdParty.cmake](../../cmake/JageThirdParty.cmake) assembles them. Keep the vendor terms with the corresponding files. See [credits](credits.md) for material already in this repository.

## Platform and compiler files

| Download and source | When and where it goes | Terms and build recipe |
|---|---|---|
| [Intel XeSS 3.0.2](https://github.com/intel/xess), two headers, `libxess.dll`, `LICENSE.txt` and `third-party-programs.txt` | Windows graphics builds, DLL beside the engine and player | Intel Simplified Software License and separate third-party terms in the two downloaded texts. [JageXess.cmake](../../cmake/JageXess.cmake) |
| [Microsoft.Direct3D.D3D12 1.621.0](https://www.nuget.org/packages/Microsoft.Direct3D.D3D12/1.621.0), NuGet package | The Windows engine holds `D3D12/D3D12Core.dll` and the licence for the Agility runtime; a built game holds both only with the setting "Also run on Windows 10". The build tree's own `jage` and `jage-dev` also get its debug layer `d3d12SDKLayers.dll`, which no installed engine and no game contains | Microsoft Software License Terms for Microsoft DirectX, package `LICENSE.txt`. [JageD3D12Agility.cmake](../../cmake/JageD3D12Agility.cmake) |
| [Slang 2026.19](https://github.com/shader-slang/slang/releases), host compiler archive | Shader compiler builds, editor and bake tools | Apache-2.0 WITH LLVM-exception and archive third-party notices. [JageSlang.cmake](../../cmake/JageSlang.cmake) |
| [DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler) 1.10.2611 and [DirectX-Headers](https://github.com/microsoft/DirectX-Headers) | On Linux and macOS the `jage_dxc` target fetches source at build time and builds the engine's DXIL compiler. Windows takes `dxcompiler.dll` and `dxil.dll` from the installed Windows SDK or `JAGE_DXC_DIR` | DXC [NCSA](../../cmake/dxc/LICENSE.TXT) and [third-party notices](../../cmake/dxc/ThirdPartyNotices.txt), DirectX-Headers MIT. The [Windows SDK's terms](../../cmake/dxc/WINDOWS-SDK-LICENSE.TXT) also apply to its binaries. [JageDxcBuild.cmake](../../cmake/JageDxcBuild.cmake), [JageSlang.cmake](../../cmake/JageSlang.cmake) |
| [LLVM source release](https://github.com/llvm/llvm-project/releases) | The `jage_lld` target on macOS builds lld and llvm-objcopy for the Linux game toolchain | [Apache-2.0 WITH LLVM-exception](../../cmake/lld/LICENSE.TXT). [JageLldBuild.cmake](../../cmake/JageLldBuild.cmake) |
| [.NET SDK 10.0.405](https://dotnet.microsoft.com/en-us/download/dotnet/10.0) and [.NET 10.0.16 packages](https://www.nuget.org/packages/Microsoft.NETCore.App.Runtime.win-x64/10.0.16) | C# builds. The SDK comes from `builds.dotnet.microsoft.com` or `JAGE_DOTNET_ROOT`. NuGet supplies the target runtime, NativeAOT, ILCompiler and ILLink packages | The SDK licence is MIT on macOS and Linux and Microsoft .NET Library terms on Windows. The Windows NativeAOT pack and ILCompiler carry MIT terms. Check each package's licence and third-party notices separately. [JageDotnet.cmake](../../cmake/JageDotnet.cmake) |
| [Mono browser runtime](https://www.nuget.org/packages/Microsoft.NETCore.App.Runtime.Mono.multithread.browser-wasm), WebAssembly SDK tasks and ILLink from NuGet | C# for the web | Runtime licence and notices from the pack, MIT for the SDK tasks. [JageWebCSharp.cmake](../../cmake/JageWebCSharp.cmake) |
| [nanobind 3.1.0](https://pypi.org/project/nanobind/3.1.0/), PyPI source archive | Python bindings, when enabled | BSD-3-Clause. [JagePython.cmake](../../cmake/JagePython.cmake) |

## Rendering, geometry and input

| Download and source | Use | Terms and build recipe |
|---|---|---|
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) | Vulkan declarations | Apache-2.0 OR MIT. [JageVulkanHeaders.cmake](../../cmake/JageVulkanHeaders.cmake) |
| [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) | Shader translation | Apache-2.0. [Shader build](../../engine/shaders/CMakeLists.txt) |
| [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), selected files | FSR 3.1 upscaling | MIT. [JageFidelityFx.cmake](../../cmake/JageFidelityFx.cmake) |
| [Dawn emdawnwebgpu](https://github.com/google/dawn/releases) | WebGPU port for Emscripten | BSD-3-Clause. [JageEmdawnwebgpu.cmake](../../cmake/JageEmdawnwebgpu.cmake) |
| [Arm astc-encoder 5.7.1](https://github.com/ARM-software/astc-encoder) | ASTC texture compression | Apache-2.0. [JageAstcEncoder.cmake](../../cmake/JageAstcEncoder.cmake) |
| [Jolt Physics 5.6.0](https://github.com/jrouwe/JoltPhysics) | Physics | MIT. [JageJolt.cmake](../../cmake/JageJolt.cmake) |
| [Recast Navigation 1.6.0](https://github.com/recastnavigation/recastnavigation) | Navigation meshes | Zlib. [JageRecast.cmake](../../cmake/JageRecast.cmake) |
| [Manifold 3.5.4](https://github.com/elalish/manifold) and [Clipper2](https://github.com/AngusJohnson/Clipper2) | Solid geometry | Manifold Apache-2.0, MIT for svd.h, SunPro notice for math.h. Clipper2 BSL-1.0. [JageManifold.cmake](../../cmake/JageManifold.cmake) |
| [Handcraft](https://github.com/kevintngo/handcraft) | Licence and, in test builds, the hand clip bank, bindings, catalogue and object data | MIT. [JageHandcraft.cmake](../../cmake/JageHandcraft.cmake) |
| [SDL_GameControllerDB](https://github.com/mdqinc/SDL_GameControllerDB) | Controller mappings and licence | Zlib. [JageControllerDatabase.cmake](../../cmake/JageControllerDatabase.cmake) |
| [Vulkan validation layers](https://github.com/KhronosGroup/Vulkan-ValidationLayers/releases) | Optional mobile development builds | Apache-2.0 with MIT, BSL-1.0 and BSD-2-Clause exceptions listed in the archive. [JageVulkanValidationLayers.cmake](../../cmake/JageVulkanValidationLayers.cmake) |
| [ARCore](https://developers.google.com/ar), SDK header and Google Maven archive | Optional mobile AR | ARCore Additional Terms of Service, Apache-2.0 and other dependency notices. [JageArCore.cmake](../../cmake/JageArCore.cmake) |

## Text, media and transport

| Download and source | Use | Terms and build recipe |
|---|---|---|
| [HarfBuzz 15.2.0](https://github.com/harfbuzz/harfbuzz/releases) | Text shaping | MIT. [JageHarfBuzz.cmake](../../cmake/JageHarfBuzz.cmake) |
| [Noto](https://github.com/notofonts) Sans, Arabic, Hebrew, Thai and CJK, [Noto Color Emoji](https://github.com/googlefonts/noto-emoji) | Default fonts and their licence files, including regular and bold text faces | SIL Open Font License 1.1. [JageFonts.cmake](../../cmake/JageFonts.cmake) |
| [Opus 1.6.1](https://downloads.xiph.org/releases/opus/) or [MacPorts mirror](https://distfiles.macports.org/libopus/) | Audio codec | BSD-3-Clause. [JageOpus.cmake](../../cmake/JageOpus.cmake) |
| [stb_vorbis.c](https://github.com/nothings/stb) | Vorbis audio | MIT or public domain. [JageStb.cmake](../../cmake/JageStb.cmake) |
| [minimp3](https://github.com/lieff/minimp3) | MP3 decoding | CC0-1.0. [JageMinimp3.cmake](../../cmake/JageMinimp3.cmake) |
| [dav1d 1.5.5](https://download.videolan.org/pub/videolan/dav1d/) | Linux video playback | BSD-2-Clause. [JageDav1d.cmake](../../cmake/JageDav1d.cmake) |
| [libsodium 1.0.22](https://download.libsodium.org/libsodium/releases/) or [GitHub release](https://github.com/jedisct1/libsodium/releases) | Runtime library | ISC. [JageSodium.cmake](../../cmake/JageSodium.cmake) |
| [ngtcp2 1.25.0](https://github.com/ngtcp2/ngtcp2/releases) and [picotls](https://github.com/h2o/picotls) | WebTransport | MIT for both. [JageQuic.cmake](../../cmake/JageQuic.cmake) |
