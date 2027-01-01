// Device classes, their requirements, limit profiles, the driver list and the selection at start (manual 08, "Device classes").
#include "jage/rhi/device_class.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/gles.hpp"

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace jage::rhi {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::array<DeviceClass, 7> kClasses = {DeviceClass::Heap, DeviceClass::Vk13Bounded, DeviceClass::Vk11, DeviceClass::Gl32, DeviceClass::Gl31, DeviceClass::Gl30, DeviceClass::WebGpu};

std::string yes_no(bool b) { return b ? "yes" : "no"; }
std::string number(std::uint32_t v) { return std::to_string(v); }
std::string gl_text(std::uint32_t v) { return v == 0 ? std::string("none") : std::to_string(v / 10) + "." + std::to_string(v % 10); }

void need_feature(std::vector<Requirement>& out, std::string_view name, bool has) { out.push_back({std::string(name), "yes", yes_no(has), has}); }
void need_at_least(std::vector<Requirement>& out, std::string_view name, std::uint32_t value, std::uint32_t needed) { out.push_back({std::string(name), ">= " + number(needed), number(value), value >= needed}); }

void need_bounded_limits(std::vector<Requirement>& out, const DeviceFacts& f) {
    need_at_least(out, "maxPerStageDescriptorSampledImages", f.sampled_images, kBoundedSampledImages);
    need_at_least(out, "maxPerStageDescriptorSamplers", f.samplers, kBoundedSamplers);
    need_at_least(out, "maxPerStageDescriptorStorageBuffers", f.storage_buffers, kBoundedStorageBuffers);
    need_at_least(out, "maxPerStageDescriptorStorageImages", f.storage_images, kBoundedStorageImages);
    need_at_least(out, "maxBoundDescriptorSets", f.bound_sets, kBoundedSets);
    need_feature(out, "shaderSampledImageArrayDynamicIndexing", f.sampled_image_array_dynamic_indexing);
    need_feature(out, "shaderStorageBufferArrayDynamicIndexing", f.storage_buffer_array_dynamic_indexing);
    if (f.stage_resources != 0) {
        const BoundedTables t = bounded_table_sizes(f);
        out.push_back({"maxPerStageResources", "room for " + number(kBoundedMinTextures) + " table textures", number(f.stage_resources), t.textures >= kBoundedMinTextures});
    }
}

void need_vulkan(std::vector<Requirement>& out, const DeviceFacts& f, std::uint32_t version) {
    const bool ok = f.vulkan && f.vulkan_api >= version;
    out.push_back({"Vulkan", ">= " + version_text(version), f.vulkan ? version_text(f.vulkan_api) : "none", ok});
}

constexpr std::array<LimitProfile, 1> kProfiles = {{
    // the TB311FU's Mali-G52 MC2, r49p1 (vkjson of 2026-12-04): 256 sampled images, 35 storage buffers, 7 sets, one draw per indirect call
    {"mali-g52", 256, 128, 35, 21, 7, 0x5u, 384, false},
}};

std::string_view vendor_name(std::uint32_t id) noexcept {
    switch (id) {
        case 0x13B5: return "ARM";
        case 0x5143: return "Qualcomm";
        case 0x1010: return "Imagination";
        case 0x10DE: return "NVIDIA";
        case 0x1002: return "AMD";
        case 0x8086: return "Intel";
        case 0x144D: return "Samsung";
        case 0x10005: return "Mesa";
        default: return {};
    }
}

bool parse_number(std::string_view text, std::uint32_t& out) noexcept {
    if (text.empty()) return false;
    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) { base = 16; text.remove_prefix(2); }
    std::uint64_t v = 0;
    for (const char c : text) {
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0 || d >= base) return false;
        v = v * static_cast<std::uint64_t>(base) + static_cast<std::uint64_t>(d);
        if (v > 0xFFFFFFFFull) return false;
    }
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool vendor_matches(std::string_view pattern, std::uint32_t id, std::string_view gl_vendor) noexcept {
    std::uint32_t n = 0;
    if (parse_number(pattern, n)) return n == id;
    const std::string_view name = vendor_name(id);
    return (!name.empty() && glob_match(pattern, name)) || (!gl_vendor.empty() && glob_match(pattern, gl_vendor));
}

bool in_range(const VersionRange& r, std::uint32_t v) noexcept { return !r.set || (v >= r.min && v < r.below); }

bool read_range(const Value& row, std::string_view key, bool gl, VersionRange& out, std::string& error) {
    const Value* v = row.find(key);
    if (v == nullptr) return true;
    if (v->type() != Type::Object) { error = std::string(key) + " is an object with \"min\" and/or \"below\""; return false; }
    out.set = true;
    for (const auto& [name, value] : v->as_object()) {
        std::uint32_t packed = 0;
        bool ok = false;
        if (value.type() == Type::Int && value.as_int() >= 0) { packed = static_cast<std::uint32_t>(value.as_int()); ok = true; }
        else if (value.type() == Type::String) {
            ok = parse_version(value.as_string(), packed);
            if (ok && gl) {
                const std::uint32_t major = packed >> 22, minor = (packed >> 12) & 0x3FFu;
                packed = major * 10 + minor;
            }
        }
        if (!ok) { error = std::string(key) + "." + name + " is no version"; return false; }
        if (name == "min") out.min = packed;
        else if (name == "below") out.below = packed;
        else { error = std::string(key) + " takes \"min\" and \"below\", not \"" + name + "\""; return false; }
    }
    return true;
}

std::string row_name(const DriverRow& r) {
    std::string n = r.origin + " row " + std::to_string(r.number);
    if (!r.reason.empty()) n += " (" + r.reason + "; " + r.source + ")";
    return n;
}

}  // namespace

std::string_view device_class_name(DeviceClass c) noexcept {
    switch (c) {
        case DeviceClass::Heap: return "vk13-heap";
        case DeviceClass::Vk13Bounded: return "vk13-bounded";
        case DeviceClass::Vk11: return "vk11";
        case DeviceClass::Gl32: return "gl32";
        case DeviceClass::Gl31: return "gl31";
        case DeviceClass::Gl30: return "gl30";
        case DeviceClass::WebGpu: return "webgpu";
        case DeviceClass::None: break;
    }
    return "none";
}

bool parse_device_class(std::string_view text, DeviceClass& out) noexcept {
    for (const DeviceClass c : kClasses)
        if (text == device_class_name(c)) { out = c; return true; }
    if (text == "none") { out = DeviceClass::None; return true; }
    return false;
}

std::string_view binding_model_name(BindingModel b) noexcept {
    switch (b) {
        case BindingModel::Heap: return "heap";
        case BindingModel::BoundedTables: return "bounded-tables";
        case BindingModel::TextureSlots: return "texture-slots";
    }
    return "heap";
}

bool is_vulkan_class(DeviceClass c) noexcept { return c == DeviceClass::Heap || c == DeviceClass::Vk13Bounded || c == DeviceClass::Vk11; }
bool is_gl_class(DeviceClass c) noexcept { return c == DeviceClass::Gl32 || c == DeviceClass::Gl31 || c == DeviceClass::Gl30; }
std::span<const DeviceClass> device_classes() noexcept { return kClasses; }

std::span<const DeviceClass> backend_classes(Backend b) noexcept {
    static constexpr DeviceClass kHeap[] = {DeviceClass::Heap};
    static constexpr DeviceClass kVulkan[] = {DeviceClass::Heap, DeviceClass::Vk13Bounded};
    static constexpr DeviceClass kGl[] = {DeviceClass::Gl32, DeviceClass::Gl31, DeviceClass::Gl30};
    static constexpr DeviceClass kWebGpu[] = {DeviceClass::WebGpu};
    if (b == Backend::Null) return kClasses;
    if (b == Backend::Vulkan) return kVulkan;
    if (b == Backend::Gles) return kGl;
    if (b == Backend::WebGpu) return kWebGpu;
    return kHeap;
}

std::span<const DeviceClass> native_classes() noexcept {
    const Backend b = native_backend();
    return b == Backend::Null ? std::span<const DeviceClass>() : backend_classes(b);
}

std::string version_text(std::uint32_t packed) {
    return std::to_string(packed >> 22) + "." + std::to_string((packed >> 12) & 0x3FFu) + "." + std::to_string(packed & 0xFFFu);
}

bool parse_version(std::string_view text, std::uint32_t& packed) noexcept {
    std::array<std::uint32_t, 3> part = {0, 0, 0};
    std::size_t i = 0;
    while (!text.empty()) {
        if (i == 3) return false;
        const std::size_t dot = text.find('.');
        const std::string_view head = text.substr(0, dot);
        if (!parse_number(head, part[i]) || head.starts_with("0x")) return false;
        ++i;
        if (dot == std::string_view::npos) break;
        text.remove_prefix(dot + 1);
        if (text.empty()) return false;
    }
    if (i == 0 || part[0] > 1023 || part[1] > 1023 || part[2] > 4095) return false;
    packed = make_version(part[0], part[1], part[2]);
    return true;
}

DeviceFacts heap_device_facts() {
    DeviceFacts f;
    f.vulkan = true;
    f.vulkan_api = make_version(1, 3, 0);
    f.dynamic_rendering = f.synchronization2 = f.timeline_semaphore = f.host_query_reset = f.maintenance4 = true;
    f.runtime_descriptor_array = f.partially_bound = f.sampled_image_update_after_bind = f.storage_buffer_update_after_bind = true;
    f.update_unused_while_pending = f.sampled_image_array_dynamic_indexing = f.storage_buffer_array_dynamic_indexing = true;
    f.shader_draw_parameters = true;
    f.sampled_images = f.samplers = f.storage_buffers = f.storage_images = 1u << 20;
    f.bound_sets = 8;
    return f;
}

std::vector<Requirement> class_requirements(DeviceClass c, const DeviceFacts& f) {
    std::vector<Requirement> out;
    switch (c) {
        case DeviceClass::Heap:
            need_vulkan(out, f, make_version(1, 3, 0));
            need_feature(out, "dynamicRendering", f.dynamic_rendering);
            need_feature(out, "synchronization2", f.synchronization2);
            need_feature(out, "timelineSemaphore", f.timeline_semaphore);
            need_feature(out, "hostQueryReset", f.host_query_reset);
            need_feature(out, "maintenance4", f.maintenance4);
            need_feature(out, "runtimeDescriptorArray", f.runtime_descriptor_array);
            need_feature(out, "descriptorBindingPartiallyBound", f.partially_bound);
            need_feature(out, "descriptorBindingSampledImageUpdateAfterBind", f.sampled_image_update_after_bind);
            need_feature(out, "descriptorBindingStorageBufferUpdateAfterBind", f.storage_buffer_update_after_bind);
            need_feature(out, "descriptorBindingUpdateUnusedWhilePending", f.update_unused_while_pending);
            need_feature(out, "shaderSampledImageArrayDynamicIndexing", f.sampled_image_array_dynamic_indexing);
            need_feature(out, "shaderStorageBufferArrayDynamicIndexing", f.storage_buffer_array_dynamic_indexing);
            break;
        case DeviceClass::Vk13Bounded:
            need_vulkan(out, f, make_version(1, 3, 0));
            need_feature(out, "dynamicRendering", f.dynamic_rendering);
            need_feature(out, "synchronization2", f.synchronization2);
            need_feature(out, "timelineSemaphore", f.timeline_semaphore);
            need_feature(out, "hostQueryReset", f.host_query_reset);
            need_feature(out, "maintenance4", f.maintenance4);
            need_bounded_limits(out, f);
            break;
        case DeviceClass::Vk11:
            need_vulkan(out, f, make_version(1, 1, 0));
            need_feature(out, "shaderDrawParameters", f.shader_draw_parameters);
            need_bounded_limits(out, f);
            break;
        case DeviceClass::Gl32:
        case DeviceClass::Gl31:
        case DeviceClass::Gl30: {
            const std::uint32_t needed = c == DeviceClass::Gl30 ? 30u : 31u;
            out.push_back({"OpenGL ES", ">= " + gl_text(needed), f.gles ? gl_text(f.gl_version) : "none", f.gles && f.gl_version >= needed});
            need_at_least(out, "GL_MAX_TEXTURE_IMAGE_UNITS", f.texture_units, gles::kRecordUnits + gles::kSlotUnits);
            if (c == DeviceClass::Gl32) {
                const bool language = f.gles && (f.gl_version >= 32 || f.gpu_shader5);
                need_feature(out, "OpenGL ES 3.2 or GL_EXT_gpu_shader5", language);
                out.push_back({"indexed sampler array probe", "compiled", f.indexed_samplers ? "compiled" : f.probes_skipped ? "skipped" : language ? "refused" : "not run", f.indexed_samplers});
            }
            break;
        }
        case DeviceClass::WebGpu:
            need_feature(out, "WebGPU adapter", f.webgpu);
            need_at_least(out, "maxSampledTexturesPerShaderStage", f.webgpu_textures, kWebGpuTextures);
            need_at_least(out, "maxSamplersPerShaderStage", f.webgpu_samplers, kWebGpuSamplers);
            need_at_least(out, "maxStorageBuffersPerShaderStage", f.webgpu_storage_buffers, kWebGpuStorageBuffers);
            need_at_least(out, "maxBindGroups", f.webgpu_bind_groups, kWebGpuBindGroups);
            need_at_least(out, "maxColorAttachmentBytesPerSample", f.webgpu_color_bytes, kWebGpuColorBytes);
            break;
        case DeviceClass::None: break;
    }
    return out;
}

bool meets_class(DeviceClass c, const DeviceFacts& facts) {
    if (c == DeviceClass::None) return true;
    const std::vector<Requirement> r = class_requirements(c, facts);
    return std::all_of(r.begin(), r.end(), [](const Requirement& q) { return q.met; });
}

std::string missing_requirements(DeviceClass c, const DeviceFacts& facts) {
    std::string out;
    for (const Requirement& r : class_requirements(c, facts)) {
        if (r.met) continue;
        if (!out.empty()) out += ", ";
        out += r.name + " (" + r.value + ", needs " + r.needed + ")";
    }
    return out;
}

DeviceClass strongest_class(const DeviceFacts& facts, std::span<const DeviceClass> allowed) {
    for (const DeviceClass c : kClasses)
        if (std::find(allowed.begin(), allowed.end(), c) != allowed.end() && meets_class(c, facts)) return c;
    return DeviceClass::None;
}

std::string class_report(const DeviceFacts& facts, DeviceClass taken) {
    std::string out = "the device";
    if (!facts.device_name.empty()) out += " " + facts.device_name;
    out += " takes " + std::string(device_class_name(taken));
    for (const DeviceClass c : kClasses) {
        if (c == taken) break;
        if (taken != DeviceClass::None && (is_gl_class(c) != is_gl_class(taken) || (c == DeviceClass::WebGpu) != (taken == DeviceClass::WebGpu))) continue;
        const std::string missing = missing_requirements(c, facts);
        if (!missing.empty()) out += "; for " + std::string(device_class_name(c)) + " it lacks " + missing;
    }
    return out;
}

BoundedTables bounded_table_sizes(const DeviceFacts& f) {
    // a stage also reads the pipeline's own buffers and textures, the seven handle tables and a fragment stage's colour targets
    constexpr std::uint32_t kTables = 7, kColourTargets = 8;
    const std::uint32_t images = std::min(f.sampled_images, kBoundedSampledImages);
    const std::uint32_t storage = std::min(f.storage_buffers, kBoundedStorageBuffers);
    BoundedTables t;
    t.textures = std::min(images > kMaxParameterTextures ? images - kMaxParameterTextures : 0u, kBindlessWindowHandles - 1);
    t.samplers = std::min(f.samplers, kBoundedSamplers);
    t.buffers = storage > kMaxParameterBuffers + kTables ? storage - kMaxParameterBuffers - kTables : 0;
    const std::uint64_t others = kMaxParameterBuffers + kTables + kMaxParameterTextures + kColourTargets;
    const std::uint64_t total = std::uint64_t{t.textures} + t.samplers + t.buffers + others;
    if (f.stage_resources != 0 && total > f.stage_resources) t.textures -= static_cast<std::uint32_t>(std::min<std::uint64_t>(t.textures, total - f.stage_resources));
    return t;
}

const LimitProfile* find_limit_profile(std::string_view name) noexcept {
    for (const LimitProfile& p : kProfiles)
        if (p.name == name) return &p;
    return nullptr;
}
std::span<const LimitProfile> limit_profiles() noexcept { return kProfiles; }

DeviceFacts limited_facts(const DeviceFacts& facts, const LimitProfile& p) {
    DeviceFacts f = facts;
    f.sampled_images = std::min(f.sampled_images, p.sampled_images);
    f.samplers = std::min(f.samplers, p.samplers);
    f.storage_buffers = std::min(f.storage_buffers, p.storage_buffers);
    f.storage_images = std::min(f.storage_images, p.storage_images);
    f.bound_sets = std::min(f.bound_sets, p.bound_sets);
    return f;
}

void apply_class_capabilities(Capabilities& caps, DeviceClass cls, const DeviceFacts& facts) {
    caps.device_class = cls;
    switch (cls) {
        case DeviceClass::Heap:
        case DeviceClass::None:
            caps.binding = BindingModel::Heap;
            caps.table_textures = caps.bindless_textures;
            caps.table_global = caps.bindless_global;
            return;
        case DeviceClass::Vk13Bounded:
        case DeviceClass::Vk11: {
            caps.binding = BindingModel::BoundedTables;
            const std::uint32_t limit = facts.sampled_images != 0 ? facts.sampled_images : kBoundedSampledImages;
            caps.table_textures = std::min({limit, kBindlessWindowHandles, caps.bindless_textures == 0 ? kBindlessWindowHandles : caps.bindless_textures});
            caps.table_global = caps.table_textures;
            caps.non_uniform_textures = false;  // their drivers refuse a module that names an indexing capability
            if (cls == DeviceClass::Vk11) caps.draw_count = false;
            return;
        }
        case DeviceClass::Gl32:
        case DeviceClass::Gl31:
        case DeviceClass::Gl30:
            caps.binding = BindingModel::TextureSlots;
            caps.table_textures = gles::kSlotUnits;
            caps.table_global = gles::kSlotUnits;
            caps.storage_buffers_graphics = false;
            caps.compute_buffers = false;
            caps.base_instance = false;
            caps.vertex_capture = true;
            caps.independent_blend = false;
            caps.fragment_storage_textures = false;
            caps.async_compute = false;
            caps.draw_count = false;
            caps.mesh_shaders = caps.raytracing = false;
            caps.sample_counts &= 0x5u;
            caps.hdr_targets = caps.hdr_targets && (!facts.gles || facts.gl_version >= 32 || facts.color_buffer_half_float);
            caps.program_binaries = caps.program_binaries && (!facts.gles || facts.program_binaries);
            if (cls == DeviceClass::Gl30) {
                caps.compute = false;
                caps.storage_textures = false;
                caps.indirect_draws = false;
                caps.texture_gather = false;
                caps.max_compute_invocations = 0;
                caps.max_compute_shared_bytes = 0;
                caps.max_compute_storage_blocks = 0;
                caps.max_compute_image_uniforms = 0;
            }
            return;
        case DeviceClass::WebGpu:
            // the texture slots of the GL classes, with what WebGPU guarantees beyond gl31 (manual 08, "WebGPU device")
            caps.binding = BindingModel::TextureSlots;
            caps.table_textures = gles::kSlotUnits;
            caps.table_global = gles::kSlotUnits;
            caps.vertex_capture = false;
            caps.async_compute = false;
            caps.draw_count = false;
            caps.mesh_shaders = caps.raytracing = false;
            caps.program_binaries = false;
            caps.wireframe_fill = false;
            caps.sample_counts &= 0x5u;
            caps.max_texture_size = std::min(caps.max_texture_size, 8192u);
            caps.max_texture_layers = std::min(caps.max_texture_layers, 256u);
            caps.max_compute_invocations = std::min(caps.max_compute_invocations, 256u);
            caps.max_compute_shared_bytes = std::min(caps.max_compute_shared_bytes, 16384u);
            caps.max_compute_storage_blocks = std::min(caps.max_compute_storage_blocks, kWebGpuStorageBuffers);
            caps.max_compute_image_uniforms = std::min(caps.max_compute_image_uniforms, 4u);
            return;
    }
}

void apply_limit_profile(Capabilities& caps, const LimitProfile& p) {
    caps.sample_counts &= p.sample_counts;
    caps.max_compute_invocations = std::min(caps.max_compute_invocations, p.max_compute_invocations);
    if (!p.draw_count) caps.draw_count = false;
    if (caps.binding == BindingModel::BoundedTables) {
        caps.table_textures = std::min(caps.table_textures, p.sampled_images);
        caps.table_global = std::min(caps.table_global, caps.table_textures);
    }
}

Capabilities full_class_capabilities(DeviceClass cls, const LimitProfile* profile) {
    Capabilities caps;
    caps.compute = caps.storage_textures = caps.fragment_storage_textures = caps.async_compute = caps.timestamps = caps.draw_count = true;
    caps.sample_counts = 0xFu;
    caps.max_texture_size = 16384;
    caps.max_compute_invocations = 1024;
    caps.max_compute_shared_bytes = 32768;
    caps.max_storage_range = 1ull << 30;
    DeviceFacts facts = heap_device_facts();
    facts.gles = facts.color_buffer_half_float = facts.program_binaries = facts.gpu_shader5 = facts.indexed_samplers = true;
    facts.gl_version = 32;
    facts.texture_units = 16;
    apply_class_capabilities(caps, cls == DeviceClass::None ? DeviceClass::Heap : cls, facts);
    if (profile != nullptr) apply_limit_profile(caps, *profile);
    return caps;
}

bool capability_present(const Capabilities& c, std::string_view name, bool& known) noexcept {
    known = true;
    if (name == "compute") return c.compute;
    if (name == "compute_buffers") return c.compute && c.compute_buffers;
    if (name == "storage_textures") return c.storage_textures;
    if (name == "fragment_storage_textures") return c.fragment_storage_textures;
    if (name == "storage_buffers_graphics") return c.storage_buffers_graphics;
    if (name == "indirect_draws") return c.indirect_draws;
    if (name == "draw_count") return c.draw_count;
    if (name == "depth_resolve_min") return c.depth_resolve_min;
    if (name == "depth_resolve_farthest") return c.depth_resolve_farthest;
    if (name == "base_instance") return c.base_instance;
    if (name == "hdr_targets") return c.hdr_targets;
    if (name == "vertex_capture") return c.vertex_capture;
    if (name == "texture_gather") return c.texture_gather;
    if (name == "independent_blend") return c.independent_blend;
    if (name == "non_uniform_textures") return c.non_uniform_textures;
    if (name == "program_binaries") return c.program_binaries;
    if (name == "link_worker") return c.link_worker;
    if (name == "async_compute") return c.async_compute;
    if (name == "timestamps") return c.timestamps;
    if (name == "bindless_tables") return c.bindless && c.binding != BindingModel::TextureSlots;
    known = false;
    return true;
}

bool turn_capability_off(Capabilities& c, std::string_view name) noexcept {
    bool* flag = name == "compute" ? &c.compute : name == "compute_buffers" ? &c.compute_buffers : name == "storage_textures" ? &c.storage_textures
               : name == "fragment_storage_textures" ? &c.fragment_storage_textures : name == "storage_buffers_graphics" ? &c.storage_buffers_graphics
               : name == "indirect_draws" ? &c.indirect_draws : name == "draw_count" ? &c.draw_count
               : name == "depth_resolve_min" ? &c.depth_resolve_min
               : name == "depth_resolve_farthest" ? &c.depth_resolve_farthest : name == "base_instance" ? &c.base_instance
               : name == "hdr_targets" ? &c.hdr_targets : name == "vertex_capture" ? &c.vertex_capture : name == "texture_gather" ? &c.texture_gather
               : name == "independent_blend" ? &c.independent_blend : name == "non_uniform_textures" ? &c.non_uniform_textures
               : name == "program_binaries" ? &c.program_binaries : name == "link_worker" ? &c.link_worker : name == "async_compute" ? &c.async_compute : name == "timestamps" ? &c.timestamps : nullptr;
    if (flag == nullptr) return false;
    *flag = false;
    return true;
}

namespace {
struct ProcessClass {
    DeviceClass cls = DeviceClass::None;
    std::vector<std::string> off;
};
ProcessClass& process_class() {
    static ProcessClass p;
    return p;
}
}  // namespace

void set_process_device_class(DeviceClass cls, std::vector<std::string> capabilities_off) {
    process_class().cls = cls;
    process_class().off = std::move(capabilities_off);
}

DeviceClass forced_device_class(const DeviceDesc& desc, std::string& error) {
    if (desc.device_class != DeviceClass::None) return desc.device_class;
    std::string env;
    if (platform::get_env("JAGE_RHI_DEVICE_CLASS", env) && !env.empty()) {
        DeviceClass c = DeviceClass::None;
        if (!parse_device_class(env, c)) {
            error = "JAGE_RHI_DEVICE_CLASS=" + env + " names no class (vk13-heap, vk13-bounded, vk11, gl32, gl31, gl30)";
            return DeviceClass::None;
        }
        return c;
    }
    return process_class().cls;
}

std::string forced_limit_profile(const DeviceDesc& desc) {
    if (!desc.limit_profile.empty()) return std::string(desc.limit_profile);
    std::string env;
    return platform::get_env("JAGE_RHI_LIMIT_PROFILE", env) ? env : std::string();
}

std::vector<std::string> forced_capabilities_off(const DeviceDesc& desc) {
    std::vector<std::string> off = desc.capabilities_off;
    for (const std::string& o : process_class().off)
        if (std::find(off.begin(), off.end(), o) == off.end()) off.push_back(o);
    return off;
}

#if !defined(JAGE_RHI_VULKAN)
bool vulkan_device_facts(DeviceFacts& out, bool allow_software, FactsProbe level) {
    (void)out;
    (void)allow_software;
    (void)level;
    return false;
}
#endif
#if !defined(JAGE_RHI_GLES)
bool gles_device_facts(DeviceFacts& out, FactsProbe level) {
    (void)out;
    (void)level;
    return false;
}
#endif

namespace {
#if defined(__ANDROID__)
std::string android_property(const char* name) {
    char value[PROP_VALUE_MAX] = {};
    const int n = __system_property_get(name, value);
    return std::string(value, n > 0 ? static_cast<std::size_t>(n) : 0);
}
#endif
}  // namespace

void fill_android_identity(DeviceFacts& f) {
#if defined(__ANDROID__)
    f.brand = android_property("ro.product.brand");
    f.product = android_property("ro.product.name");
    f.model = android_property("ro.product.model");
    std::uint32_t api = 0;
    if (parse_number(android_property("ro.build.version.sdk"), api)) f.android_api = api;
#else
    (void)f;
#endif
}

bool glob_match(std::string_view p, std::string_view t) noexcept {
    std::size_t pi = 0, ti = 0, star = std::string_view::npos, mark = 0;
    while (ti < t.size()) {
        if (pi < p.size() && (p[pi] == '?' || std::tolower(static_cast<unsigned char>(p[pi])) == std::tolower(static_cast<unsigned char>(t[ti])))) { ++pi; ++ti; }
        else if (pi < p.size() && p[pi] == '*') { star = pi++; mark = ti; }
        else if (star != std::string_view::npos) { pi = star + 1; ti = ++mark; }
        else return false;
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

int DriverRow::specificity() const noexcept {
    int n = 0;
    for (const std::string* s : {&vendor, &device, &brand, &product, &model}) n += s->empty() ? 0 : 1;
    for (const VersionRange* r : {&android_api, &vulkan_api, &driver_version, &gl_version}) n += r->set ? 1 : 0;
    return n;
}

bool parse_driver_list(std::string_view json, std::string_view origin, DriverList& out, std::string& error) {
    Value root;
    core::json::ParseError perr;
    if (!core::json::parse(json, root, perr)) { error = std::string(origin) + ": " + perr.message + " at line " + std::to_string(perr.line); return false; }
    const Value* rows = root.type() == Type::Object ? root.find("rows") : nullptr;
    if (rows == nullptr || rows->type() != Type::Array) { error = std::string(origin) + ": an object with an array \"rows\""; return false; }
    static constexpr std::array<std::string_view, 14> kKeys = {"vendor", "device", "brand", "product", "model", "android_api", "vulkan_api", "driver_version", "gl_version", "deny", "allow", "class", "off", "reason"};
    std::size_t index = 0;
    for (const Value& v : rows->as_array()) {
        DriverRow r;
        r.origin = std::string(origin);
        r.number = ++index;
        const std::string where = std::string(origin) + " row " + std::to_string(index);
        if (v.type() != Type::Object) { error = where + ": a row is an object"; return false; }
        for (const auto& [key, value] : v.as_object()) {
            if (key == "source") continue;
            if (std::find(kKeys.begin(), kKeys.end(), key) == kKeys.end()) { error = where + ": unknown field \"" + key + "\""; return false; }
            (void)value;
        }
        auto text = [&](std::string_view key, std::string& to) {
            const Value* f = v.find(key);
            if (f == nullptr) return true;
            if (f->type() == Type::Int && key == "vendor") { to = std::to_string(f->as_int()); return true; }
            if (f->type() != Type::String || f->as_string().empty()) { error = where + ": " + std::string(key) + " is a non-empty string"; return false; }
            to = f->as_string();
            return true;
        };
        if (!text("vendor", r.vendor) || !text("device", r.device) || !text("brand", r.brand) || !text("product", r.product) || !text("model", r.model) ||
            !text("deny", r.deny) || !text("allow", r.allow) || !text("reason", r.reason) || !text("source", r.source))
            return false;
        std::string range_error;
        if (!read_range(v, "android_api", false, r.android_api, range_error) || !read_range(v, "vulkan_api", false, r.vulkan_api, range_error) ||
            !read_range(v, "driver_version", false, r.driver_version, range_error) || !read_range(v, "gl_version", true, r.gl_version, range_error)) {
            error = where + ": " + range_error;
            return false;
        }
        if (r.android_api.set) {
            // an API level is a plain number, not a packed version
            const VersionRange& a = r.android_api;
            r.android_api.min = a.min >> 22 != 0 ? a.min >> 22 : a.min;
            if (a.below != 0xFFFFFFFFu) r.android_api.below = a.below >> 22 != 0 ? a.below >> 22 : a.below;
        }
        if (const Value* c = v.find("class")) {
            if (c->type() != Type::String || !parse_device_class(c->as_string(), r.max_class) || r.max_class == DeviceClass::None) {
                error = where + ": class names a device class (vk13-heap, vk13-bounded, vk11, gl32, gl31, gl30)";
                return false;
            }
        }
        if (const Value* o = v.find("off")) {
            if (o->type() != Type::Array) { error = where + ": off is an array of capability names"; return false; }
            for (const Value& name : o->as_array()) {
                bool known = false;
                const Capabilities probe;
                if (name.type() == Type::String) (void)capability_present(probe, name.as_string(), known);
                if (name.type() == Type::String && format_family_bit(name.as_string()) != 0) known = true;
                if (!known) {
                    error = where + ": off names capabilities (compute, compute_buffers, draw_count, program_binaries, hdr_targets, astc, etc2, ...)";
                    return false;
                }
                r.off.push_back(name.as_string());
            }
        }
        for (const std::string* api : {&r.deny, &r.allow})
            if (!api->empty() && *api != "vulkan" && *api != "gles") { error = where + ": deny and allow take \"vulkan\" or \"gles\""; return false; }
        if (r.deny.empty() && r.allow.empty() && r.max_class == DeviceClass::None && r.off.empty()) { error = where + ": a row needs an action (deny, allow, class or off)"; return false; }
        if (r.reason.empty() || r.source.empty()) { error = where + ": a row needs a reason and a source (a ticket or a URL)"; return false; }
        out.rows.push_back(std::move(r));
    }
    return true;
}

bool read_project_driver_list(const Value& settings, std::string_view root, DriverList& out, std::string& file, std::string& error) {
    file.clear();
    const Value* player = settings.type() == Type::Object ? settings.find("player") : nullptr;
    const Value* name = player != nullptr && player->type() == Type::Object ? player->find("android_drivers") : nullptr;
    if (name == nullptr) return true;
    if (name->type() != Type::String || name->as_string().empty()) { error = "player.android_drivers names a JSON file in the project folder"; return false; }
    file = name->as_string();
    if (file.starts_with('/') || file.starts_with('\\') || file.find(':') != std::string::npos || file.find("..") != std::string::npos) {
        error = "player.android_drivers: " + file + " is not a path inside the project folder";
        return false;
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_bounded(platform::join(root, file), 1u << 20, bytes)) { error = "player.android_drivers: " + file + " does not read"; return false; }
    return parse_driver_list(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), file, out, error);
}

bool read_graphics_packs(const Value& settings, GraphicsPacks& out, std::string& error) {
    out = GraphicsPacks{};
    const Value* player = settings.type() == Type::Object ? settings.find("player") : nullptr;
    const Value* list = player != nullptr && player->type() == Type::Object ? player->find("android_graphics_classes") : nullptr;
    std::vector<std::string> names{"vulkan-bounded", "gles", "gles-indexed"};
    if (list != nullptr) {
        names.clear();
        bool valid = list->type() == Type::Array && !list->as_array().empty();
        if (valid) {
            for (const Value& v : list->as_array()) {
                const bool known = v.type() == Type::String && (v.as_string() == "vulkan-heap" || v.as_string() == "vulkan-bounded" || v.as_string() == "gles" || v.as_string() == "gles-indexed");
                if (!known || std::find(names.begin(), names.end(), v.as_string()) != names.end()) { valid = false; break; }
                names.push_back(v.as_string());
            }
        }
        if (!valid) {
            std::string shown = core::json::write_line(*list);
            while (!shown.empty() && shown.back() == '\n') shown.pop_back();
            error = "player.android_graphics_classes is " + shown + ": a list of distinct packs from vulkan-heap, vulkan-bounded, gles and gles-indexed";
            return false;
        }
    }
    for (const std::string& n : names) {
        if (n == "vulkan-heap") out.classes.push_back(DeviceClass::Heap);
        else if (n == "vulkan-bounded") out.classes.push_back(DeviceClass::Vk13Bounded);
        else if (n == "gles") out.classes.insert(out.classes.end(), {DeviceClass::Gl31, DeviceClass::Gl30});
        else out.classes.push_back(DeviceClass::Gl32);
        (n.starts_with("gles") ? out.gles : out.spirv) = true;
    }
    return true;
}

bool engine_driver_list(DriverList& out, std::string& error) { return parse_driver_list(engine_driver_list_text(), "engine", out, error); }

DriverList merge_driver_lists(const DriverList& base, const DriverList& over) {
    DriverList out = base;
    out.rows.insert(out.rows.end(), over.rows.begin(), over.rows.end());
    return out;
}

bool row_matches(const DriverRow& r, const DeviceFacts& f, bool vulkan) noexcept {
    if (!r.vendor.empty() && !vendor_matches(r.vendor, f.vendor_id, f.gl_vendor)) return false;
    if (!r.device.empty() && !glob_match(r.device, vulkan ? std::string_view(f.device_name) : std::string_view(f.gl_renderer))) return false;
    if (!r.brand.empty() && !glob_match(r.brand, f.brand)) return false;
    if (!r.product.empty() && !glob_match(r.product, f.product)) return false;
    if (!r.model.empty() && !glob_match(r.model, f.model)) return false;
    if (!in_range(r.android_api, f.android_api)) return false;
    if (r.vulkan_api.set && (!vulkan || !in_range(r.vulkan_api, f.vulkan_api))) return false;
    if (r.driver_version.set && (!vulkan || !in_range(r.driver_version, f.driver_version))) return false;
    if (r.gl_version.set && (vulkan || !in_range(r.gl_version, f.gl_version))) return false;
    return true;
}

DriverVerdict judge_driver(const DriverList& list, const DeviceFacts& vk, const DeviceFacts& gl) {
    DriverVerdict v;
    for (const std::string_view api : {std::string_view("vulkan"), std::string_view("gles")}) {
        const bool vulkan = api == "vulkan";
        const DeviceFacts& f = vulkan ? vk : gl;
        if (vulkan ? !f.vulkan : !f.gles) continue;
        int deny = -1, allow = -1;
        std::size_t deny_row = 0, allow_row = 0;
        for (std::size_t i = 0; i < list.rows.size(); ++i) {
            const DriverRow& r = list.rows[i];
            if (!row_matches(r, f, vulkan)) continue;
            if (r.deny == api && r.specificity() > deny) { deny = r.specificity(); deny_row = i; }
            if (r.allow == api && r.specificity() > allow) { allow = r.specificity(); allow_row = i; }
            if (r.max_class != DeviceClass::None && is_vulkan_class(r.max_class) == vulkan) {
                const auto rank = [](DeviceClass c) { return static_cast<int>(c); };
                DeviceClass& cap = vulkan ? v.max_vulkan : v.max_gles;
                if (cap == DeviceClass::None || rank(r.max_class) > rank(cap)) cap = r.max_class;
                v.notes.push_back(row_name(r) + " caps the class at " + std::string(device_class_name(r.max_class)));
            }
            std::vector<std::string>& off = vulkan ? v.off_vulkan : v.off_gles;
            for (const std::string& o : r.off) {
                if (std::find(off.begin(), off.end(), o) == off.end()) off.push_back(o);
                v.notes.push_back(row_name(r) + " turns " + o + " off");
            }
        }
        if (deny >= 0 && deny > allow) {
            (vulkan ? v.vulkan_denied : v.gles_denied) = true;
            v.notes.push_back(row_name(list.rows[deny_row]) + " denies " + std::string(api));
        } else if (deny >= 0) {
            v.notes.push_back(row_name(list.rows[allow_row]) + " allows " + std::string(api) + " over " + row_name(list.rows[deny_row]));
        }
    }
    return v;
}

DeviceClass gles_class_cap(const DeviceFacts& gl, std::string* row) {
    static const DriverList engine = [] {
        DriverList list;
        std::string error;
        if (!engine_driver_list(list, error)) core::emit(core::Severity::Error, "rhi", "the engine's driver list does not read: " + error);
        return list;
    }();
    DeviceClass cap = DeviceClass::None;
    if (!gl.gles) return cap;
    for (const DriverRow& r : engine.rows) {
        if (r.max_class == DeviceClass::None || !is_gl_class(r.max_class) || !row_matches(r, gl, false)) continue;
        if (cap != DeviceClass::None && static_cast<int>(r.max_class) <= static_cast<int>(cap)) continue;
        cap = r.max_class;
        if (row != nullptr) *row = row_name(r);
    }
    return cap;
}

bool parse_graphics_choice(std::string_view text, GraphicsChoice& out) noexcept {
    if (text == "auto") out = GraphicsChoice::Auto;
    else if (text == "vulkan") out = GraphicsChoice::Vulkan;
    else if (text == "gles") out = GraphicsChoice::Gles;
    else return false;
    return true;
}

Selection select_device_class(const SelectionInput& in) {
    Selection s;
    DeviceFacts none;
    const DeviceFacts& vk = in.vulkan != nullptr ? *in.vulkan : none;
    const DeviceFacts& gl = in.gles != nullptr ? *in.gles : none;
    DriverVerdict verdict;
    if (in.list != nullptr) verdict = judge_driver(*in.list, vk, gl);
    s.notes = in.probe_notes;
    s.notes.insert(s.notes.end(), verdict.notes.begin(), verdict.notes.end());
    s.probe_stepped = in.vulkan_level != FactsProbe::Full || in.gles_level != FactsProbe::Full;
    const bool named = in.choice != GraphicsChoice::Auto;
    // the guard steps below an unfinished start; a choice by name skips it
    const DeviceClass cap = !named && in.failed != DeviceClass::None ? step_down(in.failed) : DeviceClass::Heap;
    if (!named && in.failed != DeviceClass::None) {
        const std::string from = ": classes from " + std::string(device_class_name(cap)) + " down";
        if (in.failed_reason.empty()) s.notes.push_back("the start guard found an unfinished start on " + std::string(device_class_name(in.failed)) + from);
        else s.notes.push_back("an earlier start's program failed on " + std::string(device_class_name(in.failed)) + " (" + in.failed_reason + ")" + from);
    }
    const auto shipped = [&](DeviceClass c) { return std::find(in.packs.begin(), in.packs.end(), c) != in.packs.end(); };
    for (const DeviceClass c : kClasses) {
        if (static_cast<int>(c) < static_cast<int>(cap)) continue;
        if (cap == DeviceClass::None) break;
        const bool vulkan = is_vulkan_class(c);
        if (in.choice == GraphicsChoice::Vulkan && !vulkan) continue;
        if (in.choice == GraphicsChoice::Gles && vulkan) continue;
        if (vulkan ? in.vulkan == nullptr : in.gles == nullptr) continue;
        if (vulkan ? verdict.vulkan_denied : verdict.gles_denied) continue;
        const DeviceClass cap_of_api = vulkan ? verdict.max_vulkan : verdict.max_gles;
        if (cap_of_api != DeviceClass::None && static_cast<int>(c) < static_cast<int>(cap_of_api)) continue;
        if (!vulkan && in.gles_level == FactsProbe::Minimal && c != DeviceClass::Gl30) { s.notes.push_back(std::string(device_class_name(c)) + ": not asked after a facts probe that died"); continue; }
        // a class the device does not meet is named by what it lacks, shipped or not
        const std::string missing = missing_requirements(c, vulkan ? vk : gl);
        if (!missing.empty()) { s.notes.push_back(std::string(device_class_name(c)) + ": lacks " + missing); continue; }
        if (!shipped(c)) { s.notes.push_back(std::string(device_class_name(c)) + ": the build ships no shaders for it"); continue; }
        s.cls = c;
        s.off = vulkan ? verdict.off_vulkan : verdict.off_gles;
        return s;
    }
    // a step down that leaves no class takes the guarded class again: the guard never refuses a device that starts
    if (!named && in.failed != DeviceClass::None) {
        SelectionInput again = in;
        again.failed = DeviceClass::None;
        const Selection retry = select_device_class(again);
        if (retry.cls != DeviceClass::None) {
            s.cls = retry.cls;
            s.off = retry.off;
            s.probe_stepped = retry.probe_stepped;
            s.notes.push_back("no class below " + std::string(device_class_name(in.failed)) + " runs here: the start takes " + std::string(device_class_name(retry.cls)));
            return s;
        }
    }
    const bool ships_vulkan = std::any_of(in.packs.begin(), in.packs.end(), is_vulkan_class), ships_gles = std::any_of(in.packs.begin(), in.packs.end(), is_gl_class);
    // an API whose probe was not asked has its probe note instead of "no driver"
    if (in.vulkan == nullptr && in.choice != GraphicsChoice::Gles && (!ships_vulkan || in.vulkan_level != FactsProbe::None)) s.notes.push_back(ships_vulkan ? "no Vulkan driver" : "the build ships no Vulkan shaders");
    if (in.gles == nullptr && in.choice != GraphicsChoice::Vulkan && (!ships_gles || in.gles_level != FactsProbe::None)) s.notes.push_back(ships_gles ? "no OpenGL ES 3 context" : "the build ships no OpenGL ES shaders");
    return s;
}

namespace {
std::string_view api_text(GraphicsChoice api) noexcept { return api == GraphicsChoice::Vulkan ? "Vulkan" : "OpenGL ES"; }
std::string probe_note(GraphicsChoice api, FactsProbe level, bool retry, const ProbeRecord& found) {
    const std::string head = std::string(api_text(api)) + " facts probe: ";
    if (level == FactsProbe::None) {
        std::string out = head + "died in two earlier starts";
        if (!found.device.empty()) out += " on " + found.device;
        if (!found.hardware.empty()) out += ", driver " + found.hardware;
        return out + "; " + std::string(api_text(api)) + " is not asked on this engine version";
    }
    if (level == FactsProbe::Minimal) {
        const std::string_view skipped = api == GraphicsChoice::Vulkan ? "the 1.2 and 1.3 feature structures" : "the indexed sampler probe, for gl30 alone";
        return head + "died in an earlier start; asked without " + std::string(skipped) + " (healthy starts " + std::to_string(found.healthy) + " of " + std::to_string(kProbeHealthyStarts) + ")";
    }
    if (retry) return head + "asked in full again after " + std::to_string(kProbeHealthyStarts) + " healthy starts";
    return {};
}
}  // namespace

StartChoice choose_start_class(const StartQuery& q) {
    StartChoice out;
    GraphicsChoice choice = q.choice;
    std::vector<DeviceClass> packs = q.packs.classes;
    if (q.named != DeviceClass::None) {
        if (std::find(packs.begin(), packs.end(), q.named) == packs.end()) {
            out.error = "--device-class " + std::string(device_class_name(q.named)) + ": the build ships no shaders for it (player.android_graphics_classes)";
            return out;
        }
        packs.assign(1, q.named);
        choice = is_gl_class(q.named) ? GraphicsChoice::Gles : GraphicsChoice::Vulkan;
    }
    SelectionInput in;
    in.choice = choice;
    in.packs = packs;
    in.list = q.list;
    const bool marked = q.named == DeviceClass::None;
    // one facts probe under its mark and level; false without facts
    const auto ask = [&](GraphicsChoice api, const std::function<bool(DeviceFacts&, FactsProbe)>& facts, DeviceFacts& f) {
        const bool vulkan = api == GraphicsChoice::Vulkan;
        ProbeRecord found;
        found.api = api;
        const FactsProbe level = marked && q.probe_level ? q.probe_level(api, found) : FactsProbe::Full;
        const bool retry = level == FactsProbe::Full && found.retry;
        (vulkan ? out.vulkan_level : out.gles_level) = level;
        (vulkan ? in.vulkan_level : in.gles_level) = level;
        (vulkan ? out.vulkan_fresh : out.gles_fresh) = found.fresh;
        (vulkan ? out.vulkan_retry : out.gles_retry) = retry;
        const std::string note = probe_note(api, level, retry, found);
        if (!note.empty()) in.probe_notes.push_back(note);
        if (level == FactsProbe::None) return false;
        (vulkan ? out.vulkan_probed : out.gles_probed) = true;
        if (marked && q.probe_begins) q.probe_begins(api, level, retry);
        const bool ok = facts(f, level);
        if (marked && q.probe_ended) q.probe_ended(api, level);
        return ok;
    };
    DeviceFacts vk, gl;
    bool has_vk = false, has_gl = false, gles_asked = false;
    if (q.packs.spirv && choice != GraphicsChoice::Gles && q.vulkan_facts) has_vk = ask(GraphicsChoice::Vulkan, q.vulkan_facts, vk);
    in.vulkan = has_vk ? &vk : nullptr;
    const bool guarded = choice == GraphicsChoice::Auto && q.guarded;
    if (guarded && has_vk) in.failed = q.guarded(driver_identity(vk), in.failed_reason);
    // true when the GL step ran now and left facts or a note for the selection
    const auto probe_gles = [&] {
        if (gles_asked || !q.packs.gles || choice == GraphicsChoice::Vulkan || !q.gles_facts) return false;
        gles_asked = true;
        const std::size_t notes = in.probe_notes.size();
        has_gl = ask(GraphicsChoice::Gles, q.gles_facts, gl);
        if (has_gl) in.gles = &gl;
        return has_gl || in.probe_notes.size() != notes;
    };
    // a guard that steps a Vulkan class down reaches GL: its facts come before the selection
    if (is_vulkan_class(in.failed)) (void)probe_gles();
    out.selection = select_device_class(in);
    if (out.selection.cls == DeviceClass::None && !gles_asked && probe_gles()) out.selection = select_device_class(in);
    // a GL start writes its guard under GL's identity: asked there before a GL class is taken
    if (guarded && in.failed == DeviceClass::None && has_gl && is_gl_class(out.selection.cls)) {
        in.failed = q.guarded(driver_identity(gl), in.failed_reason);
        if (in.failed != DeviceClass::None) out.selection = select_device_class(in);
    }
    if (out.selection.cls != DeviceClass::None) out.driver = driver_identity(is_gl_class(out.selection.cls) ? gl : vk);
    if (in.failed != DeviceClass::None) out.failed_reason = in.failed_reason;
    return out;
}

std::string no_class_message(const Selection& s) {
    const bool build = std::any_of(s.notes.begin(), s.notes.end(), [](const std::string& n) { return n.starts_with("the build ships no ") || n.ends_with(": the build ships no shaders for it"); });
    std::string out = s.probe_stepped ? "the graphics driver of this device did not start" : build ? "this build ships no shaders for what this device has" : "this device has neither Vulkan 1.1 nor OpenGL ES 3.0";
    for (const std::string& n : s.notes) out += "\n" + n;
    return out;
}

std::string driver_identity(const DeviceFacts& f) {
    char vendor[16];
    std::snprintf(vendor, sizeof vendor, "0x%04X", f.vendor_id);
    if (f.vulkan) return std::string(vendor) + " " + f.device_name + " " + version_text(f.driver_version);
    return std::string(vendor) + " " + f.gl_renderer + " " + gl_text(f.gl_version);
}

namespace {
Value guard_value(const GuardRecord& r) {
    core::json::Object o{{"class", Value(std::string(device_class_name(r.cls)))}, {"driver", Value(r.driver)}, {"engine", Value(r.engine)}};
    if (!r.reason.empty()) o.emplace_back("reason", Value(r.reason));
    return Value(std::move(o));
}
bool guard_of(const Value& v, GuardRecord& out) noexcept {
    if (v.type() != Type::Object) return false;
    const Value* c = v.find("class");
    const Value* d = v.find("driver");
    const Value* g = v.find("engine");
    const Value* why = v.find("reason");
    if (c == nullptr || d == nullptr || c->type() != Type::String || d->type() != Type::String || !parse_device_class(c->as_string(), out.cls)) return false;
    out.driver = d->as_string();
    out.engine = g != nullptr && g->type() == Type::String ? g->as_string() : std::string();
    out.reason = why != nullptr && why->type() == Type::String ? why->as_string() : std::string();
    return true;
}
constexpr std::size_t kFailedRecords = 4;
constexpr std::size_t kFailedFileBytes = 8192;
constexpr std::size_t kFailedReasonBytes = 256;
// a reason as one line of at most kFailedReasonBytes, cut at a UTF-8 boundary and ended with "..."
std::string short_reason(std::string_view reason) {
    std::string line(reason);
    for (char& c : line)
        if (c == '\n' || c == '\r') c = ' ';
    if (line.size() <= kFailedReasonBytes) return line;
    std::size_t cut = kFailedReasonBytes - 3;
    while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0u) == 0x80u) --cut;
    line.resize(cut);
    return line + "...";
}
constexpr std::size_t kProbeDeviceBytes = 128, kProbeHardwareBytes = 64, kProbeOsBytes = 160;
constexpr std::size_t kProbeMarkBytes = 2048;
std::string cut_utf8(std::string_view text, std::size_t max) {
    if (text.size() <= max) return std::string(text);
    std::size_t cut = max;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) --cut;
    return std::string(text.substr(0, cut));
}
std::string_view api_name(GraphicsChoice api) noexcept { return api == GraphicsChoice::Vulkan ? "vulkan" : "gles"; }
bool parse_api(const Value* v, GraphicsChoice& out) noexcept {
    if (v == nullptr || v->type() != Type::String) return false;
    if (v->as_string() == "vulkan") out = GraphicsChoice::Vulkan;
    else if (v->as_string() == "gles") out = GraphicsChoice::Gles;
    else return false;
    return true;
}
std::string string_of(const Value& v, std::string_view key) {
    const Value* f = v.find(key);
    return f != nullptr && f->type() == Type::String ? f->as_string() : std::string();
}
bool bool_of(const Value& v, std::string_view key) {
    const Value* f = v.find(key);
    return f != nullptr && f->type() == Type::Bool && f->as_bool();
}
void add_identity(core::json::Object& o, const ProbeRecord& r) {
    o.emplace_back("engine", Value(r.engine));
    o.emplace_back("os", Value(cut_utf8(r.os, kProbeOsBytes)));
    o.emplace_back("device", Value(cut_utf8(r.device, kProbeDeviceBytes)));
    o.emplace_back("hardware", Value(cut_utf8(r.hardware, kProbeHardwareBytes)));
}
void read_identity(const Value& v, ProbeRecord& r) {
    r.engine = string_of(v, "engine");
    r.os = cut_utf8(string_of(v, "os"), kProbeOsBytes);
    r.device = cut_utf8(string_of(v, "device"), kProbeDeviceBytes);
    r.hardware = cut_utf8(string_of(v, "hardware"), kProbeHardwareBytes);
}
Value probe_value(const ProbeRecord& r) {
    core::json::Object o{{"api", Value(api_name(r.api))}, {"skipped", Value(r.level == FactsProbe::None ? "all" : "optional")}};
    if (r.retry) o.emplace_back("retried", Value(true));
    if (r.healthy > 0) o.emplace_back("healthy", Value(static_cast<std::int64_t>(r.healthy)));
    add_identity(o, r);
    return Value(std::move(o));
}
bool probe_of(const Value& v, ProbeRecord& out) {
    if (v.type() != Type::Object || !parse_api(v.find("api"), out.api)) return false;
    const std::string skipped = string_of(v, "skipped");
    if (skipped != "optional" && skipped != "all") return false;
    out.level = skipped == "all" ? FactsProbe::None : FactsProbe::Minimal;
    out.retry = bool_of(v, "retried");
    const Value* h = v.find("healthy");
    out.healthy = h != nullptr && h->type() == Type::Int ? static_cast<std::uint32_t>(std::clamp<std::int64_t>(h->as_int(), 0, kProbeHealthyStarts)) : 0;
    read_identity(v, out);
    out.fresh = false;
    return true;
}
Value mark_value(const ProbeRecord& r) {
    core::json::Object o{{"api", Value(api_name(r.api))}, {"level", Value(facts_probe_name(r.level))}};
    if (r.retry) o.emplace_back("retry", Value(true));
    add_identity(o, r);
    return Value(std::move(o));
}
bool mark_of(const Value& v, ProbeRecord& out) {
    if (v.type() != Type::Object || !parse_api(v.find("api"), out.api)) return false;
    const std::string level = string_of(v, "level");
    if (level != "full" && level != "minimal") return false;
    out.level = level == "full" ? FactsProbe::Full : FactsProbe::Minimal;
    out.retry = bool_of(v, "retry");
    read_identity(v, out);
    return true;
}
bool write_text(std::string_view directory, std::string_view name, const std::string& text) {
    return platform::create_directories(directory) &&
           platform::write_file(platform::join(directory, name), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}
// graphics-failed.json: class records and probe records
struct FailedFile {
    std::vector<GuardRecord> classes;
    std::vector<ProbeRecord> probes;
};
// an array of records, or the one object an earlier engine wrote; nothing when it does not read
FailedFile read_failed(std::string_view directory) {
    FailedFile out;
    std::vector<std::uint8_t> bytes;
    if (directory.empty() || !platform::read_file_bounded(platform::join(directory, kGuardFailedFileName), kFailedFileBytes, bytes)) return out;
    Value v;
    core::json::ParseError e;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, e)) return out;
    GuardRecord r;
    ProbeRecord p;
    const auto take = [&](const Value& item) {
        if (guard_of(item, r)) out.classes.push_back(r);
        else if (probe_of(item, p) && std::none_of(out.probes.begin(), out.probes.end(), [&](const ProbeRecord& q) { return q.api == p.api; })) out.probes.push_back(p);
    };
    if (v.type() == Type::Object) take(v);
    else if (v.type() == Type::Array)
        for (const Value& item : v.as_array()) take(item);
    return out;
}
// the class records oldest first, then Vulkan's probe record, then OpenGL ES's; the oldest class records go until the reader takes the file
bool write_failed(std::string_view directory, FailedFile f) {
    std::stable_sort(f.probes.begin(), f.probes.end(), [](const ProbeRecord& a, const ProbeRecord& b) { return a.api == GraphicsChoice::Vulkan && b.api != GraphicsChoice::Vulkan; });
    std::string text;
    for (;;) {
        core::json::Array list;
        for (const GuardRecord& g : f.classes) list.push_back(guard_value(g));
        for (const ProbeRecord& p : f.probes) list.push_back(probe_value(p));
        text = core::json::write(Value(std::move(list)));
        if (text.size() <= kFailedFileBytes || f.classes.size() <= 1) break;
        f.classes.erase(f.classes.begin());
    }
    return write_text(directory, kGuardFailedFileName, text);
}
bool same_build(const ProbeRecord& a, const ProbeRecord& b) noexcept { return a.engine == b.engine && a.os == b.os; }
// the probe writers: another engine's records and another system build's probe records go, the record of `r.api` is replaced
bool write_probe_record(std::string_view directory, FailedFile f, const ProbeRecord* r, const ProbeRecord& id) {
    std::erase_if(f.classes, [&](const GuardRecord& g) { return g.engine != id.engine; });
    std::erase_if(f.probes, [&](const ProbeRecord& p) { return !same_build(p, id) || p.api == id.api; });
    if (r != nullptr) f.probes.push_back(*r);
    return write_failed(directory, std::move(f));
}
const ProbeRecord* probe_record_of(const FailedFile& f, const ProbeRecord& id) {
    for (const ProbeRecord& p : f.probes)
        if (p.api == id.api && same_build(p, id)) return &p;
    return nullptr;
}
bool usable(std::string_view directory, const ProbeRecord& id) noexcept { return !directory.empty() && id.api != GraphicsChoice::Auto; }
std::atomic<FactsProbe> g_process_facts_probe{FactsProbe::Full};
}  // namespace

std::string guard_text(const GuardRecord& r) { return core::json::write(guard_value(r)); }

bool parse_guard(std::string_view text, GuardRecord& out) noexcept {
    Value v;
    core::json::ParseError e;
    return core::json::parse(text, v, e) && guard_of(v, out);
}

bool write_guard(std::string_view directory, const GuardRecord& r) { return !directory.empty() && write_text(directory, kGuardFileName, guard_text(r)); }

bool read_guard(std::string_view directory, GuardRecord& out) {
    std::vector<std::uint8_t> bytes;
    if (directory.empty() || !platform::read_file_bounded(platform::join(directory, kGuardFileName), 4096, bytes)) return false;
    return parse_guard(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), out);
}

void clear_guard(std::string_view directory) {
    if (!directory.empty()) (void)platform::remove_file(platform::join(directory, kGuardFileName));
}

bool write_failed_class(std::string_view directory, const GuardRecord& r) {
    if (directory.empty()) return false;
    FailedFile f = read_failed(directory);
    std::erase_if(f.classes, [&](const GuardRecord& g) { return g.engine != r.engine || g.driver == r.driver; });
    std::erase_if(f.probes, [&](const ProbeRecord& p) { return p.engine != r.engine; });
    f.classes.push_back(r);
    f.classes.back().reason = short_reason(r.reason);
    if (f.classes.size() > kFailedRecords) f.classes.erase(f.classes.begin(), f.classes.end() - static_cast<std::ptrdiff_t>(kFailedRecords));
    return write_failed(directory, std::move(f));
}

DeviceClass guarded_failure(std::string_view directory, std::string_view driver, std::string_view engine, std::string* reason) {
    if (directory.empty()) return DeviceClass::None;
    GuardRecord r;
    if (read_guard(directory, r)) {
        clear_guard(directory);
        // a guard of another engine version would drop this engine's records: it goes unrecorded
        if (r.engine == engine) (void)write_failed_class(directory, r);
    }
    for (const auto guard_failures = read_failed(directory); const GuardRecord& f : guard_failures.classes) {
        if (f.driver != driver || f.engine != engine) continue;
        if (reason != nullptr) *reason = f.reason;
        return f.cls;
    }
    return DeviceClass::None;
}

std::string_view facts_probe_name(FactsProbe p) noexcept {
    switch (p) {
        case FactsProbe::Full: return "full";
        case FactsProbe::Minimal: return "minimal";
        case FactsProbe::None: return "none";
    }
    return "full";
}

std::string probe_device_text(std::string_view brand, std::string_view product, std::string_view model) {
    std::string out;
    for (const std::string_view part : {brand, product, model}) {
        if (part.empty()) continue;
        if (!out.empty()) out += ' ';
        out += part;
    }
    return cut_utf8(out, kProbeDeviceBytes);
}

ProbeRecord probe_identity(GraphicsChoice api, std::string_view engine) {
    ProbeRecord r;
    r.api = api;
    r.engine = std::string(engine);
#if defined(__ANDROID__)
    r.os = cut_utf8(android_property("ro.build.fingerprint"), kProbeOsBytes);
    r.device = probe_device_text(android_property("ro.product.brand"), android_property("ro.product.name"), android_property("ro.product.model"));
    r.hardware = cut_utf8(android_property(api == GraphicsChoice::Vulkan ? "ro.hardware.vulkan" : "ro.hardware.egl"), kProbeHardwareBytes);
#endif
    return r;
}

bool write_probe_mark(std::string_view directory, const ProbeRecord& r) {
    if (!usable(directory, r) || r.level == FactsProbe::None) return false;
    return write_text(directory, kProbeFileName, core::json::write(mark_value(r)));
}

FactsProbe probe_level(std::string_view directory, const ProbeRecord& id, ProbeRecord* found, bool* stored, ProbeRecord* credited) {
    if (stored != nullptr) *stored = true;
    if (credited != nullptr) *credited = ProbeRecord{};
    if (found != nullptr) {
        *found = ProbeRecord{};
        found->api = id.api;
    }
    if (!usable(directory, id)) return FactsProbe::Full;
    FailedFile f = read_failed(directory);
    std::optional<ProbeRecord> made;
    const std::string mark_path = platform::join(directory, kProbeFileName);
    std::vector<std::uint8_t> bytes;
    if (platform::read_file_bounded(mark_path, kProbeMarkBytes, bytes)) {
        Value v;
        core::json::ParseError e;
        ProbeRecord mark;
        const bool valid = core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, e) && mark_of(v, mark) && same_build(mark, id);
        if (!valid) {
            (void)platform::remove_file(mark_path);
        } else {
            // the probe of the mark's API died: its record steps one level down
            ProbeRecord r = mark;
            r.level = mark.level == FactsProbe::Full ? FactsProbe::Minimal : FactsProbe::None;
            r.retry = mark.level == FactsProbe::Full && mark.retry;
            r.healthy = 0;
            if (write_probe_record(directory, f, &r, mark)) {
                (void)platform::remove_file(mark_path);
                f = read_failed(directory);
            } else if (stored != nullptr) {
                *stored = false;
            }
            r.fresh = true;
            if (credited != nullptr) *credited = r;
            if (mark.api == id.api) made = r;
        }
    }
    const ProbeRecord* record = made ? &*made : probe_record_of(f, id);
    if (record == nullptr) return FactsProbe::Full;
    if (found != nullptr) *found = *record;
    if (record->level == FactsProbe::None) return FactsProbe::None;
    if (record->healthy >= kProbeHealthyStarts && !record->retry) {
        if (found != nullptr) found->retry = true;
        return FactsProbe::Full;
    }
    return FactsProbe::Minimal;
}

bool probe_returned(std::string_view directory, const ProbeRecord& id, FactsProbe level) {
    if (!usable(directory, id)) return false;
    const std::string mark_path = platform::join(directory, kProbeFileName);
    const bool gone = platform::remove_file(mark_path) || !platform::exists(mark_path);
    if (level == FactsProbe::Full) {
        const FailedFile f = read_failed(directory);
        if (probe_record_of(f, id) != nullptr) (void)write_probe_record(directory, f, nullptr, id);
    }
    return gone;
}

bool note_healthy_start(std::string_view directory, const ProbeRecord& id) {
    if (!usable(directory, id)) return false;
    FailedFile f = read_failed(directory);
    const ProbeRecord* record = probe_record_of(f, id);
    if (record == nullptr || record->level != FactsProbe::Minimal || record->healthy >= kProbeHealthyStarts) return true;
    ProbeRecord r = *record;
    ++r.healthy;
    return write_probe_record(directory, std::move(f), &r, id);
}

void set_process_facts_probe(FactsProbe level) { g_process_facts_probe.store(level, std::memory_order_release); }
FactsProbe process_facts_probe() noexcept { return g_process_facts_probe.load(std::memory_order_acquire); }

DeviceClass step_down(DeviceClass failed) noexcept {
    if (is_vulkan_class(failed)) return DeviceClass::Gl32;
    if (failed == DeviceClass::Gl32) return DeviceClass::Gl31;
    if (failed == DeviceClass::Gl31) return DeviceClass::Gl30;
    return DeviceClass::None;
}

}  // namespace jage::rhi
