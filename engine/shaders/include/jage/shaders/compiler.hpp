#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <source_location>
#include <span>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/shaders/target.hpp"

namespace jage::platform { class ResolvedRoot; }

namespace jage::shaders {

// Slang modules compile to each RHI backend's target: a blob plus a reflected layout, cached by derivation key.

enum class Stage : std::uint8_t { Vertex, Fragment, Compute, Task, Mesh };
[[nodiscard]] std::string_view stage_name(Stage s) noexcept;

enum class BindingKind : std::uint8_t { ConstantBuffer, Texture, Sampler, StorageBuffer, StorageTexture, PushConstant, Unknown };

inline constexpr std::uint32_t kNoSamplerSlot = 0xFFFFFFFFu;  // Binding::sampler_slot of a binding that takes no sampler
struct Binding {
    std::string name;
    BindingKind kind = BindingKind::Unknown;
    std::uint32_t set = 0;      // descriptor set / parameter block
    std::uint32_t slot = 0;     // binding index inside the set
    std::uint32_t count = 1;
    std::uint32_t size = 0;     // bytes for constant and push blocks; glsl-es: the length of a slot array
    bool writable = false;      // RW resources
    core::TextureKind texture{};  // textures the entry's code reads or writes: their shape and value type
    std::uint32_t sampler_slot = kNoSamplerSlot;  // glsl-es: the set-0 sampler slot a combined sampler takes; none for a fetch-only texture and every other target
};
// D3D12 numbers t and u registers apart: a read-write storage buffer reflects as its u register plus this, so kind and slot name one parameter
inline constexpr std::uint32_t kDxilUavSlotOffset = 64;

struct VertexInput {
    std::string semantic;
    std::uint32_t location = 0;
    std::uint32_t components = 0;
};
// A fragment stage's output as the GL text declares it (glsl-es): the variable's name, its location and its components.
struct StageOutput {
    std::string name;
    std::uint32_t location = 0;
    std::uint32_t components = 0;
};

// Per platform profile rules: how rhi/bindless.slang reads the handle table, severity of non-uniform indexing.
// Slots: texture units by sampler type and records in textures (the GL device, manual 07 "Texture slots").
enum class BindlessTable : std::uint8_t { StorageBuffer, ConstantBuffer, Slots };
enum class RuleSeverity : std::uint8_t { Warning, Error };
struct ProfileRules {
    BindlessTable bindless_table = BindlessTable::StorageBuffer;
    RuleSeverity non_uniform_index = RuleSeverity::Warning;
    bool low_variant = false;  // the define JAGE_PROFILE_LOW=1: shaders compile their low-profile variant (manual chapter 15, "Low-profile variants")
    std::uint32_t max_constant_buffers = 0;  // per stage, the push block and the handle-table windows included; 0: no limit
    bool storage_textures = true;  // shaders may write textures; a port's platform data turns it off (shader_limits)
    std::uint32_t max_constant_buffer_bytes = 0;  // per constant buffer of a stage; 0: no limit
    bool metal_barycentrics = true;  // Metal fragment stages guard derivatives with [[barycentric_coord]] (Apple7+; manual 07, "Derivatives")
    bool shadow_penumbra = true;  // the define JAGE_SHADOW_PENUMBRA: shaders compile the variable shadow penumbra (manual 15, "Shadow penumbra")
};
// "low": constant-buffer table, error severity, low-profile variants, no penumbra; "slots": the texture slots (record textures on
// the GL device, storage buffers on WebGPU; glsl-es, glsl-es-indexed and wgsl only), error severity, low-profile variants, no penumbra, 16384-byte constant buffers; every other profile: the defaults.
[[nodiscard]] ProfileRules profile_rules(std::string_view profile) noexcept;
// The error a stage's constant buffers get over a profile's limit (push block included); empty when they fit or the limit is 0.
[[nodiscard]] std::string constant_buffer_excess(std::span<const Binding> bindings, std::uint32_t limit);
// The error a constant buffer over a profile's byte limit gets; empty when every one fits or the limit is 0.
[[nodiscard]] std::string constant_buffer_bytes_excess(std::span<const Binding> bindings, std::uint32_t limit);
// The slots profile (manual 07, "Texture slots"): 16 units a draw, 2 of them the record textures, the rest split by sampler type.
inline constexpr std::string_view kSlotsProfile = "slots";
// The targets that compile in the slots profile and in no other: the GL device's GLSL ES forms and WebGPU's WGSL.
[[nodiscard]] constexpr bool slots_only(Target target) noexcept { return target_info(target).spirv_to_glsl_es || target == Target::Wgsl; }
// Turns off the Metal [[barycentric_coord]] quad guard explicitly (Apple6 / A13 devices without supportsShaderBarycentricCoordinates).
inline constexpr std::string_view kMetalNoBarycentricsProfile = "metal-no-barycentrics";
constexpr std::uint32_t kSlotUnits = 14, kRecordUnits = 2;
// The stored head of a glsl-es-indexed text, and the head a GL device of OpenGL ES 3.2 hands the driver in its place (manual 07, "GLSL ES").
inline constexpr std::string_view kIndexedHead310 = "#version 310 es\n#extension GL_EXT_gpu_shader5 : require\n";
inline constexpr std::string_view kIndexedHead320 = "#version 320 es\n";
constexpr std::uint32_t kSlotGlobalHandles = 256, kSlotWindowTextures = 16;  // the slot map's entries: the global range, then the selected window's textures
constexpr std::uint32_t kSlotConstantBufferBytes = 16384;  // OpenGL ES's guaranteed MAX_UNIFORM_BLOCK_SIZE
constexpr std::uint32_t kWgslConstantBufferBytes = 65536;  // WebGPU's guaranteed maxUniformBufferBindingSize, the slots profile's limit for wgsl
constexpr std::uint32_t kWgslStageTextures = 16;  // WebGPU's guaranteed sampled textures and samplers a stage, a WGSL text's limit for each
constexpr std::uint32_t kWgslPassTextures = 6;  // the camera textures a stage that reads the lighting binds by name on WGSL (gPass*, renderer/common.slang)
constexpr std::uint32_t kRecordSlots = 12;  // record buffers a stage reads (kMaxParameterBuffers)
constexpr std::uint32_t kRecordTextureWidth = 2048;  // RGBA32UI texels a row, 16 bytes each
// A family's texture units by sampler type, from the `#define JAGE_SLOTS_<TYPE> <n>` lines of its source (defaults 13, 1, 0, 0).
struct SlotSplit { std::uint32_t tex2d = 13, cube = 1, array = 0, volume = 0; };
// The split a source declares, for WGSL its `JAGE_SLOTS_<type>_WGSL` lines over the others; false with the error when a count is malformed or the four sum above kSlotUnits.
[[nodiscard]] bool slot_split(std::string_view source, SlotSplit& out, std::string& error, bool wgsl = false);
constexpr std::uint32_t kBindlessWindowHandles = 8192;  // handles per constant-buffer window: 64 KiB of 8-byte entries
constexpr std::uint32_t kBindlessTableTextures = 65536, kBindlessTableBuffers = 65536, kBindlessTableSamplers = 8192;  // rhi/bindless.slang's masks plus one
// Parameter-block buffers per shader besides the push block and bindless tables (rhi::kMaxParameterBuffers).
constexpr std::uint32_t kMaxParameterBuffers = 12;
// Textures at parameter slots per shader, and storage textures among them (rhi::kMaxParameterTextures, rhi::kMaxStorageTextures).
constexpr std::uint32_t kMaxParameterTextures = 8, kMaxStorageTextures = 4;
// D3D12 root signature budget on every platform: push DWORDs, two per parameter buffer and per table view.
constexpr std::uint32_t kRootSignatureDwords = 64;

// The Vulkan binding layout of the Spirv target (manual 07, "Vulkan binding layout").
constexpr std::uint32_t kVulkanSpirvVersion = 0x00010300;  // the version word of every module
constexpr std::uint32_t kVulkanParameterSet = 0;           // the shader's own parameters at their reflected slots
constexpr std::uint32_t kVulkanTableSet = 1;               // the handle tables, at the VulkanTable bindings
constexpr std::uint32_t kVulkanHeapSet = 2;                // the descriptor arrays the handles index, at the VulkanHeap bindings
constexpr std::uint32_t kVulkanMaxPushConstantBytes = 128;  // the maxPushConstantsSize every Vulkan 1.3 device guarantees
enum class VulkanTable : std::uint32_t { Textures = 0, TexturesCube = 1, TexturesArray = 2, Textures3D = 3, Samplers = 4, Buffers = 5, TexturesMS = 6 };
enum class VulkanHeap : std::uint32_t { Sampler = 0, CombinedImageSampler = 1, SampledImage = 2, StorageImage = 3, UniformTexelBuffer = 4, StorageTexelBuffer = 5, UniformBuffer = 6, StorageBuffer = 7, Other = 8 };
// The table binding of an engine handle table ("gTextures" ...); false for any other name.
[[nodiscard]] bool vulkan_table_binding(std::string_view name, std::uint32_t& binding) noexcept;

// Metal: whether derivative-using fragment stages take the [[barycentric_coord]] per-triangle quad guard.
enum class MetalQuadGuard : std::uint8_t { Default, Off, On };

struct CompileRequest {
    std::string source_path;            // a .slang file; imports resolve against its directory and the engine library
    std::string entry = "main";        // a generic entry point carries its specialisation arguments: "fsLit<5>"
    Stage stage = Stage::Vertex;
    Target target = Target::Spirv;
    std::vector<std::string> defines;   // "NAME" or "NAME=VALUE"
    std::vector<std::vector<std::string>> other_forms;  // the defines a pack may hold in place of these, 32 at most: a miss that finds one is no missing shader
    std::vector<std::string> search_paths;
    std::string profile;                // the platform profile whose rules apply; empty: default_profile()
    bool debug_info = false;
    bool optimize = true;
    std::string site;                   // who asked ("material_passes.cpp:136"), named in the error for an entry the file does not declare; empty: unknown
    // Slang warning codes turned off (e.g. "30081"); part of the derivation key.
    std::vector<std::string> disabled_warnings;
    MetalQuadGuard metal_quad_guard = MetalQuadGuard::Default;  // Default reads shaders::metal_quad_guard() (off in players/editor; on in reference/test/compare/replay)
};

// "file.cpp:123" of a call site: the file name without its directory, so the text is the same on every host.
[[nodiscard]] std::string site_of(const std::source_location& where);

// Whether the source, the files it includes (`#include "..."`, `#include <...>`) and the files of its module (`__include`) declare `entry`; `##` counts as yes.
[[nodiscard]] bool declares_entry(const std::string& source_path, std::string_view entry, const std::vector<std::string>& search_paths = {});
// The files the `#include` directives of a shader's text name, as they stand there and in text order.
[[nodiscard]] std::vector<std::string> include_names(const std::string& text);
// Append the project files a renderer shader's key reads, relative to the project root.
[[nodiscard]] bool project_shader_files(const platform::ResolvedRoot& project, std::string_view relative, std::vector<std::string>& files, std::string& error);
// Requests `compile` refused since the process started because the file declares no such entry.
[[nodiscard]] std::uint64_t missing_entry_requests() noexcept;
// Requests this process compiled itself, no cache, no engine folder and no memory answered.
[[nodiscard]] std::uint64_t compiled_here() noexcept;
// Requests `compile` answered from memory since the process started (manual 07, "Remembered answers").
[[nodiscard]] std::uint64_t remembered_answers() noexcept;

// A resource access whose descriptor index is not dynamically uniform per draw.
struct NonUniformAccess {
    std::string resource;   // "texture", "storage texture", "sampler", "buffer", "acceleration structure"
    bool marked = false;    // the index carries NonUniformResourceIndex
    std::string location;   // "file:line", innermost first, then the inlined call sites ("bindless.slang:21 <- lit.slang:72"); empty without debug lines
};

// The emitted function name of an entry: generic arguments dropped ("fsLit<5>" is "fsLit").
[[nodiscard]] std::string_view entry_function_name(std::string_view entry JAGE_LIFETIMEBOUND) noexcept;

struct CompileResult {
    bool ok = false;
    std::vector<std::uint8_t> code;     // Binary or text in the format of target_info(target).
    std::vector<Binding> bindings;
    std::vector<VertexInput> inputs;
    std::vector<StageOutput> outputs;   // glsl-es fragment stages; empty everywhere else
    std::vector<std::uint32_t> threadgroup;  // compute: x, y, z
    std::uint32_t shared_memory_bytes = 0;      // compute: bytes of workgroup shared storage
    std::uint32_t compute_storage_buffers = 0;  // compute: live storage buffer blocks in SPIR-V
    std::uint32_t compute_storage_images = 0;   // compute: live storage image uniforms in SPIR-V
    std::string diagnostics;            // compiler messages, empty on a clean compile
    std::string compiler_warnings;      // the compiler's warnings of a compile that succeeded, files named below their search folder; the cache keeps them
    std::vector<NonUniformAccess> non_uniform;  // under the profile's rule: an error fails the compile, a warning keeps `ok`
    std::uint64_t key = 0;              // the derivation key
    bool from_cache = false;
    bool from_shared = false;           // this request took the entry from the shared cache (jage/shaders/shared_cache.hpp); from_cache is set as well
    std::uint32_t other_forms = 0;      // missing, and the pack holds these of CompileRequest::other_forms, a bit each
    bool left_out = false;              // the batch ended before it (compile_batch's go_on)
    bool missing = false;               // a program without the compiler holds no entry for the request; reported once per key
};

// Container size, DXIL bitcode size, LLVM 3.7 instruction count and indexable local arrays of one DXIL stage.
struct DxilMetrics {
    std::size_t bytes = 0;
    std::size_t bitcode_bytes = 0;
    std::size_t instructions = 0;
    std::vector<std::string> indexable_arrays;
};
[[nodiscard]] bool dxil_metrics(std::span<const std::uint8_t> code, DxilMetrics& out, std::string& error);
// The local arrays a DXIL stage keeps in indexable storage (its allocas, manual 07 "Indexable storage"), each as "[8 x float]".
[[nodiscard]] bool dxil_indexable_arrays(std::span<const std::uint8_t> code, std::vector<std::string>& arrays, std::string& error);

// Process-wide compiler: created on first use; `shutdown` releases the Slang session.
void shutdown() noexcept;
[[nodiscard]] std::string_view slang_version() noexcept;
[[nodiscard]] std::string_view dxc_version() noexcept;  // the DXC macOS and Linux build; in the key of a dxil request on every host, so one pack answers every player
// The folder with DXC's library on macOS and Linux (manual 07, "DXC"); empty: this engine has none. On Windows the library lies beside the program.
[[nodiscard]] std::string dxc_directory();
[[nodiscard]] std::string engine_library_path();  // engine/shaders/library: the folder set below, else JAGE_SHADER_LIBRARY, else resolved from the executable
// A program's own copy of the library (a compiled canvas set's `library`, manual 07); empty: back to JAGE_SHADER_LIBRARY and the executable.
void set_engine_library_path(std::string_view dir);
// Root of the pinned shaders recorded as dep:<path>.
[[nodiscard]] std::string dependency_library_path();
// Only renderer/fsr3_ entries add the FidelityFX header directories.
[[nodiscard]] std::vector<std::string> library_search_paths(std::string_view source_path);
// The defines every compile carries, with the values of the desktop profile's Spirv target: what a code editor's language server reads a shader with.
[[nodiscard]] std::vector<std::string> common_defines();
[[nodiscard]] const std::string& editor_shader_directory();  // engine/editor/shaders relative to the executable
// Platform profile of a request without one (process-wide); empty means the desktop rules.
void set_default_profile(std::string_view profile);
[[nodiscard]] std::string default_profile();
// Whether the active Metal device supports fragment [[barycentric_coord]] (default true; MetalDevice::init reports it).
void set_metal_barycentrics(bool supported) noexcept;
[[nodiscard]] bool metal_barycentrics() noexcept;
// Default Metal per-triangle quad guard when CompileRequest::metal_quad_guard is Default (false in players and editor; true in reference/test/compare/replay).
void set_metal_quad_guard(bool on) noexcept;
[[nodiscard]] bool metal_quad_guard() noexcept;
struct ScopedMetalQuadGuard {
    bool previous = false;
    explicit ScopedMetalQuadGuard(bool on) noexcept : previous(metal_quad_guard()) { set_metal_quad_guard(on); }
    ~ScopedMetalQuadGuard() noexcept { set_metal_quad_guard(previous); }
    ScopedMetalQuadGuard(const ScopedMetalQuadGuard&) = delete;
    ScopedMetalQuadGuard& operator=(const ScopedMetalQuadGuard&) = delete;
};

// An external platform's own Slang modules for one profile; the directory's .slang texts are part of the key.
void set_platform_library(std::string_view profile, std::string_view directory);
[[nodiscard]] std::string platform_library(std::string_view profile);

// Whether this program links Slang (jage::shaders, chosen per executable by JAGE_SHADER_CACHE_ONLY) and does not withhold it; one without serves the pack and the cache and records every miss.
[[nodiscard]] bool compiler_available() noexcept;
// A program that links Slang answers from now on as one without it, for a built game's pack (jage-dev play-built); false gives the compiler back.
void withhold_compiler(bool withheld = true) noexcept;
// Whether this program compiles for `target`; false with what it lacks: Slang, or DXC for dxil.
[[nodiscard]] bool target_compiles(Target target, std::string& why);

// Whether `path` lies below one of `folders`, links and junctions of its existing part resolved: the rule a compile reads by (manual 07, "Shader roots").
[[nodiscard]] bool inside_shader_roots(std::string_view path, const std::vector<std::string>& folders);
// The same of many paths, the folders resolved once.
[[nodiscard]] std::vector<bool> inside_shader_roots(std::span<const std::string> paths, const std::vector<std::string>& folders);

// Compiles through the cache: a hit returns the stored blob and layout without touching Slang. The result is checked but inside the two scopes below.
[[nodiscard]] CompileResult compile(const CompileRequest& req);
// Whether this program can answer `req`: it links Slang, or the pack or the cache holds the entry. Asking records no miss.
[[nodiscard]] bool answers(const CompileRequest& req);

// The stages of one material, one after the other: within this call those of a source share its text and, where they ask alike, one checked compiler session.
[[nodiscard]] std::vector<CompileResult> compile_stages(std::span<const CompileRequest> requests);

// While one lives on a thread, its `compile` and `compile_stages` hand a stage out before its uniformity check (manual 07, "The check after the result").
class ChecksFollow {
public:
    ChecksFollow() noexcept;
    ~ChecksFollow() noexcept;
    ChecksFollow(const ChecksFollow&) = delete;
    ChecksFollow& operator=(const ChecksFollow&) = delete;
};
// While one lives on a thread, its `compile` and `compile_stages` take a stage another asker got before its check as it stands: for what a frame draws with.
class UncheckedAnswers {
public:
    UncheckedAnswers() noexcept;
    ~UncheckedAnswers() noexcept;
    UncheckedAnswers(const UncheckedAnswers&) = delete;
    UncheckedAnswers& operator=(const UncheckedAnswers&) = delete;
};
// Makes one source's checks that wait and writes their entries; `stop` ends it between two of them. False when no source waits.
bool run_later_checks(const std::function<bool()>& stop = {});
[[nodiscard]] std::size_t later_checks() noexcept;  // that wait
[[nodiscard]] bool later_check_waits() noexcept;    // one run_later_checks would make now: no thread is at its source
void drop_later_checks() noexcept;                  // the waiting ones: their entries are not written, and the next ChecksFollow takes their code from the cache's `.unchecked` files

// Asked while a batch runs, one at a time on any thread, with how many of its requests ended; false leaves out those nobody began.
using BatchGoOn = std::function<bool(std::size_t ended)>;
// Compiles a batch through the cache in parallel on jage::jobs, preserving serial results and log order; every result with its uniformity check.
[[nodiscard]] std::vector<CompileResult> compile_batch(std::span<const CompileRequest> requests, const BatchGoOn& go_on = {});

// Orders requests by everything that makes them different questions.
struct RequestLess {
    [[nodiscard]] bool operator()(const CompileRequest& a, const CompileRequest& b) const noexcept;
};

// Asks each different request once over all the batches of one check; a repeat takes the answer kept of the first, which holds no code.
class AskedOnce {
public:
    using Tell = std::function<void(const CompileRequest& request, const CompileResult& result)>;
    // `tell` gets every request in its order, up to the first one `go_on` left out; false when there was one.
    bool ask(std::span<const CompileRequest> requests, const BatchGoOn& go_on = {}, const Tell& tell = {});
    void clear() noexcept { answers_.clear(); }

private:
    std::map<CompileRequest, CompileResult, RequestLess> answers_;
};

// Warms the derivation cache in parallel on jage::jobs without logging or emitting warnings; no-op without a compiler.
void precompile_batch(std::span<const CompileRequest> requests);

// A batch that fills the cache on threads of its own while the caller goes on (manual 07, "Background batches"): never on jage::jobs, whose
// waits run other jobs and would hold the waiting thread for a compile. It shows as core::Work; without a compiler it is done at once.
class BackgroundBatch {
public:
    // `then` runs on the batch's threads for a request that compiled, before it counts: what its owner makes of the stage.
    // `checks_later`: the uniformity checks are left to run_later_checks, for a start whose pipeline worker calls it.
    BackgroundBatch(std::vector<CompileRequest> requests, std::string_view title, std::function<void(const CompileRequest&)> then = {}, bool checks_later = false);
    ~BackgroundBatch();  // stops, and waits for the request each thread is in
    BackgroundBatch(const BackgroundBatch&) = delete;
    BackgroundBatch& operator=(const BackgroundBatch&) = delete;
    void stop() noexcept;  // no further request begins
    void wait();           // until every request was compiled, or the ones begun before a stop
    [[nodiscard]] bool done() const noexcept;
    [[nodiscard]] std::size_t total() const noexcept;
    [[nodiscard]] std::size_t compiled() const noexcept;

private:
    struct Shared;
    std::unique_ptr<Shared> shared_;
};

// Keeps pooled compiler sessions warm across consecutive batches; trims back to one idle session on exit.
class BatchScope {
public:
    BatchScope() noexcept;
    ~BatchScope() noexcept;
    BatchScope(const BatchScope&) = delete;
    BatchScope& operator=(const BatchScope&) = delete;
};

// Inside ChecksFollow a missing entry may come from its unchecked file. Only a source request can queue its check.
// False when absent, failed or over a limit of `profile` (empty: the default).
[[nodiscard]] bool read_entry(std::uint64_t key, CompileResult& out, std::string_view profile = {});

// The inputs a request's key hashes (manual 07, "What the key holds"), and the engine and the profile's name, without a machine's paths.
struct KeyInput {
    std::string name;
    std::string value;
};
struct KeyInputs {
    std::string request;  // source, entry, stage, target and profile: what pairs a request with the pack's entry for it
    std::uint64_t key = 0;
    std::vector<KeyInput> inputs;
};
// Its key and inputs, nothing compiled; false with the reason when its sources do not read. `dxc`: the release a dxil key names.
[[nodiscard]] bool key_inputs(const CompileRequest& req, KeyInputs& out, std::string& error, std::string_view dxc = dxc_version());
// A pack's record of its entries' key inputs, which a miss compares against its own (manual 28, "Precompiled shaders").
inline constexpr std::string_view kKeyInputsFile = "key-inputs.json";
[[nodiscard]] std::vector<std::uint8_t> key_inputs_file(std::vector<KeyInputs> records);
[[nodiscard]] bool read_key_inputs_file(std::string_view text, std::vector<KeyInputs>& out);
// Whether this engine puts the same versions and profile rules into the key of a recorded entry; `differs` names the first that changed. Its sources and defines are not looked at.
[[nodiscard]] bool key_versions_current(const KeyInputs& entry, std::string& differs);

// A request as one line: what a cache-only build appends to missing.txt and `jage shader-precompile` compiles.
[[nodiscard]] std::string request_line(const CompileRequest& req);
// Compare missing requests without resolving paths from another machine.
[[nodiscard]] std::string request_without_site(std::string_view line);
[[nodiscard]] bool parse_request_line(std::string_view line, CompileRequest& out);
[[nodiscard]] std::string missing_requests_file();  // <cache directory>/missing.txt; lines accumulate across processes, each request once
// Project shaders are recorded as "project:<path>"; other absolute prefixes resolve through add_path_map.
void set_project_root(std::string_view directory);
[[nodiscard]] std::string project_root();  // the folder as given, for the recorded names
// The project root as a resolved root (manual 07); the census swaps it around a run and puts the old one back.
void set_project_resolved_root(std::shared_ptr<const platform::ResolvedRoot> root);
[[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> project_resolved_root();
// In-process commands restore the same resolved root, including its cached spelling.
class ProjectRootScope {
public:
    ProjectRootScope() = default;
    explicit ProjectRootScope(std::string_view directory) { set_project_root(directory); }
    explicit ProjectRootScope(std::shared_ptr<const platform::ResolvedRoot> root) { set_project_resolved_root(std::move(root)); }
    ~ProjectRootScope() { set_project_resolved_root(std::move(previous_)); }
    ProjectRootScope(const ProjectRootScope&) = delete;
    ProjectRootScope& operator=(const ProjectRootScope&) = delete;

private:
    std::shared_ptr<const platform::ResolvedRoot> previous_ = project_resolved_root();
};
void add_path_map(std::string_view recorded_prefix, std::string_view local_directory);
void clear_path_maps();
void set_cache_directory(std::string_view dir);  // default: JAGE_SHADER_CACHE, else the user cache directory, "jage/shaders"
[[nodiscard]] std::string cache_directory();
[[nodiscard]] std::uint64_t cache_write_failures() noexcept;  // entries of this process the cache's folder did not take (a full disk, no access)
// Default byte limit of the user shader derivation cache (2 GiB; 0 disables automatic eviction).
inline constexpr std::uint64_t kDefaultCacheMaxBytes = std::uint64_t{2} << 30;
struct CacheStats {
    bool ok = true;
    std::string error;
    std::string directory;
    std::uint64_t entries = 0;
    std::uint64_t bytes = 0;
    std::uint64_t max_bytes = 0;
    std::uint64_t removed_entries = 0;
    std::uint64_t removed_bytes = 0;
};
// Parses a byte count or a number with K, M, G or T (binary units, case-insensitive).
[[nodiscard]] bool parse_cache_size(std::string_view text, std::uint64_t& out) noexcept;
void set_cache_max_bytes(std::uint64_t max_bytes) noexcept;
void reset_cache_max_bytes() noexcept;  // back to JAGE_SHADER_CACHE_MAX_BYTES or kDefaultCacheMaxBytes
[[nodiscard]] bool cache_max_bytes_explicit() noexcept;
[[nodiscard]] std::uint64_t cache_max_bytes();
[[nodiscard]] std::uint64_t cache_trim_scans() noexcept;
[[nodiscard]] CacheStats cache_stats(std::string_view dir = {});
[[nodiscard]] CacheStats trim_cache(std::uint64_t max_bytes, std::string_view dir = {}, std::string_view keep_file = {}, std::uint32_t lock_wait_ms = 5000);
// A built game's shader pack (manual 28, "Precompiled shaders"): entries by key, read before the cache and alone by a program without the compiler; empty: none.
void set_precompiled_directory(std::string_view dir);
[[nodiscard]] std::string precompiled_directory();
// The compiled shaders an engine package brings for its own library (manual 07, "The shaders an engine brings"): entries by key a program with
// the compiler reads after its cache, which then holds them too. Default: ../share/jage/compiled-shaders beside the program's folder.
void set_shipped_directory(std::string_view dir);
[[nodiscard]] std::string shipped_directory();
// Beside the entries of the set and of a build's shader cache: the graphics pipelines a census's driver made (manual 28, "Precompiled shaders").
struct MadePipelines {
    std::string backend;  // rhi::backend_name of the devices that made them; a read into an empty one takes the file's
    std::set<std::uint64_t> hashes;
};
inline constexpr std::string_view kMadePipelinesFile = "pipelines.made";
[[nodiscard]] bool write_made_pipelines(std::string_view file, const MadePipelines& made);
// Adds to `out`. A file of another backend, engine or DXC library, and one that is no such file, is not used: false, `out` untouched, `why` says it.
[[nodiscard]] bool read_made_pipelines(std::string_view file, MadePipelines& out, std::string* why = nullptr);
[[nodiscard]] std::uint64_t shipped_hits() noexcept;  // requests of this process the set answered
[[nodiscard]] bool has_request_index();
struct PackedRequest {
    CompileRequest request;
    std::uint64_t key;
};
inline constexpr std::string_view kRequestIndexFile = "requests.idx";
inline constexpr std::string_view kGlesRequestIndexFile = "requests-gles.idx";
// `generated`: a further folder whose files a game asks for in its own cache, where the runs that recorded the requests generated them.
[[nodiscard]] bool make_request_index(std::span<const PackedRequest> requests, std::vector<std::uint8_t>& bytes, std::string& error, std::string_view generated = {});
// Whether this engine reads the bytes as a request index; `error` says why not.
[[nodiscard]] bool reads_request_index(std::span<const std::uint8_t> bytes, std::string& error);
// The bytes of an entry, as the cache and a pack store it: a compiled result, or a failed compile with its message (a shader that did not compile at build time).
[[nodiscard]] std::vector<std::uint8_t> compiled_entry(const CompileResult& r);
[[nodiscard]] std::vector<std::uint8_t> failed_entry(std::string_view diagnostics);
// A compiled stage with its key and bindings, as a player's layout ships the splash's stages; false on any other bytes.
[[nodiscard]] std::vector<std::uint8_t> stage_entry(const CompileResult& r);
[[nodiscard]] bool read_stage_entry(std::span<const std::uint8_t> bytes, CompileResult& out);
[[nodiscard]] std::string key_hex(std::uint64_t key);  // the 16 hex digits an entry is named by
// Every key a compile answers, once, as "<key>\t<ok|failed|missing>\t<request line>" into `file` (jage play --shader-requests); empty stops it.
void set_request_log(std::string_view file);
// Misses of a program without the compiler: every one counted; the first of a key is logged, written to missing.txt and handed to the handler with its request line (any thread).
using MissHandler = void (*)(const std::string& request_line, void* user);
void set_miss_handler(MissHandler handler, void* user);
[[nodiscard]] std::uint64_t cache_misses() noexcept;

// The uniformity pass on its own; `ok` is false when the words are not SPIR-V.
[[nodiscard]] std::vector<NonUniformAccess> find_non_uniform_resource_indexing(std::span<const std::uint32_t> spirv, bool& ok);

// SPIRV-Cross path; a cache-only build carries neither it nor the uniformity pass.
[[nodiscard]] bool spirv_to_metal(std::span<const std::uint8_t> spirv, std::string& msl, std::string& diagnostics);
// SPIRV-Cross's GLSL ES path (manual 07, "GLSL ES"): text of `version` (300, 310 for compute; kIndexedHead310 its head with `indexed_slots`), the GL-visible
// `bindings` (one texture per combined sampler with its sampler slot), the fragment outputs; false with a diagnostic, also for two buffers on one slot of set 0.
[[nodiscard]] bool spirv_to_glsl_es(std::span<const std::uint8_t> spirv, Stage stage, std::uint32_t version, bool indexed_slots, std::string& glsl, std::vector<Binding>& bindings, std::vector<StageOutput>& outputs,
                                    std::string& diagnostics);

// SPIRV-Tools' validator inside the pinned Slang release; false with a diagnostic when the module is invalid or no validator is linked.
[[nodiscard]] bool validate_spirv(std::span<const std::uint8_t> spirv, std::string& diagnostics);

// Every entry point of the engine library, all folders, as requests for `target` in `profile`; generic entries with every bit of their argument set.
[[nodiscard]] std::vector<CompileRequest> library_requests(Target target, std::string_view profile = {});
// A source that defines JAGE_PRECISE_FLOAT to 1 compiles without fused or reordered float operations on every target (manual 07, "Precise floats").
[[nodiscard]] inline bool precise_float(std::string_view source) noexcept { return source.find("#define JAGE_PRECISE_FLOAT 1") != std::string_view::npos; }
// The entry points a shader file declares: a [shader("stage")] attribute and the function after it.
[[nodiscard]] std::vector<std::pair<std::string, Stage>> declared_entries(std::string_view text);

}  // namespace jage::shaders
