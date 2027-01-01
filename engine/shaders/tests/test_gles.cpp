// shaders.gles: the glsl-es and glsl-es-indexed targets and the slots profile (manual 07, "GLSL ES", "Texture slots", "Records").
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"

#include "glsl_shape.hpp"
#include "library_sample.hpp"
#include "wgsl_walk.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sh = jage::shaders;
namespace p = jage::platform;

namespace {

sh::CompileResult compile_in(sh::CompileRequest req) {
    const std::string dir(p::parent_path(p::normalize(req.source_path)));
    req.search_paths.push_back(dir.empty() ? std::string(".") : dir);
    return sh::compile(req);
}

// Entries with no GL form, each with its reason: all of a file, its compute entries or one; every other entry compiles.
struct NoGlForm { const char* file; const char* entry; const char* reason; };
constexpr NoGlForm kNoGlForm[] = {
    {"renderer/cull_stage.slang", "*", "the GPU cull stage writes buffers: GL culls on the CPU (culling.stage cpu)"},
    {"renderer/occlusion.slang", "*", "occlusion culling writes buffers: off on GL (culling.occlusion off)"},
    {"renderer/occlusion_receivers.slang", "vsReceivers", "the shadow views' receiver pass reads the occlusion stage's buffers: off on GL (culling.occlusion off)"},
    {"renderer/occlusion_view.slang", "*", "the occlusion debug views read the GPU stage's buffers: off on GL"},
    {"renderer/portals_view.slang", "*", "debug view 29 reads its cells and portals from a storage buffer: off where fragment stages read none"},
    {"renderer/cluster_cull.slang", "*", "the cluster lists are built on the CPU on GL"},
    {"renderer/vegetation_stage.slang", "*", "the vegetation GPU stage writes buffers: GL grows and culls the cells on the CPU (vegetation.stage cpu)"},
    {"renderer/vegetation_lean.slang", "*", "the vegetation GPU stage's: GL's vertex stage bends the plants itself"},
    {"renderer/skinning.slang", "compute", "csSkin writes vertex buffers: GL runs vsSkin through vertex capture"},
    {"vfx/vfx_particles.slang", "compute", "the GPU simulation and csExpand write buffers: GL runs the CPU simulation and expands through vertex capture"},
    {"renderer/depth_pyramid_build.slang", "*", "the depth pyramid is a storage buffer written by compute: GL builds a texture pyramid by fragment passes"},
    {"renderer/depth_resolve.slang", "*", "multisampled linear depth resolve reads gTexturesMS: GL resolves by hardware blit"},
    {"renderer/exposure.slang", "*", "the histogram writes a buffer: GL meters the mean by a fragment downsample"},
    {"weather/sky_tables.slang", "*", "the sky tables are written where RGBA32F is writable: GL takes the CPU table (sky.gpu_tables false)"},
    {"weather/rain.slang", "csFind", "GL tests the drop's path in vsMain"},
    {"weather/rain.slang", "csDrops", "GL lights the drops in vsMain without a storage buffer"},
    {"weather/rain_order.slang", "csOrder", "GL draws all cells in order without an indirect draw"},
    {"weather/rain.slang", "vsDrops", "GL draws the drops with vsMain without a storage buffer"},
    {"renderer/jage_gi_capture.slang", "*", "the final gather reads the scene clipmap, which GL draws without"},
    {"renderer/jage_gi_trace.slang", "*", "the final gather reads the scene clipmap, which GL draws without"},
    {"renderer/reflections.slang", "*", "the traced reflections read the scene clipmap's 3D textures by compute: no GL class traces"},
    {"renderer/reflections_filter.slang", "*", "the traced reflections' filter writes an RG16F image, which GLSL ES lacks: no GL class traces"},
    {"renderer/reflections_surface.slang", "*", "the traced reflections read the scene clipmap's 3D textures by compute: no GL class traces"},
    {"renderer/scene_clipmap_bounce_filter.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_direct.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_distance.slang", "*", "the scene clipmap writes 3D textures by compute: off on GL, whose graphics form reads no clipmap"},
    {"renderer/scene_clipmap_fade.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_fade_keep.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_filter.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_gather.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_keep.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_probe.slang", "*", "the scene clipmap's probe reads its 3D textures by compute"},
    {"renderer/scene_clipmap_reach.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_scatter.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_trace.slang", "*", "the scene clipmap writes 3D textures by compute"},
    {"renderer/scene_clipmap_view.slang", "*", "debug view 17 reads the scene clipmap's integer 3D textures, which GL draws without"},
    {"water/ocean.slang", "compute", "the ocean writes textures by compute: GL sums the CPU sampler's modes into the cascades by fragment passes (water/ocean_modes.slang)"},
    {"water/wake_mips.slang", "*", "the wake mips are written by compute: GL writes them by fragment passes (water/box_mips.slang)"},
    {"renderer/upscaler_xess_inputs.slang", "*", "XeSS runs on D3D12 only and its inputs are written by compute into storage images: GL has neither"},
    {"renderer/fsr3_prepare_inputs.slang", "*", "FSR writes storage images and buffers from compute, with atomics: the GL backend has no FSR and refuses it"},
    {"renderer/fsr3_luma_pyramid.slang", "*", "FSR's luma pyramid is SPD in compute with a buffer atomic and storage images: the GL backend has no FSR"},
    {"renderer/fsr3_shading_change_pyramid.slang", "*", "FSR's shading change pyramid is SPD in compute into storage images: the GL backend has no FSR"},
    {"renderer/fsr3_shading_change.slang", "*", "FSR's shading change is written by compute into a storage image: the GL backend has no FSR"},
    {"renderer/fsr3_prepare_reactivity.slang", "*", "FSR's reactivity is written by compute into storage images it reads back: the GL backend has no FSR"},
    {"renderer/fsr3_luma_instability.slang", "*", "FSR's luma history is written by compute into storage images: the GL backend has no FSR"},
    {"renderer/fsr3_accumulate.slang", "*", "FSR's accumulation is written by compute into storage images it reads back: the GL backend has no FSR"},
    {"renderer/fsr3_rcas.slang", "*", "FSR's sharpening is written by compute into a storage image: the GL backend has no FSR"},
    {"renderer/fsr3_clear.slang", "*", "FSR's clears write storage images and buffers from compute: the GL backend has no FSR"},
    {"renderer/fog_lights.slang", "*", "the lamps' light in the fog is an RGBA16F image written by compute and read by its bindless index: GL writes none and keeps the fog without it"},
    {"renderer/light_shafts.slang", "*", "the light shafts' volume is an R16F image written by compute and read by its bindless index: GL writes none and keeps the unshaded fog"},
    {"renderer/terrain_cdlod.slang", "csTerrainSurface", "a test probe of compute devices"},
    {"renderer/terrain_cdlod.slang", "csTerrainSampleAt", "the sample probe writes a buffer: GL answers it by a fragment pass (renderer/terrain_sample_probe.slang)"},
    {"renderer/terrain_relief_compose.slang", "*", "the terrain relief is off on slot devices (relief_wanted: binding TextureSlots)"},
    {"renderer/view_mode_edges.slang", "*", "a fragment knows its barycentric coordinates from ES 3.2 on: a GL device unrolls a mesh's triangles (renderer/view_modes.slang)"},
    {"rhi/ordering.slang", "csConsume", "an RHI compute test shader writing buffers"},
    {"rhi/storage_read.slang", "*", "an RHI compute test shader writing buffers"},
    {"rhi/storage_rw.slang", "*", "an RHI storage texture test of compute devices"},
    {"rhi/storage_layers.slang", "*", "an RHI storage texture test of compute devices"},
    {"rhi/storage_mip.slang", "*", "an RHI storage texture test of compute devices"},
    {"rhi/storage_volume.slang", "*", "an RHI storage texture test of compute devices"},
    {"rhi/storage_fragment.slang", "fsWrite", "a fragment stage writing a storage texture: GL graphics stages write no image"},
    {"probe.slang", "csMain", "the library probe's compute entry writes a buffer"},
};

const NoGlForm* no_gl_form(const std::string& file, const std::string& entry, sh::Stage stage) {
    for (const NoGlForm& n : kNoGlForm) {
        const std::string_view e = n.entry;
        if (file.ends_with(n.file) && (e == "*" || (e == "compute" && stage == sh::Stage::Compute) || entry == e)) return &n;
    }
    return nullptr;
}

std::string library_file(const std::string& path) {
    const std::string lib = p::normalize(sh::engine_library_path());
    const std::string n = p::normalize(path);
    return n.starts_with(lib + "/") ? n.substr(lib.size() + 1) : n;
}

bool contains(const std::string& text, std::string_view what) { return text.find(what) != std::string::npos; }

// glslangValidator, the reference compiler (a test tool of the Linux container, never shipped); empty when this host has none
bool glslang_present() {
    p::ProcessResult r;
    const std::string_view args[] = {"--version"};
    return p::run_process(p::ProgramClass::Toolchain, "glslangValidator", args, r) && r.exit_code == 0;
}

// The .slang files below a directory, sorted
std::vector<std::string> slang_files(const std::string& dir) {
    std::vector<std::string> files;
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(dir, entries)) return files;
    for (const p::FileInfo& e : entries) {
        const std::string path = p::join(dir, e.name);
        if (e.directory && !e.link) {
            for (std::string& f : slang_files(path)) files.push_back(std::move(f));
        } else if (e.name.ends_with(".slang")) {
            files.push_back(path);
        }
    }
    return files;
}

// A record_at<Type, N> of a source, N written as a number
struct RecordRead { std::string type; std::string texels; };

std::string trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return std::string(s);
}

std::vector<RecordRead> record_reads(const std::string& text) {
    std::vector<RecordRead> reads;
    constexpr std::string_view kReader = "record_at<";
    for (std::size_t at = text.find(kReader); at != std::string::npos; at = text.find(kReader, at + 1)) {
        const std::size_t first = at + kReader.size();
        const std::size_t comma = text.find(',', first);
        const std::size_t close = text.find('>', first);
        if (comma == std::string::npos || close == std::string::npos || comma > close) continue;
        RecordRead r{trimmed(std::string_view(text).substr(first, comma - first)), trimmed(std::string_view(text).substr(comma + 1, close - comma - 1))};
        if (r.texels.empty() || r.texels.find_first_not_of("0123456789") != std::string::npos) continue;
        reads.push_back(std::move(r));
    }
    return reads;
}

// The source compiled for glsl-es with an entry that static_asserts each read's N against its record's size; a module is imported with units of every type, a family is copied
sh::CompileResult check_record_texels(const std::string& dir, const std::string& path, const std::string& text, const std::vector<RecordRead>& reads) {
    std::string probe;
    const std::size_t module = text.find("\nmodule ");
    if (text.starts_with("module ") || module != std::string::npos) {
        const std::size_t name = module == std::string::npos ? 7 : module + 8;
        probe = "#define JAGE_SLOTS_2D 6\n#define JAGE_SLOTS_CUBE 1\n#define JAGE_SLOTS_ARRAY 6\n#define JAGE_SLOTS_3D 1\nimport " +
                text.substr(name, text.find(';', name) - name) + ";\n";
    } else {
        probe = text + "\n";
    }
    probe += "[shader(\"fragment\")]\nfloat4 fsRecordTexels() : SV_Target {\n";
    for (const RecordRead& r : reads) {
        probe += "    static_assert(" + r.texels + " == (sizeof(" + r.type + ") + 15) / 16, \"record_at<" + r.type + ", " + r.texels +
                 ">: N is not the record's size in 16-byte texels\");\n";
    }
    probe += "    return float4(0.0);\n}\n";
    const std::string probe_path = p::join(dir, "record_texels_" + std::string(p::file_name(path)));
    sh::CompileRequest req;
    req.source_path = probe_path;
    const std::string lib = sh::engine_library_path();
    req.search_paths = {dir, std::string(p::parent_path(p::normalize(path))), p::join(lib, "rhi"), p::join(lib, "renderer")};
    req.entry = "fsRecordTexels";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    if (!p::write_text(probe_path, probe)) return sh::CompileResult{};
    return sh::compile(req);
}


std::size_t count_of(std::string_view s, std::string_view what) {
    std::size_t n = 0;
    for (std::size_t at = s.find(what); at != std::string_view::npos; at = s.find(what, at + 1)) ++n;
    return n;
}

// The index of each `<call>[` in a text: the text up to its closing bracket
std::vector<std::string> indices_of(std::string_view text, std::string_view call) {
    std::vector<std::string> out;
    for (std::size_t at = text.find(call); at != std::string_view::npos; at = text.find(call, at + 1)) {
        const std::size_t first = at + call.size(), close = text.find(']', first);
        if (close != std::string_view::npos) out.emplace_back(text.substr(first, close - first));
    }
    return out;
}

bool same_reflection(const sh::CompileResult& a, const sh::CompileResult& b) {
    if (a.bindings.size() != b.bindings.size() || a.outputs.size() != b.outputs.size() || a.inputs.size() != b.inputs.size()) return false;
    for (std::size_t i = 0; i < a.bindings.size(); ++i) {
        const sh::Binding &x = a.bindings[i], &y = b.bindings[i];
        if (x.name != y.name || x.kind != y.kind || x.set != y.set || x.slot != y.slot || x.count != y.count || x.size != y.size || x.writable != y.writable || x.sampler_slot != y.sampler_slot || x.texture != y.texture) return false;
    }
    for (std::size_t i = 0; i < a.outputs.size(); ++i)
        if (a.outputs[i].name != b.outputs[i].name || a.outputs[i].location != b.outputs[i].location || a.outputs[i].components != b.outputs[i].components) return false;
    for (std::size_t i = 0; i < a.inputs.size(); ++i)
        if (a.inputs[i].semantic != b.inputs[i].semantic || a.inputs[i].location != b.inputs[i].location || a.inputs[i].components != b.inputs[i].components) return false;
    return true;
}

// glslangValidator's verdict on a text written to `path`; empty when it passes
std::string glslang_failure(const std::string& path, std::string_view text) {
    if (!p::write_text(path, std::string(text))) return "cannot write " + path;
    p::ProcessResult v;
    const std::string_view args[] = {path};
    if (!p::run_process(p::ProgramClass::Toolchain, "glslangValidator", args, v)) return "glslangValidator does not run";
    return v.exit_code == 0 ? std::string() : v.stdout_text + v.stderr_text;
}

// The first argument of a call whose open parenthesis is at `open`: the text up to its comma or close at depth 0, trimmed
std::string first_argument(std::string_view text, std::size_t open) {
    int depth = 0;
    std::size_t at = open + 1;
    for (; at < text.size(); ++at) {
        const char c = text[at];
        if (c == '(' || c == '[' || c == '<') ++depth;
        else if ((c == ')' || c == ']' || c == '>') && depth > 0) --depth;
        else if ((c == ',' || c == ')') && depth == 0) break;
    }
    return trimmed(text.substr(open + 1, at - open - 1));
}
}  // namespace

// Every entry of the GL path compiles to GLSL ES 3.00 (3.10 compute), passes the reference compiler, reads no storage
// block or image in a graphics stage, gathers through fetches, keeps the push block size of the other targets and fits the 14 slot units
JAGE_TEST(gles, every_engine_entry_compiles_to_glsl_es_or_is_listed_with_its_reason) {
    const jage::test::TempDir tmp("shader-gles");
    const bool glslang = glslang_present();
    if (!glslang) std::printf("    glslangValidator is not on this host's path: the texts are not run through the reference compiler here (the Linux container's night does)\n");
    // the Linux night installs it and sets JAGE_REQUIRE_GLSLANG=1, so a missing validator fails there instead of skipping the texts
    std::string required;
    JAGE_CHECK(glslang || !p::get_env("JAGE_REQUIRE_GLSLANG", required) || required.empty() || required == "0");
    const std::vector<sh::CompileRequest> requests = sh::library_requests(sh::Target::GlslEs, sh::kSlotsProfile);
    const std::vector<sh::CompileRequest> compiled = sh::test::swept(requests);
    std::map<std::string, bool> rows_used;
    for (const sh::CompileRequest& req : requests)
        if (const NoGlForm* row = no_gl_form(library_file(req.source_path), req.entry, req.stage)) rows_used[std::string(row->file) + " " + row->entry] = true;
    std::size_t ok = 0, listed = 0, validated = 0;
    for (const sh::CompileRequest& req : compiled) {
        const std::string file = library_file(req.source_path);
        const sh::CompileResult r = compile_in(req);
        const NoGlForm* row = no_gl_form(file, req.entry, req.stage);
        // a row excuses a missing GL form, never a resource that takes an engine table's name
        if (contains(r.diagnostics, "takes the name of an engine table")) std::printf("    %s %s: %s", file.c_str(), req.entry.c_str(), r.diagnostics.c_str());
        JAGE_CHECK(!contains(r.diagnostics, "takes the name of an engine table"));
        if (!r.ok) {
            if (row == nullptr) std::printf("    %s %s has no GL form and no row:\n%s\n", file.c_str(), req.entry.c_str(), r.diagnostics.c_str());
            JAGE_CHECK(row != nullptr);
            ++listed;
            continue;
        }
        if (row != nullptr && req.stage != sh::Stage::Compute) std::printf("    %s %s compiles but is listed as without a GL form: %s\n", file.c_str(), req.entry.c_str(), row->reason);
        JAGE_CHECK(row == nullptr || req.stage == sh::Stage::Compute);
        // a listed compute entry compiles, but no GL class runs it: its text is not held to the ES rules
        if (row != nullptr) { ++listed; continue; }
        const std::string text(r.code.begin(), r.code.end());
        const bool compute = req.stage == sh::Stage::Compute;
        JAGE_CHECK(text.starts_with(compute ? "#version 310 es\n" : "#version 300 es\n"));
        if (!compute) {
            const bool storage = contains(text, " buffer ") || contains(text, "std430") || contains(text, "image2D") || contains(text, "image3D") || contains(text, "imageStore");
            if (storage) std::printf("    %s %s declares a storage block or an image\n", file.c_str(), req.entry.c_str());
            JAGE_CHECK(!storage);
            // functions of ES 3.10: the reference compiler refuses them too, but only on a host that has it
            for (const char* later : {"textureGather", "bitCount(", "findMSB(", "findLSB(", "bitfield"}) {
                if (contains(text, later)) std::printf("    %s %s calls %s in a GLSL ES 3.00 text\n", file.c_str(), req.entry.c_str(), later);
                JAGE_CHECK(!contains(text, later));
            }
        }
        std::uint32_t units = 0;
        for (const sh::Binding& b : r.bindings)
            if (b.set == 1 && b.kind == sh::BindingKind::Texture && b.slot <= 3) units += b.count;
        if (units > sh::kSlotUnits) std::printf("    %s %s reads %u slot units\n", file.c_str(), req.entry.c_str(), units);
        JAGE_CHECK(units <= sh::kSlotUnits);
        // the push block has the size the low profile's SPIR-V gives it (shaders.vulkan's rule)
        sh::CompileRequest spirv = req;
        spirv.target = sh::Target::Spirv;
        spirv.profile = "low";
        const sh::CompileResult vk = compile_in(spirv);
        std::uint32_t es_push = 0, vk_push = 0;
        for (const sh::Binding& b : r.bindings) if (b.kind == sh::BindingKind::PushConstant) es_push = b.size;
        for (const sh::Binding& b : vk.bindings) if (b.kind == sh::BindingKind::PushConstant) vk_push = b.size;
        // a compute text reflects what it declares: an entry that never reads the push block has none, and the device pushes nothing
        const bool push_ok = !vk.ok || es_push == vk_push || (compute && es_push == 0 && !contains(text, "gPush"));
        if (!push_ok) std::printf("    %s %s: push block %u bytes, %u in SPIR-V\n", file.c_str(), req.entry.c_str(), es_push, vk_push);
        JAGE_CHECK(push_ok);
        if (glslang) {
            const std::string out = p::join(tmp.path(), "entry" + std::to_string(ok) + (compute ? ".comp" : req.stage == sh::Stage::Vertex ? ".vert" : ".frag"));
            JAGE_CHECK(p::write_text(out, text));
            p::ProcessResult v;
            const std::string_view args[] = {out};
            JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "glslangValidator", args, v));
            if (v.exit_code != 0) std::printf("    %s %s fails the reference compiler:\n%s%s\n", file.c_str(), req.entry.c_str(), v.stdout_text.c_str(), v.stderr_text.c_str());
            JAGE_CHECK(v.exit_code == 0);
            ++validated;
        }
        ++ok;
    }
    for (const NoGlForm& n : kNoGlForm) {
        if (!rows_used.contains(std::string(n.file) + " " + n.entry)) std::printf("    the row %s %s names no entry of the library\n", n.file, n.entry);
        JAGE_CHECK(rows_used.contains(std::string(n.file) + " " + n.entry));
    }
    std::printf("    %zu of %zu engine entries compiled to GLSL ES (%zu run through glslangValidator), %zu without a GL form by their row\n", ok, compiled.size(), validated, listed);
    JAGE_CHECK(requests.size() > 150 && ok + listed == compiled.size());
}

// The uniformity rule holds in the slots form too, read from the table form's SPIR-V, an error as in the low profile
JAGE_TEST(gles, a_per_pixel_index_fails_the_glsl_es_compile) {
    sh::CompileRequest req;
    req.source_path = p::join(JAGE_SHADER_TEST_DIR, "per_pixel.slang");
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsPerPixel";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    const sh::CompileResult r = compile_in(req);
    std::printf("    %s\n", r.diagnostics.c_str());
    JAGE_CHECK(!r.ok && !r.non_uniform.empty() && contains(r.diagnostics, "error: non-uniform resource index"));
}

// A family's split sets the unit arrays, and a split above the 14 units fails naming the entry and its counts
JAGE_TEST(gles, a_family_split_sets_the_unit_arrays_and_one_over_the_units_fails) {
    const jage::test::TempDir tmp("shader-gles-split");
    const std::string lib = sh::engine_library_path();
    const std::string source = p::join(tmp.path(), "split.slang");
    auto write = [&](const char* split) {
        return p::write_text(source, std::string(split) + R"(
import bindless;
import bindless_array;
import bindless_volume;
#include "bindless_ops.slang"
struct Push { uint a; uint b; uint c; uint d; uint s; };
ConstantBuffer<Push> gPush;
[shader("fragment")]
float4 fsMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return bindless_sample(gPush.a, gPush.s, uv) + bindless_cube_sample(gPush.b, gPush.s, float3(uv, 1.0)) + bindless_array_sample(gPush.c, gPush.s, float3(uv, 1.0)) + bindless_3d_sample(gPush.d, gPush.s, float3(uv, 0.5));
}
)");
    };
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(lib, "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    JAGE_CHECK(write("#define JAGE_SLOTS_2D 6\n#define JAGE_SLOTS_ARRAY 6\n#define JAGE_SLOTS_CUBE 1\n#define JAGE_SLOTS_3D 1\n"));
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    std::map<std::string, std::uint32_t> count;
    for (const sh::Binding& b : r.bindings) if (b.set == 1 && b.kind == sh::BindingKind::Texture) count[b.name] = b.count;
    JAGE_CHECK(count["gSlots2D"] == 6 && count["gSlotsArray"] == 6 && count["gSlotsCube"] == 1 && count["gSlots3D"] == 1);
    const std::string text(r.code.begin(), r.code.end());
    JAGE_CHECK(contains(text, "sampler2D gSlots2D[6]") && contains(text, "sampler2DArray gSlotsArray[6]") && contains(text, "samplerCube gSlotsCube[1]") && contains(text, "sampler3D gSlots3D[1]"));
    JAGE_CHECK(write("#define JAGE_SLOTS_2D 10\n#define JAGE_SLOTS_ARRAY 4\n#define JAGE_SLOTS_CUBE 1\n"));
    const sh::CompileResult over = compile_in(req);
    std::printf("    %s", over.diagnostics.c_str());
    JAGE_CHECK(!over.ok && contains(over.diagnostics, "split.slang fsMain declares 15 texture slots (2D 10, cube 1, array 4, 3D 0)"));
}

// Array and 3D reads reach units: the engine families that read them declare their split, and a read of a type without units fails the compile
JAGE_TEST(gles, array_and_3d_reads_reach_their_units_and_a_read_without_units_fails) {
    struct Row { const char* file; const char* entry; std::uint32_t array, volume; };
    constexpr Row kRows[] = {
        {"renderer/impostor.slang", "fsImpostor", 5, 0},
        {"renderer/sprite.slang", "fsSprite", 4, 0}, {"renderer/sprite.slang", "fsSpriteMask", 4, 0}};
    std::size_t seen = 0;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::GlslEs, sh::kSlotsProfile)) {
        const std::string file = library_file(req.source_path);
        for (const Row& row : kRows) {
            if (file != row.file || sh::entry_function_name(req.entry) != row.entry) continue;
            ++seen;
            const sh::CompileResult r = compile_in(req);
            if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            std::map<std::string, sh::Binding> table;
            for (const sh::Binding& b : r.bindings) if (b.set == 1) table[b.name] = b;
            const std::string text(r.code.begin(), r.code.end());
            const bool array_ok = row.array == 0 || (table["gSlotsArray"].size == row.array && contains(text, "sampler2DArray gSlotsArray[" + std::to_string(row.array) + "]"));
            const bool volume_ok = row.volume == 0 || (table["gSlots3D"].size == row.volume && contains(text, "sampler3D gSlots3D[" + std::to_string(row.volume) + "]"));
            if (!array_ok || !volume_ok) std::printf("    %s %s: %u array and %u 3D units, %u and %u wanted\n", row.file, req.entry.c_str(), table["gSlotsArray"].size, table["gSlots3D"].size, row.array, row.volume);
            JAGE_CHECK(array_ok && volume_ok);
        }
    }
    JAGE_CHECK(seen >= std::size(kRows));
    const jage::test::TempDir tmp("shader-gles-units");
    const std::string source = p::join(tmp.path(), "units.slang");
    JAGE_CHECK(p::write_text(source, R"(
import bindless;
import bindless_array;
import bindless_volume;
#include "bindless_ops.slang"
struct Push { uint a; uint b; uint s; };
ConstantBuffer<Push> gPush;
[shader("fragment")]
float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return bindless_array_sample(gPush.a, gPush.s, float3(uv, 1.0)) + bindless_3d_sample(gPush.b, gPush.s, float3(uv, 0.5)); }
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    const sh::CompileResult none = compile_in(req);
    std::printf("    %s", none.diagnostics.c_str());
    JAGE_CHECK(!none.ok && contains(none.diagnostics, "units.slang fsMain reads a texture array without units: declare #define JAGE_SLOTS_ARRAY") &&
               contains(none.diagnostics, "units.slang fsMain reads a 3D texture without units: declare #define JAGE_SLOTS_3D"));
}

// record_at's texel count is the record's size in 16-byte texels: every engine reader passes the check, a wrong count fails it
JAGE_TEST(gles, every_record_read_passes_its_record_size_and_a_wrong_texel_count_fails) {
    const jage::test::TempDir tmp("shader-gles-record-texels");
    std::size_t files = 0;
    std::size_t reads = 0;
    for (const std::string& path : slang_files(sh::engine_library_path())) {
        std::string text;
        JAGE_CHECK(p::read_text(path, text));
        const std::vector<RecordRead> found = record_reads(text);
        if (found.empty()) continue;
        ++files;
        reads += found.size();
        const sh::CompileResult r = check_record_texels(tmp.path(), path, text, found);
        if (!r.ok) std::printf("    %s: %s\n", library_file(path).c_str(), r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
    }
    std::printf("    %zu record reads in %zu files\n", reads, files);
    JAGE_CHECK(files >= 6 && reads >= 9);
    const std::string fixture = p::join(tmp.path(), "record_fixture.slang");
    auto fixture_text = [](int texels) {
        return R"(import records;
struct Rec { float4 a; float4 b; uint4 c; };
#if JAGE_RECORD_TEXTURES
[vk::binding(0, 2)] StructuredBuffer<Rec> gRecs;
#define rec_at(i) record_at<Rec, )" + std::to_string(texels) + R"(>(0u, i)
#else
StructuredBuffer<Rec> gRecs;
#define rec_at(i) gRecs[i]
#endif
struct Push { uint i; };
ConstantBuffer<Push> gPush;
[shader("fragment")]
float4 fsMain(float4 pos : SV_Position) : SV_Target { return rec_at(gPush.i).b; }
)";
    };
    const std::string right = fixture_text(3);
    JAGE_CHECK(p::write_text(fixture, right));
    const sh::CompileResult ok = check_record_texels(tmp.path(), fixture, right, record_reads(right));
    if (!ok.ok) std::printf("%s\n", ok.diagnostics.c_str());
    JAGE_CHECK(ok.ok);
    const std::string wrong = fixture_text(2);
    JAGE_CHECK(p::write_text(fixture, wrong));
    const sh::CompileResult bad = check_record_texels(tmp.path(), fixture, wrong, record_reads(wrong));
    std::printf("    %s", bad.diagnostics.c_str());
    JAGE_CHECK(!bad.ok && contains(bad.diagnostics, "record_at<Rec, 2>: N is not the record's size in 16-byte texels"));
}

// record_at reads a record's map entry once and chooses its record texture once, then fetches each of its words from that texture
JAGE_TEST(gles, a_record_is_read_with_one_map_read_and_one_texture_choice) {
    const jage::test::TempDir tmp("shader-gles-record-form");
    const std::string source = p::join(tmp.path(), "record_form.slang");
    JAGE_CHECK(p::write_text(source, R"(import records;
struct Rec8 { uint4 words[8]; };
#if JAGE_RECORD_TEXTURES
[vk::binding(0, 2)] StructuredBuffer<Rec8> gRecs;
#define rec_at(i) record_at<Rec8, 8>(0u, i)
#else
StructuredBuffer<Rec8> gRecs;
#define rec_at(i) gRecs[i]
#endif
struct Push { uint i; };
ConstantBuffer<Push> gPush;
[shader("fragment")]
uint4 fsMain(float4 pos : SV_Position) : SV_Target { return rec_at(gPush.i).words[7]; }
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string text(r.code.begin(), r.code.end());
    const std::size_t head = text.find("\nRec8 record_at(uint slot, uint index)\n{\n");
    JAGE_CHECK(head != std::string::npos);
    if (head == std::string::npos) return;
    const std::string reader = text.substr(head, text.find("\n}\n", head) - head);
    const auto count = [](const std::string& s, std::string_view what) {
        std::size_t n = 0;
        for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + 1)) ++n;
        return n;
    };
    const std::size_t first = count(reader, "JageRecordMap_v.slots.data[slot].y"), choice = count(reader, "JageRecordMap_v.slots.data[slot].x");
    const std::size_t map = count(reader, "JageRecordMap_v"), conditionals = count(reader, "if ("), fetches = count(reader, "texelFetch(gRecords[");
    const jage::shaders::test::GlslShape shape = jage::shaders::test::glsl_shape(text);
    std::printf("    record_at<Rec8, 8>: map entry read for its first texel %zu, for its texture %zu, %zu conditionals, %zu record fetches; %llu record choices from main\n", first, choice, conditionals,
                fetches, static_cast<unsigned long long>(shape.record_choices));
    JAGE_CHECK(first == 1 && choice == 1 && map == 2 && conditionals == 1 && fetches == 16 && shape.error.empty() && shape.record_choices == 1);
}

// A resource that takes an engine table's name fails instead of reflecting as the table; the particle records keep their own slot
JAGE_TEST(gles, a_resource_named_as_an_engine_table_fails_and_the_particle_records_keep_their_slot) {
    const jage::test::TempDir tmp("shader-gles-names");
    const std::pair<const char*, const char*> kCases[] = {{"[vk::binding(7, 2)] StructuredBuffer<float4> gRecords;", "gRecords of set 2"},
                                                          {"[vk::binding(0, 0)] Texture2D gSlots2D;", "gSlots2D of set 0"},
                                                          {"[vk::binding(0, 0)] ConstantBuffer<float4> JageRecordMap;", "JageRecordMap of set 0"}};
    std::size_t n = 0;
    for (const auto& [declaration, message] : kCases) {
        const std::string source = p::join(tmp.path(), "named" + std::to_string(n++) + ".slang");
        JAGE_CHECK(p::write_text(source, std::string(declaration) + "\n[shader(\"fragment\")]\nfloat4 fsMain() : SV_Target { return float4(1.0); }\n"));
        sh::CompileRequest req;
        req.source_path = source;
        req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::GlslEs;
        const sh::CompileResult r = compile_in(req);
        std::printf("    %s", r.diagnostics.c_str());
        JAGE_CHECK(!r.ok && contains(r.diagnostics, std::string("the resource ") + message + " takes the name of an engine table"));
    }
    std::size_t seen = 0;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::GlslEs, sh::kSlotsProfile)) {
        if (library_file(req.source_path) != "vfx/vfx_particles.slang" || sh::entry_function_name(req.entry) != "vsExpand") continue;
        ++seen;
        const sh::CompileResult r = compile_in(req);
        if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        std::map<std::string, sh::Binding> by_name;
        for (const sh::Binding& b : r.bindings) by_name[b.name] = b;
        const sh::Binding& records = by_name["gParticleRecords"];
        if (records.set != 0 || records.slot != 7) std::printf("    gParticleRecords at set %u slot %u\n", records.set, records.slot);
        JAGE_CHECK(records.set == 0 && records.slot == 7 && records.kind == sh::BindingKind::StorageBuffer);
        JAGE_CHECK(by_name["gRecords"].set == 1 && by_name["gRecords"].slot == 4 && by_name["gRecords"].kind == sh::BindingKind::Texture);
    }
    JAGE_CHECK(seen == 1);
}

// The target and the profile pair only with each other; a constant buffer over 16384 bytes fails in the slots profile
JAGE_TEST(gles, the_target_pairs_with_the_slots_profile_and_constant_buffers_hold_16384_bytes) {
    const jage::test::TempDir tmp("shader-gles-pair");
    const std::string source = p::join(tmp.path(), "pair.slang");
    JAGE_CHECK(p::write_text(source, R"(
struct Big { float4 v[1025]; };
ConstantBuffer<Big> gBig;
[shader("fragment")]
float4 fsMain(float4 pos : SV_Position) : SV_Target { return gBig.v[uint(pos.x) & 1023u]; }
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    req.profile = "low";
    const sh::CompileResult mismatch = compile_in(req);
    JAGE_CHECK(!mismatch.ok && contains(mismatch.diagnostics, "compiles in the profile 'slots'"));
    req.target = sh::Target::Metal;
    req.profile = std::string(sh::kSlotsProfile);
    JAGE_CHECK(!compile_in(req).ok);
    req.target = sh::Target::GlslEs;
    req.profile.clear();
    const sh::CompileResult big = compile_in(req);
    std::printf("    %s", big.diagnostics.c_str());
    JAGE_CHECK(!big.ok && contains(big.diagnostics, "gBig (16400 bytes), the profile allows 16384 bytes"));
}

// A GL program binds a block once for both stages: a constant buffer has one slot in both, and no other one takes it, where a stage leaves some unread
JAGE_TEST(gles, both_stages_of_a_program_find_a_constant_buffer_at_one_slot) {
    struct Program { const char* file; const char* vertex; const char* fragment; };
    constexpr Program kPrograms[] = {{"renderer/terrain_cdlod.slang", "vsTerrain", "fsTerrain"}, {"renderer/terrain_cdlod.slang", "vsTerrain", "fsTerrainHoles"},
                                     {"renderer/decal.slang", "vsDecal", "fsDBufferAll"}, {"renderer/decal.slang", "vsDecal", "fsEmissive"}, {"renderer/skybox.slang", "vsSky", "fsSky"}};
    const std::vector<sh::CompileRequest> library = sh::library_requests(sh::Target::GlslEs, sh::kSlotsProfile);
    for (const Program& program : kPrograms) {
        std::map<std::string, std::uint32_t> slots;     // constant buffer -> its slot
        std::map<std::uint32_t, std::string> holders;   // slot -> its constant buffer
        std::size_t stages = 0, read = 0;
        for (const sh::CompileRequest& req : library) {
            const std::string entry(sh::entry_function_name(req.entry));
            if (library_file(req.source_path) != program.file || (entry != program.vertex && entry != program.fragment)) continue;
            const sh::CompileResult r = compile_in(req);
            if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            ++stages;
            for (const sh::Binding& b : r.bindings) {
                if (b.set != 0 || b.kind != sh::BindingKind::ConstantBuffer) continue;
                ++read;
                const std::uint32_t slot = slots.try_emplace(b.name, b.slot).first->second;
                const std::string holder = holders.try_emplace(b.slot, b.name).first->second;
                if (slot != b.slot || holder != b.name)
                    std::printf("    %s %s: %s at slot %u, which the other stage has at %u; slot %u holds %s\n", program.file, entry.c_str(), b.name.c_str(), b.slot, slot, b.slot, holder.c_str());
                JAGE_CHECK(slot == b.slot && holder == b.name);
            }
        }
        JAGE_CHECK(stages == 2 && read > slots.size() && slots.size() > 1);
    }
}

// The GL-visible interface: blocks named after their variables, varyings by location, the engine tables at the device's slots, the bases 0
JAGE_TEST(gles, the_interface_names_what_gl_sees_and_the_vertex_bases_read_zero) {
    const jage::test::TempDir tmp("shader-gles-names");
    const std::string lib = sh::engine_library_path();
    const std::string source = p::join(tmp.path(), "names.slang");
    JAGE_CHECK(p::write_text(source, R"(
import bindless;
import records;
struct Push { uint texture; uint sampler; };
ConstantBuffer<Push> gPush;
struct VOut { float4 position : SV_Position; float2 uv : TEXCOORD0; nointerpolation uint record : TEXCOORD1; };
[shader("vertex")]
VOut vsMain(float3 position : POSITION, uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    VOut o;
    o.position = float4(position, 1.0);
    o.uv = float2(float(vertex), float(instance));
    o.record = instance;
    return o;
}
#if JAGE_RECORD_TEXTURES
[vk::binding(1, 2)] StructuredBuffer<uint4> gRows;
float4 record_word(uint i) { return float4(record_load4(1u, i * 16u)); }
#else
float4 record_word(uint i) { return float4(0.0, 0.0, 0.0, 0.0); }
#endif
struct Extra { float4 tint; };
ConstantBuffer<Extra> gExtra;
Texture2D gTex;
SamplerState gLinear;
SamplerState gPoint;
[shader("fragment")]
float4 fsMain(VOut i) : SV_Target {
    return sample_bindless(gPush.texture, gPush.sampler, i.uv) + record_word(i.record) + gExtra.tint + gTex.Sample(gLinear, i.uv) + gTex.Sample(gPoint, i.uv * 2.0);
}
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(lib, "rhi")};
    req.target = sh::Target::GlslEs;
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    const sh::CompileResult vs = compile_in(req);
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    const sh::CompileResult fs = compile_in(req);
    if (!vs.ok || !fs.ok) std::printf("%s%s\n", vs.diagnostics.c_str(), fs.diagnostics.c_str());
    JAGE_CHECK(vs.ok && fs.ok);
    const std::string v(vs.code.begin(), vs.code.end()), f(fs.code.begin(), fs.code.end());
    JAGE_CHECK(contains(v, "gl_VertexID") && contains(v, "gl_InstanceID") && !contains(v, "BaseVertex") && !contains(v, "BaseInstance"));
    JAGE_CHECK(contains(v, "out highp vec2 jage_var_0") || contains(v, "out vec2 jage_var_0"));
    JAGE_CHECK(contains(f, "jage_var_0") && contains(f, "flat in") && contains(f, "jage_var_1"));
    JAGE_CHECK(contains(f, "uniform gPush") && contains(f, "uniform JageSlotMap") && contains(f, "uniform JageRecordMap") && contains(f, "gRecords[2]"));
    std::map<std::string, sh::Binding> by_name;
    for (const sh::Binding& b : fs.bindings) by_name[b.name] = b;
    // the push block keeps the size the low profile's SPIR-V gives it
    sh::CompileRequest low = req;
    low.target = sh::Target::Spirv;
    low.profile = "low";
    const sh::CompileResult vk = compile_in(low);
    JAGE_CHECK(vk.ok);
    std::uint32_t vk_push = 0;
    for (const sh::Binding& b : vk.bindings) if (b.name == "gPush") vk_push = b.size;
    JAGE_CHECK(by_name["gPush"].kind == sh::BindingKind::PushConstant && vk_push != 0 && by_name["gPush"].size == vk_push);
    JAGE_CHECK(by_name["JageSlotMap"].set == 1 && by_name["JageSlotMap"].slot == 0 && by_name["JageSlotMap"].kind == sh::BindingKind::ConstantBuffer && by_name["JageSlotMap"].size == 4 * (sh::kSlotGlobalHandles + sh::kSlotWindowTextures));
    JAGE_CHECK(by_name["JageRecordMap"].set == 1 && by_name["JageRecordMap"].slot == 1 && by_name["JageRecordMap"].size == 16 * sh::kRecordSlots);
    JAGE_CHECK(by_name["gSlots2D"].set == 1 && by_name["gSlots2D"].slot == 0 && by_name["gSlots2D"].count == 13);
    JAGE_CHECK(by_name["gRecords"].set == 1 && by_name["gRecords"].slot == 4 && by_name["gRecords"].count == sh::kRecordUnits);
    JAGE_CHECK(by_name["gSlots2D"].size == 13 && by_name["gRecords"].size == sh::kRecordUnits);
    // set 0's buffers hold one slot each: the constant buffer moves off the record buffer's slot
    JAGE_CHECK(by_name["gRows"].set == 0 && by_name["gRows"].slot == 1 && by_name["gRows"].kind == sh::BindingKind::StorageBuffer);
    JAGE_CHECK(by_name["gExtra"].set == 0 && by_name["gExtra"].kind == sh::BindingKind::ConstantBuffer && by_name["gExtra"].slot != 1 && by_name["gExtra"].slot < sh::kMaxParameterBuffers);
    // one texture binding per combined sampler, named as the text names it, with the sampler slot it takes
    std::vector<const sh::Binding*> combined;
    for (const sh::Binding& b : fs.bindings) if (b.kind == sh::BindingKind::Texture && b.set == 0) combined.push_back(&b);
    JAGE_CHECK(combined.size() == 2 && combined[0]->name == "gTex" && (combined[1]->name == "gTex_gPoint" || combined[1]->name == "gTex_gLinear"));
    if (combined.size() == 2) {
        const std::uint32_t linear = by_name["gLinear"].slot, point = by_name["gPoint"].slot;
        JAGE_CHECK(combined[0]->slot == combined[1]->slot && combined[0]->sampler_slot != combined[1]->sampler_slot);
        JAGE_CHECK((combined[0]->sampler_slot == linear || combined[0]->sampler_slot == point) && (combined[1]->sampler_slot == linear || combined[1]->sampler_slot == point));
        JAGE_CHECK(contains(f, "uniform highp sampler2D " + combined[1]->name + ";") || contains(f, "uniform sampler2D " + combined[1]->name + ";"));
    }
    // the fragment outputs as the text declares them
    JAGE_CHECK(fs.outputs.size() == 1 && vs.outputs.empty());
    if (fs.outputs.size() == 1) JAGE_CHECK(fs.outputs[0].location == 0 && fs.outputs[0].components == 4 && contains(f, " " + fs.outputs[0].name + ";"));
}

// The large-world game's largest material reads 9 window textures; with the default 13 2D units each reaches its own unit
// through the slot map's window entries 256 to 271, and a window entry past them reads no map entry
JAGE_TEST(gles, nine_window_textures_reach_nine_units_through_the_window_entries_of_the_slot_map) {
    const jage::test::TempDir tmp("shader-gles-window");
    const std::string source = p::join(tmp.path(), "window.slang");
    std::string body = "import bindless;\nstruct Push { uint window; uint s; };\nConstantBuffer<Push> gPush;\n[shader(\"fragment\")]\nfloat4 fsMain(float2 uv : TEXCOORD0) : SV_Target {\n    float4 c = float4(0.0, 0.0, 0.0, 0.0);\n";
    for (int k = 0; k < 9; ++k) body += "    c += sample_bindless(gPush.window + " + std::to_string(256 + k) + "u, gPush.s, uv);\n";
    body += "    return c;\n}\n";
    JAGE_CHECK(p::write_text(source, body));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string text(r.code.begin(), r.code.end());
    JAGE_CHECK(contains(text, "uvec4 data[68]") || contains(text, "uvec4 entries[68]"));
    JAGE_CHECK(contains(text, "sampler2D gSlots2D[13]") && contains(text, "gSlots2D[12]") && contains(text, "& 15u") && !contains(text, "8191u"));
    JAGE_CHECK(contains(text, "< 272u"));
}

// A compute entry's slot map and slot arrays are the engine tables of set 1, as a fragment's are: rhi/storage_read.slang csRead.
JAGE_TEST(gles, a_compute_entry_reads_its_bindless_textures_through_the_engine_tables) {
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "storage_read.slang");
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "csRead";
    req.stage = sh::Stage::Compute;
    req.target = sh::Target::GlslEs;
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    std::map<std::string, sh::Binding> by_name;
    for (const sh::Binding& b : r.bindings) {
        by_name[b.name] = b;
        std::printf("    %s: kind %d, set %u, slot %u, count %u, size %u\n", b.name.c_str(), static_cast<int>(b.kind), b.set, b.slot, b.count, b.size);
    }
    JAGE_CHECK(by_name.contains("JageSlotMap") && by_name["JageSlotMap"].set == 1 && by_name["JageSlotMap"].slot == 0 && by_name["JageSlotMap"].kind == sh::BindingKind::ConstantBuffer);
    JAGE_CHECK(by_name.contains("gSlots2D") && by_name["gSlots2D"].set == 1 && by_name["gSlots2D"].slot == 0 && by_name["gSlots2D"].kind == sh::BindingKind::Texture && by_name["gSlots2D"].count == 13 && by_name["gSlots2D"].size == 13);
    JAGE_CHECK(by_name.contains("gUint") && by_name["gUint"].set == 0 && by_name["gUint"].kind == sh::BindingKind::Texture);
    JAGE_CHECK(by_name.contains("gOut") && by_name["gOut"].set == 0 && by_name["gOut"].kind == sh::BindingKind::StorageBuffer);
    const std::string text(r.code.begin(), r.code.end());
    JAGE_CHECK(contains(text, "uniform JageSlotMap") && contains(text, "sampler2D gSlots2D[13]"));
}

// The slots form maps a handle from 65536 up (kInvalidBindless among them) to entry 272, past the map, which reads white without a fetch.
JAGE_TEST(gles, kInvalidBindless_reads_white_in_slots) {
    const jage::test::TempDir tmp("shader-gles-invalid");
    const std::string source = p::join(tmp.path(), "invalid.slang");
    JAGE_CHECK(p::write_text(source, "import bindless;\nstruct Push { uint h; uint s; };\nConstantBuffer<Push> gPush;\n[shader(\"fragment\")]\n"
                                     "float4 fsMain(float2 uv : TEXCOORD0) : SV_Target { return sample_bindless(gPush.h, gPush.s, uv); }\n"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string text(r.code.begin(), r.code.end());
    // below 256 the handle, below the table's 65536 its window entry, else 272
    JAGE_CHECK(contains(text, "< 256u") && contains(text, "< 65536u") && contains(text, "& 15u") && contains(text, "< 272u") && !contains(text, "8191u"));
    if (!contains(text, "< 65536u")) std::printf("%s\n", text.c_str());
    // the white of entry 0: the ladder's value for a map entry of 0
    JAGE_CHECK(contains(text, "vec4(1.0)") || contains(text, "vec4(1.0, 1.0, 1.0, 1.0)"));
}

// A Custom Function that asks for the additional directional lights reaches the cluster's list through the record reads (manual 07, "Records").
JAGE_TEST(gles, the_additional_directional_light_helpers_read_no_storage_block_in_slots) {
    const jage::test::TempDir tmp("shader-gles-fill");
    const std::string source = p::join(tmp.path(), "fill.slang");
    JAGE_CHECK(p::write_text(source, "import shadergraph;\n[shader(\"fragment\")]\n"
                                     "float4 fsMain(float3 world : TEXCOORD0, float3 normal : TEXCOORD1) : SV_Target {\n"
                                     "    float3 main_color; float main_shadow;\n"
                                     "    float3 m = sg_main_light(world, normal, main_color, main_shadow);\n"
                                     "    float3 c5; float s5; float3 c6; float s6;\n"
                                     "    float3 l5 = sg_additional_directional_light(0u, world, normal, c5, s5);\n"
                                     "    float3 l6 = sg_additional_directional_light(1u, world, normal, main_shadow, c6, s6);\n"
                                     "    float3 sum = main_color * main_shadow * saturate(dot(m, normal)) + c5 * s5 * saturate(dot(l5, normal)) + c6 * s6 * saturate(dot(l6, normal));\n"
                                     "    return float4(sum, float(sg_additional_directional_light_count(world)));\n}\n"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi"), p::join(sh::engine_library_path(), "renderer")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEs;
    req.profile = std::string(sh::kSlotsProfile);
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string text(r.code.begin(), r.code.end());
    JAGE_CHECK(text.starts_with("#version 300 es\n"));
    const bool storage = contains(text, " buffer ") || contains(text, "std430") || contains(text, "image2D") || contains(text, "image3D") || contains(text, "imageStore");
    if (storage) std::printf("    the helpers' fragment text declares a storage block or an image\n");
    JAGE_CHECK(!storage);
}

namespace {

// A library fragment's slots form request: a file's every-path entry fsMain, or one of its specialised variants by the entry's name; a file without fsMain: its first fragment's
sh::CompileRequest fragment_request(std::string_view file, std::string_view entry) {
    sh::CompileRequest found;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::GlslEs, sh::kSlotsProfile)) {
        if (library_file(req.source_path) != file || req.stage != sh::Stage::Fragment || (req.entry != "fsMain" && !found.source_path.empty())) continue;
        found = req;
        if (req.entry == "fsMain") break;
    }
    if (!found.source_path.empty()) found.entry = std::string(entry);
    return found;
}

std::string fragment_text(std::string_view file, std::string_view entry) {
    const sh::CompileRequest req = fragment_request(file, entry);
    JAGE_CHECK(!req.source_path.empty());
    if (req.source_path.empty()) return {};
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    return std::string(r.code.begin(), r.code.end());
}
std::string lit_fragment_text(std::string_view entry) { return fragment_text("renderer/lit.slang", entry); }

}  // namespace

// The lit fragment as a driver inlines it: its lines, record choices and slot ladder copies stay at most 5 percent above those measured
JAGE_TEST(gles, the_lit_fragment_stays_within_its_shape_budget) {
    struct Budget { const char* entry; std::uint64_t lines, record_choices, ladder_copies; };
    constexpr Budget kBudgets[] = {
        {"fsMain", 8873, 34, 50},
        // the plain Lit material in the low tier: the fragment a GL device links for it
        {"fsLit<36712576>", 7882, 14, 49},
        // the skin Lit material in the low tier (kLitSkin = 1 << 15)
        {"fsLit<36745344>", 8452, 14, 52},
    };
    for (const Budget& b : kBudgets) {
        const std::string text = lit_fragment_text(b.entry);
        const jage::shaders::test::GlslShape shape = jage::shaders::test::glsl_shape(text);
        if (!shape.error.empty()) std::printf("    renderer/lit.slang %s: the fold of its text fails: %s\n", b.entry, shape.error.c_str());
        JAGE_CHECK(shape.error.empty() && shape.lines > 0 && shape.record_choices > 0 && shape.ladder_copies > 0);
        std::printf("    renderer/lit.slang %s, %zu bytes, after inlining: %llu lines (at most %llu), %llu record choices (at most %llu), %llu slot ladder copies (at most %llu), %llu texture reads\n",
                    b.entry, text.size(), static_cast<unsigned long long>(shape.lines), static_cast<unsigned long long>(b.lines), static_cast<unsigned long long>(shape.record_choices),
                    static_cast<unsigned long long>(b.record_choices), static_cast<unsigned long long>(shape.ladder_copies), static_cast<unsigned long long>(b.ladder_copies),
                    static_cast<unsigned long long>(shape.texture_reads));
        JAGE_CHECK(shape.lines <= b.lines && shape.record_choices <= b.record_choices && shape.ladder_copies <= b.ladder_copies);
    }
}

// The plain Lit material's fragment holds each record reader, the fog and the main light's shadow once; an Unlit material's holds no lighting (manual 07, "GLSL ES")
JAGE_TEST(gles, the_lit_fragment_holds_each_reader_once) {
    struct Copies { const char* entry; const char* function; std::size_t arguments; std::uint64_t copies; };
    constexpr Copies kCopies[] = {
        {"fsLit<36712576>", "mix_fog", 3, 1},
        {"fsLit<36712576>", "probe_record", 1, 1},
        {"fsLit<36712576>", "glossy_environment_reflection_selected", 8, 1},
        {"fsLit<36712576>", "shadow_record", 1, 4},
        {"fsLit<36712576>", "shadow_view", 8, 2},
        {"fsLit<36712576>", "shade_main_light", 7, 1},
        {"fsLit<36712576>", "shade_lights_beside_main", 7, 1},
        {"fsLit<36712576>", "shadow_directional_on", 4, 1},
        {"fsLit<36712576>", "global_illumination_reduced", 7, 1},
        // an Unlit material in the low tier
        {"fsLit<36701184>", "mix_fog", 3, 1},
        {"fsLit<36701184>", "shade_main_light", 7, 0},
        {"fsLit<36701184>", "shade_lights_beside_main", 7, 0},
        {"fsLit<36701184>", "global_illumination_reduced", 7, 0},
        {"fsLit<36701184>", "shadow_directional_on", 4, 0},
        // a skin Lit material in the low tier (lookup form, no shadow depth read)
        {"fsLit<36745344>", "mix_fog", 3, 1},
        {"fsLit<36745344>", "probe_record", 1, 1},
        {"fsLit<36745344>", "glossy_environment_reflection_selected", 8, 1},
        {"fsLit<36745344>", "shadow_record", 1, 4},
        {"fsLit<36745344>", "shadow_view", 8, 2},
        {"fsLit<36745344>", "shadow_directional_on", 4, 1},
    };
    std::map<std::string, std::string, std::less<>> texts;
    for (const Copies& c : kCopies) {
        auto it = texts.find(c.entry);
        if (it == texts.end()) it = texts.emplace(c.entry, lit_fragment_text(c.entry)).first;
        const std::uint64_t n = jage::shaders::test::glsl_copies(it->second, c.function, c.arguments);
        if (n == 0 && c.copies != 0) std::printf("    renderer/lit.slang %s: the text has no function %s with %zu arguments\n", c.entry, c.function, c.arguments);
        else std::printf("    renderer/lit.slang %s: %llu inlined copies of %s with %zu arguments (expected %llu)\n", c.entry, static_cast<unsigned long long>(n), c.function, c.arguments,
                         static_cast<unsigned long long>(c.copies));
        JAGE_CHECK(n == c.copies);
    }
}

// A variant's text names no function of the lighting its bits leave out: the probe loop without the blend bit, every shadow reader without the shadow bit
JAGE_TEST(gles, a_fragment_holds_only_the_lighting_its_variant_names) {
    struct Row { const char* file; const char* entry; const char* function; bool held; };
    constexpr Row kRows[] = {
        // the plain Lit material in the low tier, then with probe blending, then without shadows, then without reflections
        {"renderer/lit.slang", "fsLit<36712576>", "cluster_probe_word", false},
        {"renderer/lit.slang", "fsLit<36712576>", "shadow_view", true},
        {"renderer/lit.slang", "fsLit<36974720>", "cluster_probe_word", true},
        {"renderer/lit.slang", "fsLit<36708480>", "shadow_view", false},
        {"renderer/lit.slang", "fsLit<36708480>", "shadow_record", false},
        {"renderer/lit.slang", "fsLit<36704384>", "glossy_environment_reflection_selected", false},
        {"renderer/lit.slang", "fsLit<36704384>", "shadow_view", true},
        // the skin material in the low tier without shadows
        {"renderer/lit.slang", "fsLit<36741248>", "shadow_view", false},
        {"renderer/lit.slang", "fsLit<36741248>", "cluster_probe_word", false},
        // the far proxies, the impostors and the decals: their bits are Lit's, a decal's 2 is shadow filter 1 and 6 the same with probe blending
        {"renderer/hlod.slang", "fsHlod<36704256>", "shadow_view", true},
        {"renderer/hlod.slang", "fsHlod<36704256>", "glossy_environment_reflection_selected", false},
        {"renderer/hlod.slang", "fsHlod<36708352>", "shadow_view", false},
        {"renderer/hlod.slang", "fsHlod<36708352>", "cluster_probe_word", false},
        {"renderer/impostor.slang", "fsImpostor<34607104>", "shadow_view", true},
        {"renderer/impostor.slang", "fsImpostor<34611200>", "shadow_view", false},
        {"renderer/impostor.slang", "fsImpostor<34611200>", "cluster_probe_word", false},
        {"renderer/decal.slang", "fsScreenSpace<2>", "cluster_probe_word", false},
        {"renderer/decal.slang", "fsScreenSpace<2>", "shadow_view", true},
        {"renderer/decal.slang", "fsScreenSpace<6>", "cluster_probe_word", true},
    };
    std::map<std::string, std::string, std::less<>> texts;
    for (const Row& row : kRows) {
        const std::string key = std::string(row.file) + " " + row.entry;
        auto it = texts.find(key);
        if (it == texts.end()) {
            it = texts.emplace(key, fragment_text(row.file, row.entry)).first;
            const jage::shaders::test::GlslShape shape = jage::shaders::test::glsl_shape(it->second);
            JAGE_CHECK(shape.error.empty() && shape.lines > 0);
            std::printf("    %s: %zu bytes, after inlining: %llu lines, %llu texture reads\n", key.c_str(), it->second.size(), static_cast<unsigned long long>(shape.lines),
                        static_cast<unsigned long long>(shape.texture_reads));
        }
        const bool held = contains(it->second, std::string(" ") + row.function + "(");
        if (held != row.held) std::printf("    %s: %s %s\n", key.c_str(), held ? "still holds" : "has lost", row.function);
        JAGE_CHECK(held == row.held);
    }
}

// Bug: Terrain Lit's fragment held the lighting twice, once for the base map and once for the layer groups (manual 15, "Terrain Lit")
JAGE_TEST(gles, the_terrain_fragment_lights_the_base_map_and_the_layers_through_one_call) {
    const std::string text = fragment_text("renderer/terrain_lit.slang", "fsMain");
    const std::pair<const char*, std::size_t> kOnce[] = {{"global_illumination", 5}, {"shadow_directional_on", 4}, {"splat_group", 5}};
    for (const auto& [function, arguments] : kOnce) {
        const std::uint64_t n = jage::shaders::test::glsl_copies(text, function, arguments);
        std::printf("    renderer/terrain_lit.slang fsMain: %llu inlined copies of %s (expected 1)\n", static_cast<unsigned long long>(n), function);
        JAGE_CHECK(n == 1);
    }
}

// The indexed form reads a slot array once, at the ordinal less one, behind a test against the split's count: no ladder, one call a reader
JAGE_TEST(gles, an_indexed_slot_read_is_one_read_under_a_bound_test) {
    const jage::test::TempDir tmp("shader-gles-indexed");
    const std::string source = p::join(tmp.path(), "indexed.slang");
    JAGE_CHECK(p::write_text(source, R"(#define JAGE_SLOTS_2D 6
#define JAGE_SLOTS_CUBE 1
#define JAGE_SLOTS_ARRAY 6
#define JAGE_SLOTS_3D 1
import bindless;
import bindless_array;
import bindless_volume;
#include "bindless_ops.slang"
struct Push { uint a; uint b; uint c; uint d; uint s; };
ConstantBuffer<Push> gPush;
[shader("fragment")]
float4 fsMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    uint w; uint h;
    bindless_size(gPush.a, w, h);
    return bindless_sample(gPush.a, gPush.s, uv) + bindless_load(gPush.a, int3(int2(pos.xy), 0)) + float4(float(w), float(h), 0.0, 0.0) +
           bindless_cube_sample(gPush.b, gPush.s, float3(uv, 1.0)) + bindless_array_sample(gPush.c, gPush.s, float3(uv, 1.0)) + bindless_3d_sample(gPush.d, gPush.s, float3(uv, 0.5));
}
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEsIndexed;
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string text(r.code.begin(), r.code.end());
    JAGE_CHECK(text.starts_with(sh::kIndexedHead310));
    JAGE_CHECK(!contains(text, "switch ("));
    struct Read { const char* call; std::size_t bound; };
    constexpr Read kReads[] = {{"texture(gSlots2D[", 6}, {"texelFetch(gSlots2D[", 6}, {"textureSize(gSlots2D[", 6}, {"texture(gSlotsCube[", 1}, {"texture(gSlotsArray[", 6}, {"texture(gSlots3D[", 1}};
    for (const Read& read : kReads) {
        const std::vector<std::string> at = indices_of(text, read.call);
        const bool variable = at.size() == 1 && !at[0].empty() && at[0].find_first_not_of("0123456789u") != std::string::npos;
        const bool bounded = at.size() == 1 && contains(text, at[0] + " < " + std::to_string(read.bound) + "u");
        if (!variable || !bounded) std::printf("    %s: %zu reads, index '%s', bound %zu %s\n", read.call, at.size(), at.empty() ? "" : at[0].c_str(), read.bound, bounded ? "tested" : "not tested");
        JAGE_CHECK(variable && bounded);
    }
    const jage::shaders::test::GlslShape shape = jage::shaders::test::glsl_shape(text);
    JAGE_CHECK(shape.error.empty() && shape.ladder_copies == 0 && shape.texture_reads == 5);
}

// Every entry with a GLSL ES form has an indexed one with the same reflection; each text validates under the stored head and under 320
JAGE_TEST(gles, every_engine_entry_with_a_glsl_es_form_has_an_indexed_form) {
    const jage::test::TempDir tmp("shader-gles-indexed-all");
    const bool glslang = glslang_present();
    if (!glslang) std::printf("    glslangValidator is not on this host's path: the texts are not run through the reference compiler here (the Linux container's night does)\n");
    std::string required;
    JAGE_CHECK(glslang || !p::get_env("JAGE_REQUIRE_GLSLANG", required) || required.empty() || required == "0");
    std::size_t forms = 0, validated = 0;
    const std::vector<sh::CompileRequest> requests = sh::test::swept(sh::library_requests(sh::Target::GlslEs, sh::kSlotsProfile));
    for (const sh::CompileRequest& req : requests) {
        const std::string file = library_file(req.source_path);
        if (no_gl_form(file, req.entry, req.stage) != nullptr) continue;
        const sh::CompileResult ladder = compile_in(req);
        const auto entry = sh::entry_function_name(req.entry);
        if ((file == "renderer/particles.slang" && entry == "vsMain") || (file == "vfx/vfx_particles.slang" && entry == "vsExpand")) {
            const std::string source(ladder.code.begin(), ladder.code.end());
            JAGE_CHECK(ladder.ok && !contains(source, "#extension"));
        }
        if (!ladder.ok) continue;
        sh::CompileRequest indexed_req = req;
        indexed_req.target = sh::Target::GlslEsIndexed;
        const sh::CompileResult indexed = compile_in(indexed_req);
        if (!indexed.ok) std::printf("    %s %s has a GLSL ES form and no indexed one:\n%s\n", file.c_str(), req.entry.c_str(), indexed.diagnostics.c_str());
        JAGE_CHECK(indexed.ok);
        if (!indexed.ok) continue;
        ++forms;
        const std::string text(indexed.code.begin(), indexed.code.end());
        const bool graphics = req.stage != sh::Stage::Compute;
        const bool reflection = same_reflection(ladder, indexed);
        const bool head = text.starts_with(sh::kIndexedHead310) && count_of(text, "#extension") == 1;
        const bool layout = !graphics || !contains(text, "binding =");
        const bool ladders = contains(text, "switch (slot_of(");
        if (!reflection || !head || !layout || ladders)
            std::printf("    %s %s: reflection %s, head %s, binding layouts %s, ladders %s\n", file.c_str(), req.entry.c_str(), reflection ? "equal" : "differs", head ? "stored" : "wrong",
                        layout ? "none" : "present", ladders ? "present" : "none");
        JAGE_CHECK(reflection && head && layout && !ladders);
        if (glslang) {
            const std::string suffix = req.stage == sh::Stage::Compute ? ".comp" : req.stage == sh::Stage::Vertex ? ".vert" : ".frag";
            const std::string stored = glslang_failure(p::join(tmp.path(), "entry" + std::to_string(forms) + "-310" + suffix), text);
            const std::string body = text.substr(std::min(text.size(), sh::kIndexedHead310.size()));
            const std::string es32 = glslang_failure(p::join(tmp.path(), "entry" + std::to_string(forms) + "-320" + suffix), std::string(sh::kIndexedHead320) + body);
            if (!stored.empty() || !es32.empty()) std::printf("    %s %s fails the reference compiler:\n%s%s\n", file.c_str(), req.entry.c_str(), stored.c_str(), es32.c_str());
            JAGE_CHECK(stored.empty() && es32.empty());
            ++validated;
        }
    }
    std::printf("    %zu engine entries have both GLSL ES forms (%zu run through glslangValidator under both heads)\n", forms, validated);
    JAGE_CHECK(jage::test::sanitized() ? forms * 100 > requests.size() * 45 : forms > 150);
}

JAGE_TEST(gles, the_web_library_keeps_temporal_aa_and_leaves_out_the_native_upscalers) {
    const auto forms = [](sh::Target target, std::string_view profile) {
        unsigned found = 0;
        for (const auto& req : sh::library_requests(target, profile)) {
            const auto file = library_file(req.source_path);
            if (file == "renderer/temporal_resolve.slang") found |= 1u;
            if (file.starts_with("renderer/fsr3_")) found |= 2u;
            if (file == "renderer/upscaler_xess_inputs.slang") found |= 4u;
        }
        return found;
    };
    JAGE_CHECK(forms(sh::Target::Spirv, "desktop") == 7u);
    JAGE_CHECK(forms(sh::Target::Wgsl, sh::kSlotsProfile) == 1u);
}

// The ladder form keeps its text: the three every-path entries of the shape table have their measured bytes and the 300 head
JAGE_TEST(gles, the_ladder_form_keeps_its_text) {
    struct Row { const char* file; const char* entry; std::size_t bytes; };
    constexpr Row kRows[] = {{"renderer/lit.slang", "fsMain", 145908}, {"renderer/lit.slang", "vsMain", 29102}, {"renderer/ground_splat.slang", "fsGroundSplat", 150207}};
    std::size_t seen = 0;
    for (const sh::CompileRequest& req : sh::library_requests(sh::Target::GlslEs, sh::kSlotsProfile)) {
        for (const Row& row : kRows) {
            if (library_file(req.source_path) != row.file || req.entry != row.entry) continue;
            ++seen;
            const sh::CompileResult r = compile_in(req);
            if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            const std::string text(r.code.begin(), r.code.end());
            std::printf("    %s %s: %zu bytes (%zu measured)\n", row.file, row.entry, text.size(), row.bytes);
            JAGE_CHECK(text.size() == row.bytes && text.starts_with("#version 300 es\n"));
        }
    }
    JAGE_CHECK(seen == std::size(kRows));
}

// The indexed lit fragment as a driver inlines it: at most 5 percent above the lines and texture reads measured, no ladder, no record choice
JAGE_TEST(gles, the_indexed_lit_fragment_stays_within_its_shape_budget) {
    struct Budget { const char* entry; std::uint64_t lines, texture_reads; };
    constexpr Budget kBudgets[] = {
        {"fsMain", 6459, 141},
        {"fsLit<36745344>", 5684, 113},
    };
    std::size_t seen = 0;
    for (const Budget& b : kBudgets) {
        sh::CompileRequest req = fragment_request("renderer/lit.slang", b.entry);
        JAGE_CHECK(!req.source_path.empty());
        if (req.source_path.empty()) continue;
        ++seen;
        req.target = sh::Target::GlslEsIndexed;
        const sh::CompileResult r = compile_in(req);
        if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        const std::string text(r.code.begin(), r.code.end());
        const jage::shaders::test::GlslShape shape = jage::shaders::test::glsl_shape(text);
        if (!shape.error.empty()) std::printf("    renderer/lit.slang %s: the fold of its text fails: %s\n", b.entry, shape.error.c_str());
        JAGE_CHECK(shape.error.empty() && shape.lines > 0 && shape.texture_reads > 0);
        std::printf("    renderer/lit.slang %s indexed, %zu bytes, after inlining: %llu lines (at most %llu), %llu texture reads (at most %llu), %llu record choices, %llu slot ladder copies\n",
                    b.entry, text.size(), static_cast<unsigned long long>(shape.lines), static_cast<unsigned long long>(b.lines), static_cast<unsigned long long>(shape.texture_reads),
                    static_cast<unsigned long long>(b.texture_reads), static_cast<unsigned long long>(shape.record_choices), static_cast<unsigned long long>(shape.ladder_copies));
        JAGE_CHECK(shape.lines <= b.lines && shape.texture_reads <= b.texture_reads && shape.record_choices == 0 && shape.ladder_copies == 0);
    }
    JAGE_CHECK(seen == std::size(kBudgets));
}

// The indexed record_at reads its map entry once and fetches each word from one record texture at one index, without a conditional
JAGE_TEST(gles, an_indexed_record_is_read_from_one_indexed_texture) {
    const jage::test::TempDir tmp("shader-gles-indexed-record");
    const std::string source = p::join(tmp.path(), "record_form.slang");
    JAGE_CHECK(p::write_text(source, R"(import records;
struct Rec8 { uint4 words[8]; };
#if JAGE_RECORD_TEXTURES
[vk::binding(0, 2)] StructuredBuffer<Rec8> gRecs;
#define rec_at(i) record_at<Rec8, 8>(0u, i)
#else
StructuredBuffer<Rec8> gRecs;
#define rec_at(i) gRecs[i]
#endif
struct Push { uint i; };
ConstantBuffer<Push> gPush;
[shader("fragment")]
uint4 fsMain(float4 pos : SV_Position) : SV_Target { return rec_at(gPush.i).words[7]; }
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEsIndexed;
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string text(r.code.begin(), r.code.end());
    const std::size_t head = text.find("\nRec8 record_at(uint slot, uint index)\n{\n");
    JAGE_CHECK(head != std::string::npos);
    if (head == std::string::npos) return;
    const std::string reader = text.substr(head, text.find("\n}\n", head) - head);
    const std::size_t first = count_of(reader, "JageRecordMap_v.slots.data[slot].y"), choice = count_of(reader, "min(JageRecordMap_v.slots.data[slot].x, 1u)");
    const std::size_t map = count_of(reader, "JageRecordMap_v"), conditionals = count_of(reader, "if (") + count_of(reader, " ? ");
    const std::vector<std::string> fetches = indices_of(reader, "texelFetch(gRecords[");
    bool one_index = !fetches.empty();
    for (const std::string& index : fetches) one_index = one_index && index == fetches.front();
    const jage::shaders::test::GlslShape shape = jage::shaders::test::glsl_shape(text);
    std::printf("    record_at<Rec8, 8> indexed: map entry read for its first texel %zu, for its texture %zu, %zu conditionals, %zu record fetches at %s; %llu record choices from main\n", first, choice,
                conditionals, fetches.size(), one_index ? "one index" : "several indices", static_cast<unsigned long long>(shape.record_choices));
    JAGE_CHECK(first == 1 && choice == 1 && map == 2 && conditionals == 0 && fetches.size() == 8 && one_index && shape.error.empty() && shape.record_choices == 0);
}

// The record index is outside the uniformity pass, so every record read of the library names its slot by a kRecord constant or an unsigned literal
JAGE_TEST(gles, every_record_read_of_the_library_names_a_constant_slot) {
    constexpr std::string_view kReaders[] = {"record_load(", "record_load2(", "record_load4(", "record_at<"};
    std::size_t reads = 0;
    for (const std::string& path : slang_files(sh::engine_library_path())) {
        const std::string file = library_file(path);
        if (file == "rhi/records.slang") continue;
        std::string text;
        JAGE_CHECK(p::read_text(path, text));
        for (const std::string_view reader : kReaders) {
            for (std::size_t at = text.find(reader); at != std::string::npos; at = text.find(reader, at + 1)) {
                if (at > 0 && (std::isalnum(static_cast<unsigned char>(text[at - 1])) != 0 || text[at - 1] == '_')) continue;
                std::size_t open = at + reader.size() - 1;
                if (reader == "record_at<") {
                    const std::size_t close = text.find('>', at);
                    if (close == std::string::npos || close + 1 >= text.size() || text[close + 1] != '(') continue;
                    open = close + 1;
                }
                const std::string slot = first_argument(text, open);
                const bool named = slot.starts_with("kRecord") && slot.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == std::string::npos;
                const bool literal = slot.size() >= 2 && slot.back() == 'u' && slot.find_first_not_of("0123456789") == slot.size() - 1;
                if (!named && !literal) std::printf("    %s: %.*s with the slot '%s', neither a kRecord name nor an unsigned literal\n", file.c_str(), static_cast<int>(reader.size()), reader.data(), slot.c_str());
                JAGE_CHECK(named || literal);
                ++reads;
            }
        }
    }
    std::printf("    %zu record reads of the library name a constant slot\n", reads);
    JAGE_CHECK(reads >= 20);
}

// The uniformity rule holds for the indexed form as for the ladder form, and both targets pair with the slots profile only
JAGE_TEST(gles, a_per_pixel_index_fails_the_indexed_compile) {
    sh::CompileRequest req;
    req.source_path = p::join(JAGE_SHADER_TEST_DIR, "per_pixel.slang");
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsPerPixel";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::GlslEsIndexed;
    const sh::CompileResult r = compile_in(req);
    std::printf("    %s\n", r.diagnostics.c_str());
    JAGE_CHECK(!r.ok && !r.non_uniform.empty() && contains(r.diagnostics, "error: non-uniform resource index"));
    for (const sh::Target target : {sh::Target::GlslEs, sh::Target::GlslEsIndexed}) {
        sh::CompileRequest low = req;
        low.target = target;
        low.profile = "low";
        const sh::CompileResult mismatch = compile_in(low);
        std::printf("    %s", mismatch.diagnostics.c_str());
        JAGE_CHECK(!mismatch.ok && contains(mismatch.diagnostics, "error: the target " + std::string(sh::target_name(target)) + " compiles in the profile 'slots'") &&
                   contains(mismatch.diagnostics, "for the targets glsl-es, glsl-es-indexed and wgsl only"));
    }
}

// WGSL is the slots form's code for WebGPU: no array of textures, each unit a texture and a sampler of group 1, records in storage buffers, the push block bound
JAGE_TEST(gles, wgsl_compiles_the_slots_form_with_each_unit_a_binding_and_storage_buffers) {
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "textured.slang");
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Wgsl;
    const sh::CompileResult r = compile_in(req);
    std::printf("    %s", r.diagnostics.c_str());
    const std::string code(r.code.begin(), r.code.end());
    JAGE_CHECK(r.ok && contains(code, "@binding(16) @group(1) var gSlots2D0_0 : texture_2d<f32>") && contains(code, "@binding(17) @group(1) var gSlots2D0S_0 : sampler"));
    JAGE_CHECK(!contains(code, "binding_array") && !contains(code, "array<texture") && !contains(code, "gRecords"));
    JAGE_CHECK(contains(code, "var<storage, read> gMaterials") && contains(code, "var<uniform> gPush") && contains(code, "@group(1) var<uniform> JageSlotMap"));
    req.profile = "low";
    const sh::CompileResult low = compile_in(req);
    JAGE_CHECK(!low.ok && contains(low.diagnostics, "error: the target wgsl compiles in the profile 'slots'"));
}

namespace {

// The loop walk that stays two orders below the smallest measured software adapter hang (1.5e9 blocks, six switch ladders in a loop) and above
// every library entry (5.6e5, terrain_lit fsMainDBuffer's sky loop); measured on Chrome 158's software adapter, manual 07, "Texture slots".
constexpr double kWgslWalkBudget = 2.0e7;
// The texture reads an entry's pipeline compiles with every call inlined, a slot ladder read once per unit it chooses from: the software
// adapter's compile time grows with them (manual 07, "Pass textures"); every entry that took over 20 s on 2026-12-19 read more.
constexpr std::size_t kWgslReadBudget = 350;

// Entries with no WGSL form, each with its reason: all of a file or one entry; every other entry compiles.
struct NoWgslForm { const char* file; const char* entry; const char* reason; };
constexpr NoWgslForm kNoWgslForm[] = {
    {"weather/rain.slang", "csFind", "slot devices test the drop's path in vsMain"},
    {"weather/rain.slang", "csDrops", "slot devices light the drops in vsMain (share_drop_light)"},
    {"weather/rain_order.slang", "csOrder", "slot devices draw all cells in order without an indirect draw"},
    {"weather/rain.slang", "vsDrops", "slot devices draw the drops with vsMain (share_drop_light)"},
    {"renderer/plain_lit.slang", "fsPlain", "a stand-in surface is drawn in the Scene view of the editor's window alone, and a web build has no editor (cmake/JageWeb.cmake: jage_web_leave_out)"},
    {"renderer/plain_lit_plants.slang", "*", "a stand-in surface is drawn in the Scene view of the editor's window alone, and a web build has no editor (cmake/JageWeb.cmake: jage_web_leave_out)"},
    {"renderer/plain_lit_terrain.slang", "fsPlainTerrain", "a stand-in surface is drawn in the Scene view of the editor's window alone, and a web build has no editor (cmake/JageWeb.cmake: jage_web_leave_out)"},
    {"renderer/scene_clipmap_gather.slang", "*", "the scene clipmap is off on slot devices (scene_clipmap_capable: binding TextureSlots), its five 3D reads beside the lit families' units"},
    {"renderer/scene_clipmap_probe.slang", "*", "the scene clipmap is off on slot devices (scene_clipmap_capable: binding TextureSlots), its five 3D reads beside the lit families' units"},
    {"renderer/scene_clipmap_view.slang", "*", "debug view 17 reads the scene clipmap, which is off on slot devices (scene_clipmap_capable: binding TextureSlots)"},
    {"renderer/terrain_cdlod.slang", "csTerrainSampleAt", "slot devices answer the sample probe by its fragment form (renderer/terrain_sample_probe.slang, read_sample_at: binding TextureSlots)"},
    {"renderer/terrain_relief_compose.slang", "*", "the terrain relief is off on slot devices (relief_wanted: binding TextureSlots)"},
    {"renderer/view_mode_edges.slang", "*", "WebGPU's fragments read no barycentric coordinates (Capabilities::shader_barycentrics): the view unrolls a mesh's triangles (renderer/view_modes.slang)"},
};

const NoWgslForm* no_wgsl_form(const std::string& file, const std::string& entry) {
    for (const NoWgslForm& n : kNoWgslForm)
        if (file.ends_with(n.file) && (std::string_view(n.entry) == "*" || entry == n.entry)) return &n;
    return nullptr;
}

// A WGSL text's sampled textures: the 2D units and every other one (pass textures, units of the other types)
struct WgslTextures { std::uint32_t units_2d = 0, others = 0; };
WgslTextures wgsl_textures(const std::string& code) {
    WgslTextures t;
    for (std::size_t at = code.find(" var "); at != std::string::npos; at = code.find(" var ", at + 5)) {
        const std::size_t colon = code.find(" : ", at), end = code.find(';', at);
        if (colon == std::string::npos || end == std::string::npos || colon > end) continue;
        const std::string type = code.substr(colon + 3, end - colon - 3), name = code.substr(at + 5, colon - at - 5);
        if (!type.starts_with("texture_") || type.starts_with("texture_storage")) continue;
        if (name.starts_with("gSlots2D") && name.size() > 8 && name[8] >= '0' && name[8] <= '9') ++t.units_2d;
        else ++t.others;
    }
    return t;
}

// A WGSL text of one loop that reads `reads` times through the slot map's choice and a ladder of 13 units, a switch or an if chain.
std::string ladder_loop_wgsl(int reads, bool chain) {
    std::string t = "@binding(0) @group(1) var<uniform> gMap : array<vec4<u32>, 68>;\nfn ld( i : u32) -> f32\n{\n    var v : u32;\n";
    t += "    if(i < u32(272))\n    {\n        v = gMap[i >> u32(2)][i & u32(3)];\n    }\n    else\n    {\n        v = u32(0);\n    }\n";
    if (chain) {
        t += "    var r : f32 = 1.0f;\n";
        std::string close;
        for (int k = 1; k <= 13; ++k) {
            const std::string in(static_cast<std::size_t>(4 * k), ' ');
            t += in + "if(v == u32(" + std::to_string(k) + "))\n" + in + "{\n" + in + "    r = f32(" + std::to_string(k) + ");\n" + in + "}\n";
            if (k < 13) t += in + "else\n" + in + "{\n";
            if (k < 13) close = in + "}\n" + close;
        }
        t += close + "    return r;\n}\n";
    } else {
        t += "    switch(v)\n    {\n";
        for (int k = 1; k <= 13; ++k) t += "    case u32(" + std::to_string(k) + "):\n        {\n            return f32(" + std::to_string(k) + ");\n        }\n";
        t += "    default :\n        {\n        }\n    }\n    return 1.0f;\n}\n";
    }
    t += "@fragment\nfn fsMain() -> f32\n{\n    var k : u32 = u32(0);\n    var s : f32 = 0.0f;\n    loop\n    {\n        if(k < u32(256))\n        {\n        }\n        else\n        {\n            break;\n        }\n";
    for (int i = 0; i < reads; ++i) t += "        s = s + ld(k + u32(" + std::to_string(i) + "));\n";
    t += "        k = k + u32(1);\n    }\n    return s;\n}\n";
    return t;
}

}  // namespace

// WGSL binds the camera's textures by name and reads them without a ladder; units beside them over WebGPU's 16 a stage fail the compile
JAGE_TEST(gles, wgsl_reads_the_camera_textures_by_name_and_fails_over_sixteen_sampled_textures) {
    const std::string lib = sh::engine_library_path();
    sh::CompileRequest req;
    req.source_path = p::join(lib, "renderer/lit.slang");
    req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Wgsl;
    const sh::CompileResult lit = compile_in(req);
    const std::string code(lit.code.begin(), lit.code.end());
    std::printf("    %s", lit.diagnostics.c_str());
    JAGE_CHECK(lit.ok && contains(code, "var gPassShadowAtlas_0 : texture_2d<f32>") && contains(code, "var gPassEnvReflection_0 : texture_2d<f32>") && contains(code, "var gPassFogSky_0 : texture_2d<f32>"));
    JAGE_CHECK(contains(code, "var gSlots2D8_0 : texture_2d<f32>") && !contains(code, "gSlots2D9_0"));
    JAGE_CHECK(contains(code, "var gSlotsArray0_0 : texture_2d_array<f32>") && !contains(code, "gSlotsArray1_0"));
    req.source_path = p::join(JAGE_SHADER_TEST_DIR, "wgsl_pass_textures.slang");
    req.entry = "fsOver";
    const sh::CompileResult over = compile_in(req);
    std::printf("    %s", over.diagnostics.c_str());
    JAGE_CHECK(!over.ok && contains(over.diagnostics, "binds 17 sampled textures") && contains(over.diagnostics, "WebGPU guarantees 16 of each a stage"));
}

// The walk of a software adapter's loop analysis: a switch ladder multiplies it with every read of a loop, an if chain adds to it
JAGE_TEST(gles, the_wgsl_loop_walk_multiplies_with_switch_ladders_and_adds_with_if_chains) {
    const jage::shaders::test::WgslLoopWalk six_switches = jage::shaders::test::wgsl_loop_walk(ladder_loop_wgsl(6, false));
    const jage::shaders::test::WgslLoopWalk four_switches = jage::shaders::test::wgsl_loop_walk(ladder_loop_wgsl(4, false));
    const jage::shaders::test::WgslLoopWalk eight_chains = jage::shaders::test::wgsl_loop_walk(ladder_loop_wgsl(8, true));
    std::printf("    a loop of 4 switch ladders walks %.0f blocks, of 6 %.0f, of 8 if chains %.0f (budget %.0f)\n", four_switches.worst, six_switches.worst, eight_chains.worst, kWgslWalkBudget);
    JAGE_CHECK(six_switches.error.empty() && four_switches.error.empty() && eight_chains.error.empty());
    JAGE_CHECK(six_switches.loops == 1 && eight_chains.loops == 1);
    // measured on the software adapter: four switch ladders finish, six do not, eight if chains finish
    JAGE_CHECK(four_switches.worst < kWgslWalkBudget && six_switches.worst > 10.0 * kWgslWalkBudget && eight_chains.worst < kWgslWalkBudget / 100.0);
}

// WGSL takes a conditional of pure arms as a select and keeps a texture read in its branch (manual 07, "Texture slots")
JAGE_TEST(gles, wgsl_writes_a_pure_conditional_as_a_select_and_keeps_a_read_in_its_branch) {
    const jage::test::TempDir tmp("shader-wgsl-select");
    const std::string source = p::join(tmp.path(), "select.slang");
    JAGE_CHECK(p::write_text(source, R"(#define JAGE_SLOTS_2D 2
import bindless;
#include "bindless_ops.slang"
struct Push { uint texture; uint sampler; uint count; uint pad; };
ConstantBuffer<Push> gPush;
[shader("fragment")]
float4 fsMain(float4 position : SV_Position) : SV_Target {
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    for (uint k = 0u; k < gPush.count; ++k) {
        float w = position.x > float(k) ? 2.0 : 0.5;
        float4 c = position.y > float(k) ? bindless_load(gPush.texture, int3(int(k), 0, 0)) : float4(0.0, 0.0, 0.0, 0.0);
        sum += c * w;
    }
    return sum;
}
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {p::join(sh::engine_library_path(), "rhi")};
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Wgsl;
    const sh::CompileResult r = compile_in(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string code(r.code.begin(), r.code.end());
    // the weight is a select; the read stays in a branch and the ladder is an if chain, not a switch
    JAGE_CHECK(contains(code, "select((0.5f), (2.0f), (") && !contains(code, "switch(") && contains(code, "if(jage_v"));
    const jage::shaders::test::WgslLoopWalk walk = jage::shaders::test::wgsl_loop_walk(code);
    std::printf("    the loop walks %.0f blocks\n", walk.worst);
    JAGE_CHECK(walk.error.empty() && walk.loops == 1 && walk.worst < 1000.0);
}

// The library sweeps the low resolve. High also gathers the previous depth, the seventh texture of the pass.
JAGE_TEST(gles, the_high_temporal_resolve_fits_its_seven_inputs_and_the_wgsl_read_budget) {
    const std::string lib = sh::engine_library_path();
    sh::CompileRequest req;
    req.source_path = p::join(lib, "renderer/temporal_resolve.slang");
    req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Wgsl;
    req.defines = {"JAGE_TEMPORAL_HIGH=1"};
    for (const char* entry : {"fsResolve", "fsResolveView"}) {
        req.entry = entry;
        const auto r = compile_in(req);
        if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
        JAGE_CHECK(r.ok);
        const std::string code(r.code.begin(), r.code.end());
        const auto units = wgsl_textures(code).units_2d;
        const auto walk = sh::test::wgsl_loop_walk(code);
        std::printf("    %s high: %u units, %zu texture reads with every call inlined\n", entry, units, walk.reads);
        JAGE_CHECK(units >= 7 && walk.error.empty() && walk.worst <= kWgslWalkBudget && walk.reads <= kWgslReadBudget);
    }
}

// Every engine entry has a WGSL form or a row with its reason, and no loop of a text walks more than the budget: Chrome's software adapter,
// which a browser falls back to on a blocklisted GPU, analyses every loop of a pipeline and does not finish one whose walk is too long
JAGE_TEST(gles, every_wgsl_entry_compiles_or_is_listed_and_stays_within_the_walk_and_read_budgets) {
    std::vector<sh::CompileRequest> requests = sh::library_requests(sh::Target::Wgsl, sh::kSlotsProfile);
    const std::string lib = sh::engine_library_path();
    // the test scene's lit variants on WebGPU (engine/renderer/tests/web/requests.txt)
    for (const char* entry : {"fsLit<3146752>", "fsLit<3158144>", "fsLit<3158176>", "fsLit<3158208>", "fsLit<3158224>", "fsLit<3158272>"}) {
        sh::CompileRequest req;
        req.source_path = p::join(lib, "renderer/lit.slang");
        req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
        req.entry = entry;
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Wgsl;
        req.profile = std::string(sh::kSlotsProfile);
        requests.push_back(req);
    }
    // each generic entry also without its debug view (bit 17): the variant that reads every pass texture
    const std::size_t library_count = requests.size();
    for (std::size_t i = 0; i < library_count; ++i) {
        if (!requests[i].entry.ends_with("<2147483647>")) continue;
        sh::CompileRequest req = requests[i];
        req.entry = req.entry.substr(0, req.entry.size() - 12) + "<2147352575>";
        requests.push_back(req);
    }
    const std::vector<sh::CompileRequest> compiled = sh::test::swept(requests);
    std::map<std::string, bool> rows_used;
    std::map<std::string, std::pair<std::uint32_t, std::uint32_t>> family_textures;  // per source: most 2D units, most other textures of a text
    std::map<std::string, std::size_t> unsampled;
    for (const sh::CompileRequest& req : requests) {
        ++unsampled[req.source_path];
        if (const NoWgslForm* row = no_wgsl_form(library_file(req.source_path), req.entry)) rows_used[std::string(row->file) + " " + row->entry] = true;
    }
    std::size_t ok = 0, listed = 0;
    double worst = 0.0;
    std::string worst_entry, most_reads_entry;
    std::size_t most_reads = 0;
    for (const sh::CompileRequest& req : compiled) {
        --unsampled[req.source_path];
        const std::string file = library_file(req.source_path);
        const sh::CompileResult r = compile_in(req);
        const NoWgslForm* row = no_wgsl_form(file, req.entry);
        if (!r.ok) {
            if (row == nullptr) std::printf("    %s %s has no WGSL form and no row:\n%s\n", file.c_str(), req.entry.c_str(), r.diagnostics.c_str());
            JAGE_CHECK(row != nullptr);
            ++listed;
            continue;
        }
        if (row != nullptr) std::printf("    %s %s compiles but is listed as without a WGSL form: %s\n", file.c_str(), req.entry.c_str(), row->reason);
        JAGE_CHECK(row == nullptr);
        const jage::shaders::test::WgslLoopWalk walk = jage::shaders::test::wgsl_loop_walk(std::string(r.code.begin(), r.code.end()));
        if (!walk.error.empty() || walk.worst > kWgslWalkBudget)
            std::printf("    %s %s: a loop of %s walks %.0f blocks (budget %.0f) %s\n", file.c_str(), req.entry.c_str(), walk.worst_function.c_str(), walk.worst, kWgslWalkBudget, walk.error.c_str());
        JAGE_CHECK(walk.error.empty() && walk.worst <= kWgslWalkBudget);
        if (walk.reads > kWgslReadBudget || file == "renderer/temporal_resolve.slang")
            std::printf("    %s %s: %zu texture reads with every call inlined (budget %zu)\n", file.c_str(), req.entry.c_str(), walk.reads, kWgslReadBudget);
        JAGE_CHECK(walk.reads <= kWgslReadBudget);
        if (walk.reads > most_reads) { most_reads = walk.reads; most_reads_entry = file + " " + req.entry; }
        if (walk.worst > worst) { worst = walk.worst; worst_entry = file + " " + req.entry + " (" + walk.worst_function + ")"; }
        const WgslTextures t = wgsl_textures(std::string(r.code.begin(), r.code.end()));
        auto& f = family_textures[req.source_path];
        f = {std::max(f.first, t.units_2d), std::max(f.second, t.others)};
        ++ok;
    }
    // a family keeps its GL split's 2D units on WGSL but those its fullest text needs for its other textures under WebGPU's 16 (manual 07, "Pass textures")
    for (const auto& [source, f] : family_textures) {
        if (f.first == 0) continue;
        std::string text, error;
        JAGE_CHECK(p::read_text(source, text));
        sh::SlotSplit gl, wgsl;
        JAGE_CHECK(sh::slot_split(text, gl, error, false) && sh::slot_split(text, wgsl, error, true));
        const std::uint32_t room = f.second < sh::kWgslStageTextures ? sh::kWgslStageTextures - f.second : 0u, want = std::min(gl.tex2d, room);
        if (unsampled.at(source) != 0) {
            JAGE_CHECK(wgsl.tex2d <= want);
            continue;
        }
        if (wgsl.tex2d != want) std::printf("    %s: %u 2D units on WGSL, %u on GL, its fullest text binds %u other textures: the rule gives %u\n", library_file(source).c_str(), wgsl.tex2d, gl.tex2d, f.second, want);
        JAGE_CHECK(wgsl.tex2d == want);
    }
    for (const NoWgslForm& n : kNoWgslForm) {
        if (!rows_used.contains(std::string(n.file) + " " + n.entry)) std::printf("    the row %s %s names no entry of the library\n", n.file, n.entry);
        JAGE_CHECK(rows_used.contains(std::string(n.file) + " " + n.entry));
    }
    std::printf("    %zu of %zu entries compiled to WGSL, %zu without a WGSL form by their row; the longest loop walk %.0f blocks in %s, the most texture reads %zu in %s\n", ok, compiled.size(), listed, worst, worst_entry.c_str(), most_reads, most_reads_entry.c_str());
    JAGE_CHECK(requests.size() > 150 && ok + listed == compiled.size());
}

// Bug: the resolve of the multisampled linear depth had no WGSL form, and WebGPU has no hardware resolve of R32Float to take instead
JAGE_TEST(gles, the_linear_depth_resolve_reads_its_samples_from_a_named_texture_on_wgsl) {
    const std::string lib = sh::engine_library_path();
    sh::CompileRequest req;
    req.source_path = p::join(lib, "renderer/depth_resolve.slang");
    req.search_paths = {p::join(lib, "rhi"), p::join(lib, "renderer")};
    req.entry = "fsResolveLinearDepth";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Wgsl;
    req.profile = std::string(sh::kSlotsProfile);
    const sh::CompileResult r = sh::compile(req);
    if (!r.ok) std::printf("%s\n", r.diagnostics.c_str());
    JAGE_CHECK(r.ok);
    const std::string code(r.code.begin(), r.code.end());
    JAGE_CHECK(contains(code, "texture_multisampled_2d<f32>") && contains(code, "textureLoad(") && !contains(code, "gSlots2D") && !contains(code, "JageSlotMap"));
    JAGE_CHECK(std::count_if(r.bindings.begin(), r.bindings.end(), [](const auto& b) { return b.name == "gDepthSamples"; }) == 1);
}

// A WGSL vertex entry reads each attribute at its reflected location, the parameter order the renderer's vertex layouts bind (manual 07, "Texture slots")
JAGE_TEST(gles, wgsl_vertex_inputs_sit_at_their_reflected_locations) {
    const jage::test::TempDir tmp("shader-wgsl-inputs");
    JAGE_CHECK(p::create_directories(tmp.path()));
    sh::set_cache_directory(tmp.path());
    const std::string source = p::join(tmp.path(), "inputs.slang");
    JAGE_CHECK(p::write_text(source, R"(
struct VOut { float4 clip : SV_Position; float4 tint : COLOR0; };
[shader("vertex")]
VOut vsMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0) {
    VOut o;
    o.clip = float4(position + normal + tangent.xyz, 1.0);
    o.tint = color + float4(uv0, uv1);
    return o;
}
)"));
    sh::CompileRequest req;
    req.source_path = source;
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    req.target = sh::Target::Wgsl;
    const sh::CompileResult r = compile_in(req);
    std::printf("    %s", r.diagnostics.c_str());
    JAGE_CHECK(r.ok && r.inputs.size() == 6);
    if (!r.ok || r.inputs.size() != 6) return;
    const std::string code(r.code.begin(), r.code.end());
    const char* names[] = {"position", "normal", "tangent", "uv0", "uv1", "color"};
    for (std::size_t i = 0; i < 6; ++i) {
        const std::size_t name = code.find(std::string(") ") + names[i] + "_");
        const std::size_t at = name == std::string::npos ? std::string::npos : code.rfind("@location(", name);
        const std::string location = at == std::string::npos ? std::string("none") : code.substr(at + 10, name - at - 10);
        std::printf("    %s: @location(%s), reflected %u\n", names[i], location.c_str(), r.inputs[i].location);
        JAGE_CHECK(r.inputs[i].location == i && location == std::to_string(i));
    }
}
