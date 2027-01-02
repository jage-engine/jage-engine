// The OpenGL ES device (manual 08, "OpenGL ES device"): the thread jage-gl owns the context and replays the recorded lists in submit order.
#include <map>
#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <tuple>
#include <unordered_set>

#include "gles_faults.hpp"
#include "gles_internal.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::rhi {
namespace gles {

GlFormat gl_format(Format f) noexcept {
    switch (f) {
        case Format::R8Unorm: return {GL_R8, GL_RED, GL_UNSIGNED_BYTE};
        case Format::RG8Unorm: return {GL_RG8, GL_RG, GL_UNSIGNED_BYTE};
        case Format::RGBA8Unorm: return {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
        case Format::RGBA8Srgb: return {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE};
        case Format::R16Float: return {GL_R16F, GL_RED, GL_HALF_FLOAT};
        case Format::RG16Float: return {GL_RG16F, GL_RG, GL_HALF_FLOAT};
        case Format::RGBA16Float: return {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT};
        case Format::R16Uint: return {GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT};
        case Format::R32Float: return {GL_R32F, GL_RED, GL_FLOAT};
        case Format::RG32Float: return {GL_RG32F, GL_RG, GL_FLOAT};
        case Format::RGBA32Float: return {GL_RGBA32F, GL_RGBA, GL_FLOAT};
        case Format::R32Uint: return {GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT};
        case Format::RG32Uint: return {GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT};
        case Format::RGBA32Uint: return {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT};
        case Format::RG11B10Float: return {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV};
        case Format::RGB10A2Unorm: return {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV};
        case Format::D32Float: return {GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT};
        case Format::D32FloatS8: return {GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV};
        case Format::D16Unorm: return {GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT};
        case Format::R16Unorm: return {GL_R16_EXT, GL_RED, GL_UNSIGNED_SHORT};
        case Format::RGBA8Uint: return {GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE};
        case Format::RG16Unorm: return {GL_RG16_EXT, GL_RG, GL_UNSIGNED_SHORT};
        case Format::RGBA16Unorm: return {GL_RGBA16_EXT, GL_RGBA, GL_UNSIGNED_SHORT};
        case Format::ASTC4x4Unorm: return {GL_COMPRESSED_RGBA_ASTC_4x4_KHR, 0, 0};
        case Format::ASTC4x4Srgb: return {GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR, 0, 0};
        case Format::ASTC5x5Unorm: return {GL_COMPRESSED_RGBA_ASTC_5x5_KHR, 0, 0};
        case Format::ASTC5x5Srgb: return {GL_COMPRESSED_SRGB8_ALPHA8_ASTC_5x5_KHR, 0, 0};
        case Format::ASTC6x6Unorm: return {GL_COMPRESSED_RGBA_ASTC_6x6_KHR, 0, 0};
        case Format::ASTC6x6Srgb: return {GL_COMPRESSED_SRGB8_ALPHA8_ASTC_6x6_KHR, 0, 0};
        case Format::ASTC8x8Unorm: return {GL_COMPRESSED_RGBA_ASTC_8x8_KHR, 0, 0};
        case Format::ASTC8x8Srgb: return {GL_COMPRESSED_SRGB8_ALPHA8_ASTC_8x8_KHR, 0, 0};
        case Format::Etc2Rgb8Srgb: return {GL_COMPRESSED_SRGB8_ETC2, 0, 0};
        case Format::Etc2Rgb8Unorm: return {GL_COMPRESSED_RGB8_ETC2, 0, 0};
        case Format::Etc2Rgba8Srgb: return {GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC, 0, 0};
        case Format::Etc2Rgba8Unorm: return {GL_COMPRESSED_RGBA8_ETC2_EAC, 0, 0};
        case Format::EacR11Unorm: return {GL_COMPRESSED_R11_EAC, 0, 0};
        case Format::EacRg11Unorm: return {GL_COMPRESSED_RG11_EAC, 0, 0};
        default: return {};
    }
}

namespace {

bool half_float(Format f) noexcept { return f == Format::R16Float || f == Format::RG16Float || f == Format::RGBA16Float; }
// The nearest half (ties to even), as Metal stores a clear: Mesa's llvmpipe truncates glClearBufferfv's floats into a 16-bit target
float nearest_half(float v) noexcept {
    const std::uint32_t x = std::bit_cast<std::uint32_t>(v), magnitude = x & 0x7FFFFFFFu;
    if (magnitude < 0x38800000u || magnitude >= 0x477FF000u) return v;
    return std::bit_cast<float>((x + 0x0FFFu + ((x >> 13) & 1u)) & ~0x1FFFu);
}

constexpr std::uint64_t kRecordRowBytes = std::uint64_t{kRecordWidth} * kRecordTexelBytes;
constexpr std::uint32_t kMaxRecordRows = 2048;
constexpr GLuint kVertexBuffers = 16;
std::atomic<std::uint64_t> g_gl_messages{0};
std::atomic<std::uint32_t> g_gl_devices{0};
// the live GL devices: a device that forwards to one reports the GL backend without being one
std::mutex g_live_mutex;
std::unordered_set<const Device*> g_live;
// a test's hold of the next graphics submit (gles_faults.hpp): g_hold_mutex guards the request's taking and g_held
std::atomic<bool> g_hold_next{false};
std::mutex g_hold_mutex;
std::condition_variable g_hold_cv;
bool g_held = false;

struct AttribFormat { GLint size; GLenum type; bool normalized, integer; };
AttribFormat attrib_format(VertexFormat f) noexcept {
    switch (f) {
        case VertexFormat::Float: return {1, GL_FLOAT, false, false};
        case VertexFormat::Float2: return {2, GL_FLOAT, false, false};
        case VertexFormat::Float3: return {3, GL_FLOAT, false, false};
        case VertexFormat::Float4: return {4, GL_FLOAT, false, false};
        case VertexFormat::UByte4Norm: return {4, GL_UNSIGNED_BYTE, true, false};
        case VertexFormat::UShort2: return {2, GL_UNSIGNED_SHORT, false, true};
        case VertexFormat::UInt: return {1, GL_UNSIGNED_INT, false, true};
        case VertexFormat::Half2: return {2, GL_HALF_FLOAT, false, false};
        case VertexFormat::Half4: return {4, GL_HALF_FLOAT, false, false};
        case VertexFormat::Byte4Norm: return {4, GL_BYTE, true, false};
        case VertexFormat::Short2Norm: return {2, GL_SHORT, true, false};
        case VertexFormat::Short4Norm: return {4, GL_SHORT, true, false};
        case VertexFormat::UShort2Norm: return {2, GL_UNSIGNED_SHORT, true, false};
        case VertexFormat::UShort4Norm: return {4, GL_UNSIGNED_SHORT, true, false};
    }
    return {4, GL_FLOAT, false, false};
}
GLenum gl_compare(CompareOp op) noexcept {
    switch (op) {
        case CompareOp::Never: return GL_NEVER; case CompareOp::Less: return GL_LESS; case CompareOp::Equal: return GL_EQUAL; case CompareOp::LessEqual: return GL_LEQUAL;
        case CompareOp::Greater: return GL_GREATER; case CompareOp::NotEqual: return GL_NOTEQUAL; case CompareOp::GreaterEqual: return GL_GEQUAL; case CompareOp::Always: return GL_ALWAYS;
    }
    return GL_ALWAYS;
}
GLenum gl_blend(BlendFactor f) noexcept {
    switch (f) {
        case BlendFactor::Zero: return GL_ZERO; case BlendFactor::One: return GL_ONE; case BlendFactor::SrcColor: return GL_SRC_COLOR; case BlendFactor::OneMinusSrcColor: return GL_ONE_MINUS_SRC_COLOR;
        case BlendFactor::SrcAlpha: return GL_SRC_ALPHA; case BlendFactor::OneMinusSrcAlpha: return GL_ONE_MINUS_SRC_ALPHA; case BlendFactor::DstColor: return GL_DST_COLOR;
        case BlendFactor::OneMinusDstColor: return GL_ONE_MINUS_DST_COLOR; case BlendFactor::DstAlpha: return GL_DST_ALPHA; case BlendFactor::OneMinusDstAlpha: return GL_ONE_MINUS_DST_ALPHA;
    }
    return GL_ONE;
}
GLenum gl_blend_op(BlendOp op) noexcept {
    switch (op) {
        case BlendOp::Add: return GL_FUNC_ADD; case BlendOp::Subtract: return GL_FUNC_SUBTRACT; case BlendOp::ReverseSubtract: return GL_FUNC_REVERSE_SUBTRACT;
        case BlendOp::Min: return GL_MIN; case BlendOp::Max: return GL_MAX;
    }
    return GL_FUNC_ADD;
}
GLenum gl_stencil(StencilOp op) noexcept {
    switch (op) {
        case StencilOp::Keep: return GL_KEEP; case StencilOp::Zero: return GL_ZERO; case StencilOp::Replace: return GL_REPLACE; case StencilOp::IncClamp: return GL_INCR;
        case StencilOp::DecClamp: return GL_DECR; case StencilOp::Invert: return GL_INVERT; case StencilOp::IncWrap: return GL_INCR_WRAP; case StencilOp::DecWrap: return GL_DECR_WRAP;
    }
    return GL_KEEP;
}
GLenum gl_topology(PrimitiveTopology t) noexcept {
    switch (t) {
        case PrimitiveTopology::TriangleList: return GL_TRIANGLES; case PrimitiveTopology::TriangleStrip: return GL_TRIANGLE_STRIP;
        case PrimitiveTopology::LineList: return GL_LINES; case PrimitiveTopology::PointList: return GL_POINTS;
    }
    return GL_TRIANGLES;
}
GLint gl_address(AddressMode m, bool mirror_clamp) noexcept {
    switch (m) {
        case AddressMode::Repeat: return static_cast<GLint>(GL_REPEAT);
        case AddressMode::MirrorRepeat: return static_cast<GLint>(GL_MIRRORED_REPEAT);
        case AddressMode::ClampToEdge: return static_cast<GLint>(GL_CLAMP_TO_EDGE);
        case AddressMode::ClampToBorder: return static_cast<GLint>(GL_CLAMP_TO_EDGE);
        case AddressMode::MirrorOnce: return static_cast<GLint>(mirror_clamp ? GL_MIRROR_CLAMP_TO_EDGE_EXT : GL_MIRRORED_REPEAT);
    }
    return static_cast<GLint>(GL_REPEAT);
}
GLenum texture_target(const TextureDesc& d) noexcept {
    switch (d.type) {
        case TextureType::Texture2D: return GL_TEXTURE_2D; case TextureType::Texture2DArray: return GL_TEXTURE_2D_ARRAY;
        case TextureType::Texture3D: return GL_TEXTURE_3D; case TextureType::TextureCube: return GL_TEXTURE_CUBE_MAP;
    }
    return GL_TEXTURE_2D;
}
std::uint32_t slot_type(const TextureDesc& d) noexcept {
    switch (d.type) {
        case TextureType::Texture2D: return kSlots2D; case TextureType::TextureCube: return kSlotsCube;
        case TextureType::Texture2DArray: return kSlotsArray; case TextureType::Texture3D: return kSlots3D;
    }
    return kSlots2D;
}
constexpr GLenum kSlotTargets[kSlotTypes] = {GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_2D_ARRAY, GL_TEXTURE_3D};
std::uint32_t target_type(GLenum target) noexcept {
    for (std::uint32_t t = 0; t < kSlotTypes; ++t) if (kSlotTargets[t] == target) return t;
    return kSlots2D;
}
GLint as_int(std::uint64_t v) noexcept { return static_cast<GLint>(v); }
GLsizei as_size(std::uint64_t v) noexcept { return static_cast<GLsizei>(v); }
GLintptr as_ptr(std::uint64_t v) noexcept { return static_cast<GLintptr>(v); }
const void* offset_ptr(std::uint64_t v) noexcept { return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(v)); }
void* pack_ptr(std::uint64_t v) noexcept { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(v)); }
std::uint64_t hash_text(std::string_view text) noexcept { return core::fnv1a64(text); }
std::uint32_t varying_bytes(GLenum type) noexcept {
    switch (type) {
        case GL_FLOAT: case GL_INT: case GL_UNSIGNED_INT: return 4;
        case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_UNSIGNED_INT_VEC2: return 8;
        case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_UNSIGNED_INT_VEC3: return 12;
        case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_UNSIGNED_INT_VEC4: return 16;
        default: return 0;
    }
}
// What a format does on the device, by class and extension.
struct FormatCaps { bool sampled = false, linear = false, render = false, storage = false, storage_read = false; };

void debug_message(GLenum, GLenum type, GLuint, GLenum severity, GLsizei, const GLchar* message, const void*) {
    if (type != GL_DEBUG_TYPE_ERROR_KHR && severity != GL_DEBUG_SEVERITY_HIGH_KHR) return;
    g_gl_messages.fetch_add(1, std::memory_order_relaxed);
    core::emit(core::Severity::Error, "rhi", std::string("OpenGL ES: ") + (message != nullptr ? message : ""));
}

constexpr char kArchiveMagic[8] = {'S', 'F', 'G', 'L', 'P', 'B', '0', '1'};
constexpr std::string_view kCaptureFragment = "#version 300 es\nvoid main() {}\n";
constexpr std::string_view kCaptureBody = "void main() {}\n";
constexpr char kIndexedProbe[] = "precision highp float;\nuniform highp sampler2D s[2];\nuniform uint i;\nout vec4 o;\nvoid main() { o = texture(s[min(i, 1u)], vec2(0.0)); }\n";
constexpr char kClosedWhileLinking[] = "the device closed while the program linked";
constexpr char kLostWhileLinking[] = "the GL context was lost while the program linked";
constexpr GLuint64 kLinkFenceWaitNs = 100000000u;  // one wait of a worker's completion fence: 100 ms

}  // namespace

GlesShader::GlesShader(const ShaderDesc& desc) : stage_(desc.stage), hash_(desc.code_hash), name_(desc.name), bindings_(desc.bindings.begin(), desc.bindings.end()) {
    label_ = name_.empty() ? std::string("(unnamed)") : name_;
    if (!desc.entry.empty() && desc.entry != "main") label_ += " " + std::string(desc.entry);
    text_.assign(reinterpret_cast<const char*>(desc.code.data()), desc.code.size());
    while (!text_.empty() && text_.back() == '\0') text_.pop_back();
    if (hash_ == 0) hash_ = hash_text(text_);
    for (const ShaderBinding& b : desc.bindings) names_.emplace_back(b.name);
    for (std::size_t i = 0; i < bindings_.size(); ++i) bindings_[i].name = names_[i];
}

// jage-gl's side: the context, the function tables and every GL object, touched on that thread only.
struct GlesDevice::Impl {
    explicit Impl(GlesDevice& d) : dev(d) {}
    GlesDevice& dev;
    std::unique_ptr<GlContext> ctx;
    Gl30 gl;
    Gl31 gl31;
    GlExt ext;
    platform::ThreadHandle thread;
    GlContextDesc context_desc;  // what the thread makes its context from
    std::thread::id thread_id;
    mutable std::mutex mutex;
    std::condition_variable cv, done_cv;
    std::deque<std::function<void()>> tasks;
    bool stop = false, started = false, start_ok = false;
    std::string start_error, lost;
    std::atomic<bool> dead{false};

    struct Readback { GlBuffer* buffer; std::uint64_t offset, size; };
    struct Counted { int queue = 0; std::uint64_t value = 0, frame = 0; BindingCounts total; std::vector<PassBindingCounts> passes; };
    struct Pending { GLsync fence; int queue; std::uint64_t value; std::vector<Readback> readbacks; Counted counted; };
    std::deque<Pending> pending;
    std::uint64_t submits = 0;

    // capabilities read at start
    std::uint32_t major = 3, minor = 0;               // the class's version: the gl30 class runs 3.0 on any driver
    std::uint32_t driver_major = 3, driver_minor = 0; // what the context reports
    std::string_view head = shaders::kIndexedHead310;  // the head a gl32 device's driver compiles: kIndexedHead320 on 3.2 drivers
    DeviceClass list_cap = DeviceClass::None;          // the engine driver list's GL cap for this driver, None without one
    std::string cap_row;                               // the row that set it, with its reason and source
    bool cap_lifted = false;                           // JAGE_GLES_IGNORE_CLASS_CAP=1 lets a named class above the cap through
    std::string capture_fragment{kCaptureFragment};    // a capture program's fragment stage, of the device's version
    std::uint64_t capture_hash = 0, program_seed = 0;  // program_seed: the class name, and the head on gl32
    mutable std::mutex failure_mutex;
    std::string first_failure;                         // under failure_mutex: the first program of a gl32 device that did not link from text
    std::unordered_set<std::string> extensions;
    std::array<FormatCaps, static_cast<std::size_t>(Format::Count)> formats{};
    GLint ubo_align = 256, max_units = 16, combined_units = 32, max_samples = 4;
    std::uint32_t enabled_attribs = 0;  // the shared vertex array's enabled arrays, across lists
    bool timer = false, debug = false, mirror_clamp = false, anisotropy = false, float_linear = false;
    GLint binary_formats = 0;
    std::atomic<bool> binaries_on{false};  // a format and Capabilities::program_binaries after the off rows; set at the first link
    bool binaries_decided = false;
    std::uint64_t driver_hash = 0;

    // GL objects of the device itself
    GLuint vao = 0, stream = 0, read_fbo = 0, draw_fbo = 0, pack = 0, linear_clamp = 0, nearest_clamp = 0;
    std::uint32_t pack_rows = 0, pack_used = 0;
    static constexpr std::uint32_t kPackRing = 3;  // one pack per submit in flight, the frames' depth and one more
    std::vector<GlBuffer*> submit_packed;  // the storage buffers this submit's draws read through the pack, from the recordings
    bool submit_prepacked = false;         // they were packed at the submit's first draw that reads the pack
    bool pack_bound = false;               // a draw of this submit bound the pack: a write now makes the driver copy it
    std::atomic<std::uint64_t> pack_writes{0}, pack_writes_late{0};
    // why a ring texture rewrites: copies updated in place, older copies the log did not reach, resets of a full texture, new larger textures; and framebuffer binds
    std::atomic<std::uint64_t> pack_in_place{0}, pack_log_misses{0}, pack_resets{0}, pack_grows{0}, fb_binds{0};
    // the framebuffers bound to the draw and read targets: a bind that changes neither is left out, a switch makes the driver flush the tiles
    GLuint bound_draw_fb = 0xFFFFFFFFu, bound_read_fb = 0xFFFFFFFFu;
    void fb_bind(GLenum target, GLuint name) {
        const bool draw = target != GL_READ_FRAMEBUFFER, read = target != GL_DRAW_FRAMEBUFFER;
        if ((!draw || bound_draw_fb == name) && (!read || bound_read_fb == name)) return;
        fb_binds.fetch_add(1, std::memory_order_relaxed);
        gl.glBindFramebuffer(target, name);
        if (draw) bound_draw_fb = name;
        if (read) bound_read_fb = name;
    }
    void forget_fb() { bound_draw_fb = bound_read_fb = 0xFFFFFFFFu; }
    template <class Surface> bool make_current_fb(Surface surface) {
        forget_fb();
        return ctx->make_current(surface);
    }
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> late_by_buffer;  // GL thread only: pack writes and bytes per buffer name
    GLuint pack_ring[kPackRing] = {};
    std::uint32_t pack_ring_rows[kPackRing] = {}, pack_slot = 0;
    std::uint32_t pack_ring_used[kPackRing] = {};  // each ring texture keeps what it packed: an unchanged buffer is found there again
    std::uint64_t stream_cap = 0, stream_used = 0;
    GLuint white[kSlotTypes] = {};
    struct Fbo { GLuint name; std::vector<GLuint> textures; };
    std::unordered_map<std::string, Fbo> fbos;
    std::unordered_map<std::uint64_t, GLuint> shaders;
    std::unordered_map<std::uint64_t, std::shared_ptr<GlProgram>> programs;
    static constexpr std::uint32_t kOwnBinary = 0xFFFFFFFFu;
    using Bytes = std::shared_ptr<const std::vector<std::uint8_t>>;  // shared with a link job and a flush's snapshot
    struct Binary { GLenum format; Bytes bytes; std::uint32_t archive = kOwnBinary; };  // archive: add_loaded_archive's index of the file it came from
    std::unordered_map<std::uint64_t, Binary> binaries;
    std::unordered_set<std::uint64_t> own_keys;  // programs this device linked from text: its archive's key list
    std::string archive_name;                     // pipelines-<pid>-<n>, chosen at the first flush; under flush_mutex
    std::mutex flush_mutex;                       // a whole pipeline_cache_flush: two never write at once
    bool binaries_dirty = false, parallel = false;  // parallel: KHR_parallel_shader_compile, links are polled
    // A program's link in flight: `waiters` run on jage-gl once it links or fails; `lookup`: from the cache or a stored binary.
    using LinkDone = std::function<void(const std::shared_ptr<GlProgram>&, const std::string&, bool lookup)>;
    struct Linking {
        std::uint64_t key = 0;
        GLuint program = 0;
        const GlesShader* vs = nullptr;
        const GlesShader* fs = nullptr;
        std::vector<std::string> capture;
        bool compute = false, from_binary = false;
        std::uint32_t archive = kOwnBinary;  // from_binary: where the binary came from
        GLuint stages[2] = {0, 0};
        std::vector<LinkDone> waiters;
        std::int64_t started_ns = 0;  // when the link began, for its latency
        bool needed = true;           // asked outside UncountedCompiles: the lane a frame waits for, else the replay's
        // the program's split for its line: stage text bytes, compile times (-1 from the cache), link, binary retrieval and adoption
        std::size_t text_bytes[2] = {0, 0}, binary_bytes = 0;
        std::int64_t compile_ns[2] = {-1, -1}, link_ns = 0, binary_ns = 0, adopt_ns = 0;
    };
    std::vector<Linking> linking;
    struct PackKey { const GlBuffer* buffer; std::uint64_t version, offset; bool operator==(const PackKey&) const = default; };
    struct PackHash { std::size_t operator()(const PackKey& k) const noexcept { const std::uint64_t mix = (k.version * 1315423911u) ^ (k.offset << 7); return std::hash<const void*>()(k.buffer) ^ static_cast<std::size_t>(mix ^ (mix >> 32)); } };
    std::unordered_map<PackKey, std::uint32_t, PackHash> packed;  // the first texel of a storage buffer's version in the current pack texture
    std::unordered_map<PackKey, std::uint32_t, PackHash> packed_ring[kPackRing];  // the other ring textures' entries
    std::unordered_map<const GlBuffer*, std::pair<std::uint32_t, std::uint64_t>> stale;  // this ring texture's older copies: first texel and version
    std::atomic<std::uint64_t> linked{0}, from_binary{0}, refused{0}, record_bytes{0};
    std::atomic<std::uint64_t> capture_relinked{0};  // stored binaries refused because the driver lost their captured outputs
    // the links' cost on the GL thread: the compile and link calls, the status, plan and binary after them; and each link's latency
    std::atomic<std::int64_t> link_call_ns{0}, link_finish_ns{0}, link_binary_ns{0}, link_latency_ns{0}, link_latency_max_ns{0};
    std::atomic<std::int64_t> link_compile_ns{0}, link_link_ns{0}, link_adopt_ns{0};  // the split of GlesStats
    std::atomic<std::uint64_t> links_timed{0};
    std::atomic<std::uint64_t> link_text_bytes{0}, link_binary_bytes{0};  // over the programs linked from text
    // jage-gl only: the slowest adopted programs by their split's sum, each with its line; JAGE_GLES_LINK_LOG=1 emits every line instead
    static constexpr std::size_t kSlowestLinks = 8;
    std::vector<std::pair<std::int64_t, std::string>> slowest_links;
    bool link_log = false;

    // ---- link workers: contexts of the share group on their own threads (manual 08, "OpenGL ES device", link workers) ----
    struct LinkJob {
        std::uint64_t key = 0;
        const GlesShader* vs = nullptr;
        const GlesShader* fs = nullptr;
        std::vector<std::string> capture;
        bool compute = false, needed = true;
        std::int64_t queued_ns = 0;
        GLenum binary_format = 0;
        std::uint32_t archive = kOwnBinary;
        Bytes binary;  // the stored binary, null to link from text
    };
    enum class LinkOutcome : std::uint8_t { Linked, Failed, Closing, Lost };
    struct LinkResult {
        std::uint64_t key = 0;
        GLuint program = 0;  // 0 unless linked
        LinkOutcome outcome = LinkOutcome::Failed;
        std::string error;
        bool from_binary = false, refused = false, lost_capture = false, needed = true;
        bool form_failed = false;  // the text did not link: error names the program and the driver's log
        std::uint32_t archive = kOwnBinary;
        GLenum binary_format = 0;
        Bytes binary;  // retrieved after a link from text
        std::int64_t compile_ns[2] = {-1, -1}, link_ns = 0, binary_ns = 0;
    };
    struct Worker {
        Impl* owner = nullptr;
        std::uint32_t index = 0;  // 0 jage-gl-need, 1 jage-gl-link
        std::unique_ptr<GlWorkerContext> context;  // made and destroyed on jage-gl
        platform::ThreadHandle thread{};
        std::unordered_map<std::uint64_t, GLuint> shaders;  // the worker thread's own shader objects
        bool reported = false, ok = false;  // the start handshake, under lanes_mutex
        std::string error;
        void run();
    };
    std::mutex lanes_mutex;
    std::condition_variable lanes_cv;
    std::deque<std::unique_ptr<LinkJob>> needed_lane, replay_lane;  // under lanes_mutex
    std::uint32_t workers_alive = 0;                                // under lanes_mutex: workers in their loop
    std::atomic<bool> lanes_stop{false}, retiring{false};           // written under lanes_mutex
    std::vector<std::unique_ptr<Worker>> workers;                   // jage-gl; the destructor joins them
    bool workers_started = false, handover_warned = false;          // jage-gl
    std::unordered_map<std::uint64_t, Linking> at_workers;          // jage-gl: links handed to the workers, with their waiters
    // fault switches read before the workers start
    std::int64_t link_delay_ms = 0;
    bool handover_fails = false;
    std::atomic<std::uint32_t> link_workers{0};
    std::atomic<std::uint32_t> link_jobs_queued{0}, link_jobs_held{0};  // jobs in the lanes now, jobs a worker is inside now
    std::atomic<std::uint64_t> links_on_workers{0}, links_inline{0}, links_needed{0}, handovers_refused{0};
    std::atomic<std::int64_t> link_wait_ns{0}, link_needed_wait_max_ns{0}, link_worker_start_ns{0};
    std::atomic<std::uint64_t> timestamps_resolved{0}, timestamps_disjoint{0}, timestamps_unavailable{0};  // resolve_timestamps calls by their outcome
    std::atomic<bool> force_disjoint{false};
    // binding counts: the submission replaying now, the completed ones (newest last) and the submissions each device frame made
    Counted counting;
    int counting_pass = -1;
    mutable std::mutex counts_mutex;
    std::deque<Counted> counted;
    std::unordered_map<std::uint64_t, std::uint32_t> frame_submits;
    GLint max_vertex_blocks = 12, max_fragment_blocks = 12;
    // set_table_sampler by table index, with the table entry it was set for: a reused index or a destroyed sampler falls back
    struct TableSampler { SamplerHandle sampler; std::uint64_t entry = 0; };
    std::mutex table_sampler_mutex;  // table_samplers, and each table entry read against it
    std::unordered_map<std::uint32_t, TableSampler> table_samplers;
    GLuint capture_fbo = 0, capture_rb = 0;

    // ---- the binding shadow: what GL holds on each draw unit, so a draw calls GL only for what differs (manual 08, "Binding shadow") ----
    struct UnitState { std::array<GLuint, kSlotTypes> texture{}; GLuint sampler = 0; };
    static constexpr GLuint kUnknown = 0xFFFFFFFFu;
    std::vector<UnitState> unit_state;  // draw units: every unit below the scratch unit
    GLuint active_unit = kUnknown, current_program = kUnknown;
    std::shared_ptr<const GlProgram> last_program;  // the program of the last draw, for bound_units
    // the slot map and record map as written into this submit's stream, valid until the stream is orphaned
    std::array<std::uint32_t, kSlotMapEntries> written_slot_map{};
    std::array<RecordMapEntry, kMaxParameterBuffers> written_record_map{};
    bool slot_map_written = false, record_map_written = false;
    std::uint64_t pack_generation = 1, written_pack_generation = 0, orphans = 0;
    std::uint64_t uses_serial = 0;
    std::atomic<std::uint64_t> table_sampler_generation{1};
    // the units and slot map of the last placement, and what they were derived from
    struct PlacementKey {
        std::uint64_t uses = 0, table = 0, samplers = 0;
        std::uint32_t window = kUnknown;
        std::array<std::uint32_t, kSlotTypes> base{}, count{};
        bool operator==(const PlacementKey&) const = default;
    };
    struct Placed { std::uint32_t unit, type; GLuint texture, sampler; };
    PlacementKey placed_key;
    bool placed_valid = false;
    std::vector<Placed> placed;
    std::array<std::uint32_t, kSlotTypes> placed_count{};  // per slot type: the units the placement took
    std::array<std::uint32_t, kSlotMapEntries> placed_map{};
    void tally(std::uint64_t BindingCounts::*field) {
        ++(counting.total.*field);
        if (counting_pass >= 0) ++(counting.passes[static_cast<std::size_t>(counting_pass)].counts.*field);
    }
    void activate(GLuint unit) {
        if (active_unit == unit) return;
        gl.glActiveTexture(GL_TEXTURE0 + unit);
        active_unit = unit;
    }
    // A draw unit's texture of the slot type `type` (its GL target) and its sampler, each bound only when it differs.
    void bind_unit(std::uint32_t unit, std::uint32_t type, GLuint texture, GLuint sampler) {
        if (unit >= unit_state.size()) return;
        UnitState& u = unit_state[unit];
        if (u.texture[type] != texture) {
            activate(unit);
            gl.glBindTexture(kSlotTargets[type], texture);
            u.texture[type] = texture;
            tally(&BindingCounts::unit_binds);
        }
        if (u.sampler != sampler) {
            gl.glBindSampler(unit, sampler);
            u.sampler = sampler;
            tally(&BindingCounts::sampler_binds);
        }
    }
    void use_program(GLuint program) {
        if (current_program == program) return;
        gl.glUseProgram(program);
        current_program = program;
        tally(&BindingCounts::program_binds);
    }
    // glDeleteTextures and glDeleteSamplers unbind the name from every unit: the shadow follows, as GL may hand the name out again at once
    void forget_texture(GLuint name) {
        if (name == 0) return;
        for (UnitState& u : unit_state)
            for (GLuint& t : u.texture) if (t == name) t = 0;
        placed_valid = false;
    }
    void forget_sampler(GLuint name) {
        if (name == 0) return;
        for (UnitState& u : unit_state) if (u.sampler == name) u.sampler = 0;
        placed_valid = false;
    }
    void forget_stream() { slot_map_written = record_map_written = false; }

    // ---- replay ----
    struct ReplayState {
        const GlPipeline* pipeline = nullptr;
        std::vector<std::string_view> markers;  // the open markers of the list: a pass without a name counts under the innermost
        bool state_dirty = true, attribs_dirty = true;
        std::int64_t attrib_base = 0;
        const RenderPassDesc* pass = nullptr;
        GLuint fbo = 0;
        std::uint32_t pass_w = 0, pass_h = 0;
        struct Bound {
            GlBuffer* buffer = nullptr;
            std::uint64_t offset = 0;
            std::uint64_t record_bytes() const {
                const auto bytes = buffer->desc.size;
                return bytes > kMaxRecordRows * kRecordRowBytes ? bytes : bytes - std::min(offset, bytes);
            }
        };
        std::array<Bound, kVertexBuffers> vbs{};
        GlBuffer* index = nullptr;
        GLenum index_type = GL_UNSIGNED_INT;
        std::uint64_t index_offset = 0;
        std::vector<std::uint8_t> push;
        std::array<Bound, kParameterSlotLimit> constants{}, storage{};
        struct Tex { std::uint32_t slot; GlTexture* texture; TextureRange range; BindingKind kind; };
        std::vector<Tex> textures;
        std::uint32_t window = 0;
        std::vector<GlTexture*> uses;
        std::uint64_t uses_version = 0;  // raised with every change of `uses`: part of the placement's key
        std::uint8_t stencil_ref = 0;
        std::vector<Readback>* readbacks = nullptr;
    };
    void replay_submit(const std::vector<std::shared_ptr<const GlesRecording>>& lists, int queue, std::uint64_t value, std::uint64_t frame);
    void replay(const GlesRecording& l, ReplayState& r);
    void collect_packed(const std::vector<std::shared_ptr<const GlesRecording>>& lists);
    void apply_state(ReplayState& r);
    bool bind_resources(ReplayState& r, bool compute);
    void apply_attribs(ReplayState& r, std::span<const ReplayState::Bound> buffers, std::int64_t base_vertex);
    GLuint sampler_for(const GlTexture& t, std::uint32_t index);
    void set_levels(GlTexture& t, std::uint32_t mip, std::uint32_t mips);
    void begin_pass(ReplayState& r, const RenderPassDesc& desc);
    void end_pass(ReplayState& r);
    void stamp(GlQueryPool* p, std::uint32_t index);
    void draw_shadowed(ReplayState& r, const Cmd& c, bool indexed);
    void copy_texture_to_buffer(ReplayState& r, const Cmd& c);
    // clear_at_creation: the textures the next flush clears as one batch, taken on any thread
    std::mutex clears_mutex;
    std::vector<TextureHandle> clears;
    void clear_new(const std::vector<TextureHandle>& taken);

    // ---- the thread ----
    bool on_thread() const noexcept { return std::this_thread::get_id() == thread_id; }
    void post(std::function<void()> task) {
        {
            std::lock_guard lock(mutex);
            tasks.push_back(std::move(task));
        }
        cv.notify_one();
    }
    void run(const std::function<void()>& task) {
        if (on_thread()) { task(); return; }
        struct Sync { std::mutex m; std::condition_variable c; bool done = false; } sync;
        post([&] {
            task();
            std::lock_guard lock(sync.m);
            sync.done = true;
            sync.c.notify_one();
        });
        std::unique_lock lock(sync.m);
        sync.c.wait(lock, [&] { return sync.done; });
    }
    void loop(const GlContextDesc& cdesc) {
        platform::set_current_thread_name("jage-gl");
        const bool ok = open(cdesc);
        // a context is released on the thread it is current on, else the driver keeps it
        if (!ok) ctx.reset();
        {
            std::lock_guard lock(mutex);
            started = true;
            start_ok = ok;
        }
        done_cv.notify_all();
        if (!ok) return;
        for (;;) {
            std::function<void()> task;
            bool idle_poll = false;
            {
                std::unique_lock lock(mutex);
                if (tasks.empty() && !stop) {
                    if (pending.empty() && linking.empty()) cv.wait(lock, [&] { return stop || !tasks.empty(); });
                    else idle_poll = true;
                }
                if (!idle_poll) {
                    if (tasks.empty()) break;
                    task = std::move(tasks.front());
                    tasks.pop_front();
                }
            }
            if (idle_poll) {
                poll_links();
                if (!pending.empty()) poll(true);
                else if (!linking.empty()) {
                    std::unique_lock lock(mutex);
                    cv.wait_for(lock, std::chrono::milliseconds(1), [&] { return stop || !tasks.empty(); });
                }
                continue;
            }
            task();
            poll(false);
            poll_links();
        }
        for (Linking& l : linking) finish_link(l, true);
        linking.clear();
        while (!pending.empty()) poll(true);
        close();
    }
    void poll(bool block) {
        while (!pending.empty()) {
            Pending& p = pending.front();
            const GLenum r = gl.glClientWaitSync(p.fence, GL_SYNC_FLUSH_COMMANDS_BIT, block ? 1000000u : 0u);
            if (r == GL_TIMEOUT_EXPIRED) return;
            complete(p);
            pending.pop_front();
            block = false;
        }
    }
    void complete(Pending& p) {
        for (const Readback& r : p.readbacks) {
            gl.glBindBuffer(GL_COPY_READ_BUFFER, r.buffer->name);
            if (void* src = gl.glMapBufferRange(GL_COPY_READ_BUFFER, as_ptr(r.offset), as_ptr(r.size), GL_MAP_READ_BIT)) {
                std::memcpy(r.buffer->shadow.data() + r.offset, src, static_cast<std::size_t>(r.size));
                gl.glUnmapBuffer(GL_COPY_READ_BUFFER);
            }
        }
        gl.glDeleteSync(p.fence);
        {
            std::lock_guard lock(counts_mutex);
            counted.push_back(std::move(p.counted));
            while (counted.size() > 64) counted.pop_front();
        }
        {
            std::lock_guard lock(mutex);
            dev.completed_[p.queue].store(p.value, std::memory_order_release);
        }
        done_cv.notify_all();
    }
    // On jage-gl: the device is lost; the links still in a lane are answered, a worker inside a job ends it as a loss.
    void note_lost(std::string why) {
        {
            std::lock_guard lock(mutex);
            if (lost.empty()) lost = std::move(why);
        }
        dead.store(true, std::memory_order_release);
        done_cv.notify_all();
        for (const std::unique_ptr<LinkJob>& job : take_lanes()) answer_queued(job->key, kLostWhileLinking);
    }

    // ---- start and end ----
    bool open(const GlContextDesc& cdesc) {
        ctx = GlContext::create(cdesc, start_error);
        if (ctx == nullptr) return false;
        const auto loader = [](const char* name, void* user) -> void* { return static_cast<GlContext*>(user)->proc(name); };
        const char* missing = nullptr;
        if (!load(gl, loader, ctx.get(), missing)) { start_error = std::string("the OpenGL ES library lacks ") + missing; return false; }
        const char* version = reinterpret_cast<const char*>(gl.glGetString(GL_VERSION));
        if (version == nullptr || std::sscanf(version, "OpenGL ES %u.%u", &major, &minor) != 2 || major < 3) {
            start_error = std::string("not an OpenGL ES 3 context: ") + (version != nullptr ? version : "no GL_VERSION");
            return false;
        }
        GLint n = 0;
        gl.glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n; ++i)
            if (const GLubyte* e = gl.glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i))) extensions.emplace(reinterpret_cast<const char*>(e));
        load(ext, loader, ctx.get());
        driver_major = major;
        driver_minor = minor;
        const DeviceClass named = dev.desc_.device_class;
        list_cap = driver_list_cap(cap_row);
        const bool above_cap = list_cap != DeviceClass::None && named != DeviceClass::None && static_cast<int>(named) < static_cast<int>(list_cap);
        std::string lift;
        cap_lifted = above_cap && platform::get_fault_switch("JAGE_GLES_IGNORE_CLASS_CAP", lift) && lift == "1";
        if (above_cap && !cap_lifted) {
            start_error = "the class " + std::string(device_class_name(named)) + " is capped at " + std::string(device_class_name(list_cap)) + " for this driver by the driver list (" + cap_row + ")";
            return false;
        }
        const bool want31 = named != DeviceClass::Gl30 && !(named == DeviceClass::None && list_cap == DeviceClass::Gl30);
        if (want31 && (major > 3 || minor >= 1)) {
            if (!load(gl31, loader, ctx.get(), missing)) { start_error = std::string("an OpenGL ES 3.1 driver without ") + missing; return false; }
            dev.es31_ = true;
        }
        if (!dev.es31_) { major = 3; minor = 0; }
        if (dev.desc_.device_class == DeviceClass::Gl31 && !dev.es31_) { start_error = "the class gl31 needs OpenGL ES 3.1; the driver has " + std::string(version); return false; }
        std::string probe_log;
        const bool skip = dev.desc_.facts_probe == FactsProbe::Minimal;
        probe_indexed(version, probe_log, skip);
        if (dev.desc_.device_class == DeviceClass::Gl32 && !dev.indexed_) {
            start_error = "the class gl32 needs OpenGL ES 3.2 or GL_EXT_gpu_shader5 and a driver that compiles an indexed sampler array; the driver has " + std::string(version);
            if (!probe_log.empty()) start_error += " (" + probe_log + ")";
            if (skip) start_error += "; the probe was skipped after a facts probe that died (manual 08, \"Start guard\")";
            return false;
        }
        const std::string_view class_name = dev.indexed_ ? "gl32" : dev.es31_ ? "gl31" : "gl30";
        program_seed = core::fnv1a64(class_name);
        if (dev.indexed_) {
            program_seed = core::hash_combine(program_seed, core::fnv1a64(head));
            capture_fragment = std::string(head) + std::string(kCaptureBody);
        }
        capture_hash = hash_text(capture_fragment);
        read_caps(version);
        make_objects();
        if (dev.validation_ && ext.glDebugMessageCallbackKHR != nullptr) {
            gl.glEnable(GL_DEBUG_OUTPUT_KHR);
            gl.glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS_KHR);
            ext.glDebugMessageCallbackKHR(debug_message, nullptr);
            g_gl_devices.fetch_add(1, std::memory_order_relaxed);
            debug = true;
        }
        return true;
    }
    bool has(std::string_view e) const { return extensions.contains(std::string(e)); }
    // The engine driver list's GL cap for this driver (manual 08, "Driver list"), judged on the facts read_caps reports.
    DeviceClass driver_list_cap(std::string& row) const {
        DeviceFacts f;
        f.gles = true;
        f.gl_version = static_cast<std::uint32_t>(driver_major * 10 + driver_minor);
        const char* vendor = reinterpret_cast<const char*>(gl.glGetString(GL_VENDOR));
        const char* renderer = reinterpret_cast<const char*>(gl.glGetString(GL_RENDERER));
        f.gl_vendor = vendor != nullptr ? vendor : "";
        f.gl_renderer = f.device_name = renderer != nullptr ? renderer : "OpenGL ES";
        fill_android_identity(f);
        return gles_class_cap(f, &row);
    }
    // The facts gpu_shader5 and indexed_samplers, the head and the class's form: a fragment stage that indexes a sampler array, compiled and deleted.
    void probe_indexed(const char* version, std::string& log, bool skip) {
        DeviceFacts& f = dev.facts_;
        f.gpu_shader5 = has("GL_EXT_gpu_shader5");
        f.probes_skipped = skip;
        const bool es32 = driver_major > 3 || driver_minor >= 2;
        const bool eligible = es32 || (driver_minor >= 1 && f.gpu_shader5);
        std::string asked;
        const bool stored_head = platform::get_fault_switch("JAGE_GLES_INDEXED_HEAD", asked) && asked == "310" && f.gpu_shader5;
        head = es32 && !stored_head ? shaders::kIndexedHead320 : shaders::kIndexedHead310;
        std::string result = skip ? "skipped" : "not run";
        std::int64_t ns = 0;
        if (eligible && !skip) {
            const std::int64_t from = platform::monotonic_ns();
            const GLuint sh = gl.glCreateShader(GL_FRAGMENT_SHADER);
            const GLchar* parts[2] = {head.data(), kIndexedProbe};
            const GLint lengths[2] = {static_cast<GLint>(head.size()), static_cast<GLint>(sizeof kIndexedProbe - 1)};
            gl.glShaderSource(sh, 2, parts, lengths);
            gl.glCompileShader(sh);
            GLint ok = 0;
            gl.glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            if (ok == 0) {
                GLint len = 0;
                gl.glGetShaderiv(sh, GL_INFO_LOG_LENGTH, &len);
                std::string text(static_cast<std::size_t>(std::max(len, 1)), '\0');
                gl.glGetShaderInfoLog(sh, len, nullptr, text.data());
                log = text.c_str();
            }
            gl.glDeleteShader(sh);
            ns = platform::monotonic_ns() - from;
            f.indexed_samplers = ok != 0;
            result = !f.indexed_samplers ? "refused" : head == shaders::kIndexedHead320 ? "compiled as #version 320 es" : "compiled as #version 310 es with the extension";
            if (!f.indexed_samplers)
                core::emit(core::Severity::Warning, "rhi", "OpenGL ES: the driver reports " + std::string(version) + " and does not compile an indexed sampler array (" + log + "); gl32 is not taken");
        }
        const bool capped = list_cap != DeviceClass::None && static_cast<int>(list_cap) > static_cast<int>(DeviceClass::Gl32);
        const DeviceClass named = dev.desc_.device_class;
        dev.indexed_ = f.indexed_samplers && ((named == DeviceClass::None && !capped) || named == DeviceClass::Gl32);
        if (f.indexed_samplers && capped && !(named == DeviceClass::Gl32 && cap_lifted))
            result = "capped at " + std::string(device_class_name(list_cap)) + " by the driver list (" + cap_row + "); the probe " + result;
        else if (f.indexed_samplers && capped)
            result += "; the driver list's cap at " + std::string(device_class_name(list_cap)) + " is lifted (JAGE_GLES_IGNORE_CLASS_CAP=1)";
        const char* renderer = reinterpret_cast<const char*>(gl.glGetString(GL_RENDERER));
        char ms[32];
        std::snprintf(ms, sizeof ms, "%.2f ms", static_cast<double>(ns) / 1e6);
        core::emit(core::Severity::Info, "rhi", "gles: " + std::string(renderer != nullptr ? renderer : "OpenGL ES") + ", " + version + "; GL_EXT_gpu_shader5 " + (f.gpu_shader5 ? "yes" : "no") +
                                                    "; indexed sampler arrays " + result + ", " + ms);
    }
    void read_caps(const char* version) {
        Capabilities& c = dev.caps_;
        c.backend = Backend::Gles;
        c.shader_code = dev.indexed_ ? ShaderCode::GlslEsIndexed : ShaderCode::GlslEs;
        const char* renderer = reinterpret_cast<const char*>(gl.glGetString(GL_RENDERER));
        const char* vendor = reinterpret_cast<const char*>(gl.glGetString(GL_VENDOR));
        c.device_name = renderer != nullptr ? renderer : "OpenGL ES";
        c.driver_version = version != nullptr ? version : "";
        c.software = c.device_name.find("llvmpipe") != std::string::npos || c.device_name.find("SwiftShader") != std::string::npos || c.device_name.find("softpipe") != std::string::npos;
        driver_hash = core::hash_combine(core::hash_combine(core::fnv1a64(vendor != nullptr ? vendor : ""), core::fnv1a64(c.device_name)), core::fnv1a64(version));
        c.indirect_draws = dev.es31_;
        c.texture_gather = dev.es31_;
        c.independent_blend = false;
        c.unified_memory = false;
        c.async_compute = false;
        c.frame_gpu_span = false;
        c.transient_attachments = false;
        c.draw_count = false;
        c.sampler_lod_bias = false;
        c.compute = dev.es31_;
        c.storage_textures = dev.es31_;
        c.fragment_storage_textures = false;
        GLint v = 0;
        gl.glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
        c.max_texture_size = static_cast<std::uint32_t>(std::max(v, 2048));
        GLint layers = 0;
        gl.glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &layers);
        c.max_texture_layers = static_cast<std::uint32_t>(std::max(layers, 256));
        gl.glGetIntegerv(GL_MAX_SAMPLES, &max_samples);
        c.sample_counts = 1u;
        for (std::uint32_t s = 2; s <= 8; s *= 2) if (static_cast<GLint>(s) <= max_samples) c.sample_counts |= s;
        c.sample_counts = target_sample_counts(dev.desc_.target_limits, c.sample_counts) & (c.sample_counts | 1u);
        gl.glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align);
        ubo_align = std::max(ubo_align, 16);
        gl.glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &max_units);
        gl.glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &combined_units);
        gl.glGetIntegerv(GL_MAX_VERTEX_UNIFORM_BLOCKS, &max_vertex_blocks);
        gl.glGetIntegerv(GL_MAX_FRAGMENT_UNIFORM_BLOCKS, &max_fragment_blocks);
        unit_state.assign(static_cast<std::size_t>(std::max(combined_units - 1, 0)), UnitState{});
        if (dev.es31_) {
            GLint alignment = 0;
            GLint64 block = 0;
            gl.glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment);
            gl.glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &block);
            c.storage_offset_alignment = static_cast<std::uint64_t>(std::max(alignment, 16));
            c.max_storage_range = std::min(static_cast<std::uint64_t>(block), c.max_texture_size * kRecordRowBytes);
            GLint inv = 0, shared = 0, ssbos = 0, imgs = 0;
            gl.glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &inv);
            gl.glGetIntegerv(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE, &shared);
            gl.glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &ssbos);
            gl.glGetIntegerv(GL_MAX_COMPUTE_IMAGE_UNIFORMS, &imgs);
            c.max_compute_invocations = static_cast<std::uint32_t>(std::max(inv, 0));
            c.max_compute_shared_bytes = static_cast<std::uint32_t>(std::max(shared, 0));
            c.max_compute_storage_blocks = static_cast<std::uint32_t>(std::max(ssbos, 0));
            c.max_compute_image_uniforms = static_cast<std::uint32_t>(std::max(imgs, 0));
        } else {
            c.storage_offset_alignment = kRecordTexelBytes;
            c.max_storage_range = kMaxRecordRows * kRecordRowBytes;
            c.max_compute_invocations = 0;
            c.max_compute_shared_bytes = 0;
            c.max_compute_storage_blocks = 0;
            c.max_compute_image_uniforms = 0;
        }
        parallel = has("GL_KHR_parallel_shader_compile");
        // the driver's own compiler threads: their count is the driver's choice unless asked for, and some drivers choose none
        if (parallel && ext.glMaxShaderCompilerThreadsKHR != nullptr) ext.glMaxShaderCompilerThreadsKHR(0xFFFFFFFFu);
        std::string log_switch;
        link_log = platform::get_fault_switch("JAGE_GLES_LINK_LOG", log_switch) && log_switch == "1";
        timer = has("GL_EXT_disjoint_timer_query") && ext.glQueryCounterEXT != nullptr && ext.glGetQueryObjectui64vEXT != nullptr;
        c.timestamps = timer;
        c.timestamp_period_ns = 1.0;
        gl.glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &binary_formats);
        c.program_binaries = binary_formats > 0;
        c.link_worker = true;  // a permission; a driver-list off row clears it, the workers start at the first link
        mirror_clamp = has("GL_EXT_texture_mirror_clamp_to_edge");
        anisotropy = has("GL_EXT_texture_filter_anisotropic");
        float_linear = has("GL_OES_texture_float_linear");
        const bool es32 = major > 3 || minor >= 2;
        const bool cbf = es32 || has("GL_EXT_color_buffer_float");
        const bool cbh = cbf || has("GL_EXT_color_buffer_half_float");
        const bool norm16 = has("GL_EXT_texture_norm16");
        const bool astc = has("GL_KHR_texture_compression_astc_ldr");
        GLint listed_count = 0;
        gl.glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &listed_count);
        std::vector<GLint> listed(static_cast<std::size_t>(std::max(listed_count, 0)));
        if (!listed.empty()) gl.glGetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, listed.data());
        const auto driver_lists = [&](GLenum internal) { return std::find(listed.begin(), listed.end(), static_cast<GLint>(internal)) != listed.end(); };
        for (std::size_t i = 1; i < formats.size(); ++i) {
            const Format f = static_cast<Format>(i);
            FormatCaps& fc = formats[i];
            const GlFormat g = gl_format(f);
            if (g.internal == 0) continue;
            fc.sampled = true;
            fc.linear = !format_is_integer(f) && !format_is_depth(f);
            if (format_info(f).compressed) {
                // ETC2 and EAC are core in ES 3.0 and ASTC LDR is an extension; either one samples only where the driver lists it
                fc.sampled = fc.linear = driver_lists(g.internal) && (!format_is_astc(f) || astc);
                continue;
            }
            switch (f) {
                case Format::R16Float: case Format::RG16Float: case Format::RGBA16Float: fc.render = cbh; break;
                case Format::R32Float: case Format::RG32Float: case Format::RGBA32Float: fc.render = cbf; fc.linear = float_linear; break;
                case Format::RG11B10Float: fc.render = cbf; break;
                case Format::R16Unorm: case Format::RG16Unorm: case Format::RGBA16Unorm: fc.sampled = norm16; fc.linear = norm16; fc.render = norm16; break;
                default: fc.render = true; break;
            }
            if (dev.es31_) {
                switch (f) {
                    case Format::RGBA32Float: case Format::RGBA16Float: case Format::RGBA8Unorm: case Format::RGBA32Uint: case Format::RGBA8Uint: fc.storage = true; break;
                    case Format::R32Float: case Format::R32Uint: fc.storage = true; fc.storage_read = true; break;
                    default: break;
                }
            }
        }
        if (astc && !driver_lists(GL_COMPRESSED_RGBA_ASTC_6x6_KHR))
            core::emit(core::Severity::Info, "rhi", "OpenGL ES: the driver has KHR_texture_compression_astc_ldr and lists no ASTC format in GL_COMPRESSED_TEXTURE_FORMATS: ASTC is not sampled");
        c.hdr_targets = formats[static_cast<std::size_t>(Format::RGBA16Float)].render;
        DeviceFacts& f = dev.facts_;
        f.gles = true;
        f.gl_version = static_cast<std::uint32_t>(driver_major * 10 + driver_minor);
        f.gl_vendor = vendor != nullptr ? vendor : "";
        f.gl_renderer = c.device_name;
        f.device_name = c.device_name;
        f.texture_units = static_cast<std::uint32_t>(std::max(max_units, 0));
        f.color_buffer_half_float = cbh;
        f.program_binaries = c.program_binaries;
    }
    void make_objects() {
        gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
        gl.glGenVertexArrays(1, &vao);
        gl.glBindVertexArray(vao);
        gl.glGenBuffers(1, &stream);
        gl.glGenFramebuffers(1, &read_fbo);
        gl.glGenFramebuffers(1, &draw_fbo);
        gl.glEnable(GL_SCISSOR_TEST);
        GLuint s[2];
        gl.glGenSamplers(2, s);
        linear_clamp = s[0];
        nearest_clamp = s[1];
        for (GLuint i = 0; i < 2; ++i) {
            const GLint filter = static_cast<GLint>(i == 0 ? GL_LINEAR : GL_NEAREST);
            gl.glSamplerParameteri(s[i], GL_TEXTURE_MIN_FILTER, i == 0 ? static_cast<GLint>(GL_LINEAR_MIPMAP_LINEAR) : static_cast<GLint>(GL_NEAREST_MIPMAP_NEAREST));
            gl.glSamplerParameteri(s[i], GL_TEXTURE_MAG_FILTER, filter);
            for (const GLenum w : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R}) gl.glSamplerParameteri(s[i], w, static_cast<GLint>(GL_CLAMP_TO_EDGE));
        }
        const std::uint8_t px[4 * 6] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
        gl.glGenTextures(kSlotTypes, white);
        for (std::uint32_t t = 0; t < kSlotTypes; ++t) {
            bind_scratch(kSlotTargets[t], white[t]);
            if (t == kSlotsArray || t == kSlots3D) {
                gl.glTexStorage3D(kSlotTargets[t], 1, GL_RGBA8, 1, 1, 1);
                gl.glTexSubImage3D(kSlotTargets[t], 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            } else {
                gl.glTexStorage2D(kSlotTargets[t], 1, GL_RGBA8, 1, 1);
                if (t == kSlotsCube)
                    for (GLenum face = 0; face < 6; ++face) gl.glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                else gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            }
        }
    }
    void close() {
        for (auto& [key, f] : fbos) gl.glDeleteFramebuffers(1, &f.name);
        forget_fb();
        fbos.clear();
        for (auto& [key, s] : shaders) gl.glDeleteShader(s);
        shaders.clear();
        for (auto& [key, p] : programs) gl.glDeleteProgram(p->name);
        programs.clear();
        gl.glDeleteTextures(kSlotTypes, white);
        pack_ring[pack_slot] = pack;
        for (GLuint& p : pack_ring)
            if (p != 0) gl.glDeleteTextures(1, &p);
        const GLuint samplers[2] = {linear_clamp, nearest_clamp};
        gl.glDeleteSamplers(2, samplers);
        const GLuint fb[2] = {read_fbo, draw_fbo};
        gl.glDeleteFramebuffers(2, fb);
        forget_fb();
        gl.glDeleteBuffers(1, &stream);
        gl.glDeleteVertexArrays(1, &vao);
        ctx.reset();
    }

    // ---- program binaries ----
    void decide_binaries() {
        binaries_decided = true;
        binaries_on.store(binary_formats > 0 && dev.caps_.program_binaries);
        if (binaries_on.load()) load_binaries();
    }
    void load_binaries() {
        std::uint32_t ignored = 0;
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, dev.cache_dir_, platform::EngineFolderOnly{});
        for (const PipelineArchiveEntry& f : list_pipeline_archives(dev.cache_dir_, ".bin", driver_hash, ignored)) {
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(platform::join(dev.cache_dir_, f.name), bytes)) continue;  // pruned by another process in between
            // replaced since its key list was read, no archive of this format or another driver's: left to the pruning
            if (!pipeline_archive_matches(f, bytes) || bytes.size() < 20 || std::memcmp(bytes.data(), kArchiveMagic, 8) != 0) { ++ignored; continue; }
            std::uint64_t hash = 0;
            std::uint32_t count = 0;
            std::memcpy(&hash, bytes.data() + 8, 8);
            std::memcpy(&count, bytes.data() + 16, 4);
            if (hash != driver_hash) { ++ignored; continue; }
            // only the programs the archive's stamped key list names, so a list never stands without its archive
            const std::unordered_set<std::uint64_t>& keys = f.keys;
            const std::uint32_t index = dev.add_loaded_archive(f.name, keys.size());
            std::size_t at = 20;
            for (std::uint32_t i = 0; i < count && at + 16 <= bytes.size(); ++i) {
                std::uint64_t key = 0;
                std::uint32_t format = 0, size = 0;
                std::memcpy(&key, bytes.data() + at, 8);
                std::memcpy(&format, bytes.data() + at + 8, 4);
                std::memcpy(&size, bytes.data() + at + 12, 4);
                at += 16;
                if (at + size > bytes.size()) break;
                if (keys.contains(key))
                    binaries.try_emplace(key, Binary{format, std::make_shared<const std::vector<std::uint8_t>>(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + size)), index});
                at += size;
            }
        }
        dev.cache_stats_.ignored.store(ignored, std::memory_order_relaxed);
    }
    // The device's archive: every program it linked from text, then its stamped key list; the folder keeps what was used last (prune_pipeline_archives).
    // On the calling thread under flush_mutex: jage-gl only takes the snapshot of the own binaries.
    void flush_binaries() {
        const std::lock_guard flushing(flush_mutex);
        if (!binaries_on.load()) return;
        dev.touch_used_archives();
        std::vector<std::pair<std::uint64_t, Binary>> keys;  // the own binaries by key, their bytes shared
        bool dirty = false;
        run([&] {
            if (!binaries_dirty) return;
            dirty = true;
            binaries_dirty = false;
            for (const std::uint64_t key : own_keys)
                if (const auto b = binaries.find(key); b != binaries.end()) keys.emplace_back(key, b->second);
        });
        if (!dirty) return;
        std::sort(keys.begin(), keys.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        std::vector<std::uint8_t> out(kArchiveMagic, kArchiveMagic + 8);
        const auto put = [&](const void* p, std::size_t n) { out.insert(out.end(), static_cast<const std::uint8_t*>(p), static_cast<const std::uint8_t*>(p) + n); };
        put(&driver_hash, 8);
        const std::uint32_t count = static_cast<std::uint32_t>(keys.size());
        put(&count, 4);
        for (const auto& [key, b] : keys) {
            const std::uint32_t size = static_cast<std::uint32_t>(b.bytes->size());
            put(&key, 8);
            put(&b.format, 4);
            put(&size, 4);
            put(b.bytes->data(), b.bytes->size());
        }
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, dev.cache_dir_, platform::EngineFolderOnly{});
        if (archive_name.empty()) archive_name = new_pipeline_archive_name(dev.cache_dir_, ".bin");
        std::unordered_set<std::uint64_t> listed;
        for (const auto& k : keys) listed.insert(k.first);
        if (!platform::create_directories(dev.cache_dir_) || !platform::write_file(platform::join(dev.cache_dir_, archive_name + ".bin"), out) ||
            !platform::write_text(platform::join(dev.cache_dir_, archive_name + ".keys"), stamped_pipeline_keys(out, listed, driver_hash))) {
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + archive_name + " could not be stored in " + dev.cache_dir_);
            run([&] { binaries_dirty = true; });
            return;
        }
        dev.cache_stats_.stored.store(count, std::memory_order_relaxed);
        dev.cache_stats_.evicted.fetch_add(prune_pipeline_archives(dev.cache_dir_, archive_name, ".bin"), std::memory_order_relaxed);
    }

    // ---- programs ----
    using ShaderCache = std::unordered_map<std::uint64_t, GLuint>;
    // A shader object of `cache` by its text's hash, compiled once; `ns` its compile time, -1 from the cache. With `status` its compile status is asked here, else only when a link fails.
    GLuint compile(ShaderCache& cache, GLenum stage, const std::string& text, std::uint64_t hash, std::int64_t& ns, bool status) {
        const std::uint64_t key = core::hash_combine(hash, stage);
        ns = -1;
        if (const auto it = cache.find(key); it != cache.end()) return it->second;
        const std::int64_t from = platform::monotonic_ns();
        const GLuint s = gl.glCreateShader(stage);
        const std::string_view stored = shaders::kIndexedHead310;
        if (dev.indexed_ && head != stored && std::string_view(text).starts_with(stored)) {
            // a 3.2 driver compiles the stored body under its own head
            const GLchar* parts[2] = {head.data(), text.data() + stored.size()};
            const GLint lengths[2] = {static_cast<GLint>(head.size()), static_cast<GLint>(text.size() - stored.size())};
            gl.glShaderSource(s, 2, parts, lengths);
        } else {
            const GLchar* src = text.c_str();
            gl.glShaderSource(s, 1, &src, nullptr);
        }
        gl.glCompileShader(s);
        if (status) {
            GLint ok = 0;
            gl.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        }
        ns = platform::monotonic_ns() - from;
        link_compile_ns.fetch_add(ns, std::memory_order_relaxed);
        cache.emplace(key, s);
        return s;
    }
    // Why a link failed: a stage's compile log (the stage leaves `cache`), else the program's link log.
    std::string failed_log(GLuint program, const GLuint (&stages)[2], ShaderCache& cache) {
        std::string out;
        for (const GLuint s : stages) {
            if (s == 0) continue;
            GLint ok = 0;
            gl.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
            if (ok != 0) continue;
            GLint len = 0;
            gl.glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
            std::string log(static_cast<std::size_t>(std::max(len, 1)), '\0');
            gl.glGetShaderInfoLog(s, len, nullptr, log.data());
            out += std::string(out.empty() ? "" : "; ") + "a stage does not compile: " + log.c_str();
            std::erase_if(cache, [&](const auto& e) { return e.second == s; });
            gl.glDeleteShader(s);
        }
        if (!out.empty()) return out;
        GLint len = 0;
        gl.glGetProgramiv(program, GL_INFO_LOG_LENGTH, &len);
        std::string log(static_cast<std::size_t>(std::max(len, 1)), '\0');
        gl.glGetProgramInfoLog(program, len, nullptr, log.data());
        return log.c_str();
    }
    // A program that did not link from text: on gl32 the first is kept and the step down named (manual 08, "Start guard").
    std::string form_failure(std::string sentence) {
        if (!dev.indexed_) return sentence;
        {
            const std::lock_guard lock(failure_mutex);
            if (first_failure.empty()) first_failure = sentence;
        }
        return sentence + "; the next start takes gl31 (manual 08, \"Start guard\")";
    }
    static std::string program_name(const GlesShader* vs, const GlesShader* fs) { return std::string(vs->name()) + (fs != nullptr ? " + " + std::string(fs->name()) : std::string()); }
    // The program key of a pair of stages (or one compute stage) and its captured outputs: one program per key, shared by its pipelines.
    static std::uint64_t program_key(std::uint64_t seed, const GlesShader* vs, const GlesShader* fs, std::span<const std::string> capture) {
        std::uint64_t key = core::hash_combine(seed, vs->code_hash());
        key = core::hash_combine(key, fs != nullptr ? fs->code_hash() : 0);
        for (const std::string& c : capture) key = core::hash_combine(key, core::fnv1a64(c));
        return key;
    }
    // Starts the program of the stages (from the cache, a link worker, a stored binary or the text); `done` runs on jage-gl when it links or fails.
    // `here`: jage-gl itself asks, so the program links on jage-gl and never waits for a worker.
    void start_program(const GlesShader* vs, const GlesShader* fs, std::vector<std::string> capture, bool needed, bool here, LinkDone done) {
        const std::uint64_t key = program_key(program_seed, vs, fs, capture);
        if (const auto it = programs.find(key); it != programs.end()) { done(it->second, {}, true); return; }
        for (Linking& l : linking)
            if (l.key == key) { l.waiters.push_back(std::move(done)); return; }
        if (const auto at = at_workers.find(key); at != at_workers.end() && !here) {
            at->second.waiters.push_back(std::move(done));
            if (needed && !at->second.needed) at->second.needed = promote(key);
            return;
        }
        if (!binaries_decided) decide_binaries();
        if (!workers_started) start_workers();
        Linking l;
        l.key = key;
        l.vs = vs;
        l.fs = fs;
        l.capture = std::move(capture);
        l.compute = vs->stage() == ShaderStage::Compute;
        l.needed = needed;
        l.text_bytes[0] = vs->text().size();
        if (!l.compute) l.text_bytes[1] = fs != nullptr ? fs->text().size() : capture_fragment.size();
        l.waiters.push_back(std::move(done));
        l.started_ns = platform::monotonic_ns();
        if (!here && link_workers.load(std::memory_order_relaxed) > 0) hand_to_worker(std::move(l));
        else link_here(std::move(l));
    }
    // A link on jage-gl itself: polled where the driver links in parallel, else inline.
    void link_here(Linking l) {
        links_inline.fetch_add(1, std::memory_order_relaxed);
        const std::int64_t from = platform::monotonic_ns();
        begin_link(l);
        link_call_ns.fetch_add(platform::monotonic_ns() - from, std::memory_order_relaxed);
        if (parallel) linking.push_back(std::move(l));
        else finish_link(l, false);
    }
    void name_captures(GLuint program, std::span<const std::string> capture) {
        if (capture.empty()) return;
        std::vector<const GLchar*> ptrs;
        for (const std::string& n : capture) ptrs.push_back(n.c_str());
        gl.glTransformFeedbackVaryings(program, as_size(ptrs.size()), ptrs.data(), GL_INTERLEAVED_ATTRIBS);
    }
    // The program object of a link: the stored binary when there is one, else the stages' text; no status is asked here.
    void begin_link(Linking& l) {
        l.program = gl.glCreateProgram();
        if (const auto b = binaries.find(l.key); b != binaries.end() && !l.from_binary) {
            l.from_binary = true;
            l.archive = b->second.archive;
            const std::int64_t from = platform::monotonic_ns();
            gl.glProgramBinary(l.program, b->second.format, b->second.bytes->data(), as_size(b->second.bytes->size()));
            add_link_time(l, from);
            return;
        }
        l.from_binary = false;
        l.stages[0] = compile(shaders, l.compute ? GL_COMPUTE_SHADER : GL_VERTEX_SHADER, l.vs->text(), l.vs->code_hash(), l.compile_ns[0], !parallel);
        gl.glAttachShader(l.program, l.stages[0]);
        if (!l.compute) {
            l.stages[1] = l.fs != nullptr ? compile(shaders, GL_FRAGMENT_SHADER, l.fs->text(), l.fs->code_hash(), l.compile_ns[1], !parallel)
                                          : compile(shaders, GL_FRAGMENT_SHADER, capture_fragment, capture_hash, l.compile_ns[1], !parallel);
            gl.glAttachShader(l.program, l.stages[1]);
        }
        name_captures(l.program, l.capture);
        if (binaries_on.load()) gl.glProgramParameteri(l.program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, 1);
        const std::int64_t from = platform::monotonic_ns();
        gl.glLinkProgram(l.program);
        add_link_time(l, from);
    }
    void add_link_time(Linking& l, std::int64_t from) {
        const std::int64_t ns = platform::monotonic_ns() - from;
        l.link_ns += ns;
        link_link_ns.fetch_add(ns, std::memory_order_relaxed);
    }
    // A program's line: "<vs> + <fs>: text <bytes> + <bytes>, compile <ms>|cached + ..., link <ms>, binary <ms> <bytes>, adopt <ms>, <lane>"
    std::string link_line(const Linking& l) const {
        const auto ms = [](std::int64_t ns) { char b[32]; std::snprintf(b, sizeof b, "%.2f ms", static_cast<double>(ns) / 1e6); return std::string(b); };
        const int stages = l.compute ? 1 : 2;
        std::string out(l.vs->label());
        if (l.fs != nullptr) out += " + " + std::string(l.fs->label());
        out += ": text ";
        for (int i = 0; i < stages; ++i) out += (i == 0 ? "" : " + ") + std::to_string(l.text_bytes[i]);
        out += " bytes, ";
        if (l.from_binary) {
            out += "from binary";
        } else {
            out += "compile ";
            for (int i = 0; i < stages; ++i) out += (i == 0 ? "" : " + ") + (l.compile_ns[i] < 0 ? std::string("cached") : ms(l.compile_ns[i]));
        }
        out += ", link " + ms(l.link_ns);
        if (l.binary_bytes != 0) out += ", binary " + ms(l.binary_ns) + " " + std::to_string(l.binary_bytes) + " bytes";
        return out + ", adopt " + ms(l.adopt_ns) + ", " + (l.needed ? "needed" : "replay");
    }
    // An adopted program into the slowest table, or its line at once under JAGE_GLES_LINK_LOG=1.
    void note_link(const Linking& l) {
        if (link_log) { core::emit(core::Severity::Info, "rhi", "gles link: " + link_line(l)); return; }
        std::int64_t total = l.link_ns + l.binary_ns + l.adopt_ns;
        for (const std::int64_t c : l.compile_ns) total += std::max<std::int64_t>(c, 0);
        if (slowest_links.size() == kSlowestLinks && total <= slowest_links.back().first) return;
        if (slowest_links.size() == kSlowestLinks) slowest_links.pop_back();
        const auto at = std::find_if(slowest_links.begin(), slowest_links.end(), [&](const auto& e) { return e.first < total; });
        slowest_links.emplace(at, total, link_line(l));
    }
    // Links in flight whose driver finished; the rest stay.
    void poll_links() {
        for (std::size_t i = 0; i < linking.size();) {
            GLint ready = 0;
            gl.glGetProgramiv(linking[i].program, GL_COMPLETION_STATUS_KHR, &ready);
            if (ready == 0) { ++i; continue; }
            Linking l = std::move(linking[i]);
            linking.erase(linking.begin() + static_cast<std::ptrdiff_t>(i));
            if (!finish_link(l, false)) linking.push_back(std::move(l));
        }
    }
    // The outputs a linked program captures, as the driver reports them; every one of its capture names needs a known type.
    GLint captured_count(GLuint program, bool stored) {
        GLint n = 0;
        gl.glGetProgramiv(program, GL_TRANSFORM_FEEDBACK_VARYINGS, &n);
        std::string forced;
        if (stored && platform::get_fault_switch("JAGE_GLES_BINARY_DROPS_CAPTURE", forced) && forced == "1") n = 0;
        return n;
    }
    bool captures_all(GLuint program, std::span<const std::string> capture, bool stored) {
        if (captured_count(program, stored) != static_cast<GLint>(capture.size())) return false;
        for (GLuint i = 0; i < capture.size(); ++i) {
            GLsizei size = 0;
            GLenum type = 0;
            char name[128];
            gl.glGetTransformFeedbackVarying(program, i, sizeof name, nullptr, &size, &type, name);
            if (varying_bytes(type) == 0) return false;
        }
        return true;
    }
    // A link's finishing time on jage-gl and its latency, counted when it ends.
    struct LinkTimer {
        Impl& im;
        const Linking& l;
        std::int64_t from;
        ~LinkTimer() {
            const std::int64_t now = platform::monotonic_ns();
            im.link_finish_ns.fetch_add(now - from, std::memory_order_relaxed);
            if (l.started_ns == 0) return;
            const std::int64_t latency = now - l.started_ns;
            im.link_latency_ns.fetch_add(latency, std::memory_order_relaxed);
            im.links_timed.fetch_add(1, std::memory_order_relaxed);
            std::int64_t seen = im.link_latency_max_ns.load(std::memory_order_relaxed);
            while (latency > seen && !im.link_latency_max_ns.compare_exchange_weak(seen, latency, std::memory_order_relaxed)) {}
        }
    };
    // The link's result to its waiters; false when a refused binary started a link from text that is still running.
    bool finish_link(Linking& l, bool closing) {
        const LinkTimer timed{*this, l, platform::monotonic_ns()};
        std::string error;
        GLint ok = 0;
        const std::int64_t status_from = platform::monotonic_ns();
        if (!closing) gl.glGetProgramiv(l.program, GL_LINK_STATUS, &ok);
        if (closing) error = kClosedWhileLinking;
        // a driver may hand a stored binary back without its captured outputs: that binary is refused like one it rejects
        const bool lost_capture = ok != 0 && l.from_binary && !closing && !l.capture.empty() && !captures_all(l.program, l.capture, true);
        add_link_time(l, status_from);
        if (lost_capture) capture_relinked.fetch_add(1, std::memory_order_relaxed);
        if ((ok == 0 || lost_capture) && l.from_binary && !closing) {
            refused.fetch_add(1, std::memory_order_relaxed);
            binaries.erase(l.key);
            gl.glDeleteProgram(l.program);
            begin_link(l);
            if (parallel) return false;
            const std::int64_t relink_from = platform::monotonic_ns();
            gl.glGetProgramiv(l.program, GL_LINK_STATUS, &ok);
            add_link_time(l, relink_from);
        }
        hand_over(l, ok != 0, std::move(error), true);
        return true;
    }
    // A program linked (`ok`) or failed, adopted on jage-gl: counts, the binary (`retrieve`: read here), unit plan, capture stride, cache entry, waiters.
    void hand_over(Linking& l, bool ok, std::string error, bool retrieve) {
        std::shared_ptr<GlProgram> prog;
        if (!ok && error.empty()) error = form_failure("the program " + program_name(l.vs, l.fs) + " does not link: " + failed_log(l.program, l.stages, shaders));
        const std::int64_t adopt_from = platform::monotonic_ns();
        std::int64_t retrieved_ns = 0;
        if (ok) {
            (l.from_binary ? from_binary : linked).fetch_add(1, std::memory_order_relaxed);
            if (l.from_binary && l.archive != kOwnBinary) dev.count_pipeline_hit(l.key, l.archive);
            if (retrieve && !l.from_binary && binaries_on.load()) {
                const std::int64_t b0 = platform::monotonic_ns();
                l.binary_bytes = keep_binary(l.key, l.program);
                l.binary_ns = retrieved_ns = platform::monotonic_ns() - b0;
                link_binary_ns.fetch_add(l.binary_ns, std::memory_order_relaxed);
            }
            if (!l.from_binary) {
                link_text_bytes.fetch_add(l.text_bytes[0] + l.text_bytes[1], std::memory_order_relaxed);
                link_binary_bytes.fetch_add(l.binary_bytes, std::memory_order_relaxed);
            }
            prog = std::make_shared<GlProgram>();
            prog->name = l.program;
            if (!plan(*prog, l.vs, l.fs, l.compute, error)) prog.reset();
        }
        if (prog != nullptr && !l.capture.empty()) {
            if (!captures_all(l.program, l.capture, l.from_binary)) {
                error = "the program " + std::string(l.vs->name()) + " captures " + std::to_string(captured_count(l.program, l.from_binary)) + " of its " + std::to_string(l.capture.size()) + " outputs";
                prog.reset();
            } else {
                for (GLuint i = 0; i < l.capture.size(); ++i) {
                    GLsizei size = 0;
                    GLenum type = 0;
                    char name[128];
                    gl.glGetTransformFeedbackVarying(l.program, i, sizeof name, nullptr, &size, &type, name);
                    prog->capture_stride += varying_bytes(type) * static_cast<std::uint32_t>(std::max(size, 1));
                }
            }
        }
        if (prog != nullptr) {
            programs.emplace(l.key, prog);
            l.adopt_ns = platform::monotonic_ns() - adopt_from - retrieved_ns;
            link_adopt_ns.fetch_add(l.adopt_ns, std::memory_order_relaxed);
            note_link(l);
        } else if (l.program != 0) {
            gl.glDeleteProgram(l.program);
        }
        for (const LinkDone& w : l.waiters) w(prog, error, l.from_binary);
    }
    // The program for a create on any thread: the caller waits while a link worker or jage-gl links it.
    std::shared_ptr<GlProgram> link(const GlesShader* vs, const GlesShader* fs, std::span<const std::string_view> capture, std::string& error, bool& lookup) {
        struct Wait { std::mutex m; std::condition_variable c; bool done = false; std::shared_ptr<GlProgram> prog; std::string error; bool lookup = false; };
        const auto w = std::make_shared<Wait>();
        std::vector<std::string> names(capture.begin(), capture.end());
        LinkDone done = [w](const std::shared_ptr<GlProgram>& prog, const std::string& err, bool from_store) {
            std::lock_guard lock(w->m);
            w->prog = prog;
            w->error = err;
            w->lookup = from_store;
            w->done = true;
            w->c.notify_all();
        };
        // the lane: a create under UncountedCompiles is the replay's, every other one a frame may wait for
        const bool needed = !compiles_uncounted();
        if (on_thread()) {
            const bool was = parallel;
            parallel = false;
            start_program(vs, fs, std::move(names), needed, true, std::move(done));
            parallel = was;
        } else {
            post([this, vs, fs, names = std::move(names), needed, done = std::move(done)]() mutable { start_program(vs, fs, std::move(names), needed, false, std::move(done)); });
        }
        std::unique_lock lock(w->m);
        w->c.wait(lock, [&] { return w->done; });
        error = w->error;
        lookup = w->lookup;
        return w->prog;
    }
    // The driver's binary of a linked program, null when it gives none.
    Bytes read_binary(GLuint program, GLenum& format) {
        GLint length = 0;
        gl.glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
        if (length <= 0) return nullptr;
        auto bytes = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(length));
        GLsizei written = 0;
        gl.glGetProgramBinary(program, length, &written, &format, bytes->data());
        if (written <= 0) return nullptr;
        bytes->resize(static_cast<std::size_t>(written));
        return bytes;
    }
    void store_binary(std::uint64_t key, GLenum format, Bytes bytes) {
        binaries[key] = Binary{format, std::move(bytes), kOwnBinary};
        own_keys.insert(key);
        binaries_dirty = true;
    }
    // The driver's binary of a program into the archive; its size, 0 when the driver gave none.
    std::size_t keep_binary(std::uint64_t key, GLuint program) {
        GLenum format = 0;
        Bytes bytes = read_binary(program, format);
        if (bytes == nullptr) return 0;
        const std::size_t size = bytes->size();
        store_binary(key, format, std::move(bytes));
        return size;
    }

    // ---- link workers ----
    // At the first link that misses the program cache, on jage-gl: the workers asked for, each current on its context before any job.
    void start_workers() {
        workers_started = true;
        const std::int64_t from = platform::monotonic_ns();
        std::string reason, value;
        std::uint32_t asked = 1;  // a second context cost 17.1 MiB PSS on a Mali device for 5.5 s of replay (manual 08)
        if (platform::get_fault_switch("JAGE_GLES_LINK_WORKERS", value)) asked = value == "0" ? 0u : value == "2" ? 2u : 1u;
        if (platform::get_fault_switch("JAGE_GLES_LINK_DELAY_MS", value)) {
            std::int64_t ms = 0;
            if (std::from_chars(value.data(), value.data() + value.size(), ms).ec == std::errc{} && ms > 0) link_delay_ms = ms;
        }
        handover_fails = platform::get_fault_switch("JAGE_GLES_HANDOVER_FAILS", value) && value == "1";
        if (!dev.caps_.link_worker) {
            reason = "the capability link_worker is off";
            asked = 0;
        } else if (asked == 0) {
            reason = "JAGE_GLES_LINK_WORKERS=0";
        }
        for (std::uint32_t i = 0; i < asked; ++i) {
            std::string error;
            std::unique_ptr<GlWorkerContext> context = ctx->create_worker(error);
            if (context == nullptr) { reason = error; break; }
            auto w = std::make_unique<Worker>();
            w->owner = this;
            w->index = i;
            w->context = std::move(context);
            if (!platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, [](void* self) { static_cast<Worker*>(self)->run(); }, w.get(), w->thread)) {
                reason = "a link worker's thread did not start";
                break;
            }
            workers.push_back(std::move(w));
        }
        {
            std::unique_lock lock(lanes_mutex);
            lanes_cv.wait(lock, [&] { return std::all_of(workers.begin(), workers.end(), [](const std::unique_ptr<Worker>& w) { return w->reported; }); });
        }
        for (auto it = workers.begin(); it != workers.end();) {
            if ((*it)->ok) { ++it; continue; }
            reason = (*it)->error;
            platform::join_thread((*it)->thread);
            it = workers.erase(it);
        }
        const std::uint32_t running = static_cast<std::uint32_t>(workers.size());
        link_workers.store(running, std::memory_order_relaxed);
        if (running == 0)
            core::emit(core::Severity::Info, "rhi", "gles: no link worker (" + reason + "): programs link on the GL thread, parallel compile " + (parallel ? "on" : "off"));
        else if (running < asked)
            core::emit(core::Severity::Info, "rhi", "gles: " + std::to_string(running) + " of " + std::to_string(asked) + " link workers (" + reason + ")");
        link_worker_start_ns.store(platform::monotonic_ns() - from, std::memory_order_relaxed);
    }
    // The link into its lane; its record with the waiters stays on jage-gl until the result comes back.
    void hand_to_worker(Linking l) {
        auto job = std::make_unique<LinkJob>();
        job->key = l.key;
        job->vs = l.vs;
        job->fs = l.fs;
        job->capture = l.capture;
        job->compute = l.compute;
        job->needed = l.needed;
        job->queued_ns = l.started_ns;
        if (const auto b = binaries.find(l.key); b != binaries.end()) {
            job->binary = b->second.bytes;
            job->binary_format = b->second.format;
            job->archive = b->second.archive;
        }
        const std::uint64_t key = l.key;
        at_workers.emplace(key, std::move(l));
        {
            const std::lock_guard lock(lanes_mutex);
            (job->needed ? needed_lane : replay_lane).push_back(std::move(job));
            link_jobs_queued.fetch_add(1, std::memory_order_relaxed);
        }
        lanes_cv.notify_all();
    }
    // A needed request for a key that waits in the replay lane moves its job to the needed lane; true when it moved.
    bool promote(std::uint64_t key) {
        bool moved = false;
        {
            const std::lock_guard lock(lanes_mutex);
            const auto it = std::find_if(replay_lane.begin(), replay_lane.end(), [&](const std::unique_ptr<LinkJob>& j) { return j->key == key; });
            if (it != replay_lane.end()) {
                (*it)->needed = true;
                needed_lane.push_back(std::move(*it));
                replay_lane.erase(it);
                moved = true;
            }
        }
        if (moved) lanes_cv.notify_all();
        return moved;
    }
    // Every queued job out of both lanes, the needed lane's first.
    std::vector<std::unique_ptr<LinkJob>> take_lanes() {
        std::vector<std::unique_ptr<LinkJob>> out;
        {
            const std::lock_guard lock(lanes_mutex);
            for (std::deque<std::unique_ptr<LinkJob>>* lane : {&needed_lane, &replay_lane}) {
                for (std::unique_ptr<LinkJob>& j : *lane) out.push_back(std::move(j));
                lane->clear();
            }
            link_jobs_queued.store(0, std::memory_order_relaxed);
        }
        lanes_cv.notify_all();
        return out;
    }
    // The waiters of a link handed to the workers get `error`.
    void answer_queued(std::uint64_t key, const char* error) {
        const auto at = at_workers.find(key);
        if (at == at_workers.end()) return;
        const std::vector<LinkDone> waiters = std::move(at->second.waiters);
        at_workers.erase(at);
        for (const LinkDone& w : waiters) w(nullptr, error, false);
    }
    // After a refused handover: the workers take no more jobs and end, and jage-gl links what they had queued, the needed lane first.
    void retire_workers() {
        {
            const std::lock_guard lock(lanes_mutex);
            retiring.store(true, std::memory_order_release);
        }
        link_workers.store(0, std::memory_order_relaxed);
        for (const std::unique_ptr<LinkJob>& job : take_lanes()) {
            const auto at = at_workers.find(job->key);
            if (at == at_workers.end()) continue;
            Linking l = std::move(at->second);
            at_workers.erase(at);
            link_here(std::move(l));
        }
    }
    // The next job of worker `index`, null when the workers stop or retire; with two alive jage-gl-need takes the needed lane only.
    std::unique_ptr<LinkJob> take_job(std::uint32_t index) {
        std::unique_lock lock(lanes_mutex);
        lanes_cv.wait(lock, [&] {
            if (lanes_stop.load(std::memory_order_relaxed) || retiring.load(std::memory_order_relaxed)) return true;
            return !needed_lane.empty() || ((index != 0 || workers_alive < 2) && !replay_lane.empty());
        });
        if (lanes_stop.load(std::memory_order_relaxed) || retiring.load(std::memory_order_relaxed)) {
            --workers_alive;
            return nullptr;
        }
        std::deque<std::unique_ptr<LinkJob>>& lane = !needed_lane.empty() ? needed_lane : replay_lane;
        std::unique_ptr<LinkJob> job = std::move(lane.front());
        lane.pop_front();
        link_jobs_queued.fetch_sub(1, std::memory_order_relaxed);
        link_jobs_held.fetch_add(1, std::memory_order_relaxed);
        return job;
    }
    // On a worker: proves the program complete before another context uses it, by a fence the worker waits for itself, or glFinish without one.
    LinkOutcome settle(std::string& error) {
        const GLsync fence = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (fence == nullptr) {
            gl.glFinish();
            return LinkOutcome::Linked;
        }
        LinkOutcome out = LinkOutcome::Linked;
        GLbitfield flags = GL_SYNC_FLUSH_COMMANDS_BIT;
        for (;;) {
            const GLenum waited = gl.glClientWaitSync(fence, flags, kLinkFenceWaitNs);
            flags = 0;
            if (waited == GL_ALREADY_SIGNALED || waited == GL_CONDITION_SATISFIED) break;
            if (waited == GL_WAIT_FAILED) {
                const bool lost_now = gl.glGetError() == GL_CONTEXT_LOST;
                out = lost_now ? LinkOutcome::Lost : LinkOutcome::Failed;
                if (!lost_now) error = "a link worker's completion fence failed";
                break;
            }
            if (dead.load(std::memory_order_acquire)) { out = LinkOutcome::Lost; break; }
            if (lanes_stop.load(std::memory_order_acquire)) { out = LinkOutcome::Closing; break; }
        }
        gl.glDeleteSync(fence);
        return out;
    }
    // A job on a worker's context: the stored binary or the text, the binary retrieved, the completion proven; a program that is not handed over is deleted.
    LinkResult work(LinkJob& job, ShaderCache& cache) {
        LinkResult r;
        r.key = job.key;
        r.needed = job.needed;
        const std::int64_t waited = platform::monotonic_ns() - job.queued_ns;
        link_wait_ns.fetch_add(waited, std::memory_order_relaxed);
        if (job.needed) {
            std::int64_t seen = link_needed_wait_max_ns.load(std::memory_order_relaxed);
            while (waited > seen && !link_needed_wait_max_ns.compare_exchange_weak(seen, waited, std::memory_order_relaxed)) {}
        }
        if (dead.load(std::memory_order_acquire)) { r.outcome = LinkOutcome::Lost; return r; }
        GLuint program = gl.glCreateProgram();
        GLint ok = 0;
        if (job.binary != nullptr) {
            const std::int64_t from = platform::monotonic_ns();
            gl.glProgramBinary(program, job.binary_format, job.binary->data(), as_size(job.binary->size()));
            gl.glGetProgramiv(program, GL_LINK_STATUS, &ok);
            r.lost_capture = ok != 0 && !job.capture.empty() && !captures_all(program, job.capture, true);
            r.link_ns += platform::monotonic_ns() - from;
            if (ok != 0 && !r.lost_capture) {
                r.from_binary = true;
                r.archive = job.archive;
            } else {
                r.refused = true;
                gl.glDeleteProgram(program);
                program = gl.glCreateProgram();
            }
        }
        if (!r.from_binary) {
            if (!job.needed && link_delay_ms > 0) {
                std::unique_lock lock(lanes_mutex);
                lanes_cv.wait_for(lock, std::chrono::milliseconds(link_delay_ms), [&] { return lanes_stop.load(std::memory_order_relaxed) || dead.load(std::memory_order_acquire); });
            }
            if (dead.load(std::memory_order_acquire) || lanes_stop.load(std::memory_order_acquire)) {
                gl.glDeleteProgram(program);
                r.outcome = dead.load(std::memory_order_acquire) ? LinkOutcome::Lost : LinkOutcome::Closing;
                link_link_ns.fetch_add(r.link_ns, std::memory_order_relaxed);
                return r;
            }
            GLuint stages[2] = {0, 0};
            stages[0] = compile(cache, job.compute ? GL_COMPUTE_SHADER : GL_VERTEX_SHADER, job.vs->text(), job.vs->code_hash(), r.compile_ns[0], true);
            gl.glAttachShader(program, stages[0]);
            if (!job.compute) {
                stages[1] = job.fs != nullptr ? compile(cache, GL_FRAGMENT_SHADER, job.fs->text(), job.fs->code_hash(), r.compile_ns[1], true)
                                              : compile(cache, GL_FRAGMENT_SHADER, capture_fragment, capture_hash, r.compile_ns[1], true);
                gl.glAttachShader(program, stages[1]);
            }
            name_captures(program, job.capture);
            if (binaries_on.load()) gl.glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, 1);
            const std::int64_t from = platform::monotonic_ns();
            gl.glLinkProgram(program);
            gl.glGetProgramiv(program, GL_LINK_STATUS, &ok);
            r.link_ns += platform::monotonic_ns() - from;
            if (ok == 0) {
                if (gl.glGetError() == GL_CONTEXT_LOST) {
                    r.outcome = LinkOutcome::Lost;
                } else {
                    r.error = "the program " + program_name(job.vs, job.fs) + " does not link: " + failed_log(program, stages, cache);
                    r.form_failed = true;
                }
                gl.glDeleteProgram(program);
                link_link_ns.fetch_add(r.link_ns, std::memory_order_relaxed);
                return r;
            }
            if (binaries_on.load()) {
                const std::int64_t b0 = platform::monotonic_ns();
                r.binary = read_binary(program, r.binary_format);
                r.binary_ns = platform::monotonic_ns() - b0;
                link_binary_ns.fetch_add(r.binary_ns, std::memory_order_relaxed);
            }
        }
        link_link_ns.fetch_add(r.link_ns, std::memory_order_relaxed);
        r.outcome = settle(r.error);
        if (r.outcome != LinkOutcome::Linked) {
            gl.glDeleteProgram(program);
            return r;
        }
        r.program = program;
        return r;
    }
    // A worker's result on jage-gl: a refused binary's counts first, then its outcome, the adoption check in this context and the adoption.
    void adopt(LinkResult& r) {
        const auto at = at_workers.find(r.key);
        if (at == at_workers.end()) {
            if (r.program != 0) gl.glDeleteProgram(r.program);
            return;
        }
        Linking l = std::move(at->second);
        at_workers.erase(at);
        const std::int64_t finish_from = platform::monotonic_ns();
        if (r.refused) {
            refused.fetch_add(1, std::memory_order_relaxed);
            if (r.lost_capture) capture_relinked.fetch_add(1, std::memory_order_relaxed);
            binaries.erase(r.key);
        }
        if (r.outcome != LinkOutcome::Linked) {
            const LinkTimer timed{*this, l, finish_from};
            if (r.outcome == LinkOutcome::Lost && !dead.load(std::memory_order_acquire)) note_lost("a link worker's context was lost");
            const std::string error = r.outcome == LinkOutcome::Lost ? std::string(kLostWhileLinking) : r.outcome == LinkOutcome::Closing ? std::string(kClosedWhileLinking)
                                    : r.form_failed ? form_failure(r.error) : r.error;
            for (const LinkDone& w : l.waiters) w(nullptr, error, false);
            return;
        }
        if (const auto made = programs.find(r.key); made != programs.end()) {
            const LinkTimer timed{*this, l, finish_from};
            gl.glDeleteProgram(r.program);
            for (const LinkDone& w : l.waiters) w(made->second, {}, true);
            return;
        }
        // the program was never bound in this context, so its status here is what arrived
        GLint ok = 0;
        gl.glGetProgramiv(r.program, GL_LINK_STATUS, &ok);
        if (ok == 0 || handover_fails) {
            handovers_refused.fetch_add(1, std::memory_order_relaxed);
            gl.glDeleteProgram(r.program);
            if (!handover_warned)
                core::emit(core::Severity::Warning, "rhi", "OpenGL ES: a program a link worker linked is not linked in the GL thread's context on " + dev.caps_.device_name +
                                                               ": the link workers retire and programs link on the GL thread");
            handover_warned = true;
            retire_workers();
            link_here(std::move(l));
            return;
        }
        const LinkTimer timed{*this, l, finish_from};
        links_on_workers.fetch_add(1, std::memory_order_relaxed);
        if (r.needed) links_needed.fetch_add(1, std::memory_order_relaxed);
        l.program = r.program;
        l.from_binary = r.from_binary;
        l.archive = r.archive;
        l.compile_ns[0] = r.compile_ns[0];
        l.compile_ns[1] = r.compile_ns[1];
        l.link_ns = r.link_ns;
        l.binary_ns = r.binary_ns;
        l.binary_bytes = r.binary != nullptr ? r.binary->size() : 0;
        if (r.binary != nullptr) store_binary(r.key, r.binary_format, std::move(r.binary));
        hand_over(l, true, {}, false);
    }
    // Uniform block bindings and the sampler units of the program, from both stages' reflection.
    bool plan(GlProgram& prog, const GlesShader* vs, const GlesShader* fs, bool compute, std::string& error) {
        UnitPlan& u = prog.plan;
        std::vector<ShaderBinding> all(vs->bindings().begin(), vs->bindings().end());
        if (fs != nullptr) all.insert(all.end(), fs->bindings().begin(), fs->bindings().end());
        std::unordered_set<std::string_view> seen;
        gl.glUseProgram(prog.name);
        current_program = kUnknown;
        const auto block = [&](std::string_view name, GLuint binding) -> std::uint32_t {
            const std::string n(name);
            const GLuint index = gl.glGetUniformBlockIndex(prog.name, n.c_str());
            if (index == GL_INVALID_INDEX) return 0;
            gl.glUniformBlockBinding(prog.name, index, binding);
            GLint size = 0;
            gl.glGetActiveUniformBlockiv(prog.name, index, GL_UNIFORM_BLOCK_DATA_SIZE, &size);
            return static_cast<std::uint32_t>(size);
        };
        // a slot array's active length in the linked program, 0 when no stage samples it; a binding's size, where given, wins
        const auto array_length = [&](std::string_view name) -> std::uint32_t {
            std::uint32_t n = 0;
            while (n < kSlotUnits && gl.glGetUniformLocation(prog.name, (std::string(name) + "[" + std::to_string(n) + "]").c_str()) >= 0) ++n;
            return n;
        };
        std::vector<const ShaderBinding*> params;
        for (const ShaderBinding& b : all) {
            if (!seen.insert(b.name).second) continue;
            if (b.kind == BindingKind::PushConstants) { prog.push_bytes = std::max(prog.push_bytes, block(b.name, kPushBinding)); continue; }
            if (b.set == kTableSet) {
                if (b.kind == BindingKind::ConstantBuffer && b.slot == kSlotMapBlock) u.slot_map = block(b.name, kSlotMapBinding) > 0;
                else if (b.kind == BindingKind::ConstantBuffer && b.slot == kRecordMapBlock) u.record_map = block(b.name, kRecordMapBinding) > 0;
                else if (b.kind == BindingKind::Texture && b.slot < kSlotTypes) {
                    const std::uint32_t read = array_length(b.name);
                    u.count[b.slot] = b.size > 0 ? b.size : read;
                    u.live[b.slot] = std::min(read, u.count[b.slot]);
                } else if (b.kind == BindingKind::Texture && b.slot == kRecords) u.records = kRecordUnits;
                continue;
            }
            if (b.kind == BindingKind::ConstantBuffer && b.slot < kMaxParameterBuffers) prog.block_bytes[b.slot] = block(b.name, kParameterBinding + b.slot);
            else if (b.kind == BindingKind::StorageBuffer && (!compute || b.writable)) prog.storage_slots.push_back(b.slot);
            else if (b.kind == BindingKind::Texture) params.push_back(&b);
            else if (b.kind == BindingKind::StorageTexture) prog.image_slots.push_back(b.slot);
        }
        std::sort(prog.storage_slots.begin(), prog.storage_slots.end());
        prog.storage_slots.erase(std::unique(prog.storage_slots.begin(), prog.storage_slots.end()), prog.storage_slots.end());
        // a linked program without the record map reads no record: the record buffers its stages declare bind nothing
        if (!compute && !u.record_map) prog.storage_slots.clear();
        if (!compute && !prog.storage_slots.empty() && u.records == 0) { error = "a graphics stage reads a storage buffer without the record textures (manual 08, \"OpenGL ES device\")"; return false; }
        std::uint32_t unit = u.records;
        std::uint32_t slot_units = 0;
        for (std::uint32_t t = 0; t < kSlotTypes; ++t) { u.base[t] = unit; unit += u.count[t]; slot_units += u.count[t]; }
        if (slot_units > kSlotUnits) { error = "the program's slot arrays take " + std::to_string(slot_units) + " units, the slots profile has " + std::to_string(kSlotUnits); return false; }
        for (const ShaderBinding* b : params) u.params.push_back(UnitPlan::Param{b->slot, unit++, 0});
        u.units = unit;
        const GLint usable = std::min(max_units, combined_units - 1);
        if (static_cast<GLint>(u.units) > usable) { error = "the program samples " + std::to_string(u.units) + " units, the device has " + std::to_string(usable); return false; }
        std::vector<GLint> values;
        const auto set_units = [&](std::string_view name, std::uint32_t first, std::uint32_t count) {
            const std::string n(name);
            const GLint loc = gl.glGetUniformLocation(prog.name, n.c_str());
            if (loc < 0) return;
            values.resize(count);
            for (std::uint32_t i = 0; i < count; ++i) values[i] = static_cast<GLint>(first + i);
            gl.glUniform1iv(loc, as_size(count), values.data());
        };
        seen.clear();
        std::size_t param = 0;
        for (const ShaderBinding& b : all) {
            if (b.kind != BindingKind::Texture || !seen.insert(b.name).second) continue;
            if (b.set == kTableSet && b.slot < kSlotTypes) set_units(b.name, u.base[b.slot], u.count[b.slot]);
            else if (b.set == kTableSet && b.slot == kRecords) set_units(b.name, 0, kRecordUnits);
            else if (b.set != kTableSet && param < u.params.size()) set_units(b.name, u.params[param++].unit, 1);
        }
        gl.glUseProgram(0);
        current_program = kUnknown;
        return true;
    }

    // ---- textures ----
    void create_texture(GlTexture& t, const std::vector<std::uint8_t>& data) {
        const TextureDesc& d = t.desc;
        const GlFormat f = gl_format(d.format);
        if (d.samples > 1) {
            gl.glGenRenderbuffers(1, &t.renderbuffer);
            gl.glBindRenderbuffer(GL_RENDERBUFFER, t.renderbuffer);
            gl.glRenderbufferStorageMultisample(GL_RENDERBUFFER, as_size(std::min<std::uint32_t>(d.samples, static_cast<std::uint32_t>(max_samples))), f.internal, as_size(d.width), as_size(d.height));
            return;
        }
        t.target = texture_target(d);
        gl.glGenTextures(1, &t.name);
        bind_scratch(t.target, t.name);
        if (d.type == TextureType::Texture2DArray) gl.glTexStorage3D(t.target, as_size(d.mips), f.internal, as_size(d.width), as_size(d.height), as_size(d.layers));
        else if (d.type == TextureType::Texture3D) gl.glTexStorage3D(t.target, as_size(d.mips), f.internal, as_size(d.width), as_size(d.height), as_size(d.depth));
        else gl.glTexStorage2D(t.target, as_size(d.mips), f.internal, as_size(d.width), as_size(d.height));
        gl.glTexParameteri(t.target, GL_TEXTURE_MAX_LEVEL, as_int(d.mips - 1));
        if (data.empty()) return;
        std::uint32_t pitch = 0;
        const std::uint64_t slice = mip_bytes(d, 0, pitch);
        const std::uint32_t layers = d.type == TextureType::Texture3D ? 1u : texture_layers(d);
        for (std::uint32_t l = 0; l < layers && (l + 1) * slice <= data.size(); ++l) {
            TextureRegion r;
            r.layer = l;
            upload(t, r, data.data() + l * slice, pitch);
        }
    }
    // Rows of `region` from CPU memory (or a bound unpack buffer when `pixels` is an offset) at `pitch` bytes a row.
    void upload(const GlTexture& t, const TextureRegion& region, const void* pixels, std::uint32_t pitch) {
        const TextureDesc& d = t.desc;
        std::uint32_t w, h, depth;
        mip_extent(d, region.mip, w, h, depth);
        const std::uint32_t rw = region.width == 0 ? w : region.width, rh = region.height == 0 ? h : region.height, rd = region.depth == 0 ? 1u : region.depth;
        const GlFormat f = gl_format(d.format);
        const FormatInfo& fi = format_info(d.format);
        bind_scratch(t.target, t.name);
        if (fi.compressed) {
            const std::uint32_t size = ((rw + fi.block_w - 1) / fi.block_w) * fi.bytes * ((rh + fi.block_h - 1) / fi.block_h);
            if (d.type == TextureType::Texture2DArray || d.type == TextureType::Texture3D)
                gl.glCompressedTexSubImage3D(t.target, as_int(region.mip), as_int(region.x), as_int(region.y), as_int(d.type == TextureType::Texture3D ? region.z : region.layer), as_size(rw), as_size(rh), as_size(rd), f.internal, as_size(size * rd), pixels);
            else gl.glCompressedTexSubImage2D(d.type == TextureType::TextureCube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + region.layer % 6 : t.target, as_int(region.mip), as_int(region.x), as_int(region.y), as_size(rw), as_size(rh), f.internal, as_size(size), pixels);
            return;
        }
        gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, fi.bytes != 0 && pitch != rw * fi.bytes ? as_int(pitch / fi.bytes) : 0);
        if (d.type == TextureType::Texture2DArray || d.type == TextureType::Texture3D)
            gl.glTexSubImage3D(t.target, as_int(region.mip), as_int(region.x), as_int(region.y), as_int(d.type == TextureType::Texture3D ? region.z : region.layer), as_size(rw), as_size(rh), as_size(rd), f.format, f.type, pixels);
        else gl.glTexSubImage2D(d.type == TextureType::TextureCube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + region.layer % 6 : t.target, as_int(region.mip), as_int(region.x), as_int(region.y), as_size(rw), as_size(rh), f.format, f.type, pixels);
        gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
    // Texture work outside draws binds on the last combined unit (at least 32), above the fragment stage's units, so a draw's units stay bound.
    void bind_scratch(GLenum target, GLuint texture) {
        activate(static_cast<GLuint>(combined_units - 1));
        gl.glBindTexture(target, texture);
    }
    void attach(GLenum fb, GLenum attachment, const GlTexture& t, std::uint32_t mip, std::uint32_t layer) {
        if (t.renderbuffer != 0) gl.glFramebufferRenderbuffer(fb, attachment, GL_RENDERBUFFER, t.renderbuffer);
        else if (t.desc.type == TextureType::Texture2D) gl.glFramebufferTexture2D(fb, attachment, GL_TEXTURE_2D, t.name, as_int(mip));
        else if (t.desc.type == TextureType::TextureCube) gl.glFramebufferTexture2D(fb, attachment, GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer % 6, t.name, as_int(mip));
        else gl.glFramebufferTextureLayer(fb, attachment, t.name, as_int(mip), as_int(layer));
    }
    static GLenum depth_attachment(Format f) noexcept { return f == Format::D32FloatS8 ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT; }
    // The read framebuffer with one attachment of `t` bound for reading.
    void bind_read(const GlTexture& t, std::uint32_t mip, std::uint32_t layer) {
        fb_bind(GL_READ_FRAMEBUFFER, read_fbo);
        const bool depth = format_is_depth(t.desc.format);
        gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        attach(GL_READ_FRAMEBUFFER, depth ? depth_attachment(t.desc.format) : GL_COLOR_ATTACHMENT0, t, mip, layer);
        gl.glReadBuffer(depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
    }
    void bind_draw(const GlTexture& t, std::uint32_t mip, std::uint32_t layer) {
        fb_bind(GL_DRAW_FRAMEBUFFER, draw_fbo);
        const bool depth = format_is_depth(t.desc.format);
        gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        attach(GL_DRAW_FRAMEBUFFER, depth ? depth_attachment(t.desc.format) : GL_COLOR_ATTACHMENT0, t, mip, layer);
        const GLenum buf = depth ? GL_NONE : GL_COLOR_ATTACHMENT0;
        gl.glDrawBuffers(1, &buf);
    }
    void forget_fbos(GLuint texture) {
        for (auto it = fbos.begin(); it != fbos.end();) {
            if (std::find(it->second.textures.begin(), it->second.textures.end(), texture) != it->second.textures.end()) {
                gl.glDeleteFramebuffers(1, &it->second.name);
                forget_fb();
                it = fbos.erase(it);
            } else {
                ++it;
            }
        }
    }

    // ---- streams and records ----
    void begin_submit() {
        ++submits;
        stream_used = 0;
        if (stream_cap == 0) stream_cap = 256 * 1024;
        gl.glBindBuffer(GL_UNIFORM_BUFFER, stream);
        gl.glBufferData(GL_UNIFORM_BUFFER, as_ptr(stream_cap), nullptr, GL_STREAM_DRAW);
        forget_stream();
        // the next pack of the ring: the previous submits' draws still read theirs, so writing it would make the driver copy it whole
        pack_ring[pack_slot] = pack;
        pack_ring_rows[pack_slot] = pack_rows;
        pack_ring_used[pack_slot] = pack_used;
        // older copies this submit did not bring up to date stay in the texture under their version, for its next submit
        for (const auto& [b, at] : stale) packed.emplace(PackKey{b, at.second, 0}, at.first);
        stale.clear();
        packed_ring[pack_slot] = std::move(packed);
        pack_slot = (pack_slot + 1) % kPackRing;
        pack = pack_ring[pack_slot];
        pack_rows = pack_ring_rows[pack_slot];
        pack_used = pack_ring_used[pack_slot];
        packed = std::move(packed_ring[pack_slot]);
        packed_ring[pack_slot].clear();
        // what this texture holds of a buffer's current version stays; the space after the last such entry is used again
        stale.clear();
        for (const auto& [key, first] : packed)
            if (key.version != key.buffer->version) stale[key.buffer] = {first, key.version};
        std::erase_if(packed, [](const auto& kv) { return kv.first.version != kv.first.buffer->version; });
        std::uint32_t kept_end = 0;
        for (const auto& [b, at] : stale)
            kept_end = std::max(kept_end, at.first + static_cast<std::uint32_t>((b->desc.size + kRecordTexelBytes - 1) / kRecordTexelBytes));
        for (const auto& [key, first] : packed)
            kept_end = std::max(kept_end, first + static_cast<std::uint32_t>((key.buffer->desc.size + kRecordTexelBytes - 1) / kRecordTexelBytes));
        pack_used = std::min(pack_used, kept_end);
        pack_bound = false;
        ++pack_generation;
    }
    // `size` bytes in the submit's uniform stream (`bytes` padded with zeros to `bound`); its offset.
    std::uint64_t stream_write(const void* bytes, std::uint64_t size, std::uint64_t bound) {
        const std::uint64_t align = static_cast<std::uint64_t>(ubo_align);
        std::uint64_t at = (stream_used + align - 1) / align * align;
        const std::uint64_t need = std::max(bound, size);
        gl.glBindBuffer(GL_UNIFORM_BUFFER, stream);
        if (at + need > stream_cap) {
            while (at + need > stream_cap) stream_cap *= 2;
            gl.glBufferData(GL_UNIFORM_BUFFER, as_ptr(stream_cap), nullptr, GL_STREAM_DRAW);  // the earlier draws keep the old storage
            forget_stream();
            ++orphans;
            at = 0;
        }
        // the submit's draws read earlier ranges of this storage and never this one: written unsynchronized, the driver keeps no replica
        if (need > 0) {
            if (void* to = gl.glMapBufferRange(GL_UNIFORM_BUFFER, as_ptr(at), as_ptr(need), GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT)) {
                if (size > 0) std::memcpy(to, bytes, static_cast<std::size_t>(size));
                if (need > size) std::memset(static_cast<std::uint8_t*>(to) + size, 0, static_cast<std::size_t>(need - size));
                (void)gl.glUnmapBuffer(GL_UNIFORM_BUFFER);
            } else {
                static const std::uint8_t zeros[1024] = {};
                if (size > 0) gl.glBufferSubData(GL_UNIFORM_BUFFER, as_ptr(at), as_ptr(size), bytes);
                for (std::uint64_t z = size; z < need; z += sizeof zeros) gl.glBufferSubData(GL_UNIFORM_BUFFER, as_ptr(at + z), as_ptr(std::min<std::uint64_t>(sizeof zeros, need - z)), zeros);
            }
        }
        stream_used = at + need;
        return at;
    }
    // An Upload buffer's bytes [lo, hi) copied into its GL buffer once a submit.
    void sync_upload(GlBuffer& b, std::uint64_t lo, std::uint64_t hi) {
        if (b.desc.memory != MemoryKind::Upload || !b.shadowed) return;
        hi = std::min<std::uint64_t>(hi, b.desc.size);
        if (lo >= hi) return;
        if (b.synced_submit == submits && lo >= b.synced_lo && hi <= b.synced_hi) return;
        gl.glBindBuffer(GL_COPY_WRITE_BUFFER, b.name);
        gl.glBufferSubData(GL_COPY_WRITE_BUFFER, as_ptr(lo), as_ptr(hi - lo), b.shadow.data() + lo);
        if (b.synced_submit == submits && hi >= b.synced_lo && lo <= b.synced_hi) { b.synced_lo = std::min(b.synced_lo, lo); b.synced_hi = std::max(b.synced_hi, hi); }
        else { b.synced_submit = submits; b.synced_lo = lo; b.synced_hi = hi; }
    }
    void mark_dirty(GlBuffer& b, std::uint64_t lo, std::uint64_t hi) {
        ++b.version;
        note_change(b, lo, hi);
    }
    // [lo, hi) changed in the buffer's version: older ranges keep their parts outside it; ranges 1024 versions old go; past 256 the two nearest join
    static void note_change(GlBuffer& b, std::uint64_t lo, std::uint64_t hi) {
        auto& ranges = b.changes;
        const std::uint64_t version = b.version;
        if (lo >= hi) return;
        if (ranges.size() >= 256 && version > 1024) {
            const std::uint64_t floor = version - 1024;
            std::erase_if(ranges, [&](const auto& r) {
                if (r[0] > floor) return false;
                b.changes_floor = std::max(b.changes_floor, r[0]);
                return true;
            });
        }
        auto it = std::ranges::upper_bound(ranges, lo, {}, [](const auto& r) { return r[2]; });
        std::array<std::uint64_t, 3> left{}, right{};
        bool has_left = false, has_right = false;
        auto end = it;
        while (end != ranges.end() && (*end)[1] < hi) {
            if ((*end)[1] < lo) { left = {(*end)[0], (*end)[1], lo}; has_left = true; }
            if ((*end)[2] > hi) { right = {(*end)[0], hi, (*end)[2]}; has_right = true; }
            ++end;
        }
        it = ranges.erase(it, end);
        if (has_right) it = ranges.insert(it, right);
        it = ranges.insert(it, {version, lo, hi});
        if (has_left) ranges.insert(it, left);
        while (ranges.size() > 256) {
            std::size_t join = 0;
            for (std::size_t i = 1; i + 1 < ranges.size(); ++i)
                if (ranges[i + 1][1] - ranges[i][2] < ranges[join + 1][1] - ranges[join][2]) join = i;
            ranges[join] = {std::max(ranges[join][0], ranges[join + 1][0]), ranges[join][1], ranges[join + 1][2]};
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(join) + 1);
        }
    }
    void write_rows(GLuint texture, std::uint64_t first_texel, const std::uint8_t* bytes, std::uint64_t size) {
        bind_scratch(GL_TEXTURE_2D, texture);
        const std::uint64_t texels = (size + kRecordTexelBytes - 1) / kRecordTexelBytes;
        std::uint64_t t = first_texel, done = 0;
        while (done < texels) {
            const std::uint64_t x = t % kRecordWidth, y = t / kRecordWidth;
            const std::uint64_t n = std::min<std::uint64_t>(kRecordWidth - x, texels - done);
            gl.glTexSubImage2D(GL_TEXTURE_2D, 0, as_int(x), as_int(y), as_size(n), 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, bytes + done * kRecordTexelBytes);
            t += n;
            done += n;
        }
        record_bytes.fetch_add(texels * kRecordTexelBytes, std::memory_order_relaxed);
    }
    // A large buffer has one texture per binding. Small buffers share all offsets in one texture.
    GLuint own_record(GlBuffer& b, std::uint64_t offset, RecordMapEntry& map) {
        const auto reach = dev.caps_.max_storage_range;
        const auto start = b.desc.size > reach ? offset : 0;
        const auto end = std::min(b.desc.size, start + reach);
        if (start >= end) return 0;
        map = RecordMapEntry{0, static_cast<std::uint32_t>((offset - start) / kRecordTexelBytes), 0, 0};
        auto it = std::find_if(b.records.begin(), b.records.end(), [&](const auto& w) { return w.offset == start; });
        if (it == b.records.end()) {
            const auto rows = (end - start + kRecordRowBytes - 1) / kRecordRowBytes;
            GLuint texture = 0;
            gl.glGenTextures(1, &texture);
            bind_scratch(GL_TEXTURE_2D, texture);
            gl.glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32UI, as_size(kRecordWidth), as_size(rows));
            it = b.records.insert(it, {start, 0, texture});
        }
        if (b.desc.memory == MemoryKind::Upload && (b.record_submit != submits || offset < b.record_from)) {
            mark_dirty(b, std::min(offset, b.desc.size), b.record_submit != submits ? b.desc.size : b.record_from);
            b.record_submit = submits;
            b.record_from = offset;
        }
        if (it->version == 0 || it->version < b.changes_floor) {
            write_rows(it->texture, 0, b.shadow.data() + start, end - start);
        } else if (it->version != b.version) {
            for (const auto& [version, from, to] : b.changes) {
                if (version <= it->version) continue;
                const auto lo = std::max(start, from / kRecordTexelBytes * kRecordTexelBytes);
                const auto hi = std::min(end, to);
                if (lo < hi) write_rows(it->texture, (lo - start) / kRecordTexelBytes, b.shadow.data() + lo, hi - lo);
            }
        }
        it->version = b.version;
        return it->texture;
    }
    // Room for `texels` more in the pack texture, grown before a draw packs anything, so no slot of the draw points into a deleted pack.
    bool reserve_pack(std::uint64_t texels) {
        if (pack != 0 && pack_used + texels <= std::uint64_t{pack_rows} * kRecordWidth) return true;
        const std::uint64_t rows_needed = (texels + kRecordWidth - 1) / kRecordWidth;
        if (rows_needed > kMaxRecordRows) return false;
        // a full ring texture no draw of this submit bound yet starts over in place: its entries are packed again as draws need them
        if (pack != 0 && !pack_bound && texels <= std::uint64_t{pack_rows} * kRecordWidth) {
            pack_resets.fetch_add(1, std::memory_order_relaxed);
            packed.clear();
            stale.clear();
            pack_used = 0;
            ++pack_generation;
            return true;
        }
        if (pack != 0) { forget_texture(pack); gl.glDeleteTextures(1, &pack); }  // draws already issued keep the old storage
        pack_grows.fetch_add(1, std::memory_order_relaxed);
        pack_rows = static_cast<std::uint32_t>(std::min<std::uint64_t>(kMaxRecordRows, std::max<std::uint64_t>(rows_needed * 2, 16)));
        gl.glGenTextures(1, &pack);
        bind_scratch(GL_TEXTURE_2D, pack);
        gl.glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32UI, as_size(kRecordWidth), as_size(pack_rows));
        packed.clear();
        stale.clear();
        pack_used = 0;
        ++pack_generation;
        return true;
    }
    // The first texel of the buffer's bytes from `offset` in this submit's pack texture, which reserve_pack made large enough.
    // A buffer version is packed whole once per ring texture, every binding pointing into it: a draw's own offset costs no upload.
    bool pack_record(GlBuffer& b, std::uint64_t offset, std::uint32_t& first) {
        if (b.desc.memory == MemoryKind::Upload && b.record_submit != submits) {
            mark_dirty(b, 0, b.desc.size);
            b.record_submit = submits;
            b.record_from = 0;
        }
        const std::uint32_t at = static_cast<std::uint32_t>(std::min(offset, b.desc.size) / kRecordTexelBytes);
        const PackKey key{&b, b.version, 0};
        if (const auto it = packed.find(key); it != packed.end()) { first = it->second + at; return true; }
        adopt_older(b);
        // an older copy in this texture takes only the bytes changed since its version, written where it is
        if (const auto old = stale.find(&b); old != stale.end()) {
            const std::uint64_t since = old->second.second;
            const bool logged = stale_updates(b);
            if (logged) {
                const std::uint32_t at_first = old->second.first;
                std::uint64_t written = 0;
                for (const auto& [v, clo, chi] : b.changes) {
                    if (v <= since) continue;
                    const std::uint64_t lo = clo / kRecordTexelBytes * kRecordTexelBytes, hi = std::min<std::uint64_t>(chi, b.desc.size);
                    if (lo >= hi) continue;
                    write_rows(pack, at_first + lo / kRecordTexelBytes, b.shadow.data() + lo, hi - lo);
                    written += hi - lo;
                }
                if (written != 0) {
                    pack_writes.fetch_add(1, std::memory_order_relaxed);
                    if (pack_bound) pack_writes_late.fetch_add(1, std::memory_order_relaxed);
                    auto& [count, bytes] = late_by_buffer[b.desc.name.empty() ? std::string("(unnamed)") : std::string(b.desc.name)];
                    ++count;
                    bytes += written;
                }
                stale.erase(old);
                pack_in_place.fetch_add(1, std::memory_order_relaxed);
                packed.emplace(key, at_first);
                first = at_first + at;
                return true;
            }
            pack_log_misses.fetch_add(1, std::memory_order_relaxed);
            stale.erase(old);
        }
        const std::uint64_t texels = (b.desc.size + kRecordTexelBytes - 1) / kRecordTexelBytes;
        if (pack_used + texels > std::uint64_t{pack_rows} * kRecordWidth) return false;
        write_rows(pack, pack_used, b.shadow.data(), b.desc.size);
        pack_writes.fetch_add(1, std::memory_order_relaxed);
        if (pack_bound) pack_writes_late.fetch_add(1, std::memory_order_relaxed);
        {
            auto& [count, bytes] = late_by_buffer[b.desc.name.empty() ? std::string("(unnamed)") : std::string(b.desc.name)];
            ++count;
            bytes += b.desc.size;
        }
        packed.emplace(key, pack_used);
        first = pack_used + at;
        pack_used += static_cast<std::uint32_t>(texels);
        return true;
    }
    // An entry of this ring texture that a change during the submit made old becomes the buffer's older copy.
    void adopt_older(const GlBuffer& b) {
        if (stale.contains(&b)) return;
        for (auto it = packed.begin(); it != packed.end(); ++it)
            if (it->first.buffer == &b && it->first.version != b.version) {
                stale[&b] = {it->second, it->first.version};
                packed.erase(it);
                return;
            }
    }
    // True when this ring texture holds a copy of the buffer, current or brought up to date in place: it needs no new space.
    bool holds(const GlBuffer& b) const {
        if (const auto old = stale.find(&b); old != stale.end()) return old->second.second >= b.changes_floor;
        for (const auto& [key, first] : packed)
            if (key.buffer == &b) return key.version >= b.changes_floor;
        return false;
    }
    bool stale_updates(const GlBuffer& b) const {
        const auto old = stale.find(&b);
        return old != stale.end() && old->second.second >= b.changes_floor;
    }
    // A buffer that goes leaves every ring texture's entries: another buffer may take its address.
    void forget_packed(const GlBuffer* b) {
        std::erase_if(packed, [&](const auto& kv) { return kv.first.buffer == b; });
        for (auto& ring : packed_ring) std::erase_if(ring, [&](const auto& kv) { return kv.first.buffer == b; });
        stale.erase(b);
    }
    // The texels a draw's storage buffers add to this submit's pack: each buffer not yet packed in its current version, once.
    std::uint64_t pack_texels_needed(const GlBuffer* const* buffers, std::size_t count) const {
        std::uint64_t texels = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const GlBuffer* b = buffers[i];
            bool seen = false;
            for (std::size_t j = 0; j < i; ++j) seen = seen || buffers[j] == b;
            if (seen || holds(*b)) continue;
            texels += (b->desc.size + kRecordTexelBytes - 1) / kRecordTexelBytes;
        }
        return texels;
    }
};

// A link worker's thread: current on its context, it links jobs until the workers stop or retire, then deletes its shader objects and releases the context.
void GlesDevice::Impl::Worker::run() {
    platform::set_current_thread_name(index == 0 ? "jage-gl-need" : "jage-gl-link");
    (void)platform::set_current_thread_priority(index == 0 ? platform::ThreadPriority::Normal : platform::ThreadPriority::Low);
    Impl& im = *owner;
    std::string refusal;
    const bool current = context->make_current(refusal);
    if (current && im.debug) {
        // a driver's compile warning still counts as a validation message; synchronous, so no callback runs after release()
        im.gl.glEnable(GL_DEBUG_OUTPUT_KHR);
        im.gl.glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS_KHR);
        im.ext.glDebugMessageCallbackKHR(debug_message, nullptr);
    }
    {
        const std::lock_guard lock(im.lanes_mutex);
        reported = true;
        ok = current;
        error = std::move(refusal);
        if (current) ++im.workers_alive;
    }
    im.lanes_cv.notify_all();
    if (!current) {
        context->release();
        return;
    }
    while (std::unique_ptr<LinkJob> job = im.take_job(index)) {
        const auto result = std::make_shared<LinkResult>(im.work(*job, shaders));
        im.post([&im, result] { im.adopt(*result); });
        im.link_jobs_held.fetch_sub(1, std::memory_order_relaxed);
    }
    for (const auto& [key, shader] : shaders) im.gl.glDeleteShader(shader);
    shaders.clear();
    context->release();
}

GlesDevice::GlesDevice(const DeviceDesc& desc) : DeviceBase(desc), impl_(std::make_unique<Impl>(*this)) {
    const std::uint32_t capacity = desc.bindless_textures;
    texture_entries_.assign(capacity, 0);
    // the global range is the slot map's 256 handles, and a window is 16 handles from there
    textures_idx_.reset(capacity, kGlobalHandles, texture_entries_.data(), kWindowSlots, kWindowSlots, kGlobalHandles);
    texture_table_ = &textures_idx_;
    buffers_idx_.reset(desc.bindless_buffers, kGlobalHandles, nullptr);
    samplers_idx_.reset(desc.bindless_samplers);
    caps_.bindless = true;
    caps_.bindless_textures = textures_idx_.capacity();
    caps_.bindless_global = textures_idx_.global();
    caps_.window_handles = kWindowSlots;
    caps_.window_first = kGlobalHandles;
    cache_dir_ = pipeline_cache_folder("gles");
    std::lock_guard lock(g_live_mutex);
    g_live.insert(this);
}
const GlesDevice* live_gles(const Device& device) noexcept {
    std::lock_guard lock(g_live_mutex);
    return g_live.contains(&device) ? static_cast<const GlesDevice*>(&device) : nullptr;
}

bool GlesDevice::start(std::string& error) {
    if (desc_.device_class != DeviceClass::None && !is_gl_class(desc_.device_class)) {
        error = "the GL device takes the classes gl32, gl31 and gl30, not " + std::string(device_class_name(desc_.device_class));
        return false;
    }
    GlContextDesc cdesc;
    cdesc.debug = validation_;
    cdesc.es30_only = desc_.device_class == DeviceClass::Gl30;
    Impl& im = *impl_;
    im.context_desc = cdesc;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, [](void* self) {
            Impl& own = *static_cast<Impl*>(self);
            own.thread_id = std::this_thread::get_id();
            own.loop(own.context_desc);
        }, &im, im.thread)) {
        error = "the GL thread did not start";
        return false;
    }
    std::unique_lock lock(im.mutex);
    im.done_cv.wait(lock, [&] { return im.started; });
    if (!im.start_ok) {
        error = im.start_error;
        lock.unlock();
        platform::join_thread(im.thread);
        return false;
    }
    lock.unlock();
    // OpenGL ES reports no memory: the source is the sizes of the textures and buffers the device made
    memory_source_ = make_memory_device_source(this, "GL textures and buffers", caps_.software ? core::DeviceMemoryModel::SoftwareHostMemory : core::DeviceMemoryModel::SeparateDeviceMemory, 0);
    return true;
}

GlesDevice::~GlesDevice() {
    memory_source_.reset();
    {
        std::lock_guard lock(g_live_mutex);
        g_live.erase(this);
    }
    Impl& im = *impl_;
    if (!im.thread.joinable) return;
    if (im.start_ok) {
        wait_idle();
        drop_ahead();
        release_all_deferred();
        // no caller is inside the device: the workers leave their loop, delete their shader objects, release their contexts and end
        std::vector<Impl::Worker*> ending;
        im.run([&] { for (const std::unique_ptr<Impl::Worker>& w : im.workers) ending.push_back(w.get()); });
        {
            const std::lock_guard lock(im.lanes_mutex);
            im.lanes_stop.store(true, std::memory_order_release);
        }
        im.lanes_cv.notify_all();
        for (Impl::Worker* w : ending) platform::join_thread(w->thread);
        std::string slowest;
        std::vector<std::pair<std::uint64_t, std::string>> top;
        im.run([&] {
            for (const std::unique_ptr<Impl::LinkJob>& job : im.take_lanes()) im.answer_queued(job->key, kClosedWhileLinking);
            while (!im.at_workers.empty()) im.answer_queued(im.at_workers.begin()->first, kClosedWhileLinking);
            im.workers.clear();
            for (const auto& e : im.slowest_links) slowest += (slowest.empty() ? "" : "; ") + e.second;
            for (const auto& [name, cb] : im.late_by_buffer) top.emplace_back(cb.first, name + " " + std::to_string(cb.first) + " writes, " + std::to_string(cb.second / 1024) + " KiB");
        });
        im.flush_binaries();
        const GlesStats st = stats();
        core::emit(core::Severity::Info, "rhi", "gles: " + std::to_string(st.programs_linked) + " programs linked, " + std::to_string(st.programs_from_binary) + " from binaries, " +
                   std::to_string(st.binaries_refused) + " binaries refused (" + std::to_string(st.capture_relinked) + " without their captured outputs); timestamps " +
                   std::to_string(st.timestamps_resolved) + " read, " + std::to_string(st.timestamps_disjoint) + " disjoint, " + std::to_string(st.timestamps_unavailable) + " not written yet");
        const auto ms = [](std::int64_t ns) { char b[32]; std::snprintf(b, sizeof b, "%.1f", static_cast<double>(ns) / 1e6); return std::string(b); };
        const std::uint64_t timed = im.links_timed.load(std::memory_order_relaxed);
        core::emit(core::Severity::Info, "rhi", "gles links: " + std::to_string(timed) + " timed; on the GL thread " + ms(im.link_call_ns.load(std::memory_order_relaxed)) + " ms in compile and link calls, " +
                   ms(im.link_finish_ns.load(std::memory_order_relaxed)) + " ms finishing (" + ms(im.link_binary_ns.load(std::memory_order_relaxed)) + " ms of it binaries); latency mean " +
                   ms(timed != 0 ? im.link_latency_ns.load(std::memory_order_relaxed) / static_cast<std::int64_t>(timed) : 0) + " ms, max " + ms(im.link_latency_max_ns.load(std::memory_order_relaxed)) +
                   " ms; by step compile " + ms(st.link_compile_ns) + " ms, link " + ms(st.link_link_ns) + " ms, binary " + ms(st.link_binary_ns) + " ms, adopt " + ms(st.link_adopt_ns) +
                   " ms; text " + std::to_string(st.link_text_bytes) + " bytes, binaries " + std::to_string(st.link_binary_bytes) + " bytes; workers " + std::to_string(st.link_workers) + " (start " + ms(st.link_worker_start_ns) + " ms), on workers " + std::to_string(st.links_on_workers) + " (needed " +
                   std::to_string(st.links_needed) + ", replay " + std::to_string(st.links_on_workers - st.links_needed) + "), inline " + std::to_string(st.links_inline) + ", wait " +
                   ms(st.link_wait_ns) + " ms, needed wait max " + ms(st.link_needed_wait_max_ns) + " ms, handovers refused " + std::to_string(st.handovers_refused) +
                   "; parallel compile " + (im.parallel ? "on" : "off") + "; pack writes " + std::to_string(im.pack_writes.load(std::memory_order_relaxed)) + ", " +
                   std::to_string(im.pack_writes_late.load(std::memory_order_relaxed)) + " after a draw of the submit bound the pack; " +
                   std::to_string(im.pack_in_place.load(std::memory_order_relaxed)) + " in place, " + std::to_string(im.pack_log_misses.load(std::memory_order_relaxed)) + " log misses, " +
                   std::to_string(im.pack_resets.load(std::memory_order_relaxed)) + " resets, " + std::to_string(im.pack_grows.load(std::memory_order_relaxed)) + " grows; " +
                   std::to_string(im.fb_binds.load(std::memory_order_relaxed)) + " framebuffer binds");
        if (!slowest.empty()) core::emit(core::Severity::Info, "rhi", "gles links slowest: " + slowest);
        std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        std::string line;
        for (std::size_t i = 0; i < top.size() && i < 6; ++i) line += (line.empty() ? "" : "; ") + top[i].second;
        if (!line.empty()) core::emit(core::Severity::Info, "rhi", "gles pack writes by buffer: " + line);
    }
    {
        std::lock_guard lock(im.mutex);
        im.stop = true;
    }
    im.cv.notify_all();
    platform::join_thread(im.thread);
}

bool GlesDevice::supports_format_backend(Format format, std::uint32_t usage) const noexcept {
    const FormatCaps& f = impl_->formats[static_cast<std::size_t>(format)];
    if (!f.sampled) return false;
    if ((usage & TextureUsage::StorageRead) != 0 && !f.storage_read) return false;
    if ((usage & TextureUsage::Storage) != 0 && !f.storage) return false;
    if ((usage & TextureUsage::SampledLinear) != 0 && !f.linear) return false;
    if ((usage & TextureUsage::RenderTarget) != 0 && !f.render) return false;
    return true;
}

BufferHandle GlesDevice::create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) {
    if (!check(desc.size > 0, "create_buffer: size is zero")) return {};
    if (!check(initial.size() <= desc.size, "create_buffer: initial data larger than the buffer")) return {};
    GlBuffer b;
    b.desc = desc;
    b.NamedDesc<BufferDesc>::name = std::string(desc.name);
    b.desc.name = b.NamedDesc<BufferDesc>::name;
    b.shadowed = desc.memory != MemoryKind::Device || (desc.usage & (BufferUsage::Storage | BufferUsage::Indirect)) != 0;
    if (b.shadowed) {
        const std::uint64_t rows = (desc.usage & BufferUsage::Storage) != 0 ? (desc.size + kRecordRowBytes - 1) / kRecordRowBytes * kRecordRowBytes : desc.size;
        b.shadow.assign(static_cast<std::size_t>(rows), 0);
        if (!initial.empty()) std::memcpy(b.shadow.data(), initial.data(), initial.size());
    }
    if (desc.usage & BufferUsage::Bindless) b.bindless = buffers_idx_.allocate(BindlessResidency::Global);
    if (!initial.empty() && desc.memory == MemoryKind::Device) count_create_with_data(desc.name);
    count_buffer_created();
    allocated_.fetch_add(desc.size, std::memory_order_relaxed);
    const BufferHandle h{buffers_.allocate(std::move(b))};
    account_buffer_created(desc.size);
    GlBuffer* item = buffers_.get(h);
    std::vector<std::uint8_t> data(initial.begin(), initial.end());
    impl_->post([this, item, data = std::move(data)] {
        Gl30& gl = impl_->gl;
        gl.glGenBuffers(1, &item->name);
        gl.glBindBuffer(GL_COPY_WRITE_BUFFER, item->name);
        const GLenum usage = item->desc.memory == MemoryKind::Readback ? GL_STREAM_READ : item->desc.memory == MemoryKind::Upload ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW;
        gl.glBufferData(GL_COPY_WRITE_BUFFER, as_ptr(item->desc.size), nullptr, usage);
        if (!data.empty()) gl.glBufferSubData(GL_COPY_WRITE_BUFFER, 0, as_ptr(data.size()), data.data());
        if (!data.empty() && item->shadowed) impl_->mark_dirty(*item, 0, data.size());
    });
    return h;
}

bool GlesDevice::fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) {
    GlBuffer* item = buffers_.get(h);
    if (!check_fill(item != nullptr ? &item->desc : nullptr, offset, bytes.size())) return false;
    uploads_.fills.fetch_add(1, std::memory_order_relaxed);
    impl_->post([this, item, offset, held = std::vector<std::uint8_t>(bytes.begin(), bytes.end())] {
        Gl30& gl = impl_->gl;
        gl.glBindBuffer(GL_COPY_WRITE_BUFFER, item->name);
        gl.glBufferSubData(GL_COPY_WRITE_BUFFER, as_ptr(offset), as_ptr(held.size()), held.data());
        if (!item->shadowed) return;
        std::memcpy(item->shadow.data() + offset, held.data(), held.size());
        impl_->mark_dirty(*item, offset, offset + held.size());
    });
    return true;
}

TextureHandle GlesDevice::create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) {
    return create_texture_impl(desc, initial, false);
}

TextureHandle GlesDevice::create_texture_impl(const TextureDesc& desc, std::span<const std::uint8_t> initial, bool swapchain) {
    if (!check(desc.width > 0 && desc.height > 0 && desc.mips > 0 && desc.layers > 0, "create_texture: empty extent")) return {};
    if (!check(desc.format != Format::Unknown, "create_texture: unknown format")) return {};
    if (!check(gl_format(desc.format).internal != 0 && impl_->formats[static_cast<std::size_t>(desc.format)].sampled,
               "create_texture " + std::string(desc.name) + ": OpenGL ES has no " + std::string(format_name(desc.format)))) return {};
    if (!check(!(desc.type == TextureType::TextureCube && desc.layers > 1), "create_texture " + std::string(desc.name) + ": OpenGL ES 3 has no cube arrays")) return {};
    if (!check(desc.samples <= 1 || (desc.usage & (TextureUsage::Sampled | TextureUsage::Storage)) == 0,
               "create_texture " + std::string(desc.name) + ": a multisampled texture is a render target only on OpenGL ES (a renderbuffer, resolved by blit)")) return {};
    if (!check((desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead)) == 0 || supports_format(desc.format, desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead)),
               "create_texture: " + std::string(format_name(desc.format)) + " is not a storage format of this device")) return {};
    if (!check(transient_creation_valid(desc.usage, !initial.empty()), "create_texture: a Transient texture is a RenderTarget or DepthStencil attachment without initial bytes")) return {};
    if (!check_upload_state(desc)) return {};
    GlTexture t;
    t.desc = desc;
    t.NamedDesc<TextureDesc>::name = std::string(desc.name);
    t.desc.name = t.NamedDesc<TextureDesc>::name;
    if (desc.usage & TextureUsage::Bindless) {
        t.bindless = textures_idx_.allocate(desc.residency);
        // the slot map holds 256 global handles and 16 entries a window: a global handle never spills into a window's entries
        if (t.bindless != kInvalidBindless && desc.residency == BindlessResidency::Global && t.bindless >= kGlobalHandles) {
            textures_idx_.release(t.bindless);
            t.bindless = kInvalidBindless;
        }
        if (t.bindless == kInvalidBindless)
            core::emit(core::Severity::Error, "rhi", "OpenGL ES: no bindless index for the texture " + std::string(desc.name) +
                                                         (desc.residency == BindlessResidency::Global ? ": the 256 global handles are taken" : ": every window of the table is taken"));
    }
    if (!initial.empty()) count_create_with_data(desc.name);
    t.swapchain = swapchain;
    t.allocated_bytes = computed_texture_bytes(desc);
    const std::uint64_t bytes = t.allocated_bytes;
    allocated_.fetch_add(bytes, std::memory_order_relaxed);
    const TextureHandle h{textures_.allocate(std::move(t))};
    if (!swapchain) account_texture_created(bytes);
    GlTexture* item = textures_.get(h);
    if (item->bindless != kInvalidBindless) {
        const std::uint64_t entry = static_cast<std::uint64_t>(h.index) | static_cast<std::uint64_t>(h.generation) << 32;
        textures_idx_.write(item->bindless, &entry);
    }
    std::vector<std::uint8_t> data(initial.begin(), initial.end());
    impl_->post([this, item, data = std::move(data)] { impl_->create_texture(*item, data); });
    return h;
}

SamplerHandle GlesDevice::create_sampler(const SamplerDesc& desc) {
    GlSampler s;
    s.desc = desc;
    s.desc.name = {};
    s.bindless = samplers_idx_.allocate();
    const SamplerHandle h{samplers_.allocate(std::move(s))};
    GlSampler* item = samplers_.get(h);
    impl_->post([this, item] {
        Gl30& gl = impl_->gl;
        const SamplerDesc& d = item->desc;
        gl.glGenSamplers(1, &item->name);
        const GLuint n = item->name;
        const GLenum min = d.min == Filter::Linear ? (d.mip == Filter::Linear ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : (d.mip == Filter::Linear ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
        gl.glSamplerParameteri(n, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(min));
        gl.glSamplerParameteri(n, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(d.mag == Filter::Linear ? GL_LINEAR : GL_NEAREST));
        gl.glSamplerParameteri(n, GL_TEXTURE_WRAP_S, gl_address(d.u, impl_->mirror_clamp));
        gl.glSamplerParameteri(n, GL_TEXTURE_WRAP_T, gl_address(d.v, impl_->mirror_clamp));
        gl.glSamplerParameteri(n, GL_TEXTURE_WRAP_R, gl_address(d.w, impl_->mirror_clamp));
        gl.glSamplerParameterf(n, GL_TEXTURE_MIN_LOD, d.lod_min);
        gl.glSamplerParameterf(n, GL_TEXTURE_MAX_LOD, d.lod_max);
        if (d.compare) {
            gl.glSamplerParameteri(n, GL_TEXTURE_COMPARE_MODE, static_cast<GLint>(GL_COMPARE_REF_TO_TEXTURE));
            gl.glSamplerParameteri(n, GL_TEXTURE_COMPARE_FUNC, static_cast<GLint>(gl_compare(d.compare_op)));
        }
        if (impl_->anisotropy && d.max_anisotropy > 1.0f) gl.glSamplerParameterf(n, GL_TEXTURE_MAX_ANISOTROPY_EXT, d.max_anisotropy);
    });
    return h;
}

std::unique_ptr<ShaderObject> GlesDevice::create_shader(const ShaderDesc& desc) {
    JAGE_PROFILE_ZONE("create_shader", "rhi");
    CompiledObject counted(desc);
    if (std::unique_ptr<ShaderObject> kept = take_ahead(desc, counted)) return kept;
    if (!check(!desc.code.empty(), "create_shader: empty code")) return nullptr;
    const std::string_view head(reinterpret_cast<const char*>(desc.code.data()), std::min<std::size_t>(desc.code.size(), 256));
    if (!check(head.find("#version") != std::string_view::npos, "create_shader " + std::string(desc.name) + ": the code is no GLSL ES text")) return nullptr;
    const bool indexed = head.starts_with(shaders::kIndexedHead310);
    if (!check(indexed == indexed_, "create_shader " + std::string(desc.name) + ": the code is the " + (indexed ? "indexed" : "ladder") + " GLSL ES form and the class " +
                                         std::string(device_class_name(caps_.device_class)) + " takes the other"))
        return nullptr;
    if (!check(desc.stage != ShaderStage::Compute || es31_, "create_shader " + std::string(desc.name) + ": a compute stage needs the gl31 or gl32 class")) return nullptr;
    if (!check_parameter_buffers(desc.bindings, {}, "create_shader " + std::string(desc.name))) return nullptr;
    counted.from_source();
    return std::make_unique<GlesShader>(desc);
}

PipelineHandle GlesDevice::create_graphics_pipeline(const GraphicsPipelineDesc& desc) {
    JAGE_PROFILE_ZONE("create_pipeline", "rhi");
    CompiledObject counted(desc);
    if (!check(desc.vertex != nullptr && desc.vertex->stage() == ShaderStage::Vertex, "create_graphics_pipeline: vertex shader missing or wrong stage")) return counted_pipeline({});
    if (!check(desc.fragment == nullptr || desc.fragment->stage() == ShaderStage::Fragment, "create_graphics_pipeline: fragment shader has the wrong stage")) return counted_pipeline({});
    if (!check(desc.color_count <= kMaxColorTargets, "create_graphics_pipeline: too many color targets")) return counted_pipeline({});
    for (std::uint32_t i = 1; i < desc.color_count; ++i)
        if (!check(desc.blend[i] == desc.blend[0], call_on("create_graphics_pipeline", desc.name) + ": colour target " + std::to_string(i) + " blends or masks differently from target 0 and the GL device has no independent blend")) return counted_pipeline({});
    const auto* vs = static_cast<const GlesShader*>(desc.vertex);
    const auto* fs = static_cast<const GlesShader*>(desc.fragment);
    if (!check_parameter_buffers(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}, call_on("create_graphics_pipeline", desc.name))) return counted_pipeline({});
    // each stage's uniform blocks: gPush, JageSlotMap and JageRecordMap, then its parameter blocks, within the driver's limit
    const auto blocks = [](const GlesShader& sh) {
        std::uint32_t n = 3;
        for (const ShaderBinding& b : sh.bindings()) if (b.kind == BindingKind::ConstantBuffer && !is_engine_binding(b.name)) ++n;
        return n;
    };
    for (const auto& [sh, stage, limit] : {std::tuple{vs, "vertex", impl_->max_vertex_blocks}, std::tuple{fs, "fragment", impl_->max_fragment_blocks}}) {
        if (sh == nullptr) continue;
        const std::uint32_t n = blocks(*sh);
        if (!check(n <= static_cast<std::uint32_t>(std::max(limit, 0)), call_on("create_graphics_pipeline", desc.name) + ": its " + stage + " stage takes " + std::to_string(n) +
                                                                     " uniform blocks (gPush, JageSlotMap, JageRecordMap and its parameter blocks), the driver allows " + std::to_string(limit)))
            return counted_pipeline({});
    }
    const std::uint64_t listed = listed_pipeline_key(desc);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}));
    std::string error;
    bool lookup = false;
    std::shared_ptr<GlProgram> prog = impl_->link(vs, fs, desc.capture_outputs, error, lookup);
    if (prog == nullptr) { (void)check(false, call_on("create_graphics_pipeline", desc.name) + ": " + error); return counted_pipeline({}); }
    if (lookup) count_archive_lookups(1);
    else count_pipeline_miss();
    GlPipeline p;
    p.key = listed;
    p.program = std::move(prog);
    p.desc = desc;
    p.alpha_coverage = alpha_coverage_applies(desc);
    p.attributes.assign(desc.attributes.begin(), desc.attributes.end());
    p.layouts.assign(desc.vertex_buffers.begin(), desc.vertex_buffers.end());
    p.name = std::string(desc.name);
    for (DeclaredParameterBuffer& d : declared_parameter_buffers(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{})) {
        if (d.kind == BindingKind::ConstantBuffer && d.slot < kMaxParameterBuffers && p.program->block_bytes[d.slot] > 0) p.declared_buffers.push_back(std::move(d));
    }
    p.declared_textures = declared_parameter_textures(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{});
    p.desc.attributes = {};
    p.desc.vertex_buffers = {};
    p.desc.capture_outputs = {};
    p.desc.vertex = p.desc.fragment = nullptr;
    p.desc.name = {};
    return counted_pipeline(counted.made(PipelineHandle{pipelines_.allocate(std::move(p))}));
}

PipelineHandle GlesDevice::create_compute_pipeline(const ComputePipelineDesc& desc) {
    JAGE_PROFILE_ZONE("create_pipeline", "rhi");
    CompiledObject counted(desc);
    if (!check(es31_, call_on("create_compute_pipeline", desc.name) + ": the gl30 class has no compute (Capabilities::compute)")) return counted_pipeline({});
    if (!check(desc.compute != nullptr && desc.compute->stage() == ShaderStage::Compute, "create_compute_pipeline: compute shader missing or wrong stage")) return counted_pipeline({});
    const std::uint64_t listed = listed_pipeline_key(desc);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, static_cast<const GlesShader*>(desc.compute)->bindings()));
    std::string error;
    bool lookup = false;
    std::shared_ptr<GlProgram> prog = impl_->link(static_cast<const GlesShader*>(desc.compute), nullptr, {}, error, lookup);
    if (prog == nullptr) { (void)check(false, call_on("create_compute_pipeline", desc.name) + ": " + error); return counted_pipeline({}); }
    if (lookup) count_archive_lookups(1);
    else count_pipeline_miss();
    GlPipeline p;
    p.key = listed;
    p.compute = true;
    p.program = std::move(prog);
    p.name = std::string(desc.name);
    p.declared_buffers = declared_parameter_buffers(static_cast<const GlesShader*>(desc.compute)->bindings());
    p.declared_textures = declared_parameter_textures(static_cast<const GlesShader*>(desc.compute)->bindings());
    return counted_pipeline(counted.made(PipelineHandle{pipelines_.allocate(std::move(p))}));
}

QueryPoolHandle GlesDevice::create_query_pool(std::uint32_t timestamps) {
    if (!check(timestamps > 0, "create_query_pool: zero timestamps")) return {};
    GlQueryPool p;
    p.queries.assign(timestamps, 0);
    p.written.assign(timestamps, 0);
    const QueryPoolHandle h{pools_.allocate(std::move(p))};
    GlQueryPool* item = pools_.get(h);
    if (impl_->timer) impl_->post([this, item] { impl_->gl.glGenQueries(as_size(item->queries.size()), item->queries.data()); });
    return h;
}

void GlesDevice::destroy(BufferHandle h) {
    if (const GlBuffer* b = buffers_.retire(h)) { account_buffer_deferred(b->desc.size); defer(Deferred{Deferred::Buffer, h}); }
    else (void)check(false, "destroy: buffer handle is not alive");
}
void GlesDevice::destroy(TextureHandle h) {
    if (const GlTexture* t = textures_.retire(h)) { if (!t->swapchain) account_texture_deferred(t->allocated_bytes); defer(Deferred{Deferred::Texture, h}); }
    else (void)check(false, "destroy: texture handle is not alive");
}
void GlesDevice::destroy(SamplerHandle h) { if (samplers_.retire(h) != nullptr) defer(Deferred{Deferred::Sampler, h}); else (void)check(false, "destroy: sampler handle is not alive"); }
void GlesDevice::destroy(PipelineHandle h) { if (pipelines_.retire(h) != nullptr) defer(Deferred{Deferred::Pipeline, h}); else (void)check(false, "destroy: pipeline handle is not alive"); }
void GlesDevice::destroy(QueryPoolHandle h) { if (pools_.retire(h) != nullptr) defer(Deferred{Deferred::QueryPool, h}); else (void)check(false, "destroy: query pool handle is not alive"); }

void GlesDevice::release_deferred(const Deferred& d) {
    Impl& im = *impl_;
    switch (d.kind) {
        case Deferred::Buffer:
            im.post([this, h = d.handle] {
                buffers_.recycle_with(h, [&](GlBuffer& b) {
                    impl_->gl.glDeleteBuffers(1, &b.name);
                    for (const auto& w : b.records) { impl_->forget_texture(w.texture); impl_->gl.glDeleteTextures(1, &w.texture); }
                    impl_->forget_packed(&b);
                    buffers_idx_.release(b.bindless);
                    account_buffer_retired(b.desc.size);
                    allocated_.fetch_sub(b.desc.size, std::memory_order_relaxed);
                });
            });
            break;
        case Deferred::Texture:
            im.post([this, h = d.handle] {
                textures_.recycle_with(h, [&](GlTexture& t) {
                    impl_->forget_fbos(t.name != 0 ? t.name : t.renderbuffer);
                    if (t.name != 0) { impl_->forget_texture(t.name); impl_->gl.glDeleteTextures(1, &t.name); }
                    if (t.renderbuffer != 0) impl_->gl.glDeleteRenderbuffers(1, &t.renderbuffer);
                    textures_idx_.release(t.bindless);
                    if (!t.swapchain) account_texture_retired(t.allocated_bytes);
                    allocated_.fetch_sub(t.allocated_bytes, std::memory_order_relaxed);
                });
            });
            break;
        case Deferred::Sampler:
            im.post([this, h = d.handle] { samplers_.recycle_with(h, [&](GlSampler& s) { impl_->forget_sampler(s.name); impl_->gl.glDeleteSamplers(1, &s.name); samplers_idx_.release(s.bindless); }); });
            break;
        case Deferred::Pipeline: im.post([this, h = d.handle] { pipelines_.recycle(h); }); break;
        case Deferred::QueryPool:
            im.post([this, h = d.handle] {
                pools_.recycle_with(h, [&](GlQueryPool& p) { if (impl_->timer) impl_->gl.glDeleteQueries(as_size(p.queries.size()), p.queries.data()); });
            });
            break;
        case Deferred::Backend: break;
    }
}

std::uint32_t GlesDevice::bindless_index(BufferHandle h) const noexcept { const GlBuffer* b = buffers_.get(h); return b != nullptr ? b->bindless : kInvalidBindless; }
std::uint32_t GlesDevice::bindless_index(TextureHandle h) const noexcept { const GlTexture* t = textures_.get(h); return t != nullptr ? t->bindless : kInvalidBindless; }
std::uint32_t GlesDevice::bindless_index(SamplerHandle h) const noexcept { const GlSampler* s = samplers_.get(h); return s != nullptr ? s->bindless : kInvalidBindless; }
std::uint32_t GlesDevice::bindless_free(std::uint32_t window) const noexcept { return textures_idx_.free_in(window); }
bool GlesDevice::rebind_bindless(std::uint32_t index, TextureHandle to) {
    std::lock_guard lock(impl_->table_sampler_mutex);
    std::uint64_t before = 0, now = 0, after = 0;
    const bool had = textures_idx_.read(index, &before) && before != 0;
    // the sampled indices that read the old texture; a sampler whose index reads another texture by now goes
    std::vector<std::uint32_t> readers;
    for (auto it = impl_->table_samplers.begin(); it != impl_->table_samplers.end();) {
        if (!textures_idx_.read(it->first, &now) || now != it->second.entry) { it = impl_->table_samplers.erase(it); continue; }
        if (had && now == before) readers.push_back(it->first);
        ++it;
    }
    if (!textures_idx_.rebind(index, bindless_index(to))) return false;
    if (!textures_idx_.read(index, &after)) return true;
    // an index that moved to the new texture keeps its sampler
    for (const std::uint32_t at : readers)
        if (textures_idx_.read(at, &now) && now == after) impl_->table_samplers[at].entry = after;
    impl_->table_sampler_generation.fetch_add(1, std::memory_order_release);
    return true;
}
TextureDesc GlesDevice::texture_desc(TextureHandle h) const noexcept { const GlTexture* t = textures_.get(h); return t != nullptr ? t->desc : TextureDesc{}; }
std::uint64_t GlesDevice::buffer_size(BufferHandle h) const noexcept { const GlBuffer* b = buffers_.get(h); return b != nullptr ? b->desc.size : 0; }
void* GlesDevice::map(BufferHandle h) {
    GlBuffer* b = buffers_.get(h);
    if (!check(b != nullptr, "map: buffer handle is not alive")) return nullptr;
    if (!check(b->desc.memory != MemoryKind::Device, "map: device-local buffers are not mappable")) return nullptr;
    return b->shadow.data();
}

GlTexture* GlesDevice::table_texture(std::uint32_t index) const {
    std::uint64_t entry = 0;
    if (!textures_idx_.read(index, &entry) || entry == 0) return nullptr;
    const Handle h{static_cast<std::uint32_t>(entry), static_cast<std::uint32_t>(entry >> 32)};
    return const_cast<Pool<GlTexture>&>(textures_).get_held(h);
}

void GlesDevice::declared_indices(const GlTexture& t, std::uint32_t window, std::vector<std::uint32_t>& out) const {
    out.clear();
    if (t.bindless == kInvalidBindless) return;
    const std::uint32_t entry = slot_map_index(t.bindless);
    if (entry < kGlobalHandles || (entry < kSlotMapEntries && slot_window(t.bindless) == window)) out.push_back(t.bindless);
    textures_idx_.global_aliases(t.bindless, out);
}

void GlesDevice::set_table_sampler(std::uint32_t texture_index, SamplerHandle sampler) {
    const bool live = sampler.valid() && samplers_.alive(sampler);
    std::lock_guard lock(impl_->table_sampler_mutex);
    std::uint64_t entry = 0;
    if (live && textures_idx_.read(texture_index, &entry) && entry != 0) impl_->table_samplers[texture_index] = Impl::TableSampler{sampler, entry};
    else impl_->table_samplers.erase(texture_index);
    impl_->table_sampler_generation.fetch_add(1, std::memory_order_release);
}

CommandList* GlesDevice::create_command_list(QueueType queue, std::string_view name) {
    auto l = std::make_unique<GlesCommandList>(*this, queue, std::string(name));
    CommandList* raw = l.get();
    std::lock_guard lock(lists_mutex_);
    lists_.push_back(std::move(l));
    return raw;
}
void GlesDevice::destroy_command_list(CommandList* list) {
    // a list on its way through jage-gl is replayed first
    std::unique_ptr<GlesCommandList> gone;
    {
        std::lock_guard lock(lists_mutex_);
        for (auto it = lists_.begin(); it != lists_.end(); ++it)
            if (it->get() == list) { gone = std::move(*it); lists_.erase(it); break; }
    }
    if (!check(gone != nullptr, "destroy_command_list: unknown list")) return;
    GlesCommandList* raw = gone.release();
    impl_->post([raw] { delete raw; });
}

void GlesDevice::submitted_values(std::uint64_t (&out)[static_cast<int>(QueueType::Count)]) {
    std::lock_guard lock(frame_mutex_);
    for (int q = 0; q < static_cast<int>(QueueType::Count); ++q) out[q] = submitted_[q];
}

std::uint64_t GlesDevice::submitted_value(QueueType queue) const noexcept {
    if (static_cast<int>(queue) >= static_cast<int>(QueueType::Count)) return 0;
    std::lock_guard lock(frame_mutex_);
    return submitted_[static_cast<int>(queue)];
}

bool GlesDevice::clear_at_creation(TextureHandle texture, ResourceState after) {
    if (impl_->dead.load(std::memory_order_acquire)) return false;
    const GlTexture* t = textures_.get(texture);
    if (!check_clear_at_creation(t != nullptr ? &t->desc : nullptr, after)) return false;
    std::lock_guard lock(impl_->clears_mutex);
    impl_->clears.push_back(texture);
    return true;
}

void GlesDevice::flush_uploads() {
    // held until the batch is posted: a submit on another thread posts its lists behind it
    std::lock_guard lock(impl_->clears_mutex);
    if (impl_->clears.empty()) return;
    std::vector<TextureHandle> taken;
    taken.swap(impl_->clears);
    uploads_.batches.fetch_add(1, std::memory_order_relaxed);
    uploads_.clears.fetch_add(taken.size(), std::memory_order_relaxed);
    impl_->post([this, taken = std::move(taken)] { impl_->clear_new(taken); });
}

std::uint64_t GlesDevice::submit(QueueType queue, std::span<CommandList* const> lists) {
    JAGE_PROFILE_ZONE("submit", "rhi");
    flush_uploads();
    bool hold = false;
    if (queue == QueueType::Graphics && g_hold_next.load(std::memory_order_acquire)) {
        std::lock_guard held(g_hold_mutex);
        hold = g_hold_next.exchange(false, std::memory_order_acq_rel);
        if (hold) g_held = true;
    }
    std::vector<std::shared_ptr<const GlesRecording>> run;
    for (CommandList* l : lists) {
        auto* gl = static_cast<GlesCommandList*>(l);
        if (!check(gl->queue() == queue, "submit: a list recorded for another queue")) continue;
        if (!check(!gl->recording(), "submit: list is still recording")) continue;
        if (!check(gl->recorded() != nullptr, "submit: list was never recorded")) continue;
        run.push_back(gl->recorded());
        stats_.draws += gl->draws;
        stats_.dispatches += gl->dispatches;
        stats_.render_encoders += gl->render_encoders;
        stats_.compute_encoders += gl->compute_encoders;
        stats_.blit_encoders += gl->blit_encoders;
        ++stats_.command_lists;
    }
    std::uint64_t value;
    {
        std::lock_guard lock(frame_mutex_);
        value = ++submitted_[static_cast<int>(queue)];
        const std::uint64_t frame = frame_;
        {
            std::lock_guard counts(impl_->counts_mutex);
            ++impl_->frame_submits[frame];
            if (impl_->frame_submits.size() > 64) std::erase_if(impl_->frame_submits, [&](const auto& e) { return e.first + 32 < frame; });
        }
        // the post is inside the lock: values reach jage-gl in the order they were handed out
        impl_->post([this, run = std::move(run), queue, value, frame, hold] {
            if (hold) {
                std::unique_lock held(g_hold_mutex);
                g_hold_cv.wait(held, [] { return !g_held; });
            }
            impl_->replay_submit(run, static_cast<int>(queue), value, frame);
        });
    }
    return value;
}

void GlesDevice::wait(QueueType queue, std::uint64_t value) {
    JAGE_PROFILE_ZONE("wait", "rhi");
    Impl& im = *impl_;
    if (completed_value(queue) >= value) return;
    count_gpu_wait();
    if (im.on_thread()) {
        while (completed_value(queue) < value && !im.pending.empty()) im.poll(true);
        return;
    }
    std::unique_lock lock(im.mutex);
    im.done_cv.wait(lock, [&] { return completed_value(queue) >= value || im.dead.load(std::memory_order_acquire); });
}

void GlesDevice::wait_idle() {
    Impl& im = *impl_;
    flush_uploads();
    im.run([&] {
        while (!im.pending.empty()) im.poll(true);
        im.gl.glFinish();
    });
}

std::string GlesDevice::lost_reason() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->lost;
}

void GlesDevice::each_memory_resource(MemoryVisitFn visit, void* ctx) const {
    buffers_.each_held([&](const GlBuffer& b, bool alive) {
        visit(ctx, MemoryResourceEntry{b.NamedDesc<BufferDesc>::name, b.desc.size, 0, MemoryUse::Kind::Buffer, !alive});
    });
    textures_.each_held([&](const GlTexture& t, bool alive) {
        if (!t.swapchain) visit(ctx, MemoryResourceEntry{t.NamedDesc<TextureDesc>::name, t.allocated_bytes, 0, MemoryUse::Kind::Texture, !alive});
    });
}

bool GlesDevice::resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) {
    GlQueryPool* p = pools_.get(pool);
    if (!check(p != nullptr, "resolve_timestamps: pool is not alive")) return false;
    std::fill(out_ns.begin(), out_ns.end(), 0u);
    if (!impl_->timer) return false;
    bool ok = true;
    impl_->run([&] {
        Gl30& gl = impl_->gl;
        GLint disjoint = 0;
        gl.glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
        if (impl_->force_disjoint.exchange(false, std::memory_order_relaxed)) disjoint = 1;
        if (disjoint != 0) {
            impl_->timestamps_disjoint.fetch_add(1, std::memory_order_relaxed);
            ok = false;
            return;
        }
        const std::size_t n = std::min(out_ns.size(), p->queries.size());
        // a result the GPU has not written yet is no reading: the frame's times are left out, never taken as zero
        for (std::size_t i = 0; i < n; ++i) {
            if (p->written[i] == 0) continue;  // a generated name no counter wrote is no query object yet
            GLuint available = 0;
            gl.glGetQueryObjectuiv(p->queries[i], GL_QUERY_RESULT_AVAILABLE, &available);
            if (available == 0) {
                impl_->timestamps_unavailable.fetch_add(1, std::memory_order_relaxed);
                ok = false;
                return;
            }
            GLuint64 v = 0;
            impl_->ext.glGetQueryObjectui64vEXT(p->queries[i], GL_QUERY_RESULT, &v);
            out_ns[i] = v;
        }
        impl_->timestamps_resolved.fetch_add(1, std::memory_order_relaxed);
    });
    if (!ok) std::fill(out_ns.begin(), out_ns.end(), 0u);
    return ok;
}

SwapchainHandle GlesDevice::create_swapchain(const SwapchainDesc& desc) {
    const Format format = desc.format == Format::BGRA8Unorm ? Format::RGBA8Unorm : desc.format == Format::BGRA8Srgb ? Format::RGBA8Srgb : desc.format;
    if (!check(supports_format(format, TextureUsage::RenderTarget), "create_swapchain: " + std::string(format_name(desc.format)) + " is no render target here")) return {};
    GlSwapchain sc;
    sc.desc = desc;
    sc.desc.format = format;
    sc.vsync = std::min(desc.vsync_count, 4u);
    std::string error;
    impl_->run([&] {
        sc.surface = desc.headless ? impl_->ctx->create_pbuffer(std::max(1u, desc.width), std::max(1u, desc.height), error) : impl_->ctx->create_window_surface(desc.surface.layer_or_hwnd, error);
    });
    if (!check(sc.surface != nullptr, "create_swapchain: " + error)) return {};
    TextureDesc td;
    td.width = std::max(1u, desc.width);
    td.height = std::max(1u, desc.height);
    td.format = format;
    td.usage = TextureUsage::RenderTarget | TextureUsage::CopySource | TextureUsage::Sampled;
    td.name = "swapchain";
    sc.image = create_texture_impl(td, {}, true);
    return SwapchainHandle{swapchains_.allocate(std::move(sc))};
}
void GlesDevice::resize_swapchain(SwapchainHandle h, std::uint32_t width, std::uint32_t height) {
    GlSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "resize_swapchain: not alive")) return;
    destroy(sc->image);
    sc->desc.width = width;
    sc->desc.height = height;
    if (sc->desc.headless) {
        std::string error;
        impl_->run([&] {
            impl_->ctx->destroy_surface(sc->surface);
            sc->surface = impl_->ctx->create_pbuffer(std::max(1u, width), std::max(1u, height), error);
        });
        (void)check(sc->surface != nullptr, "resize_swapchain: " + error);
    }
    TextureDesc td;
    td.width = std::max(1u, width);
    td.height = std::max(1u, height);
    td.format = sc->desc.format;
    td.usage = TextureUsage::RenderTarget | TextureUsage::CopySource | TextureUsage::Sampled;
    td.name = "swapchain";
    sc->image = create_texture_impl(td, {}, true);
}
void GlesDevice::destroy_swapchain(SwapchainHandle h) {
    GlSwapchain* sc = swapchains_.retire(h);
    if (!check(sc != nullptr, "destroy_swapchain: not alive")) return;
    destroy(sc->image);
    impl_->run([&] { impl_->ctx->destroy_surface(sc->surface); });
    swapchains_.recycle(h);
}
void GlesDevice::set_vsync_count(SwapchainHandle h, std::uint32_t count) {
    GlSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "set_vsync_count: not alive")) return;
    const std::uint32_t c = std::min(count, 4u);
    impl_->post([sc, c] { sc->vsync = c; sc->vsync_dirty = true; });
}
std::uint32_t GlesDevice::vsync_count(SwapchainHandle h) const noexcept {
    const GlSwapchain* sc = swapchains_.get(h);
    return sc != nullptr ? sc->vsync : 1;
}
TextureHandle GlesDevice::acquire_image(SwapchainHandle h) {
    JAGE_PROFILE_ZONE("acquire_image", "rhi");
    const GlSwapchain* sc = swapchains_.get(h);
    return sc != nullptr ? sc->image : TextureHandle{};
}
bool GlesDevice::set_present_time(SwapchainHandle h, std::int64_t ns) {
    GlSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "set_present_time: not alive")) return false;
    // a pbuffer has no consumer that takes a time, and Android 7's EGL dereferences its missing window
    if (sc->desc.headless || ns <= 0 || !impl_->ctx->has_presentation_time()) return false;
    impl_->post([sc, ns] { sc->present_ns = ns; });
    return true;
}
void GlesDevice::present(SwapchainHandle h) {
    JAGE_PROFILE_ZONE("present", "rhi");
    GlSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "present: not alive")) return;
    GlTexture* image = textures_.get(sc->image);
    if (image == nullptr) return;
    impl_->post([this, sc, image] {
        Impl& im = *impl_;
        Gl30& gl = im.gl;
        if (!im.make_current_fb(sc->surface)) {
            // only EGL_CONTEXT_LOST loses the device: a surface the window system took fails this one present
            if (im.ctx->lost()) im.note_lost("eglMakeCurrent on the swapchain's surface failed");
            else if (!sc->unreached_warned) core::emit(core::Severity::Warning, "rhi", "OpenGL ES: present: eglMakeCurrent on the swapchain's surface failed, the image did not reach the surface (said once until a present reaches it)");
            sc->unreached_warned = !im.ctx->lost();
            (void)im.make_current_fb(nullptr);
            return;
        }
        sc->unreached_warned = false;
        if (sc->vsync_dirty) { im.ctx->swap_interval(sc->vsync); sc->vsync_dirty = false; }
        if (sc->present_ns > 0) {
            std::string time_error;
            if (!im.ctx->set_presentation_time(sc->surface, sc->present_ns, time_error))
                core::emit(core::Severity::Warning, "rhi", "OpenGL ES: present: " + time_error + ", the image goes out without its time");
            sc->present_ns = -1;
        }
        std::uint32_t w = image->desc.width, h2 = image->desc.height;
        (void)im.ctx->surface_size(sc->surface, w, h2);
        im.bind_read(*image, 0, 0);
        im.fb_bind(GL_DRAW_FRAMEBUFFER, 0);
        gl.glDisable(GL_SCISSOR_TEST);
        // row 0 of every image is its top: the window's row 0 is its bottom
        gl.glBlitFramebuffer(0, 0, as_int(image->desc.width), as_int(image->desc.height), 0, as_int(h2), as_int(w), 0, GL_COLOR_BUFFER_BIT,
                             w == image->desc.width && h2 == image->desc.height ? GL_NEAREST : GL_LINEAR);
        gl.glEnable(GL_SCISSOR_TEST);
        std::string error;
        if (!im.ctx->swap(sc->surface, error)) {
            if (im.ctx->lost()) im.note_lost(error);
            else core::emit(core::Severity::Warning, "rhi", "OpenGL ES: present: " + error + ", the image did not reach the surface");
        }
        (void)im.make_current_fb(nullptr);
    });
}

bool GlesDevice::swapchain_pixels(SwapchainHandle h, std::vector<std::uint8_t>& out, std::uint32_t& width, std::uint32_t& height) {
    GlSwapchain* sc = swapchains_.get(h);
    if (sc == nullptr || !sc->desc.headless) return false;
    bool ok = false;
    impl_->run([&] {
        Impl& im = *impl_;
        if (!im.ctx->surface_size(sc->surface, width, height) || !im.make_current_fb(sc->surface)) return;
        std::vector<std::uint8_t> rows(std::size_t{width} * height * 4);
        im.fb_bind(GL_READ_FRAMEBUFFER, 0);
        im.gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        im.gl.glReadPixels(0, 0, as_size(width), as_size(height), GL_RGBA, GL_UNSIGNED_BYTE, rows.data());
        (void)im.make_current_fb(nullptr);
        // the surface's row 0 is its bottom
        out.resize(rows.size());
        for (std::uint32_t y = 0; y < height; ++y) std::memcpy(out.data() + std::size_t{y} * width * 4, rows.data() + std::size_t{height - 1 - y} * width * 4, std::size_t{width} * 4);
        ok = true;
    });
    return ok;
}

void GlesDevice::pipeline_cache_flush() { impl_->flush_binaries(); }
std::uint32_t GlesDevice::compiles_at_once() const noexcept { return std::max(impl_->link_workers.load(std::memory_order_relaxed), 1u); }
void GlesDevice::mark_disjoint() noexcept { impl_->force_disjoint.store(true, std::memory_order_relaxed); }
void GlesDevice::mark_lost() { impl_->run([&] { impl_->note_lost("the GL context was marked lost (gles_mark_lost)"); }); }

std::string GlesDevice::indexed_failure() const {
    const std::lock_guard lock(impl_->failure_mutex);
    return impl_->first_failure;
}

GlesStats GlesDevice::stats() const noexcept {
    GlesStats s;
    s.programs_linked = impl_->linked.load(std::memory_order_relaxed);
    s.programs_from_binary = impl_->from_binary.load(std::memory_order_relaxed);
    s.binaries_refused = impl_->refused.load(std::memory_order_relaxed);
    s.capture_relinked = impl_->capture_relinked.load(std::memory_order_relaxed);
    s.link_compile_ns = impl_->link_compile_ns.load(std::memory_order_relaxed);
    s.link_link_ns = impl_->link_link_ns.load(std::memory_order_relaxed);
    s.link_binary_ns = impl_->link_binary_ns.load(std::memory_order_relaxed);
    s.link_adopt_ns = impl_->link_adopt_ns.load(std::memory_order_relaxed);
    s.link_text_bytes = impl_->link_text_bytes.load(std::memory_order_relaxed);
    s.link_binary_bytes = impl_->link_binary_bytes.load(std::memory_order_relaxed);
    s.link_call_ns = impl_->link_call_ns.load(std::memory_order_relaxed);
    s.link_workers = impl_->link_workers.load(std::memory_order_relaxed);
    s.link_jobs_queued = impl_->link_jobs_queued.load(std::memory_order_relaxed);
    s.link_jobs_held = impl_->link_jobs_held.load(std::memory_order_relaxed);
    s.links_on_workers = impl_->links_on_workers.load(std::memory_order_relaxed);
    s.links_inline = impl_->links_inline.load(std::memory_order_relaxed);
    s.links_needed = impl_->links_needed.load(std::memory_order_relaxed);
    s.handovers_refused = impl_->handovers_refused.load(std::memory_order_relaxed);
    s.link_wait_ns = impl_->link_wait_ns.load(std::memory_order_relaxed);
    s.link_needed_wait_max_ns = impl_->link_needed_wait_max_ns.load(std::memory_order_relaxed);
    s.link_worker_start_ns = impl_->link_worker_start_ns.load(std::memory_order_relaxed);
    s.pack_writes = impl_->pack_writes.load(std::memory_order_relaxed);
    s.pack_writes_late = impl_->pack_writes_late.load(std::memory_order_relaxed);
    s.framebuffer_binds = impl_->fb_binds.load(std::memory_order_relaxed);
    s.timestamps_resolved = impl_->timestamps_resolved.load(std::memory_order_relaxed);
    s.timestamps_disjoint = impl_->timestamps_disjoint.load(std::memory_order_relaxed);
    s.timestamps_unavailable = impl_->timestamps_unavailable.load(std::memory_order_relaxed);
    s.record_bytes = impl_->record_bytes.load(std::memory_order_relaxed);
    s.draws_skipped = skipped_draws_.load(std::memory_order_relaxed);
    s.version_major = impl_->driver_major;
    s.version_minor = impl_->driver_minor;
    return s;
}
std::uint32_t GlesDevice::bound_units(GlesUnit* out, std::uint32_t capacity) const noexcept {
    std::uint32_t n = 0;
    impl_->run([&] {
        const Impl& im = *impl_;
        if (im.last_program == nullptr) return;
        const UnitPlan& u = im.last_program->plan;
        n = u.units;
        // each unit as the last draw's program reads it: the target of its sampler's type
        std::vector<std::uint32_t> type(u.units, kSlots2D);
        for (std::uint32_t t = 0; t < kSlotTypes; ++t)
            for (std::uint32_t i = 0; i < u.count[t]; ++i) if (u.base[t] + i < type.size()) type[u.base[t] + i] = t;
        for (const UnitPlan::Param& param : u.params) if (param.unit < type.size()) type[param.unit] = target_type(param.target);
        for (std::uint32_t i = 0; i < n && i < capacity; ++i) {
            const Impl::UnitState st = i < im.unit_state.size() ? im.unit_state[i] : Impl::UnitState{};
            out[i] = GlesUnit{st.texture[type[i]], st.sampler, kSlotTargets[type[i]]};
        }
    });
    return n;
}
void GlesDevice::limit_uniform_blocks(std::uint32_t vertex, std::uint32_t fragment) noexcept {
    impl_->max_vertex_blocks = std::min(impl_->max_vertex_blocks, static_cast<GLint>(vertex));
    impl_->max_fragment_blocks = std::min(impl_->max_fragment_blocks, static_cast<GLint>(fragment));
}
std::uint32_t GlesDevice::unit_texture(std::uint32_t unit, std::uint32_t type) const noexcept {
    std::uint32_t name = 0;
    impl_->run([&] { if (unit < impl_->unit_state.size() && type < kSlotTypes) name = impl_->unit_state[unit].texture[type]; });
    return name;
}
std::vector<PassBindingCounts> GlesDevice::counts_of(std::uint64_t fence, std::uint64_t frame, BindingCounts& out, bool& found) const {
    std::vector<PassBindingCounts> passes;
    std::lock_guard lock(impl_->counts_mutex);
    out = {};
    std::uint32_t seen = 0;
    const auto add = [&](const Impl::Counted& c) {
        ++seen;
        for (std::uint64_t BindingCounts::*f : {&BindingCounts::unit_binds, &BindingCounts::sampler_binds, &BindingCounts::slot_map_writes, &BindingCounts::record_map_writes, &BindingCounts::program_binds, &BindingCounts::draws}) out.*f += c.total.*f;
        for (const PassBindingCounts& pc : c.passes) {
            auto it = std::find_if(passes.begin(), passes.end(), [&](const PassBindingCounts& q) { return q.pass == pc.pass; });
            if (it == passes.end()) it = passes.insert(passes.end(), PassBindingCounts{pc.pass, {}});
            for (std::uint64_t BindingCounts::*f : {&BindingCounts::unit_binds, &BindingCounts::sampler_binds, &BindingCounts::slot_map_writes, &BindingCounts::record_map_writes, &BindingCounts::program_binds, &BindingCounts::draws}) it->counts.*f += pc.counts.*f;
        }
    };
    if (fence != 0) {
        for (const Impl::Counted& c : impl_->counted) if (c.queue == static_cast<int>(QueueType::Graphics) && c.value == fence) add(c);
        found = seen == 1;
    } else {
        for (const Impl::Counted& c : impl_->counted) if (c.frame == frame) add(c);
        const auto it = impl_->frame_submits.find(frame);
        found = seen > 0 && it != impl_->frame_submits.end() && it->second == seen;
    }
    return passes;
}

// ---- replay on jage-gl ----

// The buffers the submit's draws will read through the pack, each draw's largest left out as bind_resources does (it has a record texture of its own).
// They are packed together before any draw of the submit binds the pack: a write to a pack a queued draw reads makes the driver copy it whole.
void GlesDevice::Impl::collect_packed(const std::vector<std::shared_ptr<const GlesRecording>>& lists) {
    submit_packed.clear();
    submit_prepacked = false;
    for (const std::shared_ptr<const GlesRecording>& l : lists) {
        const GlPipeline* pipe = nullptr;
        std::array<ReplayState::Bound, kParameterSlotLimit> storage{};
        for (const Cmd& c : l->cmds) {
            if (c.op == Op::Pipeline) pipe = static_cast<const GlPipeline*>(c.p0);
            else if (c.op == Op::ParamBuffer && static_cast<BindingKind>(c.a) == BindingKind::StorageBuffer && c.b < kParameterSlotLimit) storage[c.b] = ReplayState::Bound{static_cast<GlBuffer*>(c.p0), c.x};
            else if (c.op == Op::Draw || c.op == Op::DrawIndexed || c.op == Op::DrawIndirect || c.op == Op::DrawIndexedIndirect || c.op == Op::Capture) {
                // a capture draws with the pipeline it names, as its replay does
                const GlPipeline* drawn = c.op == Op::Capture ? static_cast<const GlPipeline*>(c.p0) : pipe;
                if (drawn == nullptr || drawn->program == nullptr || drawn->compute) continue;
                const GlBuffer* own = nullptr;
                std::uint64_t own_bytes = 0;
                for (const std::uint32_t slot : drawn->program->storage_slots) {
                    if (slot >= kMaxParameterBuffers || storage[slot].buffer == nullptr) continue;
                    const std::uint64_t bytes = storage[slot].record_bytes();
                    if (own == nullptr || bytes > own_bytes) { own = storage[slot].buffer; own_bytes = bytes; }
                }
                for (const std::uint32_t slot : drawn->program->storage_slots) {
                    if (slot >= kMaxParameterBuffers) continue;
                    GlBuffer* b = storage[slot].buffer;
                    if (b != nullptr && b != own && std::find(submit_packed.begin(), submit_packed.end(), b) == submit_packed.end()) submit_packed.push_back(b);
                }
            }
        }
    }
}

void GlesDevice::Impl::replay_submit(const std::vector<std::shared_ptr<const GlesRecording>>& lists, int queue, std::uint64_t value, std::uint64_t frame) {
    Pending p{nullptr, queue, value, {}, {}};
    counting = Counted{queue, value, frame, {}, {}};
    counting_pass = -1;
    if (!dead.load(std::memory_order_acquire)) {
        begin_submit();
        collect_packed(lists);
        for (const std::shared_ptr<const GlesRecording>& l : lists) {
            ReplayState r;
            r.readbacks = &p.readbacks;
            replay(*l, r);
        }
        gl.glBindVertexArray(vao);
    }
    p.counted = std::move(counting);
    counting = Counted{};
    counting_pass = -1;
    p.fence = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    gl.glFlush();
    if (p.fence == nullptr) { complete(p); return; }
    pending.push_back(std::move(p));
}

void GlesDevice::Impl::clear_new(const std::vector<TextureHandle>& taken) {
    if (dead.load(std::memory_order_acquire)) return;
    for (const TextureHandle h : taken) {
        if (dev.textures_.get_held(h) == nullptr) continue;
        RenderPassDesc desc;
        desc.name = "clear-at-creation";
        desc.color_count = 1;
        desc.colors[0].texture = h;
        desc.colors[0].load = LoadOp::Clear;
        for (float& c : desc.colors[0].clear) c = 0.0f;
        ReplayState r;
        begin_pass(r, desc);
        end_pass(r);
    }
    counting = Counted{};
    counting_pass = -1;
}

GLuint GlesDevice::Impl::sampler_for(const GlTexture& t, std::uint32_t index) {
    const Format f = t.desc.format;
    // integer and depth textures and 32-bit floats without linear filtering are incomplete under a filtering sampler
    const bool nearest = format_is_integer(f) || format_is_depth(f) || !formats[static_cast<std::size_t>(f)].linear;
    if (index != kInvalidBindless) {
        std::lock_guard lock(table_sampler_mutex);
        if (const auto it = table_samplers.find(index); it != table_samplers.end()) {
            std::uint64_t entry = 0;
            const GlSampler* sm = dev.samplers_.get(it->second.sampler);
            if (sm == nullptr || !dev.textures_idx_.read(index, &entry) || entry != it->second.entry) table_samplers.erase(it);
            else if (sm->name != 0 && (!nearest || sm->desc.compare || (sm->desc.min == Filter::Nearest && sm->desc.mag == Filter::Nearest))) return sm->name;
        }
    }
    return nearest ? nearest_clamp : linear_clamp;
}

void GlesDevice::Impl::set_levels(GlTexture& t, std::uint32_t mip, std::uint32_t mips) {
    if (t.name == 0) return;
    const GLint base = static_cast<GLint>(mip), max = static_cast<GLint>(mip + mips - 1);
    if (t.base_level == base && t.max_level == max) return;
    bind_scratch(t.target, t.name);
    gl.glTexParameteri(t.target, GL_TEXTURE_BASE_LEVEL, base);
    gl.glTexParameteri(t.target, GL_TEXTURE_MAX_LEVEL, max);
    t.base_level = base;
    t.max_level = max;
}

void GlesDevice::Impl::apply_state(ReplayState& r) {
    const GlPipeline& p = *r.pipeline;
    use_program(p.program->name);
    r.state_dirty = false;
    if (p.compute) return;
    const GraphicsPipelineDesc& d = p.desc;
    const BlendState& b = d.blend[0];
    if (d.color_count > 0 && b.enabled) {
        gl.glEnable(GL_BLEND);
        gl.glBlendFuncSeparate(gl_blend(b.src_color), gl_blend(b.dst_color), gl_blend(b.src_alpha), gl_blend(b.dst_alpha));
        gl.glBlendEquationSeparate(gl_blend_op(b.color_op), gl_blend_op(b.alpha_op));
    } else {
        gl.glDisable(GL_BLEND);
    }
    const std::uint8_t m = d.color_count > 0 ? b.write_mask : std::uint8_t{0};
    gl.glColorMask((m & 1) != 0, (m & 2) != 0, (m & 4) != 0, (m & 8) != 0);
    if (d.depth.test) { gl.glEnable(GL_DEPTH_TEST); gl.glDepthFunc(gl_compare(d.depth.compare)); }
    else gl.glDisable(GL_DEPTH_TEST);
    gl.glDepthMask(d.depth.write);
    const StencilState& st = d.depth.stencil;
    if (st.enabled) {
        gl.glEnable(GL_STENCIL_TEST);
        gl.glStencilFuncSeparate(GL_FRONT_AND_BACK, gl_compare(st.compare), r.stencil_ref, st.read_mask);
        gl.glStencilOpSeparate(GL_FRONT_AND_BACK, gl_stencil(st.fail), gl_stencil(st.depth_fail), gl_stencil(st.pass));
        gl.glStencilMaskSeparate(GL_FRONT_AND_BACK, st.write_mask);
    } else {
        gl.glDisable(GL_STENCIL_TEST);
    }
    if (d.raster.cull == CullMode::None) gl.glDisable(GL_CULL_FACE);
    else { gl.glEnable(GL_CULL_FACE); gl.glCullFace(d.raster.cull == CullMode::Front ? GL_FRONT : GL_BACK); }
    // the vertex stages flip y, which turns the winding: the front face swaps
    gl.glFrontFace(d.raster.front == FrontFace::CounterClockwise ? GL_CW : GL_CCW);
    if (d.raster.depth_bias != 0.0f || d.raster.slope_bias != 0.0f) { gl.glEnable(GL_POLYGON_OFFSET_FILL); gl.glPolygonOffset(d.raster.slope_bias, d.raster.depth_bias); }
    else gl.glDisable(GL_POLYGON_OFFSET_FILL);
    if (p.alpha_coverage) gl.glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    else gl.glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
}

void GlesDevice::Impl::apply_attribs(ReplayState& r, std::span<const ReplayState::Bound> buffers, std::int64_t base_vertex) {
    const GlPipeline& p = *r.pipeline;
    std::uint32_t enabled = 0;
    for (const VertexAttribute& a : p.attributes) {
        if (a.buffer >= buffers.size() || buffers[a.buffer].buffer == nullptr || a.location >= 32) continue;
        GlBuffer& vb = *buffers[a.buffer].buffer;
        const VertexBufferLayout layout = a.buffer < p.layouts.size() ? p.layouts[a.buffer] : VertexBufferLayout{};
        sync_upload(vb, buffers[a.buffer].offset, vb.desc.size);
        const AttribFormat f = attrib_format(a.format);
        const std::int64_t shift = layout.per_instance || layout.constant ? 0 : base_vertex * static_cast<std::int64_t>(layout.stride);
        const std::int64_t at = static_cast<std::int64_t>(buffers[a.buffer].offset + a.offset) + shift;
        gl.glBindBuffer(GL_ARRAY_BUFFER, vb.name);
        if (f.integer) gl.glVertexAttribIPointer(a.location, f.size, f.type, as_size(layout.constant ? 0u : layout.stride), offset_ptr(static_cast<std::uint64_t>(std::max<std::int64_t>(at, 0))));
        else gl.glVertexAttribPointer(a.location, f.size, f.type, f.normalized, as_size(layout.constant ? 0u : layout.stride), offset_ptr(static_cast<std::uint64_t>(std::max<std::int64_t>(at, 0))));
        // a constant attribute reads element 0 for every vertex and instance: a divisor no instance count reaches
        gl.glVertexAttribDivisor(a.location, layout.constant ? 0x7FFFFFFFu : layout.per_instance ? 1u : 0u);
        gl.glEnableVertexAttribArray(a.location);
        enabled |= 1u << a.location;
    }
    for (GLuint l = 0; l < 32; ++l)
        if ((enabled_attribs & ~enabled & (1u << l)) != 0) gl.glDisableVertexAttribArray(l);
    enabled_attribs = enabled;
    r.attribs_dirty = false;
    r.attrib_base = base_vertex;
}

bool GlesDevice::Impl::bind_resources(ReplayState& r, bool compute) {
    const GlPipeline& p = *r.pipeline;
    const GlProgram& prog = *p.program;
    const UnitPlan& u = prog.plan;
    if (r.state_dirty) apply_state(r);
    if (last_program.get() != &prog) last_program = p.program;
    if (compute) {
        for (std::uint32_t s = 0; s < kParameterSlotLimit; ++s) {
            if (r.storage[s].buffer == nullptr) continue;
            GlBuffer& b = *r.storage[s].buffer;
            const auto offset = r.storage[s].offset;
            const auto bytes = std::min(b.desc.size - offset, dev.caps_.max_storage_range);
            sync_upload(b, offset, offset + bytes);
            gl.glBindBufferRange(GL_SHADER_STORAGE_BUFFER, s, b.name, as_ptr(offset), as_ptr(bytes));
        }
        for (const std::uint32_t s : prog.storage_slots)
            if (s < kParameterSlotLimit && r.storage[s].buffer != nullptr) r.storage[s].buffer->shadow_stale = r.storage[s].buffer->shadowed;
        for (const ReplayState::Tex& t : r.textures) {
            if (t.kind != BindingKind::StorageTexture || t.texture->name == 0) continue;
            // an image unit whose level lies outside the texture's levels is invalid: its stores are dropped
            GlTexture& image = *t.texture;
            if (image.max_level >= image.base_level && std::find(prog.image_slots.begin(), prog.image_slots.end(), t.slot) != prog.image_slots.end()) {
                const std::uint32_t lo = std::min(static_cast<std::uint32_t>(image.base_level), t.range.mip);
                set_levels(image, lo, std::max(static_cast<std::uint32_t>(image.max_level), t.range.mip) + 1 - lo);
            }
            const bool layered = t.texture->desc.type != TextureType::Texture2D && t.range.layers > 1;
            const GLenum access = (t.texture->desc.usage & TextureUsage::StorageRead) != 0 ? GL_READ_WRITE : GL_WRITE_ONLY;
            gl31.glBindImageTexture(t.slot, t.texture->name, as_int(t.range.mip), layered, as_int(t.range.layer), access, gl_format(t.texture->desc.format).internal);
        }
    }
    std::array<RecordMapEntry, kMaxParameterBuffers> record_map{};
    const bool records = !compute && !prog.storage_slots.empty();
    if (records) {
        GlBuffer* own = nullptr;
        GLuint own_texture = 0;
        std::uint64_t own_bytes = 0;
        for (const std::uint32_t s : prog.storage_slots) {
            const ReplayState::Bound& bound = r.storage[s];
            if (bound.buffer == nullptr) continue;
            const std::uint64_t bytes = bound.record_bytes();
            if (own == nullptr || bytes > own_bytes) { own = bound.buffer; own_bytes = bytes; }
        }
        const GlBuffer* to_pack[kMaxParameterBuffers];
        std::size_t to_pack_count = 0;
        for (const std::uint32_t s : prog.storage_slots)
            if (s < kMaxParameterBuffers && r.storage[s].buffer != nullptr && r.storage[s].buffer != own) to_pack[to_pack_count++] = r.storage[s].buffer;
        // the submit's first draw that reads the pack packs every buffer the submit's draws read, before any of them binds it
        if (!submit_prepacked && to_pack_count > 0) {
            submit_prepacked = true;
            std::vector<const GlBuffer*> all;
            for (GlBuffer* b : submit_packed) if (!b->shadow_stale) all.push_back(b);
            const std::uint64_t all_texels = pack_texels_needed(all.data(), all.size());
            if (all_texels > 0 && reserve_pack(all_texels + pack_texels_needed(to_pack, to_pack_count))) {
                std::uint32_t ignored = 0;
                for (GlBuffer* b : submit_packed) if (!b->shadow_stale && !pack_record(*b, 0, ignored)) break;
            }
        }
        const std::uint64_t pack_texels = pack_texels_needed(to_pack, to_pack_count);
        if (pack_texels > 0 && !reserve_pack(pack_texels)) { core::emit(core::Severity::Error, "rhi", "OpenGL ES: the frame's record texture is full"); return false; }
        for (const std::uint32_t s : prog.storage_slots) {
            const ReplayState::Bound& bound = r.storage[s];
            if (bound.buffer == nullptr || s >= kMaxParameterBuffers) continue;
            GlBuffer& b = *bound.buffer;
            if (b.shadow_stale) {
                core::emit(core::Severity::Error, "rhi", "OpenGL ES: a draw reads the storage buffer " + std::string(b.desc.name) + ", which the GPU wrote: a draw reads only buffers the CPU wrote (manual 08, \"OpenGL ES device\")");
                return false;
            }
            if (&b == own) {
                const GLuint texture = own_record(b, bound.offset, record_map[s]);
                if (texture == 0 || (own_texture != 0 && own_texture != texture)) {
                    core::emit(core::Severity::Error, "rhi", "OpenGL ES: the draw needs incompatible record windows");
                    return false;
                }
                own_texture = texture;
            } else {
                std::uint32_t first = 0;
                if (!pack_record(b, bound.offset, first)) { core::emit(core::Severity::Error, "rhi", "OpenGL ES: the frame's record texture is full"); return false; }
                record_map[s] = RecordMapEntry{1, first, 0, 0};
            }
        }
        bind_unit(0, kSlots2D, own_texture, nearest_clamp);
        // a draw that packs nothing reads no pack: its unit holds nothing, whatever the submits before packed
        if (to_pack_count > 0) { bind_unit(1, kSlots2D, pack, nearest_clamp); pack_bound = true; }
        else bind_unit(1, kSlots2D, 0, 0);
    }
    // each type's units go to the pass's declared reads in order, then to the window's textures in entry order (manual 08, "OpenGL ES device")
    std::array<std::uint32_t, kSlotTypes> filled{};
    if (u.slot_map) {
        const PlacementKey key{r.uses_version, dev.textures_idx_.generation(), table_sampler_generation.load(std::memory_order_acquire), r.window, u.base, u.count};
        if (!placed_valid || !(key == placed_key)) {
            placed.clear();
            placed_map.fill(0);
            std::array<std::uint32_t, kSlotTypes> next{}, wanted{}, declared_reads{};
            std::array<const GlTexture*, kSlotTypes> left_out{};
            std::array<std::uint32_t, kSlotTypes> left_out_entry{};
            const auto place = [&](GlTexture& t, std::uint32_t index, std::uint32_t entry) {
                const std::uint32_t type = slot_type(t.desc);
                if (u.count[type] == 0) return;
                ++wanted[type];
                if (next[type] >= u.count[type]) {
                    if (left_out[type] == nullptr && entry >= kGlobalHandles) { left_out[type] = &t; left_out_entry[type] = entry - kGlobalHandles; }
                    return;
                }
                const std::uint32_t ordinal = next[type]++;
                if (t.max_level < 0) set_levels(t, 0, t.desc.mips);
                placed.push_back(Placed{u.base[type] + ordinal, type, t.name, sampler_for(t, index)});
                placed_map[entry] = slot_map_entry(ordinal);
            };
            std::vector<std::uint32_t> declared;
            for (GlTexture* t : r.uses) {
                if (t->name == 0) continue;
                dev.declared_indices(*t, r.window, declared);
                for (const std::uint32_t index : declared) place(*t, index, slot_map_index(index));
            }
            declared_reads = wanted;
            const std::uint32_t first = dev.textures_idx_.window_base(r.window);
            for (std::uint32_t o = 0; o < kWindowSlots; ++o) {
                GlTexture* t = dev.table_texture(first + o);
                if (t == nullptr || t->name == 0 || placed_map[kGlobalHandles + o] != 0) continue;
                place(*t, first + o, kGlobalHandles + o);
            }
            // the list checked the window at record time; the submit's window may hold more
            for (std::uint32_t type = 0; type < kSlotTypes; ++type) {
                if (wanted[type] <= u.count[type]) continue;
                if (p.first_overflow()) {
                    static constexpr std::string_view kNames[kSlotTypes] = {"2D", "cube", "array", "3D"};
                    const std::string tn(kNames[type]), what = std::string(compute ? "a dispatch" : "a draw") + " with the pipeline " + (p.name.empty() ? std::string("(unnamed)") : p.name);
                    const std::string units_text = std::to_string(u.count[type]) + " " + tn + " units (manual 08, \"OpenGL ES device\")";
                    if (declared_reads[type] > u.count[type])
                        core::emit(core::Severity::Error, "rhi", "OpenGL ES: " + what + ": " + std::to_string(declared_reads[type]) + " " + tn + " textures declared with use_resources, the program has " + units_text);
                    else
                        core::emit(core::Severity::Error, "rhi", "OpenGL ES: " + what + ": the texture " + (left_out[type] != nullptr ? std::string(left_out[type]->desc.name) : std::string("(unnamed)")) + " (window " + std::to_string(r.window) +
                                                                     ", entry " + std::to_string(left_out_entry[type]) + ") has no " + tn + " unit at the submit: " + std::to_string(wanted[type]) + " " + tn + " textures for the pass and its window, the program has " + units_text);
                }
                placed_valid = false;
                if (!compute) dev.count_skipped_draw();
                return false;
            }
            placed_count = next;
            placed_key = key;
            placed_valid = true;
        }
        for (const Placed& pl : placed) bind_unit(pl.unit, pl.type, pl.texture, pl.sampler);
        filled = placed_count;
    }
    // a slot unit the linked program reads and the placement leaves out holds no texture and no sampler
    for (std::uint32_t type = 0; type < kSlotTypes; ++type)
        for (std::uint32_t i = filled[type]; i < u.live[type]; ++i) bind_unit(u.base[type] + i, type, 0, 0);
    for (const UnitPlan::Param& param : u.params) {
        const auto it = std::find_if(r.textures.begin(), r.textures.end(), [&](const ReplayState::Tex& t) { return t.slot == param.slot && t.kind == BindingKind::Texture; });
        if (it == r.textures.end() || it->texture->name == 0) { bind_unit(param.unit, target_type(param.target), 0, 0); continue; }
        GlTexture& t = *it->texture;
        std::uint32_t mips = it->range.mips;
        // a dispatch that reads one mip and stores into a later one keeps both inside the levels
        if (compute) {
            for (const ReplayState::Tex& image : r.textures)
                if (image.kind == BindingKind::StorageTexture && image.texture == &t && std::find(prog.image_slots.begin(), prog.image_slots.end(), image.slot) != prog.image_slots.end()) {
                    if (image.range.mip < it->range.mip) {
                        core::emit(core::Severity::Error, "rhi", "OpenGL ES: a dispatch stores into mip " + std::to_string(image.range.mip) + " of the texture " + std::string(t.desc.name) + " and reads from mip " + std::to_string(it->range.mip) +
                                                                     ": a read mip lies below the stored ones (manual 08, \"OpenGL ES device\")");
                        return false;
                    }
                    mips = std::max(mips, image.range.mip + 1 - it->range.mip);
                }
        }
        set_levels(t, it->range.mip, mips);
        bind_unit(param.unit, target_type(t.target), t.name, sampler_for(t, t.bindless));
    }
    // the stream: a write that grows it orphans the ranges bound before it in this draw, so the draw writes them once more
    for (int round = 0; round < 2; ++round) {
        const std::uint64_t orphaned = orphans;
        if (prog.push_bytes > 0) {
            const std::uint64_t at = stream_write(r.push.data(), std::min<std::uint64_t>(r.push.size(), prog.push_bytes), prog.push_bytes);
            gl.glBindBufferRange(GL_UNIFORM_BUFFER, kPushBinding, stream, as_ptr(at), as_ptr(prog.push_bytes));
        }
        for (std::uint32_t s = 0; s < kMaxParameterBuffers; ++s) {
            const std::uint32_t size = prog.block_bytes[s];
            if (size == 0 || r.constants[s].buffer == nullptr) continue;
            GlBuffer& b = *r.constants[s].buffer;
            const std::uint64_t off = r.constants[s].offset;
            sync_upload(b, off, off + size);
            if (off % static_cast<std::uint64_t>(ubo_align) == 0 && off + size <= b.desc.size) {
                gl.glBindBufferRange(GL_UNIFORM_BUFFER, kParameterBinding + s, b.name, as_ptr(off), as_ptr(size));
            } else if (b.shadowed && !b.shadow_stale) {
                const std::uint64_t n = off < b.desc.size ? std::min<std::uint64_t>(size, b.desc.size - off) : 0;
                const std::uint64_t at = stream_write(b.shadow.data() + off, n, size);
                gl.glBindBufferRange(GL_UNIFORM_BUFFER, kParameterBinding + s, stream, as_ptr(at), as_ptr(size));
            } else {
                core::emit(core::Severity::Error, "rhi", "OpenGL ES: the constant buffer " + std::string(b.desc.name) + " at offset " + std::to_string(off) + " is not aligned to " + std::to_string(ubo_align) + " bytes and has no CPU copy");
                return false;
            }
        }
        // the maps: written only when they differ from the ones this submit's stream holds
        if (records && u.record_map && (!record_map_written || record_map != written_record_map || written_pack_generation != pack_generation)) {
            const std::uint64_t at = stream_write(record_map.data(), sizeof record_map, sizeof record_map);
            gl.glBindBufferRange(GL_UNIFORM_BUFFER, kRecordMapBinding, stream, as_ptr(at), as_ptr(sizeof record_map));
            written_record_map = record_map;
            written_pack_generation = pack_generation;
            record_map_written = true;
            tally(&BindingCounts::record_map_writes);
        }
        if (u.slot_map && (!slot_map_written || placed_map != written_slot_map)) {
            const std::uint64_t at = stream_write(placed_map.data(), sizeof placed_map, sizeof placed_map);
            gl.glBindBufferRange(GL_UNIFORM_BUFFER, kSlotMapBinding, stream, as_ptr(at), as_ptr(sizeof placed_map));
            written_slot_map = placed_map;
            slot_map_written = true;
            tally(&BindingCounts::slot_map_writes);
        }
        if (orphans == orphaned) break;
    }
    if (!compute) tally(&BindingCounts::draws);
    return true;
}

void GlesDevice::Impl::begin_pass(ReplayState& r, const RenderPassDesc& desc) {
    r.pass = &desc;
    {
        const std::string_view name = !desc.name.empty() ? desc.name : !r.markers.empty() ? r.markers.back() : std::string_view("unnamed");
        const auto it = std::find_if(counting.passes.begin(), counting.passes.end(), [&](const PassBindingCounts& c) { return c.pass == name; });
        counting_pass = static_cast<int>(it - counting.passes.begin());
        if (it == counting.passes.end()) counting.passes.push_back(PassBindingCounts{std::string(name), {}});
    }
    std::string key;
    std::vector<GLuint> names;
    std::vector<GlTexture*> colors(desc.color_count, nullptr);
    GlTexture* depth = desc.depth.texture.valid() ? dev.textures_.get_held(desc.depth.texture) : nullptr;
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        colors[i] = dev.textures_.get_held(desc.colors[i].texture);
        if (colors[i] == nullptr) continue;
        const GLuint n = colors[i]->name != 0 ? colors[i]->name : colors[i]->renderbuffer;
        key += "c" + std::to_string(i) + ":" + std::to_string(n) + "/" + std::to_string(desc.colors[i].mip) + "/" + std::to_string(desc.colors[i].layer) + (colors[i]->renderbuffer != 0 ? "r;" : ";");
        names.push_back(n);
    }
    if (depth != nullptr) {
        const GLuint n = depth->name != 0 ? depth->name : depth->renderbuffer;
        key += "d:" + std::to_string(n) + (depth->renderbuffer != 0 ? "r" : "");
        names.push_back(n);
    }
    auto it = fbos.find(key);
    if (it == fbos.end()) {
        Fbo f{0, names};
        gl.glGenFramebuffers(1, &f.name);
        fb_bind(GL_FRAMEBUFFER, f.name);
        for (std::uint32_t i = 0; i < desc.color_count; ++i)
            if (colors[i] != nullptr) attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, *colors[i], desc.colors[i].mip, desc.colors[i].layer);
        if (depth != nullptr) attach(GL_FRAMEBUFFER, depth_attachment(depth->desc.format), *depth, 0, 0);
        const GLenum status = gl.glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) core::emit(core::Severity::Error, "rhi", "OpenGL ES: the framebuffer of pass " + std::string(desc.name) + " is incomplete (status " + std::to_string(status) + ")");
        it = fbos.emplace(key, std::move(f)).first;
    }
    r.fbo = it->second.name;
    fb_bind(GL_FRAMEBUFFER, r.fbo);
    // no draw unit keeps an attachment of this pass bound, on any target: strict drivers refuse the draw (ES 3.0 section 4.4.3)
    for (std::uint32_t unit = 0; unit < unit_state.size(); ++unit)
        for (std::uint32_t type = 0; type < kSlotTypes; ++type) {
            const GLuint held = unit_state[unit].texture[type];
            if (held != 0 && std::find(names.begin(), names.end(), held) != names.end()) bind_unit(unit, type, white[type], unit_state[unit].sampler);
        }
    GLenum bufs[kMaxColorTargets];
    for (std::uint32_t i = 0; i < desc.color_count; ++i) bufs[i] = colors[i] != nullptr ? GL_COLOR_ATTACHMENT0 + i : GL_NONE;
    if (desc.color_count > 0) gl.glDrawBuffers(as_size(desc.color_count), bufs);
    else { const GLenum none = GL_NONE; gl.glDrawBuffers(1, &none); }
    const GlTexture* first = desc.color_count > 0 && colors[0] != nullptr ? colors[0] : depth;
    std::uint32_t w = 1, h = 1, dd = 1;
    if (first != nullptr) mip_extent(first->desc, desc.color_count > 0 && colors[0] != nullptr ? desc.colors[0].mip : 0u, w, h, dd);
    r.pass_w = w;
    r.pass_h = h;
    gl.glViewport(0, 0, as_size(w), as_size(h));
    gl.glScissor(0, 0, as_size(w), as_size(h));
    gl.glDepthRangef(0.0f, 1.0f);
    std::vector<GLenum> invalid;
    for (std::uint32_t i = 0; i < desc.color_count; ++i) if (colors[i] != nullptr && desc.colors[i].load == LoadOp::DontCare) invalid.push_back(GL_COLOR_ATTACHMENT0 + i);
    if (depth != nullptr && desc.depth.load == LoadOp::DontCare) invalid.push_back(depth_attachment(depth->desc.format));
    if (!invalid.empty()) gl.glInvalidateFramebuffer(GL_FRAMEBUFFER, as_size(invalid.size()), invalid.data());
    gl.glColorMask(1, 1, 1, 1);
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        if (colors[i] == nullptr || desc.colors[i].load != LoadOp::Clear) continue;
        const float* c = desc.colors[i].clear;
        if (format_is_integer(colors[i]->desc.format)) {
            const GLuint v[4] = {static_cast<GLuint>(c[0]), static_cast<GLuint>(c[1]), static_cast<GLuint>(c[2]), static_cast<GLuint>(c[3])};
            gl.glClearBufferuiv(GL_COLOR, as_int(i), v);
        } else if (half_float(colors[i]->desc.format)) {
            const float halves[4] = {nearest_half(c[0]), nearest_half(c[1]), nearest_half(c[2]), nearest_half(c[3])};
            gl.glClearBufferfv(GL_COLOR, as_int(i), halves);
        } else {
            gl.glClearBufferfv(GL_COLOR, as_int(i), c);
        }
    }
    if (depth != nullptr && desc.depth.load == LoadOp::Clear) {
        gl.glDepthMask(1);
        gl.glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFF);
        if (depth->desc.format == Format::D32FloatS8) gl.glClearBufferfi(GL_DEPTH_STENCIL, 0, desc.depth.clear_depth, desc.depth.clear_stencil);
        else gl.glClearBufferfv(GL_DEPTH, 0, &desc.depth.clear_depth);
    }
    r.state_dirty = true;
    if (desc.timestamps.valid() && desc.timestamp_begin != kNoTimestamp) stamp(dev.pools_.get_held(desc.timestamps), desc.timestamp_begin);
}

void GlesDevice::Impl::stamp(GlQueryPool* p, std::uint32_t index) {
    if (!timer || p == nullptr || index >= p->queries.size()) return;
    ext.glQueryCounterEXT(p->queries[index], GL_TIMESTAMP_EXT);
    p->written[index] = 1;
}

void GlesDevice::Impl::end_pass(ReplayState& r) {
    const RenderPassDesc& desc = *r.pass;
    bool resolved = false;
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        if (!desc.colors[i].resolve.valid()) continue;
        GlTexture* dst = dev.textures_.get_held(desc.colors[i].resolve);
        if (dst == nullptr) continue;
        if (!resolved) { gl.glDisable(GL_SCISSOR_TEST); resolved = true; }
        fb_bind(GL_READ_FRAMEBUFFER, r.fbo);
        gl.glReadBuffer(GL_COLOR_ATTACHMENT0 + i);
        bind_draw(*dst, 0, 0);
        gl.glBlitFramebuffer(0, 0, as_int(r.pass_w), as_int(r.pass_h), 0, 0, as_int(r.pass_w), as_int(r.pass_h), GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    if (resolved) gl.glEnable(GL_SCISSOR_TEST);
    std::vector<GLenum> invalid;
    for (std::uint32_t i = 0; i < desc.color_count; ++i) if (desc.colors[i].store == StoreOp::DontCare) invalid.push_back(GL_COLOR_ATTACHMENT0 + i);
    if (desc.depth.texture.valid() && desc.depth.store == StoreOp::DontCare)
        if (const GlTexture* d = dev.textures_.get_held(desc.depth.texture)) invalid.push_back(depth_attachment(d->desc.format));
    if (!invalid.empty()) {
        fb_bind(GL_FRAMEBUFFER, r.fbo);
        gl.glInvalidateFramebuffer(GL_FRAMEBUFFER, as_size(invalid.size()), invalid.data());
    }
    if (desc.timestamps.valid() && desc.timestamp_end != kNoTimestamp) stamp(dev.pools_.get_held(desc.timestamps), desc.timestamp_end);
    r.pass = nullptr;
    r.fbo = 0;
    r.uses.clear();
    r.uses_version = ++uses_serial;
    counting_pass = -1;
}

// An indirect draw from the argument buffer's CPU copy: the gl30 class, and gl31 where the index buffer sits at an offset.
void GlesDevice::Impl::draw_shadowed(ReplayState& r, const Cmd& c, bool indexed) {
    GlBuffer& args = *static_cast<GlBuffer*>(c.p0);
    if (!args.shadowed || args.shadow_stale) {
        core::emit(core::Severity::Error, "rhi", "OpenGL ES: the indirect arguments in " + std::string(args.desc.name) + " were written by the GPU; this device reads them on the CPU");
        return;
    }
    const GLenum topo = gl_topology(r.pipeline->desc.topology);
    for (std::uint32_t i = 0; i < c.a; ++i) {
        const std::uint64_t at = c.x + static_cast<std::uint64_t>(i) * c.b;
        std::uint32_t rec[5] = {};
        if (at + (indexed ? 20u : 16u) > args.shadow.size()) break;
        std::memcpy(rec, args.shadow.data() + at, indexed ? 20 : 16);
        if (indexed) {
            std::int32_t base = 0;
            std::memcpy(&base, &rec[3], 4);
            if (rec[1] == 0 || rec[0] == 0) continue;
            if (r.attribs_dirty || r.attrib_base != base) apply_attribs(r, r.vbs, base);
            const std::uint64_t isize = r.index_type == GL_UNSIGNED_SHORT ? 2u : 4u;
            sync_upload(*r.index, r.index_offset + rec[2] * isize, r.index_offset + (rec[2] + std::uint64_t{rec[0]}) * isize);
            gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r.index->name);
            gl.glDrawElementsInstanced(topo, as_size(rec[0]), r.index_type, offset_ptr(r.index_offset + rec[2] * isize), as_size(rec[1]));
        } else {
            if (rec[1] == 0 || rec[0] == 0) continue;
            if (r.attribs_dirty || r.attrib_base != 0) apply_attribs(r, r.vbs, 0);
            gl.glDrawArraysInstanced(topo, as_int(rec[2]), as_size(rec[0]), as_size(rec[1]));
        }
    }
}

void GlesDevice::Impl::copy_texture_to_buffer(ReplayState& r, const Cmd& c) {
    GlTexture& src = *static_cast<GlTexture*>(c.p0);
    GlBuffer& dst = *static_cast<GlBuffer*>(c.p1);
    const TextureRegion& region = c.r0;
    std::uint32_t w, h, depth;
    mip_extent(src.desc, region.mip, w, h, depth);
    const std::uint32_t rw = region.width == 0 ? w : region.width, rh = region.height == 0 ? h : region.height, rd = region.depth == 0 ? 1u : region.depth;
    const GlFormat f = gl_format(src.desc.format);
    const std::uint32_t bpp = format_info(src.desc.format).bytes;
    const std::uint32_t pitch = c.a;
    // A normalized surface can require an RGBA read even when the texture has fewer channels.
    const auto fmt = src.desc.format;
    const bool bytes8 = fmt == Format::R8Unorm || fmt == Format::RG8Unorm;
    if (bytes8 || fmt == Format::R16Unorm || fmt == Format::RG16Unorm) {
        const std::uint32_t pixel = bytes8 ? 4u : 8u;
        std::vector<std::uint8_t> wide(static_cast<std::size_t>(rw) * rh * pixel);
        std::vector<std::uint8_t> row(static_cast<std::size_t>(rw) * bpp);
        gl.glBindBuffer(GL_COPY_WRITE_BUFFER, dst.name);
        for (std::uint32_t z = 0; z < rd; ++z) {
            bind_read(src, region.mip, src.desc.type == TextureType::Texture3D ? region.z + z : region.layer);
            gl.glReadPixels(as_int(region.x), as_int(region.y), as_size(rw), as_size(rh), GL_RGBA, bytes8 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT, wide.data());
            for (std::uint32_t y = 0; y < rh; ++y) {
                const std::uint64_t at = c.x + (static_cast<std::uint64_t>(z) * rh + y) * pitch;
                if (at >= dst.desc.size) break;
                for (std::uint32_t x = 0; x < rw; ++x)
                    std::memcpy(row.data() + static_cast<std::size_t>(x) * bpp, wide.data() + (static_cast<std::size_t>(y) * rw + x) * pixel, bpp);
                gl.glBufferSubData(GL_COPY_WRITE_BUFFER, as_ptr(at), as_ptr(std::min<std::uint64_t>(static_cast<std::uint64_t>(rw) * bpp, dst.desc.size - at)), row.data());
            }
        }
    } else {
        gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, dst.name);
        gl.glPixelStorei(GL_PACK_ROW_LENGTH, pitch != rw * bpp && bpp != 0 ? as_int(pitch / bpp) : 0);
        for (std::uint32_t z = 0; z < rd; ++z) {
            bind_read(src, region.mip, src.desc.type == TextureType::Texture3D ? region.z + z : region.layer);
            gl.glReadPixels(as_int(region.x), as_int(region.y), as_size(rw), as_size(rh), f.format, f.type, pack_ptr(c.x + static_cast<std::uint64_t>(z) * pitch * rh));
        }
        gl.glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    fb_bind(GL_READ_FRAMEBUFFER, r.fbo);
    const std::uint64_t bytes = static_cast<std::uint64_t>(pitch) * (static_cast<std::uint64_t>(rh) * rd - 1) + static_cast<std::uint64_t>(rw) * bpp;
    if (dst.desc.memory == MemoryKind::Readback) r.readbacks->push_back(Readback{&dst, c.x, std::min<std::uint64_t>(bytes, dst.desc.size - c.x)});
    else if (dst.shadowed) dst.shadow_stale = true;
}

void GlesDevice::Impl::replay(const GlesRecording& l, ReplayState& r) {
    struct ListGroup {
        const GlExt& api;
        bool pushed = false;
        ListGroup(const GlExt& e, const std::string& label) : api(e) {
            if (!label.empty() && api.glPushDebugGroupKHR != nullptr && api.glPopDebugGroupKHR != nullptr) {
                api.glPushDebugGroupKHR(GL_DEBUG_SOURCE_APPLICATION_KHR, 0, as_size(label.size()), label.c_str());
                pushed = true;
            }
        }
        ~ListGroup() { if (pushed) api.glPopDebugGroupKHR(); }
    } list_group(ext, l.list_name);
    gl.glBindVertexArray(vao);
    for (const Cmd& c : l.cmds) {
        switch (c.op) {
            case Op::Barrier: {
                bool memory = false;
                for (std::uint32_t i = 0; i < c.count; ++i) {
                    const TextureBarrier& b = l.texture_barriers[c.first + i];
                    memory |= b.before == ResourceState::ShaderWrite;
                    GlTexture* t = dev.textures_.get_held(b.texture);
                    TextureRange range;
                    if (t == nullptr || !resolve_range(t->desc, b.range, range) || range.mip >= 32) continue;
                    const std::uint32_t end = std::min(range.mip + range.mips, 32u);
                    const std::uint32_t bits = (end >= 32 ? ~0u : (1u << end) - 1u) & ~((1u << range.mip) - 1u);
                    const bool read = b.after == ResourceState::ShaderRead || b.after == ResourceState::DepthRead;
                    t->read_mips = read ? t->read_mips | bits : t->read_mips & ~bits;
                    if (read) t->last_read = end - 1;
                    // a mip leaving the read state leaves the levels too, unless they never held it
                    const bool leaves = !read && t->max_level >= t->base_level && range.mip <= static_cast<std::uint32_t>(t->max_level) && end > static_cast<std::uint32_t>(t->base_level);
                    if (!read && !leaves) continue;
                    // the levels span the run of read mips around the latest read barrier's highest mip, or the nearest read mip below it
                    std::uint32_t anchor = t->last_read;
                    while (anchor > 0 && (t->read_mips >> anchor & 1u) == 0) --anchor;
                    if ((t->read_mips >> anchor & 1u) == 0) {
                        if (t->read_mips == 0) continue;
                        while ((t->read_mips >> anchor & 1u) == 0) ++anchor;
                    }
                    std::uint32_t lo = anchor, hi = anchor + 1;
                    while (lo > 0 && (t->read_mips >> (lo - 1) & 1u) != 0) --lo;
                    while (hi < 32 && (t->read_mips >> hi & 1u) != 0) ++hi;
                    set_levels(*t, lo, hi - lo);
                }
                for (std::uint32_t i = 0; i < c.a; ++i) memory |= l.buffer_barriers[c.b + i].before == ResourceState::ShaderWrite;
                if (memory && gl31.glMemoryBarrier != nullptr) gl31.glMemoryBarrier(GL_ALL_BARRIER_BITS);
                break;
            }
            case Op::Uses:
                for (std::uint32_t i = 0; i < c.count; ++i)
                    if (GlTexture* t = dev.textures_.get_held(l.textures[c.first + i])) r.uses.push_back(t);
                r.uses_version = ++uses_serial;
                break;
            case Op::BeginRender:
                begin_pass(r, l.passes[c.a]);
                for (std::uint32_t i = 0; i < c.count; ++i)
                    if (GlTexture* t = dev.textures_.get_held(l.textures[c.first + i])) r.uses.push_back(t);
                r.uses_version = ++uses_serial;
                break;
            case Op::EndRender: end_pass(r); break;
            case Op::BeginCompute:
                r.uses.clear();
                for (std::uint32_t i = 0; i < c.count; ++i)
                    if (GlTexture* t = dev.textures_.get_held(l.textures[c.first + i])) r.uses.push_back(t);
                r.uses_version = ++uses_serial;
                stamp(static_cast<GlQueryPool*>(c.p0), c.a);
                break;
            case Op::EndCompute:
                stamp(static_cast<GlQueryPool*>(c.p0), c.a);
                r.uses.clear();
                r.uses_version = ++uses_serial;
                break;
            case Op::Pipeline:
                r.pipeline = static_cast<const GlPipeline*>(c.p0);
                r.state_dirty = true;
                r.attribs_dirty = true;
                break;
            case Op::Viewport:
                gl.glViewport(static_cast<GLint>(c.f[0]), static_cast<GLint>(c.f[1]), static_cast<GLsizei>(c.f[2]), static_cast<GLsizei>(c.f[3]));
                gl.glDepthRangef(c.f[4], c.f[5]);
                break;
            case Op::Scissor: gl.glScissor(c.s, static_cast<GLint>(c.e), as_size(c.a), as_size(c.b)); break;
            case Op::StencilRef:
                r.stencil_ref = static_cast<std::uint8_t>(c.a);
                if (r.pipeline != nullptr && !r.pipeline->compute && r.pipeline->desc.depth.stencil.enabled)
                    gl.glStencilFuncSeparate(GL_FRONT_AND_BACK, gl_compare(r.pipeline->desc.depth.stencil.compare), r.stencil_ref, r.pipeline->desc.depth.stencil.read_mask);
                break;
            case Op::VertexBuffer:
                if (c.a < kVertexBuffers) r.vbs[c.a] = ReplayState::Bound{static_cast<GlBuffer*>(c.p0), c.x};
                r.attribs_dirty = true;
                break;
            case Op::IndexBuffer:
                r.index = static_cast<GlBuffer*>(c.p0);
                r.index_type = c.a == 0 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
                r.index_offset = c.x;
                break;
            case Op::Push: r.push.assign(l.bytes.data() + c.first, l.bytes.data() + c.first + c.count); break;
            case Op::ParamBuffer:
                if (c.b < kParameterSlotLimit) (static_cast<BindingKind>(c.a) == BindingKind::StorageBuffer ? r.storage : r.constants)[c.b] = ReplayState::Bound{static_cast<GlBuffer*>(c.p0), c.x};
                break;
            case Op::ParamTexture: {
                const ReplayState::Tex t{c.a, static_cast<GlTexture*>(c.p0), TextureRange{c.b, c.c, c.d, c.e}, static_cast<BindingKind>(c.s)};
                const auto it = std::find_if(r.textures.begin(), r.textures.end(), [&](const ReplayState::Tex& x) { return x.slot == t.slot && x.kind == t.kind; });
                if (it != r.textures.end()) *it = t;
                else r.textures.push_back(t);
                break;
            }
            case Op::Window: r.window = c.a; break;
            case Op::Draw:
                if (!bind_resources(r, false)) break;
                if (r.attribs_dirty || r.attrib_base != 0) apply_attribs(r, r.vbs, 0);
                gl.glDrawArraysInstanced(gl_topology(r.pipeline->desc.topology), as_int(c.c), as_size(c.a), as_size(c.b));
                break;
            case Op::DrawIndexed: {
                if (r.index == nullptr || !bind_resources(r, false)) break;
                if (r.attribs_dirty || r.attrib_base != c.s) apply_attribs(r, r.vbs, c.s);
                const std::uint64_t isize = r.index_type == GL_UNSIGNED_SHORT ? 2u : 4u;
                sync_upload(*r.index, r.index_offset + c.c * isize, r.index_offset + (std::uint64_t{c.c} + c.a) * isize);
                gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r.index->name);
                gl.glDrawElementsInstanced(gl_topology(r.pipeline->desc.topology), as_size(c.a), r.index_type, offset_ptr(r.index_offset + c.c * isize), as_size(c.b));
                break;
            }
            case Op::DrawIndirect:
            case Op::DrawIndexedIndirect: {
                const bool indexed = c.op == Op::DrawIndexedIndirect;
                if ((indexed && r.index == nullptr) || !bind_resources(r, false)) break;
                if (gl31.glDrawArraysIndirect == nullptr || (indexed && r.index_offset != 0)) { draw_shadowed(r, c, indexed); break; }
                GlBuffer& args = *static_cast<GlBuffer*>(c.p0);
                sync_upload(args, c.x, c.x + std::uint64_t{c.a} * c.b + 20);
                if (r.attribs_dirty || r.attrib_base != 0) apply_attribs(r, r.vbs, 0);
                gl.glBindBuffer(GL_DRAW_INDIRECT_BUFFER, args.name);
                const GLenum topo = gl_topology(r.pipeline->desc.topology);
                if (indexed) {
                    sync_upload(*r.index, 0, r.index->desc.size);
                    gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r.index->name);
                }
                for (std::uint32_t i = 0; i < c.a; ++i) {
                    if (indexed) gl31.glDrawElementsIndirect(topo, r.index_type, offset_ptr(c.x + std::uint64_t{i} * c.b));
                    else gl31.glDrawArraysIndirect(topo, offset_ptr(c.x + std::uint64_t{i} * c.b));
                }
                gl.glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
                break;
            }
            case Op::Dispatch:
                if (!bind_resources(r, true)) break;
                gl31.glDispatchCompute(c.a, c.b, c.c);
                break;
            case Op::DispatchIndirect: {
                if (!bind_resources(r, true)) break;
                GlBuffer& args = *static_cast<GlBuffer*>(c.p0);
                sync_upload(args, c.x, c.x + 12);
                gl.glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, args.name);
                gl31.glDispatchComputeIndirect(as_ptr(c.x));
                gl.glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0);
                break;
            }
            case Op::CopyBuffer: {
                GlBuffer& src = *static_cast<GlBuffer*>(c.p0);
                GlBuffer& dst = *static_cast<GlBuffer*>(c.p1);
                const bool cpu = src.shadowed && !src.shadow_stale;
                if (cpu && src.desc.memory == MemoryKind::Upload) {
                    gl.glBindBuffer(GL_COPY_WRITE_BUFFER, dst.name);
                    gl.glBufferSubData(GL_COPY_WRITE_BUFFER, as_ptr(c.y), as_ptr(c.z), src.shadow.data() + c.x);
                } else {
                    gl.glBindBuffer(GL_COPY_READ_BUFFER, src.name);
                    gl.glBindBuffer(GL_COPY_WRITE_BUFFER, dst.name);
                    gl.glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, as_ptr(c.x), as_ptr(c.y), as_ptr(c.z));
                }
                if (dst.desc.memory == MemoryKind::Readback) {
                    r.readbacks->push_back(Readback{&dst, c.y, c.z});
                } else if (dst.shadowed) {
                    if (cpu) {
                        std::memmove(dst.shadow.data() + c.y, src.shadow.data() + c.x, static_cast<std::size_t>(c.z));
                        mark_dirty(dst, c.y, c.y + c.z);
                        if (c.y == 0 && c.z >= dst.desc.size) dst.shadow_stale = false;
                    } else {
                        dst.shadow_stale = true;
                    }
                }
                break;
            }
            case Op::CopyBufferToTexture: {
                GlBuffer& src = *static_cast<GlBuffer*>(c.p0);
                GlTexture& dst = *static_cast<GlTexture*>(c.p1);
                const FormatInfo& fi = format_info(dst.desc.format);
                if (src.shadowed && !src.shadow_stale) {
                    std::uint32_t w, h, depth;
                    mip_extent(dst.desc, c.r0.mip, w, h, depth);
                    const std::uint32_t rw = c.r0.width == 0 ? w : c.r0.width, rh = c.r0.height == 0 ? h : c.r0.height;
                    const std::uint32_t tight = fi.compressed ? (rw + fi.block_w - 1) / fi.block_w * fi.bytes : rw * fi.bytes;
                    if (fi.compressed && c.a != tight) {
                        // compressed rows at a pitch: repacked tight, OpenGL ES has no row length for blocks
                        const std::uint32_t rows = (rh + fi.block_h - 1) / fi.block_h * std::max(1u, c.r0.depth);
                        std::vector<std::uint8_t> packed_rows(static_cast<std::size_t>(tight) * rows);
                        for (std::uint32_t y = 0; y < rows; ++y) std::memcpy(packed_rows.data() + std::size_t{y} * tight, src.shadow.data() + c.x + std::uint64_t{y} * c.a, tight);
                        upload(dst, c.r0, packed_rows.data(), tight);
                    } else {
                        upload(dst, c.r0, src.shadow.data() + c.x, c.a);
                    }
                } else {
                    if (fi.compressed) { core::emit(core::Severity::Error, "rhi", "OpenGL ES: compressed texels from a buffer without a CPU copy into " + std::string(dst.desc.name)); break; }
                    gl.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, src.name);
                    upload(dst, c.r0, offset_ptr(c.x), c.a);
                    gl.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                }
                break;
            }
            case Op::CopyTextureToBuffer: copy_texture_to_buffer(r, c); break;
            case Op::CopyTexture: {
                GlTexture& src = *static_cast<GlTexture*>(c.p0);
                GlTexture& dst = *static_cast<GlTexture*>(c.p1);
                std::uint32_t w, h, depth;
                mip_extent(src.desc, c.r0.mip, w, h, depth);
                const std::uint32_t rw = c.r0.width == 0 ? w : c.r0.width, rh = c.r0.height == 0 ? h : c.r0.height, rd = c.r0.depth == 0 ? 1u : c.r0.depth;
                const GLbitfield mask = format_is_depth(src.desc.format) ? (src.desc.format == Format::D32FloatS8 ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_DEPTH_BUFFER_BIT) : GL_COLOR_BUFFER_BIT;
                gl.glDisable(GL_SCISSOR_TEST);
                for (std::uint32_t z = 0; z < rd; ++z) {
                    bind_read(src, c.r0.mip, src.desc.type == TextureType::Texture3D ? c.r0.z + z : c.r0.layer);
                    bind_draw(dst, c.r1.mip, dst.desc.type == TextureType::Texture3D ? c.r1.z + z : c.r1.layer);
                    gl.glBlitFramebuffer(as_int(c.r0.x), as_int(c.r0.y), as_int(c.r0.x + rw), as_int(c.r0.y + rh), as_int(c.r1.x), as_int(c.r1.y), as_int(c.r1.x + rw), as_int(c.r1.y + rh), mask, GL_NEAREST);
                }
                gl.glEnable(GL_SCISSOR_TEST);
                fb_bind(GL_FRAMEBUFFER, r.fbo);
                break;
            }
            case Op::Timestamp:
                stamp(static_cast<GlQueryPool*>(c.p0), c.a);
                break;
            case Op::Capture: {
                const GlPipeline* saved = r.pipeline;
                r.pipeline = static_cast<const GlPipeline*>(c.p0);
                r.state_dirty = true;
                GlBuffer& out = *static_cast<GlBuffer*>(c.p1);
                if (capture_fbo == 0) {
                    gl.glGenRenderbuffers(1, &capture_rb);
                    gl.glBindRenderbuffer(GL_RENDERBUFFER, capture_rb);
                    gl.glRenderbufferStorageMultisample(GL_RENDERBUFFER, 0, GL_RGBA8, 1, 1);
                    gl.glGenFramebuffers(1, &capture_fbo);
                    fb_bind(GL_FRAMEBUFFER, capture_fbo);
                    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, capture_rb);
                }
                fb_bind(GL_FRAMEBUFFER, capture_fbo);
                std::vector<GlTexture*> uses;
                uses.swap(r.uses);
                const std::uint64_t uses_version = r.uses_version;
                r.uses_version = ++uses_serial;
                if (bind_resources(r, false)) {
                    std::array<ReplayState::Bound, kVertexBuffers> vbs{};
                    for (std::uint32_t i = 0; i < c.count && i < kVertexBuffers; ++i) vbs[i] = ReplayState::Bound{dev.buffers_.get_held(l.buffers[c.first + i]), 0};
                    apply_attribs(r, vbs, 0);
                    gl.glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, out.name, as_ptr(c.x), as_ptr(std::uint64_t{c.b} * r.pipeline->program->capture_stride));
                    gl.glEnable(GL_RASTERIZER_DISCARD);
                    gl.glBeginTransformFeedback(GL_POINTS);
                    gl.glDrawArraysInstanced(GL_POINTS, as_int(c.a), as_size(c.b), 1);
                    gl.glEndTransformFeedback();
                    gl.glDisable(GL_RASTERIZER_DISCARD);
                    gl.glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
                    if (out.shadowed) out.shadow_stale = true;
                }
                uses.swap(r.uses);
                r.uses_version = uses_version;
                // the capture's own draw leaves the maps and the program for the next draw to set again
                forget_stream();
                current_program = kUnknown;
                if (r.fbo != 0) fb_bind(GL_FRAMEBUFFER, r.fbo);  // outside a pass the next capture finds its framebuffer bound
                r.pipeline = saved;
                r.state_dirty = true;
                r.attribs_dirty = true;
                break;
            }
            case Op::PushMarker:
                r.markers.emplace_back(reinterpret_cast<const char*>(l.bytes.data() + c.first), c.count);
                if (ext.glPushDebugGroupKHR != nullptr) ext.glPushDebugGroupKHR(GL_DEBUG_SOURCE_APPLICATION_KHR, 0, as_size(c.count), reinterpret_cast<const GLchar*>(l.bytes.data() + c.first));
                break;
            case Op::PopMarker:
                if (!r.markers.empty()) r.markers.pop_back();
                if (ext.glPopDebugGroupKHR != nullptr) ext.glPopDebugGroupKHR();
                break;
        }
    }
}

}  // namespace gles

GlesStats gles_stats(const Device& device) noexcept {
    const gles::GlesDevice* d = device.capabilities().backend == Backend::Gles ? static_cast<const gles::GlesDevice*>(&device) : nullptr;
    return d != nullptr ? d->stats() : GlesStats{};
}
namespace gles {
bool binding_counts(const Device& device, std::uint64_t fence, BindingCounts& out, std::vector<PassBindingCounts>* by_pass) {
    const auto* d = live_gles(device);
    if (d == nullptr || fence == 0) return false;
    bool found = false;
    std::vector<PassBindingCounts> passes = d->counts_of(fence, 0, out, found);
    if (found && by_pass != nullptr) *by_pass = std::move(passes);
    return found;
}
bool frame_binding_counts(const Device& device, std::uint64_t frame, BindingCounts& out, std::vector<PassBindingCounts>* by_pass) {
    const auto* d = live_gles(device);
    if (d == nullptr) return false;
    bool found = false;
    std::vector<PassBindingCounts> passes = d->counts_of(0, frame, out, found);
    if (found && by_pass != nullptr) *by_pass = std::move(passes);
    return found;
}
std::string indexed_form_failure(const Device& device) {
    const auto* d = live_gles(device);
    return d != nullptr ? d->indexed_failure() : std::string();
}
}  // namespace gles
bool gles_device_facts(DeviceFacts& out, FactsProbe level) {
    if (level == FactsProbe::None) return false;
    DeviceDesc dd;
    dd.backend = Backend::Gles;
    dd.prefer_native = false;
    dd.name = "gl-facts";
    if (level == FactsProbe::Minimal) {
        dd.device_class = DeviceClass::Gl30;
        dd.facts_probe = FactsProbe::Minimal;
    }
    std::unique_ptr<Device> dev = create_gles_device(dd);
    if (dev == nullptr) return false;
    out = dev->facts();
    fill_android_identity(out);
    return out.gles;
}
void gles_mark_disjoint(Device& device) noexcept {
    if (gles::GlesDevice* d = const_cast<gles::GlesDevice*>(gles::live_gles(device))) d->mark_disjoint();
}
void gles_mark_lost(Device& device) {
    if (gles::GlesDevice* d = const_cast<gles::GlesDevice*>(gles::live_gles(device))) d->mark_lost();
}
void gles_limit_uniform_blocks(Device& device, std::uint32_t vertex, std::uint32_t fragment) noexcept {
    if (gles::GlesDevice* d = const_cast<gles::GlesDevice*>(gles::live_gles(device))) d->limit_uniform_blocks(vertex, fragment);
}
std::uint32_t gles_unit_texture(const Device& device, std::uint32_t unit, std::uint32_t type) noexcept {
    const gles::GlesDevice* d = gles::live_gles(device);
    return d != nullptr ? d->unit_texture(unit, type) : 0u;
}
std::uint32_t gles_bound_units(const Device& device, GlesUnit* out, std::uint32_t capacity) noexcept {
    const gles::GlesDevice* d = device.capabilities().backend == Backend::Gles ? static_cast<const gles::GlesDevice*>(&device) : nullptr;
    return d != nullptr ? d->bound_units(out, capacity) : 0;
}

bool gles_swapchain_pixels(Device& device, SwapchainHandle swapchain, std::vector<std::uint8_t>& out, std::uint32_t& width, std::uint32_t& height) {
    if (device.capabilities().backend != Backend::Gles) return false;
    return static_cast<gles::GlesDevice&>(device).swapchain_pixels(swapchain, out, width, height);
}

std::uint32_t gles_texture_name(const Device& device, TextureHandle texture) noexcept {
    if (device.capabilities().backend != Backend::Gles) return 0;
    const gles::GlTexture* t = static_cast<const gles::GlesDevice&>(device).textures_.get(texture);
    return t != nullptr ? (t->name != 0 ? t->name : t->renderbuffer) : 0;
}
std::uint32_t gles_sampler_name(const Device& device, SamplerHandle sampler) noexcept {
    if (device.capabilities().backend != Backend::Gles) return 0;
    const gles::GlSampler* s = static_cast<const gles::GlesDevice&>(device).samplers_.get(sampler);
    return s != nullptr ? s->name : 0;
}

std::unique_ptr<Device> create_gles_device(const DeviceDesc& desc) {
    auto d = std::make_unique<gles::GlesDevice>(desc);
    std::string error;
    if (!d->start(error)) {
        core::emit(core::Severity::Warning, "rhi", "no OpenGL ES device: " + error);
        return nullptr;
    }
    return d;
}

namespace gles_faults {
void hold_next_graphics_submit() noexcept { gles::g_hold_next.store(true, std::memory_order_release); }
void release_held_queue() noexcept {
    {
        std::lock_guard held(gles::g_hold_mutex);
        gles::g_hold_next.store(false, std::memory_order_release);
        gles::g_held = false;
    }
    gles::g_hold_cv.notify_all();
}
}  // namespace gles_faults

ValidationCount gles_validation_count() noexcept { return {gles::g_gl_devices.load(std::memory_order_relaxed), gles::g_gl_messages.load(std::memory_order_relaxed), 0}; }

}  // namespace jage::rhi
