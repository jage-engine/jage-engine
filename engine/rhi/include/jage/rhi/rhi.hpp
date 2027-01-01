#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/shader_code.hpp"
#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::rhi {

// Thin explicit layer over Metal, D3D12 and Vulkan: parallel command lists, bindless tables, frame-fenced destruction.

using DisplayTime = std::shared_ptr<std::atomic<std::int64_t>>;  // monotonic ns, zero until the display reports the picture

struct DeviceFacts;  // jage/rhi/device_class.hpp
struct DeviceTable;  // jage/rhi/device_table.hpp

// External: a backend outside this repository, registered through `register_external_backend`. Gles: OpenGL ES 3.0 and 3.1 (manual 08, "OpenGL ES device").
// WebGpu: the browser's WebGPU through webgpu.h (manual 08, "WebGPU device").
enum class Backend : std::uint8_t { Null, Metal, D3D12, Vulkan, External, Gles, WebGpu };
// External: the registered name ("external" when none); registered names stay valid for the process lifetime.
[[nodiscard]] std::string_view backend_name(Backend b) noexcept;
// Shader objects and pipelines every device of the process made so far (any thread): what a loading screen's progress counts.
[[nodiscard]] std::uint64_t compiled_objects() noexcept;
// What those shader objects were made from and the time their creation took, summed over threads (manual 08, "Shader objects").
struct CompileStats {
    std::uint64_t shaders_from_source = 0;   // Metal shading language text the OS compiled
    std::uint64_t shaders_from_library = 0;  // compiled code: a Metal library, DXIL, SPIR-V
    std::uint64_t pipelines = 0;
    std::int64_t shader_ns = 0, pipeline_ns = 0;
};
[[nodiscard]] CompileStats compile_stats() noexcept;
// True when an rhi error's text names the GPU's own recovery: a hang or timeout that other work on the GPU caused (manual 08).
[[nodiscard]] bool names_gpu_recovery(std::string_view text) noexcept;
// While one lives, what its thread makes counts in neither of those nor in the object journal: a replay that runs beside play.
class UncountedCompiles {
public:
    UncountedCompiles() noexcept;
    ~UncountedCompiles();
    UncountedCompiles(const UncountedCompiles&) = delete;
    UncountedCompiles& operator=(const UncountedCompiles&) = delete;
};
[[nodiscard]] bool compiles_uncounted() noexcept;  // this thread's
// Whether `code` starts as a compiled Metal library (a metallib: the magic MTLB), and whether it is a whole one: its header's size field is its size.
[[nodiscard]] bool has_metal_library_magic(std::span<const std::uint8_t> code) noexcept;
[[nodiscard]] bool is_metal_library(std::span<const std::uint8_t> code) noexcept;
// The arguments of Apple's offline `metal` compiler that give the library a Metal device's source compile gives (Metal 3.2, fast math, no macros).
[[nodiscard]] std::vector<std::string> metal_compile_arguments(std::string_view minimum_system);
// "null", "metal", "d3d12", "vulkan", "gles" or the registered external backend's name.
[[nodiscard]] bool parse_backend(std::string_view name, Backend& out) noexcept;
// What callers ask the shader pipeline for; Glsl feeds platform compilers that build their own binaries offline.
using ShaderCode = core::ShaderCode;

enum class Format : std::uint8_t {
    Unknown,
    R8Unorm, RG8Unorm, RGBA8Unorm, RGBA8Srgb, BGRA8Unorm, BGRA8Srgb,
    R16Float, RG16Float, RGBA16Float, R16Uint, R32Float, RG32Float, RGBA32Float, R32Uint, RG32Uint, RGBA32Uint,
    RG11B10Float, RGB10A2Unorm,
    D32Float, D32FloatS8, D16Unorm,
    BC1Srgb, BC3Srgb, BC4Unorm, BC5Unorm, BC6HFloat, BC7Srgb,
    BC7Unorm,  // BC7 read linear (four channels of data: impostor surface atlases); appended so serialised format values stay
    R16Unorm, RGBA8Uint,
    RG16Unorm, RGBA16Unorm,
    ASTC4x4Unorm, ASTC4x4Srgb, ASTC5x5Unorm, ASTC5x5Srgb, ASTC6x6Unorm, ASTC6x6Srgb, ASTC8x8Unorm, ASTC8x8Srgb,  // LDR, 16 bytes a block
    Etc2Rgb8Srgb, Etc2Rgb8Unorm, Etc2Rgba8Srgb, Etc2Rgba8Unorm, EacR11Unorm, EacRg11Unorm,  // ETC2 and EAC, 4x4 blocks (8 or 16 bytes)
    Count
};
[[nodiscard]] std::uint32_t format_bytes_per_block(Format f) noexcept;  // bytes per pixel, or per block for BC, ASTC and ETC2/EAC
// A block's texels across and down: 1 uncompressed, 4 for BC and ETC2/EAC, the footprint for ASTC; copies count rows and pitches in blocks.
[[nodiscard]] std::uint32_t format_block_width(Format f) noexcept;
[[nodiscard]] std::uint32_t format_block_height(Format f) noexcept;
[[nodiscard]] bool format_is_astc(Format f) noexcept;
[[nodiscard]] bool format_is_etc2(Format f) noexcept;
[[nodiscard]] bool format_is_srgb(Format f) noexcept;
[[nodiscard]] bool format_is_depth(Format f) noexcept;
[[nodiscard]] bool format_is_compressed(Format f) noexcept;
[[nodiscard]] bool format_is_integer(Format f) noexcept;  // unsigned integer channels: cleared as integers, resolved from sample 0
[[nodiscard]] std::string_view format_name(Format f) noexcept;
// Buffer row pitch of texture copies: D3D12 needs multiples of 256 bytes, so portable callers use it on every backend.
constexpr std::uint32_t kTextureCopyPitchAlignment = 256;
[[nodiscard]] constexpr std::uint32_t texture_copy_pitch(std::uint32_t row_bytes) noexcept { return (row_bytes + kTextureCopyPitchAlignment - 1u) & ~(kTextureCopyPitchAlignment - 1u); }

enum class QueueType : std::uint8_t { Graphics, Compute, Copy, Count };
enum class MemoryKind : std::uint8_t { Device, Upload, Readback };
enum class SubmitState : std::uint8_t { Pending, Done, Failed };

namespace BufferUsage {
constexpr std::uint32_t Vertex = 1, Index = 2, Constant = 4, Storage = 8, Indirect = 16, CopySource = 32, CopyDest = 64, Bindless = 128;
}
namespace TextureUsage {
constexpr std::uint32_t Sampled = 1, Storage = 2, RenderTarget = 4, DepthStencil = 8, CopySource = 16, CopyDest = 32, Bindless = 64;
// With Storage: shaders also read the storage view (RWTexture); supports_format answers which formats allow it (manual 08, "Storage textures").
constexpr std::uint32_t StorageRead = 128;
// With RenderTarget or DepthStencil alone: an attachment that never leaves its pass (Capabilities::transient_attachments), else plain.
constexpr std::uint32_t Transient = 256;
// With Sampled: linear-filtered sampling; supports_format answers from each backend's capability query (manual 08).
constexpr std::uint32_t SampledLinear = 512;
[[nodiscard]] constexpr bool transient_only(std::uint32_t usage) noexcept { return (usage & Transient) != 0 && (usage & ~(RenderTarget | DepthStencil | Transient)) == 0 && (usage & (RenderTarget | DepthStencil)) != 0; }
static_assert(Sampled + Storage + RenderTarget + DepthStencil + CopySource + CopyDest + Bindless + StorageRead + Transient + SampledLinear == (Sampled | Storage | RenderTarget | DepthStencil | CopySource | CopyDest | Bindless | StorageRead | Transient | SampledLinear), "each texture usage has its own bit");
}
enum class TextureType : std::uint8_t { Texture2D, Texture2DArray, Texture3D, TextureCube };
// Global indices are mirrored into every constant-buffer window; Window indices live in one window's private part.
enum class BindlessResidency : std::uint8_t { Global, Window };

// Resource states for explicit transitions; Metal tracks hazards itself, D3D12 and Vulkan need them.
enum class ResourceState : std::uint8_t { Undefined, Common, RenderTarget, DepthWrite, DepthRead, ShaderRead, ShaderWrite, CopySource, CopyDest, Present, IndirectArgument };

struct BufferDesc {
    std::uint64_t size = 0;
    std::uint32_t usage = 0;
    MemoryKind memory = MemoryKind::Device;
    std::string_view name;
    bool may_fail = false;  // no error when the memory is full: the caller has another way
};
struct TextureDesc {
    TextureType type = TextureType::Texture2D;
    Format format = Format::RGBA8Unorm;
    std::uint32_t width = 1, height = 1, depth = 1, mips = 1, layers = 1, samples = 1;
    std::uint32_t usage = TextureUsage::Sampled;
    BindlessResidency residency = BindlessResidency::Global;  // with the Bindless usage
    std::string_view name;
    bool premultiplied = false;  // colour stored multiplied by alpha (a render texture): readers composite it with One, OneMinusSrcAlpha
    // Created with data: the state its upload batch leaves it in, CopyDest or ShaderRead (manual 08, "Creates with data").
    ResourceState upload_state = ResourceState::CopyDest;
};
enum class Filter : std::uint8_t { Nearest, Linear };
enum class AddressMode : std::uint8_t { Repeat, MirrorRepeat, ClampToEdge, ClampToBorder, MirrorOnce };  // MirrorOnce: mirrored once, then clamped to the edge (Unity's TextureWrapMode.MirrorOnce)
enum class CompareOp : std::uint8_t { Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always };
struct SamplerDesc {
    Filter min = Filter::Linear, mag = Filter::Linear, mip = Filter::Linear;
    AddressMode u = AddressMode::Repeat, v = AddressMode::Repeat, w = AddressMode::Repeat;
    float max_anisotropy = 1.0f;
    bool compare = false;
    CompareOp compare_op = CompareOp::LessEqual;
    float lod_min = 0.0f, lod_max = 1000.0f;
    // Added to the level of detail, clamped to -16..15.99; takes effect where Capabilities::sampler_lod_bias is true.
    float mip_lod_bias = 0.0f;
    std::string_view name;
};

enum class ShaderStage : std::uint8_t { Vertex, Fragment, Compute };
enum class BindingKind : std::uint8_t { ConstantBuffer, StorageBuffer, Texture, StorageTexture, Sampler, PushConstants };
// One global shader parameter from reflection; engine globals are the bindless tables and `gPush`.
struct ShaderBinding {
    std::string_view name;
    BindingKind kind = BindingKind::ConstantBuffer;
    std::uint32_t set = 0, slot = 0, size = 0;
    bool writable = false;  // RW buffers and textures (D3D12: u registers, Vulkan: storage)
    core::TextureKind texture{};  // set_parameter_texture refuses a texture of another kind; Unknown takes any
};
// The slot of a parameter the shader does not declare (reflection leaves out the buffers an entry never reads): binding to it does nothing.
inline constexpr std::uint32_t kNoParameterSlot = 0xFFFFFFFFu;
// The engine's own globals: the push block `gPush` and the bindless tables.
[[nodiscard]] bool is_engine_binding(std::string_view name) noexcept;
// Constant and storage buffers that are not engine globals, each name counted once across both spans.
[[nodiscard]] std::uint32_t parameter_buffer_count(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b = {}) noexcept;
[[nodiscard]] std::uint32_t root_signature_dwords(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b = {}) noexcept;  // D3D12's, checked on every platform
// The reflected size of the stages' push block: `CommandList::push_constants` fails on fewer bytes on every backend
[[nodiscard]] std::uint32_t push_block_bytes(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b = {}) noexcept;
// The failure text of a push shorter than the pipeline's block, built only when it fails
[[nodiscard]] std::string short_push_message(std::size_t pushed, std::uint32_t block);
// Code for this backend's target (SPIR-V, Metal source or DXIL) plus the reflected bindings.
struct ShaderDesc {
    ShaderStage stage = ShaderStage::Vertex;
    std::span<const std::uint8_t> code;
    std::string_view entry = "main";
    std::span<const ShaderBinding> bindings;
    std::uint32_t threadgroup[3] = {1, 1, 1};  // compute: the declared numthreads
    std::uint64_t code_hash = 0;  // the derivation key of the shader pipeline; keys the pipeline cache
    std::string_view name;
    bool on_first_use = false;  // code given as text (Metal) is compiled when the driver first needs it, and what it refuses fails that pipeline
};

enum class VertexFormat : std::uint8_t { Float, Float2, Float3, Float4, UByte4Norm, UShort2, UInt, Half2, Half4, Byte4Norm, Short2Norm, Short4Norm, UShort2Norm, UShort4Norm };
// `location` matches the attribute order (Metal, Vulkan); `semantic` plus index match the D3D12 HLSL signature.
struct VertexAttribute {
    std::uint32_t location = 0;
    VertexFormat format = VertexFormat::Float3;
    std::uint32_t offset = 0;
    std::uint32_t buffer = 0;
    std::string_view semantic = "ATTRIBUTE";
    std::uint32_t semantic_index = 0;
};
// `constant`: the buffer's first element for every vertex and instance (an attribute a mesh does not carry).
struct VertexBufferLayout { std::uint32_t stride = 0; bool per_instance = false; bool constant = false; };
enum class PrimitiveTopology : std::uint8_t { TriangleList, TriangleStrip, LineList, PointList };
enum class CullMode : std::uint8_t { None, Front, Back };
enum class FrontFace : std::uint8_t { CounterClockwise, Clockwise };
enum class BlendFactor : std::uint8_t { Zero, One, SrcColor, OneMinusSrcColor, SrcAlpha, OneMinusSrcAlpha, DstColor, OneMinusDstColor, DstAlpha, OneMinusDstAlpha };
enum class BlendOp : std::uint8_t { Add, Subtract, ReverseSubtract, Min, Max };
struct BlendState {
    bool enabled = false;
    BlendFactor src_color = BlendFactor::One, dst_color = BlendFactor::Zero;
    BlendOp color_op = BlendOp::Add;
    BlendFactor src_alpha = BlendFactor::One, dst_alpha = BlendFactor::Zero;
    BlendOp alpha_op = BlendOp::Add;
    std::uint8_t write_mask = 0xF;
    [[nodiscard]] bool operator==(const BlendState&) const noexcept = default;
};
enum class StencilOp : std::uint8_t { Keep, Zero, Replace, IncClamp, DecClamp, Invert, IncWrap, DecWrap };
struct StencilState {
    bool enabled = false;
    CompareOp compare = CompareOp::Always;
    StencilOp fail = StencilOp::Keep, depth_fail = StencilOp::Keep, pass = StencilOp::Keep;
    std::uint8_t read_mask = 0xFF, write_mask = 0xFF;
};
struct DepthState { bool test = false; bool write = false; CompareOp compare = CompareOp::Less; StencilState stencil; };
struct RasterState { CullMode cull = CullMode::Back; FrontFace front = FrontFace::CounterClockwise; bool wireframe = false; float depth_bias = 0, slope_bias = 0; };

constexpr std::uint32_t kMaxColorTargets = 8;
constexpr std::uint32_t kMaxPushConstantBytes = 128;
// One draw of draw_indexed_indirect_count (manual 08, "Draws with a count"): instance base, indexed draw from that base, index buffer index, zero.
struct DrawCountRecord {
    std::uint32_t base = 0, indices = 0, instances = 0, first_index = 0;
    std::int32_t base_vertex = 0;
    std::uint32_t first_instance = 0, index_buffer = 0, zero = 0;
};
static_assert(sizeof(DrawCountRecord) == 32, "a draw-count record is 32 bytes");
// A run's range beside its records: its first record and how many of them draw.
struct DrawCountRange { std::uint32_t first = 0, count = 0; };
// Parameter-block buffers per pipeline besides the push block and the bindless tables, 12 on every platform.
constexpr std::uint32_t kMaxParameterBuffers = 12;
// Textures bound to parameter slots per pipeline, and of them storage textures per stage (Vulkan's guaranteed maxPerStageDescriptorStorageImages).
constexpr std::uint32_t kMaxParameterTextures = 8;
constexpr std::uint32_t kMaxStorageTextures = 4;
// The constant-buffer handle table: 8192 handles of 8 bytes per 64 KiB window; sampler handles read window 0.
constexpr std::uint32_t kBindlessWindowHandles = 8192;
constexpr std::uint32_t kBindlessWindowBytes = kBindlessWindowHandles * 8;
constexpr std::uint32_t kBindlessGlobalWindow = 0xFFFFFFFFu;  // Device::bindless_alias: the global range
// Entries of each table buffer: the shaders mask every index into its table, and the last entry, where kInvalidBindless lands, stays unused.
constexpr std::uint32_t kBindlessTableTextures = 65536, kBindlessTableBuffers = 65536, kBindlessTableSamplers = 8192;

class ShaderObject;
struct GraphicsPipelineDesc {
    const ShaderObject* vertex = nullptr;
    const ShaderObject* fragment = nullptr;
    std::span<const VertexAttribute> attributes;
    std::span<const VertexBufferLayout> vertex_buffers;
    PrimitiveTopology topology = PrimitiveTopology::TriangleList;
    RasterState raster;
    DepthState depth;
    std::uint32_t color_count = 1;
    Format color_formats[kMaxColorTargets] = {Format::RGBA8Unorm};
    BlendState blend[kMaxColorTargets];
    Format depth_format = Format::Unknown;
    std::uint32_t samples = 1;
    bool alpha_to_coverage = false;  // the first target's alpha sets the sample coverage (manual 08, "Alpha to coverage")
    // Vertex capture (Capabilities::vertex_capture): the vertex outputs CommandList::capture_vertices stores, interleaved in this order, by reflected name.
    std::span<const std::string_view> capture_outputs;
    std::string_view name;
    bool listed_only = false;  // a census: the handle and its list record at once, the driver's object when Device::make_listed is called
    bool given_back = false;   // it goes to Device::unmake_listed: a cache that would keep a software driver's object alive leaves it out
};
// What the backends set: alpha to coverage needs a fragment stage writing a first colour target.
[[nodiscard]] constexpr bool alpha_coverage_applies(const GraphicsPipelineDesc& d) noexcept { return d.alpha_to_coverage && d.color_count > 0 && d.fragment != nullptr; }
struct ComputePipelineDesc {
    const ShaderObject* compute = nullptr;
    std::string_view name;
};

struct PipelineHandle;
// A backend's create_shader and pipeline creation hold one: it counts for compiled_objects when it leaves scope, and
// while record_pipelines is on it writes what is made into the process's pipeline list.
struct CompiledObject {
    explicit CompiledObject(const ShaderDesc& desc);
    explicit CompiledObject(const GraphicsPipelineDesc& desc);
    explicit CompiledObject(const ComputePipelineDesc& desc);
    ~CompiledObject();
    CompiledObject(const CompiledObject&) = delete;
    CompiledObject& operator=(const CompiledObject&) = delete;
    void from_source() noexcept { source_ = true; }  // a shader the backend compiled from text
    void handed_over() noexcept { handed_ = true; }  // a shader or pipeline the loader made ahead: counted and noted when it was made, not again
    void only_listed() noexcept { listed_ = true; }  // a pipeline no driver took yet: recorded, but neither counted nor among the made ones
    // The pipeline this create returns: a valid one puts its record into the pipeline list when the object leaves scope.
    [[nodiscard]] PipelineHandle made(PipelineHandle pipeline) noexcept;

private:
    void start(bool shader) noexcept;
    void note_made() noexcept;
    void keep_record() noexcept;
    std::vector<std::uint8_t> record_;  // a pipeline's list record while recording, kept only when the create made it
    std::int64_t start_ns_ = 0;
    bool shader_ = false, source_ = false, handed_ = false, listed_ = false, made_ = false;
    const ShaderDesc* shader_desc_ = nullptr;  // noted when it leaves scope, unless it was handed over
    const GraphicsPipelineDesc* graphics_ = nullptr;  // noted when it leaves scope, unless it was handed over
    const ComputePipelineDesc* compute_ = nullptr;
};
// The pipeline list (manual 26, "Loading screen"): every pipeline made while recording with the shaders it is made of, each
// shader by its derivation key and without its code. Sorted, so a run's list does not depend on its threads. Any thread.
void record_pipelines(bool on) noexcept;  // turned on from off it starts empty: never an earlier device's records
[[nodiscard]] std::vector<std::uint8_t> recorded_pipelines();
// While one lives on its thread, a pipeline the recording takes first carries `group` (a census's forced pipelines, manual 26 "Prewarm"); `group` outlives it.
class RecordGroup {
public:
    explicit RecordGroup(std::string_view group) noexcept;
    ~RecordGroup();
    RecordGroup(const RecordGroup&) = delete;
    RecordGroup& operator=(const RecordGroup&) = delete;

private:
    std::string_view previous_;
};
[[nodiscard]] std::vector<std::string> recorded_pipeline_groups();  // the groups the recording's pipelines carry, sorted
[[nodiscard]] std::string_view record_group() noexcept;  // the thread's innermost RecordGroup
// The recording without the pipelines of `groups` and the shaders only they asked for.
[[nodiscard]] std::vector<std::uint8_t> recorded_pipelines_without(std::span<const std::string> groups);
[[nodiscard]] std::vector<std::uint8_t> merge_pipeline_lists(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b);
[[nodiscard]] std::size_t pipeline_list_size(std::span<const std::uint8_t> list);  // its pipelines
// `list` without the pipelines `made` holds too: what a replay still has to make. A shader `made` holds stays only where a pipeline left asks for it, and the tiers stay named.
[[nodiscard]] std::vector<std::uint8_t> subtract_pipeline_lists(std::span<const std::uint8_t> list, std::span<const std::uint8_t> made);
[[nodiscard]] bool is_pipeline_list(std::span<const std::uint8_t> bytes) noexcept;  // starts with the list's magic
[[nodiscard]] std::string_view pipeline_list_format() noexcept;  // the magic this engine writes and reads: "SFPIPE04"
// The magic of a list of the family ("SFPIPE03" of an older engine, this engine's own too); empty for any other bytes.
[[nodiscard]] std::string pipeline_list_format_of(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::string pipeline_key_hex(std::uint64_t key);  // a derivation key as 16 hex digits
// One pipeline of a list, named by the shader records the list holds for its keys (manual 08, "Pipeline lists: reading one").
struct ListedPipeline {
    bool compute = false;
    std::uint64_t first_key = 0, second_key = 0;  // vertex or compute; fragment, 0 without one
    std::string first_entry, second_entry;         // empty where the list holds no shader record of the key
    std::string first_binding;                     // the first shader's first binding: tells two entries of one name apart
    std::uint32_t attributes = 0, samples = 0;
    std::vector<Format> color_formats;
    Format depth_format = Format::Unknown;
    bool depth_test = false, depth_write = false, stencil_enabled = false, alpha_to_coverage = false;
    CullMode cull = CullMode::None;
    std::vector<std::string> capture_outputs;
};
// Every pipeline record of `list` in the list's order; a record that does not read is left out, a truncated list gives what read.
[[nodiscard]] std::vector<ListedPipeline> describe_pipeline_list(std::span<const std::uint8_t> list);
// A pipeline as one line of `jage rhi-pipelines`: "compute csDecide 1f2e3d4c (gCullFrame)", "graphics vsLit 0a1b2c3d + fsLit 4e5f6a7b, 6 attributes, ...".
[[nodiscard]] std::string listed_pipeline_line(const ListedPipeline& p);
// A listed shader compiled for another target: its key there, its bindings and its threadgroup (an Android build's census runs on Metal).
struct RetargetedShader {
    struct Binding {
        std::string name;
        BindingKind kind = BindingKind::ConstantBuffer;
        std::uint32_t set = 0, slot = 0, size = 0;
        bool writable = false;
    };
    std::uint64_t key = 0;
    std::vector<Binding> bindings;
    std::uint32_t threadgroup[3] = {1, 1, 1};
};
// The list with every shader under its other target's key and bindings and every colour target's format through `formats` (from, to);
// a pipeline with a shader `find` does not know is left out.
[[nodiscard]] std::vector<std::uint8_t> retarget_pipeline_list(std::span<const std::uint8_t> list, const std::function<const RetargetedShader*(std::uint64_t key)>& find,
                                                               std::span<const std::pair<Format, Format>> formats = {});

// The object journal (manual 08, "Shader objects"): what was made while noting, with its thread's ObjectCause. Any thread.
struct NotedObject {
    std::string kind;   // "shader", "pipeline", "compute pipeline", or a subsystem's: "texture upload", "mesh upload", "glyphs", ...
    std::string name;   // the shader file and entry, the pipeline's name, the upload's
    std::string cause;  // what asked for it; empty: no subsystem said
    std::vector<std::uint64_t> keys;  // the derivation keys of the shader or of the pipeline's shaders
    std::uint64_t thread = 0;         // platform::current_thread_id of the thread that made it
};
inline constexpr std::size_t kMaxNotedObjects = 4096;  // a journal not taken keeps the first ones
void note_objects(bool on) noexcept;
void note_object(std::string_view kind, std::string_view name, std::span<const std::uint64_t> keys = {});
[[nodiscard]] std::vector<NotedObject> take_noted_objects();  // and empties the journal
// Names what the objects its thread makes while it lives were made for; `what` outlives it.
class ObjectCause {
public:
    explicit ObjectCause(std::string_view what) noexcept;
    ~ObjectCause();
    ObjectCause(const ObjectCause&) = delete;
    ObjectCause& operator=(const ObjectCause&) = delete;

private:
    std::string_view previous_;
};
[[nodiscard]] std::string_view object_cause() noexcept;  // the thread's innermost cause

// Index plus generation, zero is null; destruction waits until the frames that may use the resource completed.
struct Handle {
    std::uint32_t index = 0, generation = 0;
    [[nodiscard]] constexpr bool valid() const noexcept { return generation != 0; }
    [[nodiscard]] constexpr bool operator==(const Handle&) const noexcept = default;
};
struct BufferHandle : Handle {};
struct TextureHandle : Handle {};
struct SamplerHandle : Handle {};
struct PipelineHandle : Handle {};
struct QueryPoolHandle : Handle {};
struct SwapchainHandle : Handle {};
struct ReadbackTicket { std::uint64_t value = 0; [[nodiscard]] constexpr bool valid() const noexcept { return value != 0; } };

constexpr std::uint32_t kInvalidBindless = 0xFFFFFFFFu;

enum class LoadOp : std::uint8_t { Load, Clear, DontCare };
enum class StoreOp : std::uint8_t { Store, DontCare };
struct ColorAttachment {
    TextureHandle texture;
    TextureHandle resolve;   // optional single-sample target the multisampled attachment resolves into at the end of the pass (in the RenderTarget state)
    std::uint32_t mip = 0, layer = 0;
    LoadOp load = LoadOp::Clear;
    StoreOp store = StoreOp::Store;
    float clear[4] = {0, 0, 0, 1};
};
// How a depth resolve makes one depth of a pixel's samples: Farthest takes the largest value, Minimum the smallest.
enum class DepthResolve : std::uint8_t { Farthest, Minimum };
struct DepthAttachment {
    TextureHandle texture;
    LoadOp load = LoadOp::Clear;
    StoreOp store = StoreOp::Store;
    float clear_depth = 1.0f;
    std::uint8_t clear_stencil = 0;
    TextureHandle resolve{};  // optional single-sample depth target of the same format (in DepthWrite), where the device supports resolve_mode
    DepthResolve resolve_mode = DepthResolve::Farthest;
};
// A Transient texture is made without bytes and attached without Load and Store (manual 08, "Transient attachments").
[[nodiscard]] constexpr bool transient_creation_valid(std::uint32_t usage, bool has_bytes) noexcept { return (usage & TextureUsage::Transient) == 0 || (TextureUsage::transient_only(usage) && !has_bytes); }
[[nodiscard]] constexpr bool transient_attachment_valid(std::uint32_t usage, LoadOp load, StoreOp store) noexcept { return (usage & TextureUsage::Transient) == 0 || (load != LoadOp::Load && store == StoreOp::DontCare); }
constexpr std::uint32_t kNoTimestamp = 0xFFFFFFFFu;
struct RenderPassDesc {
    std::string_view name;
    std::uint32_t color_count = 0;
    ColorAttachment colors[kMaxColorTargets];
    DepthAttachment depth;
    QueryPoolHandle timestamps;  // optional: a timestamp pair sampled at the pass boundaries
    std::uint32_t timestamp_begin = kNoTimestamp, timestamp_end = kNoTimestamp;
    // Optional vertex-stage span beside the fragment span on Metal TBDR; left unset on immediate-mode backends.
    std::uint32_t vertex_timestamp_begin = kNoTimestamp, vertex_timestamp_end = kNoTimestamp;
};
struct ComputePassDesc {
    std::string_view name;
    QueryPoolHandle timestamps;
    std::uint32_t timestamp_begin = kNoTimestamp, timestamp_end = kNoTimestamp;
};
struct Viewport { float x = 0, y = 0, width = 0, height = 0, min_depth = 0, max_depth = 1; };
struct Rect { std::int32_t x = 0, y = 0; std::uint32_t width = 0, height = 0; };
enum class IndexType : std::uint8_t { UInt16, UInt32 };

// Mips and layers of a texture; kRemaining: to the last. A cube's layers are its faces (cube * 6 + face), a 3D texture has one layer.
constexpr std::uint32_t kRemaining = 0xFFFFFFFFu;
struct TextureRange {
    std::uint32_t mip = 0, mips = kRemaining, layer = 0, layers = kRemaining;
    [[nodiscard]] constexpr bool operator==(const TextureRange&) const noexcept = default;
};
// `range` moves only those subresources; the default is the whole texture.
struct TextureBarrier { TextureHandle texture; ResourceState before = ResourceState::Undefined, after = ResourceState::Common; TextureRange range{}; };
struct BufferBarrier { BufferHandle buffer; ResourceState before = ResourceState::Common, after = ResourceState::Common; };

struct TextureRegion {
    std::uint32_t mip = 0, layer = 0;
    std::uint32_t x = 0, y = 0, z = 0;
    std::uint32_t width = 0, height = 0, depth = 1;  // 0 = whole mip
};

class ShaderObject {
public:
    virtual ~ShaderObject() = default;
    [[nodiscard]] virtual ShaderStage stage() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t code_hash() const noexcept = 0;
    // The compiled code, entry, stage and bindings (shader_content_hash): what the pipeline cache keys a shader by.
    [[nodiscard]] virtual std::uint64_t content_hash() const noexcept { return code_hash(); }
};
// XXH64 over the code bytes, the entry, the stage, the threadgroup size and the bindings: equal for equal compiled shaders in every game.
[[nodiscard]] std::uint64_t shader_content_hash(const ShaderDesc& desc) noexcept;

// Native code receives each texture in its current state.
struct NativeTexture { TextureHandle texture; ResourceState state = ResourceState::ShaderRead; };
inline constexpr std::uint32_t kMaxNativeTextures = 8;
// D3D12 resources and their states follow the input texture order.
struct NativeCommandContext {
    Backend backend = Backend::Null;
    void* device = nullptr;
    void* command_list = nullptr;
    void* textures[kMaxNativeTextures] = {};
    std::uint32_t states[kMaxNativeTextures] = {};
};
using NativeCommandFn = bool (*)(const NativeCommandContext& context, void* user);

// Records on any thread; one queue per list, submitted per queue in the given order, reusable once its fence completed.
class CommandList {
public:
    virtual ~CommandList() = default;
    [[nodiscard]] virtual QueueType queue() const noexcept = 0;
    // Debug label attached to the list; set_name takes effect on the next begin() (and immediately while recording).
    [[nodiscard]] virtual std::string_view name() const noexcept { return {}; }
    virtual void set_name(std::string_view name) { (void)name; }
    virtual void begin() = 0;
    virtual void end() = 0;

    virtual void push_marker(std::string_view name) = 0;
    virtual void pop_marker() = 0;

    virtual void barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier> buffers) = 0;
    // Resources the next pass reads without binding them directly (bindless); Metal turns them into useResource.
    virtual void use_resources(std::span<const TextureHandle> textures, std::span<const BufferHandle> buffers) { (void)textures; (void)buffers; }

    virtual void begin_render_pass(const RenderPassDesc& desc) = 0;
    virtual void end_render_pass() = 0;
    virtual void set_pipeline(PipelineHandle pipeline) = 0;
    virtual void set_viewport(const Viewport& vp) = 0;
    virtual void set_scissor(const Rect& r) = 0;
    virtual void set_stencil_reference(std::uint8_t ref) { (void)ref; }
    virtual void set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) = 0;
    virtual void set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) = 0;
    virtual void push_constants(std::span<const std::uint8_t> data) = 0;      // the pipeline's push block, at most kMaxPushConstantBytes
    // Parameter-block buffers by reflected kind and slot (Metal buffer index, D3D12 register, Vulkan binding); kNoParameterSlot binds nothing.
    virtual void set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) = 0;
    // A texture view at a reflected slot (manual 08, "Storage textures"): Texture reads `range`, StorageTexture writes one mip of the range's
    // layers (a 3D texture's whole level) and reads it too with the StorageRead usage; held for the pass's next draws or dispatches.
    virtual void set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) = 0;
    // Windows of the constant-buffer handle table for the next draws and dispatches (0 and 0 at `begin`).
    virtual void set_bindless_window(std::uint32_t textures, std::uint32_t buffers) = 0;
    virtual void draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) = 0;
    virtual void draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) = 0;
    virtual void draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) = 0;
    virtual void draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) = 0;
    // Capabilities::draw_count: records from `first` as the range counts, up to `max_draws` whose records past the count draw no instance (manual 08)
    virtual void draw_indexed_indirect_count(BufferHandle records, std::uint32_t first, BufferHandle ranges, std::uint64_t range_offset, std::uint32_t max_draws) = 0;

    virtual void begin_compute_pass(const ComputePassDesc& desc) = 0;
    virtual void end_compute_pass() = 0;
    virtual void dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) = 0;
    virtual void dispatch_indirect(BufferHandle args, std::uint64_t offset) = 0;

    virtual void copy_buffer(BufferHandle src, std::uint64_t src_offset, BufferHandle dst, std::uint64_t dst_offset, std::uint64_t size) = 0;
    virtual void copy_buffer_to_texture(BufferHandle src, std::uint64_t src_offset, std::uint32_t src_row_pitch, TextureHandle dst, const TextureRegion& region) = 0;
    virtual void copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t dst_offset, std::uint32_t dst_row_pitch) = 0;
    virtual void copy_texture(TextureHandle src, const TextureRegion& src_region, TextureHandle dst, const TextureRegion& dst_region) = 0;
    virtual void write_timestamp(QueryPoolHandle pool, std::uint32_t index) = 0;  // outside passes; inside, use the pass descriptors

    // Outside passes: the pipeline's capture_outputs of `count` vertices into `out` (Capabilities::vertex_capture; manual 08, "OpenGL ES device").
    virtual bool capture_vertices(PipelineHandle pipeline, std::span<const BufferHandle> vertex_buffers, BufferHandle out, std::uint64_t out_offset, std::uint32_t first_vertex, std::uint32_t count);
    // An imported external frame image into `target`, an RGBA8Srgb render target of its size, in its own pass (manual 08); false where unsupported.
    virtual bool convert_external_image(TextureHandle image, TextureHandle target) { (void)image; (void)target; return false; }
    // An imported external frame image drawn over the open render pass's first colour target, linear, the view's corners at `uv` (manual 08).
    virtual bool draw_external_image(TextureHandle image, std::span<const float, 8> uv) { (void)image; (void)uv; return false; }
    // Outside passes: the camera hands the image over before a pass draws it and takes it back after.
    virtual bool acquire_external_image(TextureHandle image) { (void)image; return false; }
    virtual void release_external_image(TextureHandle image) { (void)image; }
    // Record outside render passes. Unsupported backends return false without calling fn.
    virtual bool run_native(std::span<const NativeTexture> textures, NativeCommandFn fn, void* user) { (void)textures; (void)fn; (void)user; return false; }
};

// What an external frame image is (manual 08, "External frame images"): the buffer's own size and format and the conversion the device chose.
struct ExternalImageInfo {
    std::uint32_t width = 0, height = 0;
    std::uint32_t format = 0;           // the platform's format code (Android: AHARDWAREBUFFER_FORMAT_*)
    std::uint64_t external_format = 0;  // the driver's external format (VkAndroidHardwareBufferFormatPropertiesANDROID::externalFormat)
    std::uint32_t model = 0, range = 0;  // VkSamplerYcbcrModelConversion and VkSamplerYcbcrRange of the conversion
    std::uint32_t x_chroma = 0, y_chroma = 0;  // VkChromaLocation of the conversion
    bool linear_chroma = false;          // chroma reconstructed with linear filtering
};
// The imports a device holds and has made: what the leak check of a run counts.
struct ExternalImageStats {
    std::uint32_t held = 0;
    std::uint64_t imported = 0, released = 0, converted = 0;  // converted: images drawn or converted
    std::uint32_t conversions = 0;  // the sampler conversions made, one per external format
};

// The device classes of manual 08, "Device classes", strongest first after None; Heap is what Metal, D3D12 and today's Vulkan devices are.
enum class DeviceClass : std::uint8_t { None, Heap, Vk13Bounded, Vk11, Gl32, Gl31, Gl30, WebGpu };
// How much a facts probe or a device asks of its driver beyond what its weakest class needs (manual 08, "Start guard").
enum class FactsProbe : std::uint8_t { Full, Minimal, None };
// How a draw reaches its textures: the descriptor heap, bounded tables of a window and a global part, or GL texture slots.
enum class BindingModel : std::uint8_t { Heap, BoundedTables, TextureSlots };

struct Capabilities {
    Backend backend = Backend::Null;
    DeviceClass device_class = DeviceClass::Heap;  // for reports and logs only: the renderer decides on the fields below
    BindingModel binding = BindingModel::Heap;
    std::uint32_t table_textures = 65536, table_global = 2048;  // textures one draw reaches, and of them the global part
    bool storage_buffers_graphics = true;  // vertex and fragment stages read storage buffers
    bool compute_buffers = true;           // compute writes buffers that draws read
    bool indirect_draws = true;            // draw_indirect and draw_indexed_indirect run on the GPU
    bool base_instance = true;             // first_instance reaches the shader without its help
    bool hdr_targets = true;               // RGBA16Float is a render target
    bool vertex_capture = false;           // CommandList::capture_vertices
    bool vertex_capture_described = false; // a census device of TargetLimits::Gles30: a capture pipeline is described for its list and never made
    bool texture_gather = true;
    bool independent_blend = true;         // each colour target of a pipeline takes its own blend state and write mask
    bool program_binaries = true;          // the pipeline cache stores the driver's binaries
    bool link_worker = false;              // the GL device may link programs on worker contexts of its share group
    std::string device_name;
    std::uint32_t vendor_id = 0;  // PCI/adapter vendor id (D3D12 VendorId, Vulkan vendorID; 0 on Metal, GLES and Null)
    std::uint32_t device_id = 0;  // PCI/adapter device id (D3D12 DeviceId, Vulkan deviceID; 0 on Metal, GLES and Null)
    std::string driver_version;   // D3D12 UMD version, Vulkan driverInfo and driverVersion, Metal OS build, GLES GL_VERSION
    std::uint64_t device_memory = 0;
    bool unified_memory = false;
    bool bindless = true;
    bool timestamps = true;
    bool frame_gpu_span = false;  // Device::frame_gpu_span answers (Metal, Vulkan and D3D12; manual 08, "Frame GPU span")
    bool transient_attachments = false;  // TextureUsage::Transient takes no memory up front (Vulkan: lazily allocated; never on Metal, manual 08)
    bool async_compute = true;
    bool async_copy = false;  // copies have a queue apart from graphics
    std::uint32_t copy_queue_family = ~0u;  // Vulkan family index, unset on other APIs
    bool copy_whole_mips = false;  // partial image copies use graphics
    bool mesh_shaders = false;
    bool raytracing = false;
    bool shader_barycentrics = false;  // a fragment reads SV_Barycentrics (Metal: Apple7+, supportsShaderBarycentricCoordinates; D3D12: BarycentricsSupported; Vulkan: VK_KHR_fragment_shader_barycentric)
    bool software = false;      // a software rasteriser (WARP, lavapipe) stands in for a GPU
    ShaderCode shader_code = ShaderCode::Spirv;  // Metal: Metal, D3D12: Dxil, Null and Vulkan: Spirv, external backends: their own
    std::uint32_t max_texture_size = 16384;
    std::uint32_t max_texture_layers = 2048;  // a 2D array texture's layers; GL ES 3.0 guarantees 256
    double timestamp_period_ns = 1.0;
    std::uint32_t bindless_textures = 0, bindless_global = 0;  // the texture table's capacity and its global range
    // SamplerDesc::mip_lod_bias takes effect: D3D12 always, Metal on the Apple10 GPU family (M5 and later), macOS 26.
    bool sampler_lod_bias = true;
    // Textures at parameter slots, read and written by compute shaders, and written by fragment shaders (Vulkan: fragmentStoresAndAtomics).
    bool storage_textures = true;
    bool depth_resolve_min = false;
    bool depth_resolve_farthest = false;  // DepthAttachment::resolve (manual 08, "Depth resolve")
    bool wireframe_fill = false;  // RasterState::wireframe draws triangle edges in hardware; false uses the barycentric shader path
    bool fragment_storage_textures = true;
    // Bit n set: colour and depth targets with 2^n samples (Vulkan: framebufferColorSampleCounts and framebufferDepthSampleCounts; a Mali GPU has no 2).
    std::uint32_t sample_counts = 0xFu;
    std::uint64_t storage_offset_alignment = 1;      // alignment in bytes of a storage binding's offset
    std::uint64_t max_storage_range = 0xFFFFFFFFull;  // bytes one storage-buffer binding reaches (Vulkan: maxStorageBufferRange)
    bool compute = true;                             // compute pipelines and dispatches (Null: none)
    std::uint32_t max_compute_invocations = 1024;    // threads of one compute group along x (Vulkan: maxComputeWorkGroupInvocations and maxComputeWorkGroupSize[0])
    std::uint32_t max_compute_shared_bytes = 32768;  // group-shared memory of one compute group (Vulkan: maxComputeSharedMemorySize)
    std::uint32_t max_compute_storage_blocks = 16;   // compute shader storage buffer bindings (GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS)
    std::uint32_t max_compute_image_uniforms = 8;    // compute shader storage image bindings (GL_MAX_COMPUTE_IMAGE_UNIFORMS)
    bool draw_count = false;  // draw_indexed_indirect_count: the backends' rules in manual 08, "Draws with a count"
    bool device_scope_atomics = true;  // a SPIR-V atomic may name Device scope (Vulkan: no vulkanMemoryModel, or vulkanMemoryModelDeviceScope)
    bool non_uniform_textures = true;  // a shader may read the texture and sampler tables at an index that differs within a draw (Vulkan: shaderSampledImageArrayNonUniformIndexing)
    // Texture windows (manual 08, "Bindless windows"): handles a window spans and the first handle of window 0; slots: 16 from 256.
    std::uint32_t window_handles = kBindlessWindowHandles, window_first = 0;
    std::uint64_t local_memory_budget = 0;  // DXGI local segment budget at creation, zero if unknown
};
// The window of a texture handle; kBindlessGlobalWindow for a handle below caps.window_first (a global one on texture slots).
[[nodiscard]] constexpr std::uint32_t bindless_window(std::uint32_t index, const Capabilities& caps) noexcept {
    return index < caps.window_first ? kBindlessGlobalWindow : (index - caps.window_first) / caps.window_handles;
}
// The texture windows of a device: windows the table holds whole.
[[nodiscard]] constexpr std::uint32_t bindless_windows(const Capabilities& caps) noexcept {
    if (caps.window_first > 0) return caps.bindless_textures > caps.window_first ? (caps.bindless_textures - caps.window_first) / caps.window_handles : 0u;
    return caps.bindless_textures == 0 ? 1u : (caps.bindless_textures + caps.window_handles - 1) / caps.window_handles;
}
// OpenGL ES 3.1 guaranteed minimum compute limits (manual 08, "Compute limits").
inline constexpr std::uint32_t kEs31MinComputeStorageBlocks = 4;
inline constexpr std::uint32_t kEs31MinComputeImageUniforms = 4;
inline constexpr std::uint32_t kEs31MinComputeInvocations = 128;
inline constexpr std::uint32_t kEs31MinComputeSharedBytes = 16384;
// Per-entry compute resource requirements checked before creating a compute family's shaders and pipelines.
struct ComputeEntryNeeds {
    std::string_view entry;
    std::uint32_t storage_blocks = 0;
    std::uint32_t image_uniforms = 0;
    std::uint32_t invocations = 0;
    std::uint32_t shared_bytes = 0;
};
// Constructs compute entry needs directly from live SPIR-V counts, threadgroup dimensions and workgroup shared bytes.
[[nodiscard]] ComputeEntryNeeds compute_entry_needs(std::string_view entry, std::uint32_t storage_blocks, std::uint32_t image_uniforms, const std::uint32_t threadgroup[3], std::uint32_t shared_bytes) noexcept;
// Empty when `caps` meets `needs`; otherwise describes the exceeded limit.
[[nodiscard]] std::string compute_entry_limit_excess(const Capabilities& caps, const ComputeEntryNeeds& needs);
// Checks every compute entry of `family` against `caps`; emits one Warning naming the family and exceeded limit when unsupported.
[[nodiscard]] bool compute_family_supported(const Capabilities& caps, std::string_view family, std::span<const ComputeEntryNeeds> entries, std::string_view fallback_form, std::string_view channel = "rhi");
// The sample count a target asking for `wanted` gets: the smallest the device has at or above it up to 8, else the largest below it.
[[nodiscard]] std::uint32_t supported_samples(const Capabilities& caps, std::uint32_t wanted) noexcept;

class Device;
// Runs body(i) for every i below count on any threads and returns when all ran.
using ParallelFor = std::function<void(std::size_t count, const std::function<void(std::size_t)>& body)>;
// Makes every pipeline of `list` on `device` with its shaders and hands each to Device::keep_ahead as it is made (one kept already stays);
// one it cannot make is named with the reason in an Info (eight a call). The pipelines kept; `cancel` ends it; no `parallel`: this thread.
enum class ReplayPart : std::uint8_t { Everything, Shaders, Pipelines };
// Every pipeline a LazyPipeline of this process described since the recording last began, as a list without shaders.
[[nodiscard]] std::vector<std::uint8_t> described_pipelines();  // Pipelines: from shaders of their own, none taken or kept ahead
// The described pipelines without those of `groups` (a RecordGroup around LazyPipeline::describe) and those made on `unmade_on`, and their groups.
[[nodiscard]] std::vector<std::uint8_t> described_pipelines_without(std::span<const std::string> groups, const Device* unmade_on = nullptr);
[[nodiscard]] std::vector<std::string> described_pipeline_groups();
// A census list's features (manual 26, "Prewarm"): the groups of the renderer's own pipelines the game turns on, as records of the list.
[[nodiscard]] std::vector<std::uint8_t> pipeline_list_with_features(std::span<const std::uint8_t> list, std::span<const std::string> features);
[[nodiscard]] bool pipeline_list_features(std::span<const std::uint8_t> list, std::vector<std::string>& features);  // false: the list names none
// A list's quality tiers (manual 08, "Pipeline lists: the tiers"): `list` with a record that `tier` drew the pipelines of `made`, beside those it was said to draw.
[[nodiscard]] std::vector<std::uint8_t> pipeline_list_with_tier(std::span<const std::uint8_t> list, std::string_view tier, std::span<const std::uint8_t> made);
// `list` without the pipelines only other tiers drew and the shaders only those ask for; the whole list where it does not name `tier`.
[[nodiscard]] std::vector<std::uint8_t> pipeline_list_of_tier(std::span<const std::uint8_t> list, std::string_view tier);
// The list a start wrote itself, to merge with the build's: whose a pipeline of the build's list is, that list alone says.
[[nodiscard]] std::vector<std::uint8_t> pipeline_list_beside(std::span<const std::uint8_t> own, std::span<const std::uint8_t> built);
// While recording: the graphics pipelines a device made or took from DeviceDesc::proven_pipelines, none only described: hashes of their records, sorted.
[[nodiscard]] std::set<std::uint64_t> made_graphics_pipelines();
void record_described_pipelines();  // while recording: the described pipelines enter the recording, made or not (a census lists them)
// `came_to`: the pipelines it tried before a cancel, with their shaders.
[[nodiscard]] std::size_t replay_pipelines(Device& device, std::span<const std::uint8_t> list, const std::atomic<bool>* cancel = nullptr, const ParallelFor& parallel = {},
                                           ReplayPart part = ReplayPart::Everything, std::vector<std::uint8_t>* came_to = nullptr);
// `list` without the graphics pipelines of a sample count `caps` lacks and the shaders only they ask for; a replay leaves the same out, counted in one Info.
[[nodiscard]] std::vector<std::uint8_t> supported_pipeline_list(std::span<const std::uint8_t> list, const Capabilities& caps);

// What the device offers beyond its own limits (manual 08, "Target limits"): VulkanCore keeps render targets and samples to every Vulkan
// device's, Gles30 to OpenGL ES 3.0's with gl30's form capabilities, so a census on any host makes the pipelines that device makes.
enum class TargetLimits : std::uint8_t { None, VulkanCore, Gles30 };
[[nodiscard]] bool parse_target_limits(std::string_view text, TargetLimits& out) noexcept;
[[nodiscard]] std::string_view target_limits_name(TargetLimits limits) noexcept;
// The usage of a format a device with `limits` refuses even where its GPU has it.
[[nodiscard]] bool within_target_limits(TargetLimits limits, Format format, std::uint32_t usage) noexcept;
// The sample counts a device with `limits` offers; VulkanCore and Gles30: 1 and 4, which every such device has, on any host GPU.
[[nodiscard]] std::uint32_t target_sample_counts(TargetLimits limits, std::uint32_t sample_counts) noexcept;

struct DeviceDesc {
    Backend backend = Backend::Null;   // Null picks the platform's backend when `prefer_native` is set
    bool prefer_native = true;
    bool validation = false;           // wraps the platform validation layer (Metal: MTL_DEBUG_LAYER, D3D12: debug layer, Vulkan: validation layers)
    bool gpu_validation = false;       // with `validation`, D3D12: GPU-based validation where the debug layer offers it; other backends ignore it
    bool allow_software = true;        // D3D12: fall back to WARP unless JAGE_D3D12_NO_SOFTWARE_FALLBACK=1 refuses fallback (warns beside a hardware adapter)
    bool software_adapter = false;     // D3D12: WARP even beside a GPU, as the CI virtual machines render (JAGE_D3D12_SOFTWARE=1 sets it)
    std::uint32_t frames_in_flight = 3;
    std::uint32_t bindless_textures = 65536, bindless_buffers = 65536, bindless_samplers = 1024;
    // The global range of the texture and buffer tables, mirrored into every window.
    std::uint32_t bindless_global = 2048;
    std::string_view pipeline_cache_directory;  // empty: pipeline_cache_root()/<backend>, the folder every game of the user shares
    // A census run: a file of shaders::write_made_pipelines; the driver makes no graphics pipeline that stands in it and its draws are dropped (manual 08). GLES ignores it.
    std::string_view proven_pipelines;
    // Tests: a pipeline a loaded archive lists fails unless that archive serves it (Metal; D3D12 counts it a miss without this)
    bool fail_on_archive_miss = false;
    // Tests: the Metal device keeps pipeline archives on macOS as it does on iOS (manual 08, "A Mac keeps no binary archive")
    bool archives_on_a_mac = false;
    std::string_view name = "jage";
    TargetLimits target_limits = TargetLimits::None;
    // A lower class than the driver allows (manual 08, "Forcing a class"); None: the strongest the device meets. JAGE_RHI_DEVICE_CLASS names it too.
    DeviceClass device_class = DeviceClass::None;
    FactsProbe facts_probe = FactsProbe::Full;  // Minimal: the GL device runs no optional probe
    // A table of limits the device takes the minimum with ("mali-g52"); empty: none. JAGE_RHI_LIMIT_PROFILE names it too.
    std::string_view limit_profile;
    // The null device: the facts it reports instead of its own (tests stand in for a phone's driver with them).
    const DeviceFacts* stand_in_facts = nullptr;
    // The null device: it answers with a real device's capabilities, backend and formats (manual 08, "Device tables"), and still draws nothing.
    const DeviceTable* table = nullptr;
    // Capabilities reported false whatever the device has: the driver list's off rows (capability_present's names).
    std::vector<std::string> capabilities_off;
    // Creates with data (manual 08, "Creates with data"): pending bytes over the first submit their batch at once, bytes of
    // submitted batches over the second make a create wait for the oldest. The defaults hold on every backend.
    std::uint64_t upload_pending_cap = 16ull << 20;
    std::uint64_t upload_in_flight_cap = 64ull << 20;
};

// The platform validation layer over the process: devices that enabled it and the messages it reported (Vulkan's layer, D3D12's debug layer; Metal counts none).
struct ValidationCount {
    std::uint32_t devices = 0;
    std::uint64_t messages = 0;
    std::uint32_t gpu_devices = 0;  // D3D12 devices among them that also run GPU-based validation
};
[[nodiscard]] ValidationCount validation_count_in_process() noexcept;
// The folder of the backends' pipeline caches: JAGE_PIPELINE_CACHE, else the user cache's "pipelines".
[[nodiscard]] std::string pipeline_cache_root();
// Pipeline creations over the process that returned no pipeline, on every backend.
[[nodiscard]] std::uint64_t pipeline_failures_in_process() noexcept;

enum class OutputMode : std::uint8_t { SDR, HDR10, ScRGB };

struct DisplayCaps {
    bool hdr10 = false, scrgb = false;
    float min_nits = 0, max_nits = 0, full_frame_nits = 0;
    float headroom = 0;  // relative to desktop white on EDR displays
    bool operator==(const DisplayCaps&) const = default;

    [[nodiscard]] constexpr OutputMode choose(OutputMode request) const noexcept {
        if (request == OutputMode::HDR10 && hdr10) return request;
        if (request == OutputMode::ScRGB && scrgb) return request;
        return OutputMode::SDR;
    }
};

struct SwapchainOutput {
    DisplayCaps display;
    OutputMode active = OutputMode::SDR;
};

struct SwapchainDesc {
    platform::NativeSurface surface;
    std::uint32_t width = 0, height = 0;
    Format format = Format::BGRA8Unorm;
    std::uint32_t vsync_count = 1;  // QualitySettings.vSyncCount (platform::vsync_count): 0 presents at once, 1 to 4 wait for that many vertical blanks
    std::uint32_t images = 3;
    // Android: the frame is drawn turned into the display's own orientation (swapchain_quarter_turns); false leaves the turn to the compositor.
    bool pre_rotate = true;
    // Tests: a surface without a window (Vulkan's VK_EXT_headless_surface), `width` x `height` as its size; `surface` is not read.
    bool headless = false;
    OutputMode output = OutputMode::SDR;
};

// What a device's pipeline cache did since it was created (manual 08, "One pipeline cache for every game").
struct PipelineCacheStats {
    std::uint32_t archives = 0;  // loaded from the shared folder (Metal loads one at the first pipeline its key list names)
    std::uint32_t ignored = 0;   // left unloaded: damaged, of another device or driver, without a key list, no regular file or past the bounds
    std::uint32_t keys = 0;      // pipelines the loaded archives list
    std::uint32_t hits = 0;      // distinct pipelines created from a loaded archive
    std::uint32_t misses = 0;    // distinct pipelines compiled, which its own archive takes
    std::uint32_t stored = 0;    // pipelines it stored: its own archive when last stored, with the archives a Metal flush rotated out
    std::uint32_t evicted = 0;   // archives its stores removed from the shared folder
};

struct FrameStats {
    std::uint64_t frame = 0;
    std::uint32_t command_lists = 0, draws = 0, dispatches = 0, pipeline_misses = 0;
    std::uint32_t pipeline_archive_lookups = 0;  // archives the created pipelines were looked up in, one each at most
    // The encoders the submitted lists opened, by kind (manual 08, "Encoders per frame"): a pass, a run of copies or a timestamp outside a pass.
    std::uint32_t render_encoders = 0, compute_encoders = 0, blit_encoders = 0;
    std::uint64_t deferred_destroys = 0;
    // Waits of the thread that called begin_frame for the GPU until end_frame, and of a joined thread until the next begin_frame (manual 08,
    // "Creates with data", W1); the pacing wait of begin_frame for the frame frames_in_flight ago is counted apart.
    std::uint32_t gpu_waits = 0, pacing_waits = 0;
    std::uint32_t creates_with_data = 0;  // textures and Device buffers created with data in the frame, any thread
    std::uint32_t buffers_created = 0;    // buffers created in the frame, any thread
    std::uint64_t ui_upload_bytes = 0;    // recorded by the UI's FrameUploads in the frame (its bound; the streamed assets have none)
    // The UI's in-place copies of repainted runtime images (manual 13, "Images"), outside the bound above, under a bound of their own.
    std::uint64_t ui_image_copy_bytes = 0;
    std::uint32_t ui_image_copies = 0, ui_image_copies_deferred = 0, ui_image_repaints_skipped = 0;
};

// The device's upload batches of creates with data (manual 08, "Creates with data"), any thread.
struct UploadStats {
    std::uint64_t pending_bytes = 0;     // appended, not submitted yet
    std::uint64_t in_flight_bytes = 0;   // submitted, staging not reclaimed yet
    std::uint64_t in_flight_peak = 0;
    std::uint64_t reclaimed_bytes = 0;
    std::uint64_t dropped_bytes = 0;     // pending when the device was lost, or in a batch that failed on the GPU
    std::uint64_t batches = 0;           // submitted
    std::uint64_t cap_waits = 0;         // creates that waited for the oldest batch (upload_in_flight_cap)
    std::uint64_t creates_with_data = 0;
    std::uint64_t clears_at_creation = 0;  // clear_at_creation calls the batches took
    std::uint64_t fills = 0;               // fill_buffer calls
};

// The kernel's shared events of one machine, every process's together (macOS: IOSurfaceSharedEvent); with none left no process gets a Metal device.
inline constexpr std::uint32_t kSystemSharedEventLimit = 65535;

// Live GPU memory of one resource name and kind; resources destroyed and waiting for the frames in flight come apart.
struct MemoryUse {
    enum class Kind : std::uint8_t { Texture, Buffer };
    std::string name;
    std::uint64_t bytes = 0;  // committed: a transient attachment counts what the device backs it with (Vulkan's commitment of a lazy image)
    std::uint32_t count = 0;  // resources of the name and kind
    bool deferred = false;
    std::uint64_t transient_reserved = 0;   // of transient attachments: the size a plain allocation would take
    std::uint64_t transient_committed = 0;  // of transient attachments: what of `bytes` they hold
    Kind kind = Kind::Texture;
};

// Running GPU memory totals of a device's live and deferred textures and buffers (manual 08, "Memory by name").
struct MemoryTotals {
    std::uint64_t texture_bytes = 0;
    std::uint64_t buffer_bytes = 0;
    std::uint64_t deferred_bytes = 0;
    std::uint32_t textures = 0;
    std::uint32_t buffers = 0;
};
// The textures and the buffers of a name as one entry, largest first: a bench record keeps one figure per name.
[[nodiscard]] std::vector<MemoryUse> merge_kinds(std::vector<MemoryUse> uses);

// What a device holds of the queue timeline and its swapchains (manual 08, "Shared events and drawables"): a count that rises with the frame number is a leak.
struct TimelineObjects {
    std::uint32_t shared_events = 0;         // the queues' own, created with the device (Metal: one a queue)
    std::uint32_t drawables = 0;             // swapchain images acquired and not freed yet (Metal: each one a window showed holds a kernel shared event)
    std::uint32_t system_shared_events = 0;  // every process's on this machine, of kSystemSharedEventLimit (Metal on macOS; 0: not known)
    std::uint32_t retired_command_lists = 0;  // destroyed while on the GPU, freed with their frame's deferred objects (D3D12)
    std::uint32_t spare_allocators = 0;       // D3D12: allocators of lists begun again while their last submit ran, the running ones and up to 16 idle a queue
};

// How often and how long a device held its work back because the GPU had stopped answering (manual 08, "After a hang").
struct GpuPauses {
    std::uint64_t count = 0;
    std::int64_t ns = 0;  // all of them together, a running one up to now
};
[[nodiscard]] std::string pauses_text(const GpuPauses& pauses);  // for a run's last lines; empty without a pause
void wait_for_pause(Device& device);  // until the device takes work or is lost: for a call that cannot keep its work

struct GpuRun;  // jage/rhi/gpu_runs.hpp

class Device {
    std::atomic<bool> memory_full_told_{false};
    mutable std::atomic<std::uint32_t> lazy_pipeline_requests_{0};
    friend void set_lazy_pipelines_off_frame(const Device&, bool);
    friend bool lazy_pipelines_off_frame(const Device&);
    friend BufferHandle create_drawn_buffer(Device& device, BufferDesc desc, std::span<const std::uint8_t> initial, MemoryKind* got);

public:
    virtual ~Device() = default;
    [[nodiscard]] virtual const Capabilities& capabilities() const noexcept JAGE_LIFETIMEBOUND = 0;
    // What the driver reports for the class decision (manual 08, "Device classes"); empty facts on a device that reports none.
    [[nodiscard]] virtual const DeviceFacts& facts() const noexcept JAGE_LIFETIMEBOUND;
    // Settles the class at creation (create_device calls it once): `cls` None keeps the device's own; takes the class's capabilities,
    // the limit profile's and reports each of `off` false. False with `error` when the device does not run or meet the class.
    virtual bool restrict_to_class(DeviceClass cls, std::string_view limit_profile, std::span<const std::string> off, std::string& error);
    [[nodiscard]] virtual bool validation() const noexcept = 0;
    // Whether a texture of `format` can be created with every bit of `texture_usage` (Bindless and copy bits always hold); Storage: shaders
    // write it, Storage | StorageRead: they read and write it (manual 08, "Storage textures").
    [[nodiscard]] virtual bool supports_format(Format format, std::uint32_t texture_usage) const noexcept = 0;

    // Frame fences: `begin_frame` waits for the frame `frames_in_flight` ago and releases what it deferred.
    virtual void begin_frame() = 0;
    virtual void end_frame() = 0;
    // Non-blocking reclaim of completed deferred destroys and upload staging; call on the frame thread between end_frame and begin_frame.
    virtual void reclaim_deferred() {}
    [[nodiscard]] virtual std::uint64_t frame_index() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t frames_in_flight() const noexcept = 0;  // a frame this many frames ago has completed after begin_frame
    [[nodiscard]] virtual bool in_frame() const noexcept { return true; }       // true between begin_frame and end_frame; a device that does not track it answers true
    [[nodiscard]] virtual FrameStats frame_stats() const noexcept = 0;
    [[nodiscard]] virtual UploadStats upload_stats() const noexcept { return {}; }
    // A thread that records, submits or ends frame `frame` (frame_index() where it was opened) counts its GPU waits into it as the opening
    // thread does, and after its end until the next begin_frame; a frame already ended adds nothing.
    virtual void join_frame(std::uint64_t frame) noexcept { (void)frame; }
    // FrameUploads tells the device what it recorded, for FrameStats::ui_upload_bytes.
    virtual void count_ui_uploads(std::uint64_t bytes) noexcept { (void)bytes; }
    // The UI's in-place image copies recorded, deferred to the next frame and repaints skipped at the staging cap, for FrameStats.
    virtual void count_ui_image_copies(std::uint64_t bytes, std::uint32_t copies, std::uint32_t deferred, std::uint32_t skipped) noexcept {
        (void)bytes;
        (void)copies;
        (void)deferred;
        (void)skipped;
    }

    // With data (a texture's: mip 0, tightly packed) neither create waits for the GPU: the copy joins the device's upload batch, which
    // the next submit of any queue, end_frame and wait_idle submit ahead of everything else (manual 08, "Creates with data").
    [[nodiscard]] virtual BufferHandle create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial = {}) = 0;
    [[nodiscard]] virtual TextureHandle create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial = {}) = 0;
    // Writes a range of a Device buffer, multiples of 4 bytes, on any thread and without a wait for the GPU: lists submitted after the call read
    // it, and none submitted before may still use that range (manual 08, "Fills"); this default submits a list of its own.
    virtual bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes);
    [[nodiscard]] virtual SamplerHandle create_sampler(const SamplerDesc& desc) = 0;
    [[nodiscard]] virtual std::unique_ptr<ShaderObject> create_shader(const ShaderDesc& desc) = 0;
    [[nodiscard]] virtual PipelineHandle create_graphics_pipeline(const GraphicsPipelineDesc& desc) = 0;
    [[nodiscard]] virtual PipelineHandle create_compute_pipeline(const ComputePipelineDesc& desc) = 0;
    // The driver's object of a pipeline created with `listed_only` from the same description: false when the driver refuses it (its Error says
    // why). Any thread, one call a pipeline; a backend that made the object at once has nothing left to do.
    [[nodiscard]] virtual bool make_listed(PipelineHandle h, const GraphicsPipelineDesc& desc) { (void)desc; return h.valid(); }
    // Gives the driver's object of make_listed back at once, for a pipeline no command list was recorded with: the handle is only listed again.
    // Any thread; a backend that makes the object at the create keeps it.
    virtual void unmake_listed(PipelineHandle h) { (void)h; }
    // A pipeline made ahead of its first use (replay_pipelines): the device keeps it until the first create of the same description takes it
    virtual void keep_ahead(PipelineHandle h) { destroy(h); }
    // A shader made ahead of its first use (replay_pipelines): kept until the first create_shader of the same key, entry and bindings takes it
    virtual void keep_ahead(const ShaderDesc& desc, std::unique_ptr<ShaderObject> shader) { (void)desc; shader.reset(); }
    // The pipelines kept ahead and not yet taken (keep_ahead); a device that keeps none: 0
    [[nodiscard]] virtual std::size_t kept_ahead() const noexcept { return 0; }
    // Whether a create of the description would take a pipeline kept ahead (no compile); a device that keeps none: false
    [[nodiscard]] virtual bool holds_ahead(const GraphicsPipelineDesc& desc) const noexcept { (void)desc; return false; }
    [[nodiscard]] virtual bool holds_ahead(const ComputePipelineDesc& desc) const noexcept { (void)desc; return false; }
    [[nodiscard]] virtual QueryPoolHandle create_query_pool(std::uint32_t timestamps) = 0;
    // A 2D colour target of one mip, layer and sample, made without data and unused: zero in `after` (ShaderRead or RenderTarget) for every
    // list submitted after the call, by the pending batch (manual 08, "Clears at creation"); this default submits a list of its own.
    virtual bool clear_at_creation(TextureHandle texture, ResourceState after);
    virtual void destroy(BufferHandle h) = 0;    // deferred by frames_in_flight frames
    virtual void destroy(TextureHandle h) = 0;
    virtual void destroy(SamplerHandle h) = 0;
    virtual void destroy(PipelineHandle h) = 0;
    virtual void destroy(QueryPoolHandle h) = 0;

    [[nodiscard]] virtual bool alive(BufferHandle h) const noexcept = 0;
    [[nodiscard]] virtual bool alive(TextureHandle h) const noexcept = 0;
    [[nodiscard]] virtual bool alive(SamplerHandle h) const noexcept = 0;
    [[nodiscard]] virtual bool alive(PipelineHandle h) const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t bindless_index(BufferHandle h) const noexcept = 0;   // kInvalidBindless without the Bindless usage
    [[nodiscard]] virtual std::uint32_t bindless_index(TextureHandle h) const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t bindless_index(SamplerHandle h) const noexcept = 0;
    // An index of the texture readable by a draw in `window`, made once; kInvalidBindless when the window is full.
    [[nodiscard]] virtual std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) = 0;
    // A further index of the texture in `window` beside the ones it has there, which texture slots bind with a sampler of its own
    // (set_table_sampler); kInvalidBindless when the window is full. Table devices read the sampler from the shader: bindless_alias.
    [[nodiscard]] virtual std::uint32_t bindless_alias_again(std::uint32_t index, std::uint32_t window) { return bindless_alias(index, window); }
    // Returns an alias to its window's free entries (a primary index: nothing), and every alias of a window.
    virtual void bindless_unalias(std::uint32_t alias) { (void)alias; }
    virtual void bindless_window_release(std::uint32_t window) { (void)window; }
    // Free private texture entries of a window (kBindlessGlobalWindow: of the global range).
    [[nodiscard]] virtual std::uint32_t bindless_free(std::uint32_t window) const noexcept = 0;
    // Every index the texture at `index` is read under now reads `to`: one table write, a frame in flight reads either texture.
    [[nodiscard]] virtual bool rebind_bindless(std::uint32_t index, TextureHandle to) = 0;
    [[nodiscard]] virtual TextureDesc texture_desc(TextureHandle h) const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t buffer_size(BufferHandle h) const noexcept = 0;
    // Whether the buffer's bytes lie in memory the GPU reads without the bus: its own, or the one memory it shares with the CPU.
    [[nodiscard]] virtual bool in_device_memory(BufferHandle h) const noexcept { (void)h; return true; }

    // Upload and readback buffers are persistently mapped.
    [[nodiscard]] virtual void* map(BufferHandle h) JAGE_LIFETIMEBOUND = 0;
    virtual void unmap(BufferHandle h) = 0;
    // Asynchronous read-back (manual 08, "Read-back"): asked after the submit that wrote a Readback buffer, map() reads it once the ticket is
    // ready. The desktop and GL devices answer at once; WebGPU answers after a later poll_completions.
    [[nodiscard]] virtual ReadbackTicket request_readback(BufferHandle h);
    [[nodiscard]] virtual bool readback_ready(ReadbackTicket ticket) const noexcept { return ticket.valid(); }
    // Takes in what the GPU and the browser completed since the last call (read-backs, submits, pipelines); the presenter calls it at a frame's start.
    virtual void poll_completions() {}

    // Command lists belong to the device and are reused across frames; recording is thread-safe per list.
    [[nodiscard]] virtual CommandList* create_command_list(QueueType queue, std::string_view name = {}) JAGE_LIFETIMEBOUND = 0;
    virtual void destroy_command_list(CommandList* list) = 0;
    // Submits in order and returns the queue's timeline value that completes when the lists are done.
    virtual std::uint64_t submit(QueueType queue, std::span<CommandList* const> lists) = 0;
    // The same with the queue's value in `value`; false when nothing went to the GPU: refused by the gate, no buffer from the driver, a lost device.
    virtual bool try_submit(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& value);
    // What became of a submit of one list: Failed when it ended in error or the device was lost, although its value counts as completed then.
    [[nodiscard]] virtual SubmitState submit_state(QueueType queue, std::uint64_t value) const noexcept;
    [[nodiscard]] virtual std::uint64_t completed_value(QueueType queue) const noexcept = 0;
    // Newest timeline value returned by submit on `queue` (0 when none submitted or when the backend needs no cross-queue wait).
    [[nodiscard]] virtual std::uint64_t submitted_value(QueueType queue) const noexcept = 0;
    virtual void wait(QueueType queue, std::uint64_t value) = 0;                      // CPU waits
    virtual void queue_wait(QueueType waiting, QueueType signaling, std::uint64_t value) = 0;  // GPU-side cross-queue wait before the next submit
    virtual void wait_idle() = 0;
    // A fault (manual 08, "Injected GPU wait"): the next graphics submit waits on the GPU until release_held_submit; false: no such hold here.
    virtual bool hold_next_submit() noexcept { return false; }
    virtual void release_held_submit() noexcept {}
    // 0 while no GPU work failed, else the failures the backend could count (Metal: command buffers that ended in error, the first eight described by an rhi error; D3D12: 1 once the device was removed). Exact after wait_idle, it can lag the last frames before.
    [[nodiscard]] virtual std::uint64_t gpu_errors() const noexcept { return 0; }
    // Of gpu_errors (their rhi errors: names_gpu_recovery), the failed buffers that name the GPU's own recovery (a hang that other work on the GPU caused), never counted by a backend that cannot tell.
    [[nodiscard]] virtual std::uint64_t gpu_recovery_errors() const noexcept { return 0; }
    // Submissions the backend's submit gate refused without executing (Metal background gate or metal_faults::refuse_submits).
    [[nodiscard]] virtual std::uint64_t refused_submits() const noexcept { return 0; }
    // Empty while the device works; once it is lost (D3D12 removal, Vulkan's device loss), why, with the breadcrumbs' summary under validation (manual 08, "Device loss").
    [[nodiscard]] virtual std::string lost_reason() const { return {}; }
    // The pauses after a hang so far; only Metal goes on after one, on every other API the first hang loses the device.
    [[nodiscard]] virtual GpuPauses gpu_pauses() const { return {}; }
    // False while such a pause refuses every submit: a frame rests and a loader keeps its work. Asks the card when that is due; true once the device is lost.
    [[nodiscard]] virtual bool takes_work() { return true; }
    // Reads the kernel's table (about a millisecond): for reports, tests and rhi-info, not for every frame.
    [[nodiscard]] virtual TimelineObjects timeline_objects() const { return {}; }
    // Every live texture and buffer by name and kind, largest first (manual 08, "Memory by name"); empty where the backend cannot tell.
    [[nodiscard]] virtual std::vector<MemoryUse> memory_by_name() const { return {}; }
    // Running live and deferred texture and buffer totals (manual 08, "Memory by name"); no pool walk unless lazy images are live.
    [[nodiscard]] virtual MemoryTotals memory_totals() const noexcept { return {}; }
    // True when memory_by_name() and memory_totals() derive texture bytes from descriptions rather than a native allocation query.
    [[nodiscard]] virtual bool memory_bytes_computed() const noexcept { return false; }
    // Total bytes allocated on the graphics device (manual 08, "Allocated bytes"); 0 where the backend cannot tell.
    [[nodiscard]] virtual std::uint64_t allocated_bytes() const noexcept { return 0; }
    // Of the memory a buffer copies read from comes out of (MemoryKind::Upload): what this process may still take now, asked at every call; none where the API does not say.
    [[nodiscard]] virtual std::optional<std::uint64_t> free_upload_memory() const noexcept { return {}; }
    // D3D12 returns ID3D12Device*. Other backends return null.
    [[nodiscard]] virtual void* native_device() const noexcept { return nullptr; }

    // Enables or disables per-submit frame GPU span collection (manual 08, "Frame GPU span"); ref-counted by consumers.
    virtual void set_frame_gpu_span_enabled(bool on) noexcept { (void)on; }
    // The GPU time of device frame `frame`: its runs, less what an earlier frame still ran in (manual 08); false until it and those before it completed, or where unsupported.
    [[nodiscard]] virtual bool frame_gpu_span(std::uint64_t frame, std::uint64_t& ns) const { (void)frame; ns = 0; return false; }
    // True when a closed frame has no timed work that could give a span. Unknown backends keep the reading pending.
    [[nodiscard]] virtual bool frame_gpu_span_empty(std::uint64_t frame) const { (void)frame; return false; }
    // The merged runs of the timed frames before `frame` (jage/rhi/gpu_runs.hpp); false while one of them still runs, or where frame_gpu_span is unsupported.
    [[nodiscard]] virtual bool earlier_gpu_runs(std::uint64_t frame, std::vector<GpuRun>& merged) const { (void)frame; (void)merged; return false; }
    // Timestamps resolve after the submission that wrote them completed; values in nanoseconds.
    [[nodiscard]] virtual bool resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) = 0;

    [[nodiscard]] virtual SwapchainHandle create_swapchain(const SwapchainDesc& desc) = 0;
    [[nodiscard]] virtual SwapchainOutput swapchain_output(SwapchainHandle) const { return {}; }
    virtual void resize_swapchain(SwapchainHandle sc, std::uint32_t width, std::uint32_t height) = 0;
    virtual void destroy_swapchain(SwapchainHandle sc) = 0;
    // A backend that cannot change the sync interval of a live swapchain keeps the one it was created with.
    virtual void set_vsync_count(SwapchainHandle sc, std::uint32_t count) { (void)sc; (void)count; }
    [[nodiscard]] virtual std::uint32_t vsync_count(SwapchainHandle sc) const noexcept { (void)sc; return 1; }
    [[nodiscard]] virtual TextureHandle acquire_image(SwapchainHandle sc) = 0;  // the texture to render into this frame
    // Quarter turns clockwise the upright frame takes into the acquired image, whose size is then the window's turned (Android's pre-rotation; 0 elsewhere).
    [[nodiscard]] virtual std::uint32_t swapchain_quarter_turns(SwapchainHandle sc) const noexcept { (void)sc; return 0; }
    virtual void present(SwapchainHandle sc) = 0;                               // after the graphics submit that rendered the image
    virtual void present_timed(SwapchainHandle sc, DisplayTime, std::int64_t /* refresh_ns */) { present(sc); }
    // The timestamp in monotonic ns the next present gives its image (a video encoder's surface takes it as the frame's time); false where the backend cannot.
    [[nodiscard]] virtual bool set_present_time(SwapchainHandle sc, std::int64_t ns) { (void)sc; (void)ns; return false; }

    // External frame images (manual 08, "External frame images"): Vulkan on Android imports an AHardwareBuffer and Metal imports a
    // bi-planar CVPixelBufferRef via CVMetalTextureCache; the image never enters the bindless tables. D3D12 and null answer false.
    [[nodiscard]] virtual bool supports_external_images() const noexcept { return false; }
    // The texture of `buffer` (Android: AHardwareBuffer*, Apple: CVPixelBufferRef), made at first import and deduplicated until
    // another buffer or release_external_images; holds its own reference on the buffer. Invalid where unsupported or failed.
    [[nodiscard]] virtual TextureHandle import_external_image(void* buffer, ExternalImageInfo& info) { (void)buffer; info = {}; return {}; }
    // Every import goes, its memory and reference after the frames that may read it completed.
    virtual void release_external_images() {}
    [[nodiscard]] virtual ExternalImageStats external_image_stats() const noexcept { return {}; }
    // A pass of one `color` target at `samples` that draws external images: each conversion makes its pipeline ahead of that draw.
    virtual void prepare_external_image_draw(Format color, std::uint32_t samples) { (void)color; (void)samples; }

    // The sampler a texture-slot device (BindingModel::TextureSlots) binds with the texture at table index `texture_index`; default its linear
    // clamp sampler. Every other device ignores it.
    virtual void set_table_sampler(std::uint32_t texture_index, SamplerHandle sampler) { (void)texture_index; (void)sampler; }

    // The most pipelines the driver compiles side by side; more threads gain nothing. Metal names its number, elsewhere it is the usable CPUs.
    [[nodiscard]] virtual std::uint32_t compiles_at_once() const noexcept;
    // The pipeline cache on disk; `pipeline_cache_flush` writes what this run created.
    [[nodiscard]] virtual std::string pipeline_cache_directory() const = 0;
    virtual void pipeline_cache_flush() = 0;
    [[nodiscard]] virtual PipelineCacheStats pipeline_cache_stats() const noexcept { return {}; }
    // One more index of its own for the texture, with aliases of its own: a rebind of it leaves every other reader alone. The caller returns it with
    // bindless_unshare once no frame in flight reads it, before or after the texture goes. kInvalidBindless where the device has none (manual 08).
    [[nodiscard]] virtual std::uint32_t bindless_share(TextureHandle h, BindlessResidency residency) { (void)h; (void)residency; return kInvalidBindless; }
    virtual void bindless_unshare(std::uint32_t index) { (void)index; }

    // The block format families turned off at creation ("astc", "etc2"): supports_format answers false for them (manual 08, "Format families off").
    void turn_format_family_off(std::uint32_t families) noexcept { formats_off_ |= families; }
    [[nodiscard]] std::uint32_t format_families_off() const noexcept { return formats_off_; }
    [[nodiscard]] bool format_family_off(Format format) const noexcept;

private:
    std::uint32_t formats_off_ = 0;
};

// Where bytes lie that are written once and drawn for long: the device's own memory, or mapped memory on a device that shares one with the CPU.
[[nodiscard]] inline MemoryKind drawn_memory(const Device& device) noexcept { return device.capabilities().unified_memory ? MemoryKind::Upload : MemoryKind::Device; }
// A buffer there (desc.memory is not read); in mapped memory, with one Warning a device, when the device's own is full. `got`: which it is.
[[nodiscard]] BufferHandle create_drawn_buffer(Device& device, BufferDesc desc, std::span<const std::uint8_t> initial = {}, MemoryKind* got = nullptr);
// A frame's read-back of one buffer (manual 08, "Read-back"): asked once the submit that wrote it is past, read once ready, not written while open.
struct LateReadback {
    ReadbackTicket ticket;
    void ask(Device& device, BufferHandle buffer) { if (!ticket.valid()) ticket = device.request_readback(buffer); }
    [[nodiscard]] bool ready(const Device& device) const noexcept { return ticket.valid() && device.readback_ready(ticket); }
    [[nodiscard]] bool open(const Device& device) const noexcept { return ticket.valid() && !device.readback_ready(ticket); }
    void clear() noexcept { ticket = {}; }
};
inline constexpr std::uint32_t kFormatFamilyAstc = 1, kFormatFamilyEtc2 = 2;
// The family bit of an off name, "astc" or "etc2"; 0 for any other name.
[[nodiscard]] std::uint32_t format_family_bit(std::string_view name) noexcept;

// A pipeline made at its first use from a description taken at the owner's start (manual 08, "Pipelines at first use").
// The stages it names outlive it; `get` makes it once from any thread, a failed create is tried again by no later call.
class LazyPipeline {
public:
    LazyPipeline() = default;
    LazyPipeline(const LazyPipeline&) = delete;
    LazyPipeline& operator=(const LazyPipeline&) = delete;
    ~LazyPipeline();  // the owner releases it with `release` while its device lives
    void describe(Device& device, const GraphicsPipelineDesc& desc);  // without vertex attributes or buffers
    void describe(Device& device, const ComputePipelineDesc& desc);
    [[nodiscard]] PipelineHandle get() const;
    [[nodiscard]] bool described() const noexcept { return device_ != nullptr; }
    [[nodiscard]] bool made() const noexcept { return state_.load(std::memory_order_acquire) == kMade; }
    [[nodiscard]] bool failed() const noexcept { return state_.load(std::memory_order_acquire) == kFailed; }
    void release();  // destroys a made pipeline; describe makes the next one
    [[nodiscard]] const std::string& group() const noexcept JAGE_LIFETIMEBOUND { return group_; }

    // Bindable now without a compile here: made or held ahead by its device; off the frame any other goes to the lazy worker
    // (false until made), else `get` makes it now. A failed one is false and never handed over again (manual 08).
    [[nodiscard]] bool ready_off_frame() const;

private:
    static constexpr int kWaiting = 0, kMade = 1, kFailed = 2;
    Device* device_ = nullptr;
    bool compute_ = false;
    GraphicsPipelineDesc graphics_;
    ComputePipelineDesc compute_desc_;
    std::string name_, group_;
    std::uint64_t record_ = 0;  // of its description in described_pipelines
    mutable std::atomic<int> state_{kWaiting};
    mutable std::mutex making_;
    mutable PipelineHandle handle_;
};

// Keeps Device::frame_gpu_span enabled while in scope; pairs nested calls through the device's reference count.
class FrameGpuSpanScope {
public:
    explicit FrameGpuSpanScope(Device& device) noexcept : device_(&device) { device_->set_frame_gpu_span_enabled(true); }
    ~FrameGpuSpanScope() { if (device_ != nullptr) device_->set_frame_gpu_span_enabled(false); }
    FrameGpuSpanScope(const FrameGpuSpanScope&) = delete;
    FrameGpuSpanScope& operator=(const FrameGpuSpanScope&) = delete;

private:
    Device* device_ = nullptr;
};

// Pair each request with one release, or hold a LazyPipelineRequest (manual 08, "Pipelines at first use").
void set_lazy_pipelines_off_frame(const Device& device, bool on);
[[nodiscard]] bool lazy_pipelines_off_frame(const Device& device);
class LazyPipelineRequest {
public:
    LazyPipelineRequest() = default;
    ~LazyPipelineRequest() { reset(); }
    LazyPipelineRequest(const LazyPipelineRequest&) = delete;
    LazyPipelineRequest& operator=(const LazyPipelineRequest&) = delete;
    void reset(const Device* device = nullptr);

private:
    const Device* device_ = nullptr;
};

// A hidden frame builds its own programs immediately on this thread.
class InlineLazyPipelines {
public:
    // Leave: what an earlier frame asked the worker for stays in its line and is not ready here.
    enum class InLine : std::uint8_t { Make, Leave };
    explicit InlineLazyPipelines(const Device& device, InLine in_line = InLine::Make) noexcept;
    ~InlineLazyPipelines();
    InlineLazyPipelines(const InlineLazyPipelines&) = delete;
    InlineLazyPipelines& operator=(const InlineLazyPipelines&) = delete;

private:
    friend bool lazy_pipelines_off_frame(const Device&);
    friend bool leaves_lazy_line(const Device&);
    const Device* device_;
    const InlineLazyPipelines* previous_;
    InLine in_line_;
};
[[nodiscard]] bool leaves_lazy_line(const Device& device);  // this thread's innermost scope of the device says Leave

[[nodiscard]] std::uint64_t lazy_pipelines_made_off_frame() noexcept;  // made on the worker since the process started
// What that worker was handed since the process started, pipelines and builds, and how many of them it has not finished.
struct LazyWork { std::uint64_t asked = 0, unfinished = 0; };
[[nodiscard]] LazyWork lazy_work();
[[nodiscard]] std::uint64_t lazy_misses() noexcept;  // how often this thread asked that worker for one it has not finished
[[nodiscard]] std::uint32_t lazy_threads();  // how many of them are made side by side
// A fault (manual 08): every LazyPipeline whose name holds `part` fails at its first use as a refused create; empty: none.
void refuse_lazy_pipelines(std::string_view part);
// A fault (manual 08, "Injected GPU wait"): the calling thread waits once for the GPU; `before_wait` runs between the submit and the wait.
void inject_gpu_wait(Device& device, const std::function<void(std::uint64_t value)>& before_wait = {});
// A feature's first build (its shaders and pipelines) that off the frame runs on one of the lazy pipelines' threads; its frames leave the
// feature out until `ready` answers true. Otherwise `ready` runs it on the calling thread. The owner keeps it alive past the build.
class OffFrameBuild {
public:
    OffFrameBuild() = default;
    OffFrameBuild(const OffFrameBuild&) = delete;
    OffFrameBuild& operator=(const OffFrameBuild&) = delete;
    ~OffFrameBuild();  // waits for a build the worker runs
    [[nodiscard]] bool ready(const Device& device, std::function<void()> build);
    [[nodiscard]] bool start_on_worker(std::function<void()>&& build);  // false if no worker started, never runs inline
    void wait() const;
    void finish();  // needed now: one the worker has not begun runs on the calling thread, one it runs is waited for
    void reset();
    [[nodiscard]] bool pending() const noexcept { return state_.load(std::memory_order_acquire) == 1; }
    [[nodiscard]] bool started() const noexcept { return state_.load(std::memory_order_acquire) != 0; }
    [[nodiscard]] bool done() const noexcept { return state_.load(std::memory_order_acquire) == 2; }

private:
    friend struct OffFrameRunner;
    std::atomic<int> state_{0};  // 0 not begun, 1 on the worker, 2 done
    std::function<void()> build_;
};

[[nodiscard]] std::unique_ptr<Device> create_device(const DeviceDesc& desc);
[[nodiscard]] std::vector<Backend> available_backends();   // what this binary can create on this machine
// JAGE_RHI_NO_NATIVE_DEVICE=1 (fault switch, ignored in release game builds): answers as a machine without a graphics driver (manual 08)
[[nodiscard]] bool native_devices_hidden() noexcept;
// "no native graphics device (<the platform's backends>) on this machine", naming the switch when it is the cause and on Linux what is missing: what a player says
[[nodiscard]] std::string no_native_device_message();
// The same for the person in front of a game: what the computer has, what the game needs and what to do. Empty where the cause is none a person can change.
struct DeviceRefusal {
    std::string english, german;
    [[nodiscard]] bool empty() const noexcept { return english.empty(); }
};
[[nodiscard]] DeviceRefusal device_refusal();
[[nodiscard]] std::string device_absence();  // why this thread's last native device was not made and what helps: what `jage test-scene` says
[[nodiscard]] Backend native_backend() noexcept;            // a native external backend, else Metal on Apple, D3D12 on Windows, Vulkan elsewhere

// A console RHI backend built into jage_rhi through JAGE_PLATFORM_DIR, registered once per process (again replaces).
struct ExternalBackendDesc {
    std::string_view name;                                            // "--backend <name>", backend_name(Backend::External)
    std::unique_ptr<Device> (*create)(const DeviceDesc& desc) = nullptr;  // null when the device cannot start (no GPU, no display)
    bool native = false;                                              // the build's own backend: native_backend() and prefer_native pick it
    std::string_view reference_suffix = {};                           // reference file infix (".<name>" when empty)
};
void register_external_backend(const ExternalBackendDesc& desc);
void unregister_external_backend() noexcept;
[[nodiscard]] bool has_external_backend() noexcept;

// The seven external frame image shader stages (external_image.slang and external_image_ycbcr.slang) for `code`: compiled
// on every target so cross-host shader census retargeting and precompiled packs hold both Vulkan and Metal paths (manual 28).
[[nodiscard]] bool ask_external_image_stages(ShaderCode code, std::string& error);

// The pipeline cache key: the shaders' content hashes plus every state field, stable across runs, games and engine builds.
[[nodiscard]] std::uint64_t pipeline_key(const GraphicsPipelineDesc& desc) noexcept;
[[nodiscard]] std::uint64_t pipeline_key(const ComputePipelineDesc& desc) noexcept;

// Small scenes every backend must render identically; images are RGBA8 rows top-down, compute cases give raw bytes.
struct ReferenceCase {
    std::string_view name;
    std::uint32_t width = 64, height = 64;
    bool needs_raster = true;   // false: the null backend can produce it (clears, copies)
    bool compute = false;
};
[[nodiscard]] std::span<const ReferenceCase> reference_cases() noexcept;
// `profile` is the shader platform profile (empty: default), `texture_window` the window the texture is aliased into.
struct ReferenceOptions {
    std::string_view profile;
    std::uint32_t texture_window = 0;
};
[[nodiscard]] bool render_reference(Device& device, const ReferenceCase& c, std::vector<std::uint8_t>& out, std::string& error, const ReferenceOptions& options = {});
// A case in two halves for a device that reads back asynchronously (manual 08, "Read-back"): start records, submits and asks for the read-back,
// finish reads the image once device.readback_ready(run.ticket); render_reference runs both in a row and refuses a device that would have it wait.
struct ReferenceRun {
    BufferHandle readback;
    ReadbackTicket ticket;
    std::uint64_t bytes = 0;
    std::function<bool(std::string&)> after;  // the case's checks once the image is read
};
[[nodiscard]] bool start_reference(Device& device, const ReferenceCase& c, ReferenceRun& run, std::string& error, const ReferenceOptions& options = {});
[[nodiscard]] bool finish_reference(Device& device, ReferenceRun& run, std::vector<std::uint8_t>& out, std::string& error);
// `jage rhi-bench empty-indirect`: `draws` indexed indirect draws of zero instances, one call each, in a render pass, against the same pass without them.
struct EmptyIndirectBench {
    std::uint32_t draws = 1000, frames = 200, width = 1920, height = 1080;
};
struct EmptyIndirectResult {
    double empty_gpu_ms = 0, draws_gpu_ms = 0;  // medians of the two passes' timestamps
    double record_us = 0;                       // median CPU time recording the draws
    std::uint32_t frames = 0;                   // timed, the first left out
};
[[nodiscard]] bool bench_empty_indirect(Device& device, const EmptyIndirectBench& spec, EmptyIndirectResult& out, std::string& error);
// `jage rhi-bench uploads`: a texture's mip 0 created with data, on an idle queue and behind `busy_copies` buffer copies of 256 MiB
// already submitted, against the same bytes written into an Upload buffer and copied by a list submitted without a wait.
struct UploadBenchCase {
    std::string name;
    Format format = Format::RGBA8Unorm;
    std::uint32_t width = 0, height = 0;
};
struct UploadBench {
    std::uint32_t runs = 3, busy_copies = 8;
};
struct UploadBenchRun {
    double create_idle_ms = 0;  // create_texture with data, the queue idle
    double busy_ms = 0;         // the busy copies alone: submit to completion, CPU clock
    double create_busy_ms = 0;  // create_texture with data right after the busy copies were submitted
    double staged_cpu_ms = 0;   // rows written into a mapped Upload buffer, a list with the barrier and copy_buffer_to_texture recorded and submitted
    double copy_roundtrip_ms = 0;  // from the start of the staged copy to its completion on the CPU clock, the queue idle
    double copy_gpu_ms = 0;        // the GPU span of the frame that holds only that list (Device::frame_gpu_span); -1 where unsupported
    double frame_uploads_cpu_ms = 0;    // the same rows as a FrameUploads copy request, record (Bounded, one band) and submit, CPU clock
    double frame_uploads_gpu_ms = 0;    // the GPU span of that frame; -1 where unsupported
};
[[nodiscard]] std::vector<UploadBenchCase> upload_bench_cases();
[[nodiscard]] bool bench_uploads(Device& device, const UploadBench& spec, const UploadBenchCase& c, std::vector<UploadBenchRun>& out, std::string& error);
// The triangle vertex (0 the first, 2 the last) whose nointerpolation outputs the fragments receive; the engine needs 0 (manual 08, "Flat values").
[[nodiscard]] bool flat_vertex(Device& device, std::uint32_t& vertex, std::string& error);
// Three triangles of four drawn directly and by draw_indexed_indirect_count (a record before `first`, a range at an offset, zero records to max_draws, a zero count) then a plain indirect draw.
[[nodiscard]] bool draw_count_images(Device& device, std::vector<std::uint8_t>& counted, std::vector<std::uint8_t>& direct, std::string& error);
// A cutout quad edge drawn at 4 samples and resolved into 64 x 8 RGBA8 pixels, with the first target's alpha as coverage or without (manual 08, "Alpha to coverage").
[[nodiscard]] bool alpha_coverage_image(Device& device, bool alpha_to_coverage, std::vector<std::uint8_t>& out, std::string& error);
// A sampled texture's mip 0 drawn texel for texel (nearest, `width` x `height`, a multiple of 64 wide) into RGBA8 and read back: a format's GPU decode.
[[nodiscard]] bool render_texture_texels(Device& device, TextureHandle texture, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out, std::string& error);
// The infix of a backend's own reference file before its extension: "" for Metal, ".d3d12", ".vulkan", ".gles", and ".<name>" (or ExternalBackendDesc::reference_suffix) for a registered external backend; "" for Null or an unregistered external backend.
[[nodiscard]] std::string_view reference_suffix(Backend backend) noexcept;
// Compares with the stored reference; tolerance is per channel. Returns the number of differing bytes.
[[nodiscard]] std::size_t compare_reference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, int tolerance) noexcept;
// How two RGBA8 images of `width` pixels differ, for a failure message: the pixels that differ, their bounding box, the worst channel delta and the first pixel's two values; empty when they match.
[[nodiscard]] std::string describe_difference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, std::uint32_t width);
// The same for RGBA32F images, the deltas in value units; a NaN against a number counts as a difference and is named, two NaN are equal.
[[nodiscard]] std::string describe_difference(std::span<const float> a, std::span<const float> b, std::uint32_t width);
// The folder named by the environment variable JAGE_PROBE_FAILURE_DIR, where a probe keeps the frames of a failed equality check (CI uploads it); empty when the variable is unset.
[[nodiscard]] std::string probe_failure_directory();
// Writes one frame of `width` pixels as raw RGBA to <folder>/<name>-<width>x<height>.rgba8 (floats: .rgba32f); the path, empty when the variable is unset or the write failed.
[[nodiscard]] std::string keep_probe_frame(std::string_view name, std::span<const std::uint8_t> rgba8, std::uint32_t width);
[[nodiscard]] std::string keep_probe_frame(std::string_view name, std::span<const float> rgba32f, std::uint32_t width);
// Empty while the device counted no GPU error; else the failure text of a probe whose frames cannot be trusted: the GPU dropped work of this process, a runner event and no render difference.
[[nodiscard]] std::string gpu_error_text(const Device& device);
// The failure text of a "two frames of one moment" check: how the frames differ, whether a further frame equals the first or the second, and the files `keep_as` names when the folder is set.
template <typename T>
[[nodiscard]] std::string moment_difference(const std::vector<T>& first, const std::vector<T>& second, std::uint32_t width, std::type_identity_t<const std::vector<T>*> further, std::string_view keep_as) {
    std::string text = describe_difference(first, second, width);
    if (text.empty()) text = "the frames compare unequal where no value differs (NaN)";
    if (further != nullptr) text += std::string("; a further frame equals the first: ") + (*further == first ? "yes" : "no") + ", the second: " + (*further == second ? "yes" : "no");
    if (!probe_failure_directory().empty() && !keep_as.empty()) {
        const std::string a = keep_probe_frame(std::string(keep_as) + "-first", first, width), b = keep_probe_frame(std::string(keep_as) + "-second", second, width);
        const std::string c = further != nullptr ? keep_probe_frame(std::string(keep_as) + "-further", *further, width) : std::string();
        text += "; frames kept: " + a + " " + b + (c.empty() ? std::string() : " " + c);
    }
    return text;
}
// Returns the bytes beyond `tolerance`; pixels the resolve touches are not pinned, `edges` receives their count.
[[nodiscard]] std::size_t compare_msaa_reference(std::span<const std::uint8_t> msaa, std::span<const std::uint8_t> one_sample, std::span<const std::uint8_t> ref_msaa,
                                                 std::span<const std::uint8_t> ref_one_sample, int tolerance, std::size_t* edges = nullptr) noexcept;

}  // namespace jage::rhi

JAGE_FP_STRICT_END
