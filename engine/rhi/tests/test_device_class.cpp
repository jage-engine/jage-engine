// Device classes, forcing, limit profiles, the start guard and the driver list on the null device with stand-in identities (manual 08, "Device classes").
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/common/device_base.hpp"
#include "../src/common/device_refusal.hpp"
#include "../src/d3d12/d3d12_runtime.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace r = jage::rhi;

namespace {

// The TB311FU's Mali-G52 as vkjson reported it: Vulkan 1.3 without the descriptor heap's indexing features.
r::DeviceFacts tb311fu() {
    r::DeviceFacts f;
    f.vulkan = true;
    f.vendor_id = 0x13B5;
    f.device_name = "Mali-G52 MC2";
    f.brand = "Lenovo";
    f.model = "TB311FU";
    f.android_api = 34;
    f.vulkan_api = r::make_version(1, 3, 278);
    f.driver_version = r::make_version(49, 1, 0);
    f.dynamic_rendering = f.synchronization2 = f.timeline_semaphore = f.host_query_reset = f.maintenance4 = true;
    f.sampled_image_array_dynamic_indexing = f.storage_buffer_array_dynamic_indexing = f.shader_draw_parameters = true;
    f.sampled_images = 256;
    f.samplers = 128;
    f.storage_buffers = 35;
    f.storage_images = 21;
    f.bound_sets = 7;
    f.gles = true;
    f.gl_version = 32;
    f.texture_units = 16;
    return f;
}

r::DeviceFacts vulkan11() {
    r::DeviceFacts f = tb311fu();
    f.device_name = "Mali-T880";
    f.vulkan_api = r::make_version(1, 1, 87);
    f.dynamic_rendering = f.synchronization2 = f.timeline_semaphore = f.host_query_reset = f.maintenance4 = false;
    return f;
}

r::DeviceFacts gles_only(std::uint32_t version) {
    r::DeviceFacts f;
    f.gles = true;
    f.gl_version = version;
    f.gl_vendor = "ARM";
    f.gl_renderer = "Mali-400 MP";
    f.texture_units = 16;
    return f;
}

struct Lines {
    std::vector<std::string> warnings, errors;
};
void keep(const jage::core::Diagnostic& d, void* user) {
    auto& l = *static_cast<Lines*>(user);
    if (d.severity == jage::core::Severity::Warning) l.warnings.emplace_back(d.message);
    if (d.severity >= jage::core::Severity::Error) l.errors.emplace_back(d.message);
}
struct Capture {
    Lines lines;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    Capture() { before = jage::core::diagnostic_sink(&before_user); jage::core::set_diagnostic_sink(&keep, &lines); }
    ~Capture() { jage::core::set_diagnostic_sink(before, before_user); }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
};

std::unique_ptr<r::Device> null_device(const r::DeviceFacts* facts, r::DeviceClass cls = r::DeviceClass::None, std::string_view profile = {}) {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.stand_in_facts = facts;
    d.device_class = cls;
    d.limit_profile = profile;
    return r::create_device(d);
}

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

}  // namespace

JAGE_TEST(device_class, each_class_names_its_requirements_with_the_devices_values) {
    const r::DeviceFacts tab = tb311fu();
    JAGE_CHECK(!r::meets_class(r::DeviceClass::Heap, tab) && r::meets_class(r::DeviceClass::Vk13Bounded, tab) && r::meets_class(r::DeviceClass::Vk11, tab));
    const std::string heap = r::missing_requirements(r::DeviceClass::Heap, tab);
    std::printf("    TB311FU for vk13-heap lacks %s\n", heap.c_str());
    for (const char* f : {"runtimeDescriptorArray", "descriptorBindingPartiallyBound", "descriptorBindingSampledImageUpdateAfterBind",
                          "descriptorBindingStorageBufferUpdateAfterBind", "descriptorBindingUpdateUnusedWhilePending"})
        JAGE_CHECK(contains(heap, f));
    JAGE_CHECK(!contains(heap, "dynamicRendering") && !contains(heap, "Vulkan ("));
    JAGE_CHECK(r::strongest_class(tab, r::device_classes()) == r::DeviceClass::Vk13Bounded);
    // a per-stage limit below the bounded tables' names itself with both values
    r::DeviceFacts small = tab;
    small.storage_buffers = 24;
    JAGE_CHECK(r::missing_requirements(r::DeviceClass::Vk13Bounded, small) == "maxPerStageDescriptorStorageBuffers (24, needs >= 35)");
    JAGE_CHECK(r::strongest_class(vulkan11(), r::device_classes()) == r::DeviceClass::Vk11);
    JAGE_CHECK(contains(r::missing_requirements(r::DeviceClass::Vk13Bounded, vulkan11()), "Vulkan (1.1.87, needs >= 1.3.0)"));
    // Vulkan 1.0 takes the GL class; ES 3.0 is the floor; ES 2.0 meets nothing
    r::DeviceFacts v10 = vulkan11();
    v10.vulkan_api = r::make_version(1, 0, 61);
    JAGE_CHECK(r::strongest_class(v10, r::device_classes()) == r::DeviceClass::Gl31);
    JAGE_CHECK(r::strongest_class(gles_only(30), r::device_classes()) == r::DeviceClass::Gl30);
    JAGE_CHECK(r::strongest_class(gles_only(20), r::device_classes()) == r::DeviceClass::None);
    JAGE_CHECK(r::missing_requirements(r::DeviceClass::Gl30, gles_only(20)) == "OpenGL ES (2.0, needs >= 3.0)");
    for (const r::DeviceClass c : r::device_classes()) {
        r::DeviceClass back = r::DeviceClass::None;
        JAGE_CHECK(r::parse_device_class(r::device_class_name(c), back) && back == c && !r::class_requirements(c, tab).empty());
    }
}

JAGE_TEST(device_class, the_device_check_warns_with_every_missing_feature_and_the_class_taken) {
    const r::DeviceFacts tab = tb311fu();
    Capture capture;
    const std::unique_ptr<r::Device> dev = null_device(&tab);
    JAGE_CHECK(dev != nullptr && dev->capabilities().device_class == r::DeviceClass::Vk13Bounded && dev->capabilities().binding == r::BindingModel::BoundedTables);
    JAGE_CHECK(capture.lines.warnings.size() == 1);
    if (capture.lines.warnings.size() != 1) return;
    const std::string& w = capture.lines.warnings[0];
    std::printf("    %s\n", w.c_str());
    JAGE_CHECK(contains(w, "Mali-G52 MC2 takes vk13-bounded") && contains(w, "for vk13-heap it lacks"));
    for (const char* f : {"runtimeDescriptorArray", "descriptorBindingPartiallyBound", "descriptorBindingSampledImageUpdateAfterBind",
                          "descriptorBindingStorageBufferUpdateAfterBind", "descriptorBindingUpdateUnusedWhilePending"})
        JAGE_CHECK(contains(w, f));
    // a device that meets the strongest class warns nothing
    capture.lines.warnings.clear();
    const std::unique_ptr<r::Device> heap = null_device(nullptr);
    JAGE_CHECK(heap != nullptr && heap->capabilities().device_class == r::DeviceClass::Heap && capture.lines.warnings.empty());
}

JAGE_TEST(device_class, a_forced_class_takes_its_capabilities_and_a_limit_profile_its_minimums) {
    const auto caps_of = [](r::DeviceClass c, std::string_view profile = {}) {
        const std::unique_ptr<r::Device> d = null_device(nullptr, c, profile);
        return d != nullptr ? d->capabilities() : r::Capabilities{};
    };
    const r::Capabilities heap = caps_of(r::DeviceClass::Heap);
    JAGE_CHECK(heap.device_class == r::DeviceClass::Heap && heap.binding == r::BindingModel::Heap && heap.table_textures == heap.bindless_textures &&
               heap.table_global == heap.bindless_global && heap.storage_buffers_graphics && heap.compute_buffers && heap.base_instance);
    const r::Capabilities bounded = caps_of(r::DeviceClass::Vk13Bounded, "mali-g52");
    JAGE_CHECK(bounded.device_class == r::DeviceClass::Vk13Bounded && bounded.binding == r::BindingModel::BoundedTables && bounded.table_textures == 256 &&
               bounded.table_global == bounded.table_textures && bounded.sample_counts == 0x5u && bounded.max_compute_invocations <= 384 && !bounded.draw_count &&
               bounded.storage_buffers_graphics && bounded.indirect_draws);
    const r::Capabilities vk11 = caps_of(r::DeviceClass::Vk11);
    JAGE_CHECK(vk11.device_class == r::DeviceClass::Vk11 && vk11.binding == r::BindingModel::BoundedTables && !vk11.draw_count && vk11.storage_buffers_graphics);
    const r::Capabilities gl31 = caps_of(r::DeviceClass::Gl31);
    JAGE_CHECK(gl31.binding == r::BindingModel::TextureSlots && gl31.table_textures == r::gles::kSlotUnits && gl31.table_global == r::gles::kSlotUnits &&
               !gl31.storage_buffers_graphics && !gl31.compute_buffers && !gl31.base_instance && gl31.vertex_capture && gl31.indirect_draws && gl31.texture_gather &&
               !gl31.async_compute && !gl31.draw_count && !gl31.fragment_storage_textures);
    const r::Capabilities gl30 = caps_of(r::DeviceClass::Gl30);
    JAGE_CHECK(gl30.device_class == r::DeviceClass::Gl30 && !gl30.compute && !gl30.storage_textures && !gl30.indirect_draws && !gl30.texture_gather &&
               gl30.max_compute_invocations == 0 && gl30.vertex_capture);
    // no module of a class with fixed tables names an indexing capability
    JAGE_CHECK(heap.non_uniform_textures && !bounded.non_uniform_textures && !vk11.non_uniform_textures);
    // one blend state and write mask per colour target: every class but the texture slots classes
    const r::Capabilities gl32 = caps_of(r::DeviceClass::Gl32);
    JAGE_CHECK(heap.independent_blend && bounded.independent_blend && vk11.independent_blend && !gl32.independent_blend && !gl31.independent_blend && !gl30.independent_blend);
    bool known = false;
    JAGE_CHECK(r::capability_present(heap, "independent_blend", known) && known && !r::capability_present(gl31, "independent_blend", known) && known);
    // the environment's switch forces as the description does; a name it does not know, an unknown profile and a class the device does not meet fail
    {
        Capture capture;
        JAGE_CHECK(jage::platform::set_env("JAGE_RHI_DEVICE_CLASS", "gl31"));
        const std::unique_ptr<r::Device> d = null_device(nullptr);
        JAGE_CHECK(d != nullptr && d->capabilities().device_class == r::DeviceClass::Gl31);
        JAGE_CHECK(jage::platform::set_env("JAGE_RHI_DEVICE_CLASS", "gl29"));
        JAGE_CHECK(null_device(nullptr) == nullptr && !capture.lines.errors.empty() && contains(capture.lines.errors.back(), "JAGE_RHI_DEVICE_CLASS=gl29"));
        JAGE_CHECK(jage::platform::unset_env("JAGE_RHI_DEVICE_CLASS"));
        JAGE_CHECK(null_device(nullptr, r::DeviceClass::Heap, "mali-g99") == nullptr && contains(capture.lines.errors.back(), "no limit profile mali-g99 (mali-g52)"));
        const r::DeviceFacts tab = tb311fu();
        JAGE_CHECK(null_device(&tab, r::DeviceClass::Heap) == nullptr && contains(capture.lines.errors.back(), "cannot take vk13-heap: it lacks runtimeDescriptorArray"));
    }
    // a capability the driver list turns off is reported false
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.capabilities_off = {"program_binaries", "hdr_targets"};
    const std::unique_ptr<r::Device> off = r::create_device(d);
    JAGE_CHECK(off != nullptr && !off->capabilities().program_binaries && !off->capabilities().hdr_targets && off->capabilities().texture_gather);
}

// The webgpu class (manual 08, "WebGPU device"): the texture slots of the GL classes and what WebGPU guarantees beyond gl31
JAGE_TEST(device_class, the_webgpu_class_takes_texture_slots_with_storage_buffers_compute_and_indirect_draws) {
    r::DeviceClass parsed = r::DeviceClass::None;
    JAGE_CHECK(r::parse_device_class("webgpu", parsed) && parsed == r::DeviceClass::WebGpu && r::device_class_name(parsed) == "webgpu");
    const std::span<const r::DeviceClass> classes = r::backend_classes(r::Backend::WebGpu);
    JAGE_CHECK(classes.size() == 1 && classes[0] == r::DeviceClass::WebGpu);
    const std::unique_ptr<r::Device> d = null_device(nullptr, r::DeviceClass::WebGpu);
    JAGE_CHECK(d != nullptr);
    if (d == nullptr) return;
    const r::Capabilities& c = d->capabilities();
    JAGE_CHECK(c.device_class == r::DeviceClass::WebGpu && c.binding == r::BindingModel::TextureSlots && c.table_textures == r::gles::kSlotUnits);
    JAGE_CHECK(c.storage_buffers_graphics && c.compute_buffers && c.indirect_draws && c.independent_blend && c.texture_gather && c.base_instance);
    JAGE_CHECK(!c.draw_count && !c.async_compute && !c.vertex_capture && !c.program_binaries && c.sample_counts == 0x5u);
    JAGE_CHECK(c.max_texture_size <= 8192 && c.max_compute_invocations <= 256 && c.max_compute_shared_bytes <= 16384 && c.max_compute_storage_blocks <= 8);
    // an adapter under the specification's defaults misses the class with the limit named
    r::DeviceFacts small;
    small.webgpu = true;
    small.webgpu_textures = 16;
    small.webgpu_samplers = 16;
    small.webgpu_storage_buffers = 4;
    small.webgpu_bind_groups = 4;
    small.webgpu_color_bytes = 32;
    JAGE_CHECK(!r::meets_class(r::DeviceClass::WebGpu, small) && contains(r::missing_requirements(r::DeviceClass::WebGpu, small), "maxStorageBuffersPerShaderStage (4, needs >= 8)"));
    small.webgpu_storage_buffers = 8;
    JAGE_CHECK(r::meets_class(r::DeviceClass::WebGpu, small) && !r::meets_class(r::DeviceClass::WebGpu, r::DeviceFacts{}));
}

JAGE_TEST(device_class, the_start_guard_steps_one_class_down_for_its_driver_and_engine) {
    const jage::test::TempDir dir("guard");
    const r::DeviceFacts tab = tb311fu();
    const std::string driver = r::driver_identity(tab);
    JAGE_CHECK(driver == "0x13B5 Mali-G52 MC2 49.1.0");
    JAGE_CHECK(r::guarded_failure(dir.path(), driver, "1.0") == r::DeviceClass::None);
    // a start that wrote its guard and never presented a frame
    JAGE_CHECK(r::write_guard(dir.path(), {r::DeviceClass::Vk13Bounded, driver, "1.0", {}}));
    JAGE_CHECK(r::guarded_failure(dir.path(), driver, "1.0") == r::DeviceClass::Vk13Bounded);
    JAGE_CHECK(!jage::platform::exists(jage::platform::join(dir.path(), r::kGuardFileName)));
    JAGE_CHECK(r::step_down(r::DeviceClass::Vk13Bounded) == r::DeviceClass::Gl32 && r::step_down(r::DeviceClass::Gl32) == r::DeviceClass::Gl31 &&
               r::step_down(r::DeviceClass::Gl31) == r::DeviceClass::Gl30 && r::step_down(r::DeviceClass::Gl30) == r::DeviceClass::None);
    const r::DeviceClass packs[] = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    r::DeviceFacts tab_gl = tab;
    tab_gl.indexed_samplers = true;
    r::SelectionInput in;
    in.vulkan = &tab;
    in.gles = &tab_gl;
    in.packs = packs;
    in.failed = r::guarded_failure(dir.path(), driver, "1.0");
    const r::Selection stepped = r::select_device_class(in);
    JAGE_CHECK(stepped.cls == r::DeviceClass::Gl32 && !stepped.notes.empty() && contains(stepped.notes.back(), "unfinished start on vk13-bounded"));
    // a build without gles-indexed passes gl32 over and takes gl31; the guard's note stays among the notes
    const r::DeviceClass ladder_packs[] = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    in.packs = ladder_packs;
    const r::Selection ladder = r::select_device_class(in);
    JAGE_CHECK(ladder.cls == r::DeviceClass::Gl31 && !ladder.notes.empty() && contains(ladder.notes.back(), "gl32: the build ships no shaders for it"));
    JAGE_CHECK(std::any_of(ladder.notes.begin(), ladder.notes.end(), [](const std::string& n) { return contains(n, "unfinished start on vk13-bounded"); }));
    in.packs = packs;
    // the step down stays for the driver, a later finished start does not lift it; another driver or engine version starts from the top
    r::clear_guard(dir.path());
    JAGE_CHECK(r::guarded_failure(dir.path(), driver, "1.0") == r::DeviceClass::Vk13Bounded);
    JAGE_CHECK(r::guarded_failure(dir.path(), "0x13B5 Mali-G52 MC2 50.0.0", "1.0") == r::DeviceClass::None);
    JAGE_CHECK(r::guarded_failure(dir.path(), driver, "1.1") == r::DeviceClass::None);
    // a step down that leaves no class takes the guarded class again: the guard never refuses a device that starts
    const r::DeviceClass vulkan_only[] = {r::DeviceClass::Vk13Bounded};
    in.packs = vulkan_only;
    const r::Selection again = r::select_device_class(in);
    JAGE_CHECK(again.cls == r::DeviceClass::Vk13Bounded && contains(again.notes.back(), "no class below vk13-bounded runs here: the start takes vk13-bounded"));
    in.packs = packs;
    // a choice by name skips the guard
    in.choice = r::GraphicsChoice::Vulkan;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Vk13Bounded);
    // a start takes the classes this build's native backend runs; the null device runs every class
    const std::span<const r::DeviceClass> native = r::native_classes();
    JAGE_CHECK(native.empty() == (r::native_backend() == r::Backend::Null) && (native.empty() || native[0] == r::DeviceClass::Heap));
    JAGE_CHECK(r::backend_classes(r::Backend::Null).size() == r::device_classes().size() && r::backend_classes(r::Backend::Vulkan).size() == 2 &&
               r::backend_classes(r::Backend::Vulkan)[1] == r::DeviceClass::Vk13Bounded && r::backend_classes(r::Backend::Metal).size() == 1);
}

JAGE_TEST(device_class, selection_follows_the_packs_the_choice_and_the_driver_list) {
    const r::DeviceFacts tab = tb311fu();
    const r::DeviceClass android[] = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    const r::DeviceClass all[] = {r::DeviceClass::Heap, r::DeviceClass::Vk13Bounded, r::DeviceClass::Vk11, r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    const r::DeviceFacts heap_device = [] { r::DeviceFacts f = r::heap_device_facts(); f.gles = true; f.gl_version = 32; f.texture_units = 16; return f; }();
    const r::DeviceFacts indexed_device = [&] { r::DeviceFacts f = heap_device; f.indexed_samplers = true; return f; }();
    r::SelectionInput in;
    in.vulkan = &heap_device;
    in.gles = &heap_device;
    in.packs = android;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Vk13Bounded);  // the default packs give a heap device the bounded class
    in.packs = all;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Heap);
    in.choice = r::GraphicsChoice::Gles;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Gl31);
    // a driver that compiled the probe takes gl32 where the build ships it; elsewhere gl32 is passed over by name, and a gl31 row caps it
    in.gles = &indexed_device;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Gl32);
    in.packs = android;
    const r::Selection unshipped = r::select_device_class(in);
    JAGE_CHECK(unshipped.cls == r::DeviceClass::Gl31 && !unshipped.notes.empty() && unshipped.notes[0] == "gl32: the build ships no shaders for it");
    in.packs = all;
    r::DriverList gl31_cap;
    std::string cap_error;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"device": "*", "class": "gl31", "reason": "r", "source": "GAME-2538"}]})", "test", gl31_cap, cap_error));
    in.list = &gl31_cap;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Gl31);
    in.list = nullptr;
    in.gles = &heap_device;
    in.choice = r::GraphicsChoice::Auto;
    in.vulkan = &tab;
    in.gles = &tab;
    const r::Selection s = r::select_device_class(in);
    JAGE_CHECK(s.cls == r::DeviceClass::Vk13Bounded && !s.notes.empty() && contains(s.notes[0], "vk13-heap: lacks runtimeDescriptorArray"));
    // a list that denies Vulkan for the device gives it GL, and one that caps the class gives it the cap
    r::DriverList deny, cap;
    std::string error;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"model": "TB311FU", "deny": "vulkan", "reason": "r", "source": "GAME-2136"}]})", "test", deny, error));
    in.list = &deny;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Gl31);
    // a Vulkan driver's off rows do not reach the GL class the device takes, and they do reach its Vulkan class
    r::DriverList deny_off, off_only;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"model": "TB311FU", "deny": "vulkan", "reason": "r", "source": "GAME-2136"},
        {"device": "Mali-G52*", "off": ["program_binaries"], "reason": "r", "source": "GAME-2136"}]})", "test", deny_off, error));
    in.list = &deny_off;
    const r::Selection gl = r::select_device_class(in);
    JAGE_CHECK(gl.cls == r::DeviceClass::Gl31 && gl.off.empty());
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"device": "Mali-G52*", "off": ["program_binaries"], "reason": "r", "source": "GAME-2136"}]})", "test", off_only, error));
    in.list = &off_only;
    const r::Selection vk = r::select_device_class(in);
    JAGE_CHECK(vk.cls == r::DeviceClass::Vk13Bounded && vk.off.size() == 1 && vk.off[0] == "program_binaries");
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"vendor": "ARM", "class": "vk11", "reason": "r", "source": "GAME-2136"}]})", "test", cap, error));
    in.list = &cap;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Vk11);
    // a GL cap of the same device leaves the Vulkan cap as it is
    r::DriverList both;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"vendor": "ARM", "class": "vk11", "reason": "r", "source": "GAME-2136"},
        {"model": "TB311FU", "class": "gl30", "reason": "r", "source": "GAME-2136"}]})", "test", both, error));
    const r::DriverVerdict caps = r::judge_driver(both, tab, tab);
    JAGE_CHECK(caps.max_vulkan == r::DeviceClass::Vk11 && caps.max_gles == r::DeviceClass::Gl30);
    in.list = &both;
    JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Vk11);
    // no class: the dialog's sentence and every reason
    const r::DeviceFacts es2 = gles_only(20);
    r::SelectionInput none;
    none.gles = &es2;
    none.packs = all;
    const r::Selection n = r::select_device_class(none);
    const std::string message = r::no_class_message(n);
    std::printf("    %s\n", message.c_str());
    JAGE_CHECK(n.cls == r::DeviceClass::None && message.starts_with("this device has neither Vulkan 1.1 nor OpenGL ES 3.0") && contains(message, "no Vulkan driver") &&
               contains(message, "gl30: lacks OpenGL ES (2.0, needs >= 3.0)"));
    // the process's choice reaches every later device
    r::set_process_device_class(r::DeviceClass::Gl30, {"program_binaries"});
    const std::unique_ptr<r::Device> d = null_device(nullptr);
    r::set_process_device_class(r::DeviceClass::None, {});
    JAGE_CHECK(d != nullptr && d->capabilities().device_class == r::DeviceClass::Gl30 && !d->capabilities().program_binaries);
}

// player.android_graphics_classes: the packs an Android build makes and the classes their devices may take; every form that is no list of distinct names is refused.
JAGE_TEST(device_class, graphics_classes_name_the_packs_and_the_classes_they_serve) {
    namespace js = jage::core::json;
    const auto packs_of = [](std::string_view player, r::GraphicsPacks& out, std::string& error) {
        js::Value settings;
        js::ParseError pe;
        JAGE_CHECK(js::parse(std::string(R"({"player": )") + std::string(player) + "}", settings, pe));
        return r::read_graphics_packs(settings, out, error);
    };
    r::GraphicsPacks p;
    std::string error;
    JAGE_CHECK(packs_of("{}", p, error) && p.spirv && p.gles);
    JAGE_CHECK((p.classes == std::vector<r::DeviceClass>{r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl31, r::DeviceClass::Gl30, r::DeviceClass::Gl32}));
    JAGE_CHECK(packs_of(R"({"android_graphics_classes": ["vulkan-heap"]})", p, error) && p.spirv && !p.gles && (p.classes == std::vector<r::DeviceClass>{r::DeviceClass::Heap}));
    JAGE_CHECK(packs_of(R"({"android_graphics_classes": ["gles"]})", p, error) && !p.spirv && p.gles && (p.classes == std::vector<r::DeviceClass>{r::DeviceClass::Gl31, r::DeviceClass::Gl30}));
    JAGE_CHECK(packs_of(R"({"android_graphics_classes": ["gles-indexed"]})", p, error) && !p.spirv && p.gles && (p.classes == std::vector<r::DeviceClass>{r::DeviceClass::Gl32}));
    JAGE_CHECK(packs_of(R"({"android_graphics_classes": ["vulkan-heap", "vulkan-bounded", "gles"]})", p, error) && p.classes.size() == 4);
    for (const char* bad : {R"([])", R"("gles")", R"(["metal"])", R"(["gles", "gles"])", R"(["gles-indexed", "gles-indexed"])", R"([1])"}) {
        error.clear();
        JAGE_CHECK(!packs_of(std::string(R"({"android_graphics_classes": )") + bad + "}", p, error));
        std::printf("    %s: %s\n", bad, error.c_str());
        JAGE_CHECK(contains(error, "player.android_graphics_classes is ") && contains(error, "a list of distinct packs from vulkan-heap, vulkan-bounded, gles and gles-indexed"));
    }
}

// TargetLimits::Gles30: OpenGL ES 3.0's colour targets (the host's BGRA frame among them), samples 1 and 4, and gl30's form capabilities on
// a device of another API, whose capture pipelines a census describes instead of making.
JAGE_TEST(device_class, gles30_target_limits_keep_es30_targets_and_mask_the_forms) {
    r::TargetLimits limits = r::TargetLimits::None;
    JAGE_CHECK(r::parse_target_limits("gles30", limits) && limits == r::TargetLimits::Gles30 && r::target_limits_name(limits) == "gles30");
    const std::uint32_t rt = r::TextureUsage::RenderTarget;
    for (const r::Format f : {r::Format::RGBA8Unorm, r::Format::RGBA8Srgb, r::Format::BGRA8Unorm, r::Format::RGB10A2Unorm, r::Format::R32Uint}) JAGE_CHECK(r::within_target_limits(limits, f, rt));
    for (const r::Format f : {r::Format::RGBA16Float, r::Format::R16Float, r::Format::R32Float, r::Format::RG11B10Float}) JAGE_CHECK(!r::within_target_limits(limits, f, rt));
    JAGE_CHECK(r::within_target_limits(limits, r::Format::RGBA16Float, r::TextureUsage::Sampled));
    JAGE_CHECK(r::target_sample_counts(limits, 0xFu) == (1u | 4u));
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.target_limits = r::TargetLimits::Gles30;
    const std::unique_ptr<r::Device> dev = r::create_device(d);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    const r::Capabilities& c = dev->capabilities();
    JAGE_CHECK(!c.compute && !c.compute_buffers && !c.storage_textures && !c.indirect_draws && !c.hdr_targets && c.max_compute_invocations == 0);
    JAGE_CHECK(c.vertex_capture_described == !c.vertex_capture);
    d.target_limits = r::TargetLimits::None;
    const std::unique_ptr<r::Device> plain = r::create_device(d);
    JAGE_CHECK(plain != nullptr && plain->capabilities().indirect_draws && !plain->capabilities().vertex_capture_described);
}

// An Android start's probes and choice: GL comes before the selection when the guard steps a Vulkan class down, only after it otherwise, a
// named class takes Vulkan's facts whatever the setting, and a device the build ships no pack for is told so.
JAGE_TEST(device_class, the_start_probes_gl_when_the_guard_steps_vulkan_down_and_names_what_the_build_lacks) {
    const r::DeviceFacts heap = [] { r::DeviceFacts f = r::heap_device_facts(); f.gles = true; f.gl_version = 32; f.texture_units = 16; return f; }();
    int vk_probes = 0, gl_probes = 0;
    r::StartQuery q;
    q.packs.spirv = q.packs.gles = true;
    q.packs.classes = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    q.vulkan_facts = [&](r::DeviceFacts& f, r::FactsProbe) { ++vk_probes; f = heap; return true; };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe) { ++gl_probes; f = heap; return true; };
    // a Vulkan device that starts: GL is never asked
    r::StartChoice c = r::choose_start_class(q);
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Vk13Bounded && c.vulkan_probed && !c.gles_probed && gl_probes == 0 && !c.driver.empty());
    // the guard found an unfinished vk13-bounded start: GL's facts come first and the start takes gl31, not the failed class again
    q.guarded = [](const std::string&, std::string&) { return r::DeviceClass::Vk13Bounded; };
    c = r::choose_start_class(q);
    std::printf("    guarded: %s, GL probed %s\n", std::string(r::device_class_name(c.selection.cls)).c_str(), c.gles_probed ? "yes" : "no");
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl31 && c.gles_probed && gl_probes == 1);
    // a device whose Vulkan 1.1 meets no shipped class and whose gl31 start died: the guard is asked with GL's identity and gl30 is taken
    const r::DeviceFacts old_vulkan = vulkan11();
    std::string gl_identity;
    q.vulkan_facts = [&](r::DeviceFacts& f, r::FactsProbe) { f = old_vulkan; return true; };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe) { f = heap; gl_identity = r::driver_identity(f); return true; };
    q.guarded = [&](const std::string& driver, std::string&) { return driver == gl_identity ? r::DeviceClass::Gl31 : r::DeviceClass::None; };
    c = r::choose_start_class(q);
    std::printf("    gl31 start died: %s\n", std::string(r::device_class_name(c.selection.cls)).c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl30);
    q.vulkan_facts = [&](r::DeviceFacts& f, r::FactsProbe) { ++vk_probes; f = heap; return true; };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe) { ++gl_probes; f = heap; return true; };
    q.guarded = nullptr;
    // player.android_graphics gles with --device-class vk13-bounded: the named class probes Vulkan and takes it
    q.choice = r::GraphicsChoice::Gles;
    q.named = r::DeviceClass::Vk13Bounded;
    vk_probes = 0;
    c = r::choose_start_class(q);
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Vk13Bounded && vk_probes == 1);
    // a named class the build ships no shaders for is refused before any probe
    q.named = r::DeviceClass::Heap;
    vk_probes = gl_probes = 0;
    c = r::choose_start_class(q);
    std::printf("    %s\n", c.error.c_str());
    JAGE_CHECK(c.error == "--device-class vk13-heap: the build ships no shaders for it (player.android_graphics_classes)" && vk_probes == 0 && gl_probes == 0);
    // a GL-only device and a build without the GL pack: the dialog names the build, not the device
    q.choice = r::GraphicsChoice::Auto;
    q.named = r::DeviceClass::None;
    q.packs.gles = false;
    q.packs.classes = {r::DeviceClass::Vk13Bounded};
    q.vulkan_facts = [](r::DeviceFacts&, r::FactsProbe) { return false; };
    c = r::choose_start_class(q);
    const std::string message = r::no_class_message(c.selection);
    std::printf("    %s\n", message.c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::None && message.starts_with("this build ships no shaders for what this device has") && contains(message, "no Vulkan driver") && contains(message, "the build ships no OpenGL ES shaders") && !contains(message, "no OpenGL ES 3 context"));
    // gles-indexed alone on an OpenGL ES 3.0 phone: the dialog names the build too
    const r::DeviceFacts es30 = gles_only(30);
    q.choice = r::GraphicsChoice::Gles;
    q.packs.gles = true;
    q.packs.spirv = false;
    q.packs.classes = {r::DeviceClass::Gl32};
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe) { f = es30; return true; };
    c = r::choose_start_class(q);
    const std::string es30_message = r::no_class_message(c.selection);
    std::printf("    %s\n", es30_message.c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::None && es30_message.starts_with("this build ships no shaders for what this device has") &&
               contains(es30_message, "gl31: lacks OpenGL ES (3.0, needs >= 3.1)") && contains(es30_message, "gl30: the build ships no shaders for it"));
}

// The class gl32: OpenGL ES 3.2, or 3.1 with GL_EXT_gpu_shader5, and an indexed sampler array the driver compiled; the report names what is missing.
JAGE_TEST(device_class, gl32_needs_the_language_and_a_compiled_probe) {
    const r::DeviceClass gl[] = {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    r::DeviceFacts es32 = gles_only(32);
    es32.indexed_samplers = true;
    JAGE_CHECK(r::meets_class(r::DeviceClass::Gl32, es32) && r::strongest_class(es32, gl) == r::DeviceClass::Gl32);
    r::DeviceFacts es31 = gles_only(31);
    es31.gpu_shader5 = es31.indexed_samplers = true;
    JAGE_CHECK(r::meets_class(r::DeviceClass::Gl32, es31));
    const r::DeviceFacts refused = gles_only(32);
    JAGE_CHECK(r::strongest_class(refused, gl) == r::DeviceClass::Gl31);
    const std::string report = r::class_report(refused, r::DeviceClass::Gl31);
    std::printf("    %s\n", report.c_str());
    JAGE_CHECK(contains(report, "takes gl31; for gl32 it lacks indexed sampler array probe (refused, needs compiled)") && !contains(report, "GL_EXT_gpu_shader5"));
    const std::string plain = r::missing_requirements(r::DeviceClass::Gl32, gles_only(31));
    std::printf("    3.1 without the extension: %s\n", plain.c_str());
    JAGE_CHECK(plain == "OpenGL ES 3.2 or GL_EXT_gpu_shader5 (no, needs yes), indexed sampler array probe (not run, needs compiled)");
    {
        // a device forced to gl31 on a driver that meets gl32 warns nothing; a description that names gl32 on a refused probe fails
        Capture capture;
        const std::unique_ptr<r::Device> forced = null_device(&es32, r::DeviceClass::Gl31);
        JAGE_CHECK(forced != nullptr && forced->capabilities().device_class == r::DeviceClass::Gl31 && capture.lines.warnings.empty());
        const std::unique_ptr<r::Device> own = null_device(&es32);
        JAGE_CHECK(own != nullptr && own->capabilities().device_class == r::DeviceClass::Gl32 && own->capabilities().binding == r::BindingModel::TextureSlots);
        JAGE_CHECK(null_device(&refused, r::DeviceClass::Gl32) == nullptr && !capture.lines.errors.empty() &&
                   contains(capture.lines.errors.back(), "cannot take gl32: it lacks indexed sampler array probe (refused, needs compiled)"));
    }
    // the null device takes gl32 with the texture slots of gl31
    const std::unique_ptr<r::Device> null32 = null_device(nullptr, r::DeviceClass::Gl32);
    JAGE_CHECK(null32 != nullptr && null32->capabilities().device_class == r::DeviceClass::Gl32 && null32->capabilities().table_textures == r::gles::kSlotUnits &&
               null32->capabilities().indirect_draws && null32->capabilities().vertex_capture);
    // an unshipped class the device meets is named as unshipped, one it does not meet by what it lacks
    const r::DeviceClass ladder[] = {r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    r::SelectionInput in;
    in.gles = &es32;
    in.packs = ladder;
    const r::Selection met = r::select_device_class(in);
    JAGE_CHECK(met.cls == r::DeviceClass::Gl31 && !met.notes.empty() && met.notes[0] == "gl32: the build ships no shaders for it");
    in.gles = &refused;
    const r::Selection unmet = r::select_device_class(in);
    JAGE_CHECK(unmet.cls == r::DeviceClass::Gl31 && !unmet.notes.empty() && unmet.notes[0] == "gl32: lacks indexed sampler array probe (refused, needs compiled)");
    // a phone that meets no GL class gets the device's headline, also from a build without gles-indexed
    const r::DeviceFacts es2 = gles_only(20);
    const r::DeviceClass dropped[] = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    in.gles = &es2;
    in.packs = dropped;
    const r::Selection none = r::select_device_class(in);
    const std::string message = r::no_class_message(none);
    std::printf("    %s\n", message.c_str());
    JAGE_CHECK(none.cls == r::DeviceClass::None && message.starts_with("this device has neither Vulkan 1.1 nor OpenGL ES 3.0") && contains(message, "gl32: lacks OpenGL ES (2.0, needs >= 3.1)") &&
               contains(message, "gl31: lacks OpenGL ES (2.0, needs >= 3.1)") && contains(message, "gl30: lacks OpenGL ES (2.0, needs >= 3.0)") && !contains(message, "ships no shaders for it"));
    r::DeviceClass parsed = r::DeviceClass::None;
    JAGE_CHECK(r::parse_device_class("gl32", parsed) && parsed == r::DeviceClass::Gl32 && r::is_gl_class(parsed) && r::backend_classes(r::Backend::Gles).size() == 3);
}

// The engine's driver list caps Mesa's llvmpipe at gl31 by GL_RENDERER, as a GL device and in the selection; its Vulkan twin and other renderers are not capped.
JAGE_TEST(device_class, llvmpipe_is_capped_at_gl31_and_no_other_renderer_is) {
    r::DeviceFacts llvmpipe = gles_only(32);
    llvmpipe.gl_vendor = "Mesa";
    llvmpipe.gl_renderer = llvmpipe.device_name = "llvmpipe (LLVM 20.1.2, 256 bits)";
    llvmpipe.indexed_samplers = true;
    JAGE_CHECK(r::meets_class(r::DeviceClass::Gl32, llvmpipe));
    std::string row;
    JAGE_CHECK(r::gles_class_cap(llvmpipe, &row) == r::DeviceClass::Gl31);
    std::printf("    %s: capped at gl31 by %s\n", llvmpipe.gl_renderer.c_str(), row.c_str());
    JAGE_CHECK(contains(row, "engine row ") && contains(row, "llvmpipe compiles a sampler-array read at a variable unit") && contains(row, "lp_bld_sample_soa.c#L4059)"));
    r::DriverList engine;
    std::string error;
    JAGE_CHECK(r::engine_driver_list(engine, error));
    const r::DeviceClass gl[] = {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    r::SelectionInput in;
    in.gles = &llvmpipe;
    in.packs = gl;
    in.list = &engine;
    const r::Selection s = r::select_device_class(in);
    JAGE_CHECK(s.cls == r::DeviceClass::Gl31);
    JAGE_CHECK(std::any_of(s.notes.begin(), s.notes.end(), [&](const std::string& n) { return n == row + " caps the class at gl31"; }));
    // lavapipe's Vulkan device carries the same name: the row's GL version never matches Vulkan facts
    r::DeviceFacts lavapipe = llvmpipe;
    lavapipe.vulkan = true;
    lavapipe.gles = false;
    lavapipe.vulkan_api = r::make_version(1, 4, 318);
    const r::DriverVerdict vk = r::judge_driver(engine, lavapipe, r::DeviceFacts{});
    JAGE_CHECK(vk.max_vulkan == r::DeviceClass::None && vk.max_gles == r::DeviceClass::None && vk.notes.empty());
    JAGE_CHECK(r::gles_class_cap(lavapipe) == r::DeviceClass::None);
    for (const char* other : {"Mali-G715 MC7", "softpipe", "SwiftShader Device (LLVM 10.0.0)"}) {
        r::DeviceFacts f = llvmpipe;
        f.gl_renderer = f.device_name = other;
        JAGE_CHECK(r::gles_class_cap(f) == r::DeviceClass::None);
        in.gles = &f;
        JAGE_CHECK(r::select_device_class(in).cls == r::DeviceClass::Gl32);
    }
}

// graphics-failed.json holds one record per driver: a failed program of gl32 steps that driver down to gl31 with its reason, beside a Vulkan record.
JAGE_TEST(device_class, a_failed_program_steps_gl32_down_for_its_driver_and_keeps_another_drivers_record) {
    const jage::test::TempDir dir("failed");
    const r::DeviceFacts tab = tb311fu();
    r::DeviceFacts gl = gles_only(32);
    gl.indexed_samplers = true;
    const std::string vk_id = r::driver_identity(tab), gl_id = r::driver_identity(gl);
    const std::string why = "the program vsLit + fsLit does not link: L0001 sampler index";
    JAGE_CHECK(r::write_guard(dir.path(), {r::DeviceClass::Vk13Bounded, vk_id, "1.0", {}}));
    JAGE_CHECK(r::guarded_failure(dir.path(), vk_id, "1.0") == r::DeviceClass::Vk13Bounded);
    JAGE_CHECK(r::write_failed_class(dir.path(), {r::DeviceClass::Gl32, gl_id, "1.0", why}));
    std::string reason = "unchanged";
    JAGE_CHECK(r::guarded_failure(dir.path(), vk_id, "1.0", &reason) == r::DeviceClass::Vk13Bounded && reason.empty());
    JAGE_CHECK(r::guarded_failure(dir.path(), gl_id, "1.0", &reason) == r::DeviceClass::Gl32 && reason == why);
    // the next start: no Vulkan driver here, GL's record steps gl32 down with its reason
    r::StartQuery q;
    std::string error;
    JAGE_CHECK(r::read_graphics_packs(jage::core::json::Value(jage::core::json::Object{}), q.packs, error));
    q.vulkan_facts = [](r::DeviceFacts&, r::FactsProbe) { return false; };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe) { f = gl; return true; };
    q.guarded = [&](const std::string& driver, std::string& r_reason) { return r::guarded_failure(dir.path(), driver, "1.0", &r_reason); };
    const r::StartChoice c = r::choose_start_class(q);
    for (const std::string& n : c.selection.notes) std::printf("    %s\n", n.c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl31 && c.failed_reason == why && c.driver == gl_id);
    JAGE_CHECK(std::any_of(c.selection.notes.begin(), c.selection.notes.end(), [&](const std::string& n) {
        return n == "an earlier start's program failed on gl32 (" + why + "): classes from gl31 down";
    }));
    // another engine version reads none; the one-object file of an earlier engine reads as one record
    JAGE_CHECK(r::guarded_failure(dir.path(), gl_id, "1.1") == r::DeviceClass::None);
    const std::string one = r::guard_text({r::DeviceClass::Gl31, gl_id, "1.0", {}});
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(dir.path(), r::kGuardFailedFileName), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(one.data()), one.size())));
    JAGE_CHECK(r::guarded_failure(dir.path(), gl_id, "1.0", &reason) == r::DeviceClass::Gl31 && reason.empty());
    // four more drivers drop the oldest record; a record of a newer engine drops those of the older one
    for (int i = 1; i <= 4; ++i) JAGE_CHECK(r::write_failed_class(dir.path(), {r::DeviceClass::Gl32, "driver " + std::to_string(i), "1.0", why}));
    JAGE_CHECK(r::guarded_failure(dir.path(), gl_id, "1.0") == r::DeviceClass::None);
    for (int i = 1; i <= 4; ++i) JAGE_CHECK(r::guarded_failure(dir.path(), "driver " + std::to_string(i), "1.0") == r::DeviceClass::Gl32);
    JAGE_CHECK(r::write_failed_class(dir.path(), {r::DeviceClass::Gl30, "driver 5", "1.1", {}}));
    JAGE_CHECK(r::guarded_failure(dir.path(), "driver 1", "1.0") == r::DeviceClass::None && r::guarded_failure(dir.path(), "driver 5", "1.1") == r::DeviceClass::Gl30);
    // a driver's log of 4000 bytes on many lines is stored as one line of 256 bytes, cut at a UTF-8 boundary; four of them stay under 8192 bytes
    std::string log;
    while (log.size() < 4000) log += "0:12(3): error: \xc3\xbc" "ber sampler index\n";
    log.resize(4000);
    for (int i = 1; i <= 4; ++i) JAGE_CHECK(r::write_failed_class(dir.path(), {r::DeviceClass::Gl32, "long driver " + std::to_string(i), "1.2", log}));
    for (int i = 1; i <= 4; ++i) {
        std::string stored;
        JAGE_CHECK(r::guarded_failure(dir.path(), "long driver " + std::to_string(i), "1.2", &stored) == r::DeviceClass::Gl32);
        JAGE_CHECK(stored.size() <= 256 && stored.size() >= 250 && stored.ends_with("...") && stored.find('\n') == std::string::npos && log.starts_with(stored.substr(0, 16)));
        // the cut leaves no partial character: every continuation byte follows a lead byte
        bool whole = true;
        for (std::size_t k = 0; k + 3 < stored.size(); ++k)
            if ((static_cast<unsigned char>(stored[k]) & 0xE0u) == 0xC0u) whole = whole && (static_cast<unsigned char>(stored[k + 1]) & 0xC0u) == 0x80u;
        JAGE_CHECK(whole);
    }
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(dir.path(), r::kGuardFailedFileName), bytes) && bytes.size() < 8192);
    std::printf("    four records with cut reasons: %zu bytes\n", bytes.size());
    // a file over the limit is no record
    const std::string big = "[" + r::guard_text({r::DeviceClass::Gl32, "long driver 1", "1.2", {}}) + std::string(9000, ' ') + "]";
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(dir.path(), r::kGuardFailedFileName), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(big.data()), big.size())));
    JAGE_CHECK(r::guarded_failure(dir.path(), "long driver 1", "1.2") == r::DeviceClass::None);
}

JAGE_TEST(driver_list, the_engine_list_parses_and_every_row_has_a_reason_and_a_source) {
    r::DriverList list;
    std::string error;
    JAGE_CHECK(r::engine_driver_list(list, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(list.rows.size() >= 2);
    for (const r::DriverRow& row : list.rows) JAGE_CHECK(!row.reason.empty() && !row.source.empty() && row.origin == "engine");
}

JAGE_TEST(driver_list, rows_match_by_every_field_they_name_with_globs_and_ranges) {
    JAGE_CHECK(r::glob_match("Mali-G*", "Mali-G52 MC2") && r::glob_match("mali-g?2*", "Mali-G52 MC2") && !r::glob_match("Mali-T*", "Mali-G52 MC2"));
    JAGE_CHECK(r::glob_match("*", "") && r::glob_match("a*b*c", "aXXbYc") && !r::glob_match("a*b", "ab c") && r::glob_match("SM-G5?6B", "SM-G556B"));
    std::uint32_t v = 0;
    JAGE_CHECK(r::parse_version("1.473.1397", v) && v == r::make_version(1, 473, 1397) && r::version_text(v) == "1.473.1397");
    JAGE_CHECK(r::parse_version("1.3", v) && v == r::make_version(1, 3, 0) && !r::parse_version("1..3", v) && !r::parse_version("1.2.3.4", v) && !r::parse_version("1.5000", v));
    r::DriverList list;
    std::string error;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [
        {"vendor": "0x13B5", "device": "Mali-G5*", "brand": "lenovo", "model": "TB3??FU", "android_api": {"min": 30, "below": 35},
         "vulkan_api": {"min": "1.3"}, "driver_version": {"below": "50.0"}, "deny": "vulkan", "reason": "r", "source": "GAME-2136"},
        {"vendor": "ARM", "gl_version": {"below": "3.1"}, "deny": "gles", "reason": "r", "source": "GAME-2136"}]})", "test", list, error));
    JAGE_CHECK(error.empty() && list.rows.size() == 2 && list.rows[0].specificity() == 7 && list.rows[1].specificity() == 2);
    r::DeviceFacts tab = tb311fu();
    JAGE_CHECK(r::row_matches(list.rows[0], tab, true));
    for (const auto& change : std::vector<void (*)(r::DeviceFacts&)>{
             [](r::DeviceFacts& f) { f.vendor_id = 0x5143; }, [](r::DeviceFacts& f) { f.device_name = "Mali-G710"; }, [](r::DeviceFacts& f) { f.brand = "Samsung"; },
             [](r::DeviceFacts& f) { f.model = "TB320FU1"; }, [](r::DeviceFacts& f) { f.android_api = 35; }, [](r::DeviceFacts& f) { f.vulkan_api = r::make_version(1, 2, 0); },
             [](r::DeviceFacts& f) { f.driver_version = r::make_version(50, 0, 0); }}) {
        r::DeviceFacts other = tab;
        change(other);
        JAGE_CHECK(!r::row_matches(list.rows[0], other, true));
    }
    // a Vulkan range never matches a GL context, a GL range never a Vulkan device; the vendor's name matches its id and GL_VENDOR
    JAGE_CHECK(!r::row_matches(list.rows[0], tab, false));
    r::DeviceFacts es30 = gles_only(30);
    JAGE_CHECK(r::row_matches(list.rows[1], es30, false) && !r::row_matches(list.rows[1], tab, true) && !r::row_matches(list.rows[1], gles_only(31), false));
}

JAGE_TEST(driver_list, each_action_acts_and_a_more_specific_allow_lifts_a_deny) {
    r::DriverList base, project;
    std::string error;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [
        {"vendor": "ARM", "deny": "vulkan", "reason": "every ARM driver", "source": "https://example.invalid/arm"},
        {"vendor": "ARM", "deny": "gles", "reason": "every ARM GL driver", "source": "GAME-2136"},
        {"device": "Mali-G52*", "off": ["compute", "draw_count"], "reason": "r", "source": "GAME-2136"}]})", "engine", base, error));
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"vendor": "ARM", "model": "TB311FU", "allow": "vulkan", "reason": "measured", "source": "GAME-2136"}]})", "project.json", project, error));
    const r::DeviceFacts tab = tb311fu();
    const r::DriverVerdict denied = r::judge_driver(base, tab, tab);
    JAGE_CHECK(denied.vulkan_denied && denied.gles_denied && denied.off_vulkan.size() == 2 && denied.off_gles.empty() && denied.notes.size() == 4);
    const r::DriverList merged = r::merge_driver_lists(base, project);
    const r::DriverVerdict allowed = r::judge_driver(merged, tab, tab);
    JAGE_CHECK(!allowed.vulkan_denied && allowed.gles_denied);
    bool named = false;
    for (const std::string& n : allowed.notes) named = named || contains(n, "project.json row 1 (measured; GAME-2136) allows vulkan over engine row 1");
    JAGE_CHECK(named);
    // an allow row of lower specificity than the deny does not lift it
    r::DriverList weak;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"model": "TB311FU", "deny": "vulkan", "vendor": "ARM", "reason": "r", "source": "s"}, {"vendor": "ARM", "allow": "vulkan", "reason": "r", "source": "s"}]})", "t", weak, error));
    JAGE_CHECK(r::judge_driver(weak, tab, tab).vulkan_denied);
    // the engine list's row for Imagination: below Vulkan 1.1.170 or driver 1.473.1397 the device takes GL
    r::DriverList engine;
    JAGE_CHECK(r::engine_driver_list(engine, error));
    r::DeviceFacts img = vulkan11();
    img.vendor_id = 0x1010;
    img.device_name = "PowerVR Rogue GE8320";
    img.vulkan_api = r::make_version(1, 1, 160);
    img.driver_version = r::make_version(1, 500, 0);
    JAGE_CHECK(r::judge_driver(engine, img, img).vulkan_denied);
    img.vulkan_api = r::make_version(1, 1, 180);
    JAGE_CHECK(!r::judge_driver(engine, img, img).vulkan_denied);
    img.driver_version = r::make_version(1, 400, 0);
    JAGE_CHECK(r::judge_driver(engine, img, img).vulkan_denied && !r::judge_driver(engine, tab, tab).vulkan_denied);
}

JAGE_TEST(driver_list, a_row_without_reason_source_or_action_and_an_unknown_name_are_refused) {
    const auto refused = [](const char* json, std::string_view part) {
        r::DriverList l;
        std::string error;
        const bool ok = r::parse_driver_list(json, "test", l, error);
        if (ok || error.find(part) == std::string::npos) std::printf("    %s -> %s\n", json, ok ? "accepted" : error.c_str());
        return !ok && error.find(part) != std::string::npos;
    };
    JAGE_CHECK(refused(R"({"rows": [{"vendor": "ARM", "deny": "vulkan", "source": "s"}]})", "test row 1: a row needs a reason and a source"));
    JAGE_CHECK(refused(R"({"rows": [{"vendor": "ARM", "deny": "vulkan", "reason": "r"}]})", "a row needs a reason and a source"));
    JAGE_CHECK(refused(R"({"rows": [{"vendor": "ARM", "reason": "r", "source": "s"}]})", "a row needs an action"));
    JAGE_CHECK(refused(R"({"rows": [{"vendor": "ARM", "deny": "metal", "reason": "r", "source": "s"}]})", "deny and allow take"));
    JAGE_CHECK(refused(R"({"rows": [{"vendor": "ARM", "class": "vk12", "reason": "r", "source": "s"}]})", "class names a device class"));
    JAGE_CHECK(refused(R"({"rows": [{"vendor": "ARM", "off": ["bindless_magic"], "reason": "r", "source": "s"}]})", "off names capabilities"));
    JAGE_CHECK(refused(R"({"rows": [{"gpu": "ARM", "deny": "vulkan", "reason": "r", "source": "s"}]})", "unknown field \"gpu\""));
    JAGE_CHECK(refused(R"({"rows": [{"vulkan_api": {"above": "1.1"}, "deny": "vulkan", "reason": "r", "source": "s"}]})", "takes \"min\" and \"below\""));
    JAGE_CHECK(refused(R"({"rows": {}})", "an object with an array \"rows\""));
}

JAGE_TEST(driver_list, a_projects_rows_come_from_the_file_its_settings_name_inside_the_project) {
    const jage::test::TempDir dir("drivers");
    const std::string rows = R"({"rows": [{"model": "TB311FU", "allow": "vulkan", "reason": "measured", "source": "GAME-2136"}]})";
    JAGE_CHECK(jage::platform::write_file(dir.child("drivers.json"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rows.data()), rows.size())));
    const auto read = [&](const char* settings, r::DriverList& out, std::string& file, std::string& error) {
        jage::core::json::Value v;
        jage::core::json::ParseError e;
        return jage::core::json::parse(settings, v, e) && r::read_project_driver_list(v, dir.path(), out, file, error);
    };
    r::DriverList list;
    std::string file, error;
    JAGE_CHECK(read(R"({"player": {}})", list, file, error) && list.rows.empty() && file.empty());
    JAGE_CHECK(read(R"({"player": {"android_drivers": "drivers.json"}})", list, file, error) && file == "drivers.json" && list.rows.size() == 1 &&
               list.rows[0].origin == "drivers.json" && list.rows[0].allow == "vulkan");
    JAGE_CHECK(!read(R"({"player": {"android_drivers": "../drivers.json"}})", list, file, error) && contains(error, "is not a path inside the project folder"));
    JAGE_CHECK(!read(R"({"player": {"android_drivers": "missing.json"}})", list, file, error) && contains(error, "missing.json does not read"));
    JAGE_CHECK(!read(R"({"player": {"android_drivers": 3}})", list, file, error) && contains(error, "names a JSON file"));
}

// link_worker is a capability name: present while true, turned off by name, and a driver list row may name it.
JAGE_TEST(device_class, the_link_worker_capability_is_named_turned_off_and_listed) {
    r::Capabilities c;
    bool known = false;
    JAGE_CHECK(!r::capability_present(c, "link_worker", known) && known);
    c.link_worker = true;
    JAGE_CHECK(r::capability_present(c, "link_worker", known) && known);
    JAGE_CHECK(r::turn_capability_off(c, "link_worker") && !c.link_worker);
    r::DriverList list;
    std::string error;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"device": "Adreno*", "off": ["link_worker"], "reason": "r", "source": "GAME-2517"}]})", "test", list, error));
    JAGE_CHECK(list.rows.size() == 1 && list.rows[0].off.size() == 1 && list.rows[0].off[0] == "link_worker");
}

JAGE_TEST(device_class, a_format_family_turned_off_samples_nowhere_and_a_driver_row_may_name_it) {
    r::DeviceDesc d;
    d.backend = r::Backend::Null;
    d.prefer_native = false;
    d.capabilities_off = {"astc", "program_binaries"};
    const std::unique_ptr<r::Device> off = r::create_device(d);
    JAGE_CHECK(off != nullptr && off->format_families_off() == r::kFormatFamilyAstc && !off->capabilities().program_binaries);
    JAGE_CHECK(!off->supports_format(r::Format::ASTC6x6Srgb, r::TextureUsage::Sampled) && !off->supports_format(r::Format::ASTC4x4Unorm, r::TextureUsage::Sampled));
    JAGE_CHECK(off->supports_format(r::Format::Etc2Rgb8Srgb, r::TextureUsage::Sampled) && off->supports_format(r::Format::BC7Srgb, r::TextureUsage::Sampled));
    d.capabilities_off = {"astc", "etc2"};
    const std::unique_ptr<r::Device> both = r::create_device(d);
    JAGE_CHECK(both != nullptr && !both->supports_format(r::Format::Etc2Rgb8Srgb, r::TextureUsage::Sampled) && !both->supports_format(r::Format::EacRg11Unorm, r::TextureUsage::Sampled));
    JAGE_CHECK(r::format_family_bit("etc2") == r::kFormatFamilyEtc2 && r::format_family_bit("compute") == 0);
    r::DriverList rows;
    std::string error;
    JAGE_CHECK(r::parse_driver_list(R"({"rows": [{"device": "Mali-G52*", "off": ["astc"], "reason": "r", "source": "GAME-2152"}]})", "test", rows, error));
    JAGE_CHECK(!r::parse_driver_list(R"({"rows": [{"device": "Mali-G52*", "off": ["bc7"], "reason": "r", "source": "GAME-2152"}]})", "test", rows, error) && error.find("astc, etc2") != std::string::npos);
}

namespace {

namespace fs = jage::platform;

r::ProbeRecord probe_id(r::GraphicsChoice api, std::string_view engine = "1.0", std::string_view os = "fp/1") {
    r::ProbeRecord id;
    id.api = api;
    id.engine = std::string(engine);
    id.os = std::string(os);
    id.device = "Google akita Pixel 8a";
    id.hardware = api == r::GraphicsChoice::Vulkan ? "mali" : "mali-egl";
    return id;
}
r::ProbeRecord mark_of(const r::ProbeRecord& id, r::FactsProbe level, bool retry = false) {
    r::ProbeRecord m = id;
    m.level = level;
    m.retry = retry;
    return m;
}
bool has_mark(const std::string& dir) { return fs::exists(fs::join(dir, r::kProbeFileName)); }
std::string failed_text(const std::string& dir) {
    std::string text;
    return fs::read_text(fs::join(dir, r::kGuardFailedFileName), text) ? text : std::string();
}
bool any_note(const r::Selection& s, std::string_view text) { return std::find(s.notes.begin(), s.notes.end(), text) != s.notes.end(); }
const r::DeviceFacts* gles32_facts() {
    static const r::DeviceFacts f = [] { r::DeviceFacts g = gles_only(32); g.gl_renderer = "Mali-G715"; g.indexed_samplers = true; return g; }();
    return &f;
}

}  // namespace

// A mark the probe of an API leaves behind steps that API one level at the next start: full to minimal, minimal to not asked.
JAGE_TEST(device_class, a_probe_mark_left_by_a_dead_probe_steps_its_api_one_level) {
    const jage::test::TempDir dir("probe-mark");
    const r::ProbeRecord gl = probe_id(r::GraphicsChoice::Gles), vk = probe_id(r::GraphicsChoice::Vulkan);
    r::ProbeRecord found;
    bool stored = false;
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found, &stored) == r::FactsProbe::Full && stored && !found.fresh);
    JAGE_CHECK(r::write_probe_mark(dir.path(), mark_of(gl, r::FactsProbe::Full)) && has_mark(dir.path()));
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found, &stored) == r::FactsProbe::Minimal && stored && found.fresh && found.level == r::FactsProbe::Minimal && found.device == gl.device);
    JAGE_CHECK(!has_mark(dir.path()) && failed_text(dir.path()).find(R"("skipped": "optional")") != std::string::npos);
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::Minimal && !found.fresh);
    JAGE_CHECK(r::write_probe_mark(dir.path(), mark_of(gl, r::FactsProbe::Minimal)));
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::None && found.fresh && found.level == r::FactsProbe::None && !has_mark(dir.path()));
    JAGE_CHECK(failed_text(dir.path()).find(R"("skipped": "all")") != std::string::npos);
    JAGE_CHECK(r::probe_level(dir.path(), vk, &found) == r::FactsProbe::Full);
    // a mark of GL found while Vulkan asks first is credited to GL
    const jage::test::TempDir other("probe-mark-other");
    JAGE_CHECK(r::write_probe_mark(other.path(), mark_of(gl, r::FactsProbe::Full)));
    r::ProbeRecord credited;
    JAGE_CHECK(r::probe_level(other.path(), vk, &found, &stored, &credited) == r::FactsProbe::Full && !found.fresh && stored && !has_mark(other.path()));
    JAGE_CHECK(credited.fresh && credited.api == r::GraphicsChoice::Gles && credited.level == r::FactsProbe::Minimal && credited.device == gl.device);
    JAGE_CHECK(r::probe_level(other.path(), gl, &found, &stored, &credited) == r::FactsProbe::Minimal && !found.fresh && !credited.fresh);
    // a mark of another engine version or system build, one that does not parse, names auto or the level none: removed, nothing recorded
    const jage::test::TempDir stale("probe-mark-stale");
    const std::string mark_path = fs::join(stale.path(), r::kProbeFileName);
    for (const r::ProbeRecord& m : {mark_of(probe_id(r::GraphicsChoice::Gles, "0.9"), r::FactsProbe::Full), mark_of(probe_id(r::GraphicsChoice::Gles, "1.0", "fp/0"), r::FactsProbe::Full)}) {
        JAGE_CHECK(r::write_probe_mark(stale.path(), m));
        JAGE_CHECK(r::probe_level(stale.path(), gl, &found) == r::FactsProbe::Full && !has_mark(stale.path()));
    }
    for (const char* text : {"{\"api\": \"gles\", \"level\":", R"({"api": "auto", "level": "full", "engine": "1.0", "os": "fp/1"})", R"({"api": "gles", "level": "none", "engine": "1.0", "os": "fp/1"})"}) {
        JAGE_CHECK(fs::write_text(mark_path, text));
        JAGE_CHECK(r::probe_level(stale.path(), gl, &found) == r::FactsProbe::Full && !has_mark(stale.path()));
    }
    JAGE_CHECK(failed_text(stale.path()).empty());
    r::ProbeRecord automatic = gl;
    automatic.api = r::GraphicsChoice::Auto;
    JAGE_CHECK(!r::write_probe_mark(stale.path(), mark_of(automatic, r::FactsProbe::Full)) && !r::write_probe_mark(stale.path(), mark_of(gl, r::FactsProbe::None)));
    JAGE_CHECK(r::probe_level(stale.path(), automatic) == r::FactsProbe::Full && r::facts_probe_name(r::FactsProbe::Minimal) == "minimal");
}

// After ten healthy starts at the minimal level one start asks in full again; a full probe that returns removes the record, one that dies holds the step.
JAGE_TEST(device_class, ten_healthy_starts_bring_one_full_probe_back) {
    const jage::test::TempDir dir("probe-healthy");
    const r::ProbeRecord gl = probe_id(r::GraphicsChoice::Gles);
    r::ProbeRecord found;
    JAGE_CHECK(r::write_probe_mark(dir.path(), mark_of(gl, r::FactsProbe::Full)));
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::Minimal && found.healthy == 0);
    for (std::uint32_t i = 1; i < r::kProbeHealthyStarts; ++i) {
        JAGE_CHECK(r::note_healthy_start(dir.path(), gl));
        JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::Minimal && found.healthy == i && !found.retry);
    }
    JAGE_CHECK(r::note_healthy_start(dir.path(), gl));
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::Full && found.retry && found.healthy == r::kProbeHealthyStarts);
    JAGE_CHECK(r::probe_returned(dir.path(), gl, r::FactsProbe::Full));
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::Full && !found.retry && failed_text(dir.path()).find("\"api\"") == std::string::npos);
    // the full probe died: the mark of the retry gives the minimal level for good
    JAGE_CHECK(r::write_probe_mark(dir.path(), mark_of(gl, r::FactsProbe::Full, true)));
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::Minimal && found.fresh && found.retry);
    JAGE_CHECK(failed_text(dir.path()).find(R"("retried": true)") != std::string::npos);
    for (std::uint32_t i = 0; i < r::kProbeHealthyStarts + 1; ++i) JAGE_CHECK(r::note_healthy_start(dir.path(), gl));
    JAGE_CHECK(r::probe_level(dir.path(), gl, &found) == r::FactsProbe::Minimal && found.healthy == r::kProbeHealthyStarts);
}

// graphics-failed.json holds class records and probe records side by side: each writer keeps the other kind, in one order, within the reader's limit.
JAGE_TEST(device_class, probe_records_and_class_records_keep_each_other_in_the_failed_file) {
    const jage::test::TempDir dir("probe-failed");
    const r::ProbeRecord gl = probe_id(r::GraphicsChoice::Gles), vk = probe_id(r::GraphicsChoice::Vulkan);
    JAGE_CHECK(r::write_failed_class(dir.path(), {r::DeviceClass::Gl32, "gl driver", "1.0", "a reason"}));
    JAGE_CHECK(r::write_probe_mark(dir.path(), mark_of(gl, r::FactsProbe::Full)) && r::probe_level(dir.path(), gl) == r::FactsProbe::Minimal);
    JAGE_CHECK(r::guarded_failure(dir.path(), "gl driver", "1.0") == r::DeviceClass::Gl32);
    JAGE_CHECK(r::write_failed_class(dir.path(), {r::DeviceClass::Vk13Bounded, "vk driver", "1.0", {}}) && r::probe_level(dir.path(), gl) == r::FactsProbe::Minimal);
    JAGE_CHECK(r::write_probe_mark(dir.path(), mark_of(vk, r::FactsProbe::Full)) && r::probe_level(dir.path(), vk) == r::FactsProbe::Minimal);
    JAGE_CHECK(r::note_healthy_start(dir.path(), gl) && r::guarded_failure(dir.path(), "gl driver", "1.0") == r::DeviceClass::Gl32 && r::guarded_failure(dir.path(), "vk driver", "1.0") == r::DeviceClass::Vk13Bounded);
    // the class records oldest first, then Vulkan's probe record, then OpenGL ES's
    jage::core::json::Value v;
    jage::core::json::ParseError e;
    JAGE_CHECK(jage::core::json::parse(failed_text(dir.path()), v, e) && v.type() == jage::core::json::Type::Array);
    std::vector<std::string> order;
    if (v.type() == jage::core::json::Type::Array)
        for (const jage::core::json::Value& item : v.as_array()) {
            const jage::core::json::Value* driver = item.find("driver");
            const jage::core::json::Value* api = item.find("api");
            order.push_back(driver != nullptr ? driver->as_string() : api != nullptr ? api->as_string() : std::string("?"));
        }
    JAGE_CHECK((order == std::vector<std::string>{"gl driver", "vk driver", "vulkan", "gles"}));
    // four class records of 256-byte reasons and two probe records at their bounds fit the reader and read back
    const jage::test::TempDir full("probe-failed-bounds");
    r::ProbeRecord big_gl = probe_id(r::GraphicsChoice::Gles, "1.0", std::string(160, 'o'));
    big_gl.device = std::string(127, 'd') + "\xc3\xbc" + std::string(171, 'e');
    big_gl.hardware = std::string(64, 'h');
    r::ProbeRecord big_vk = big_gl;
    big_vk.api = r::GraphicsChoice::Vulkan;
    for (int i = 1; i <= 4; ++i) JAGE_CHECK(r::write_failed_class(full.path(), {r::DeviceClass::Gl32, "driver " + std::to_string(i), "1.0", std::string(400, 'x')}));
    JAGE_CHECK(r::write_probe_mark(full.path(), mark_of(big_vk, r::FactsProbe::Full)) && r::probe_level(full.path(), big_vk) == r::FactsProbe::Minimal);
    r::ProbeRecord found;
    JAGE_CHECK(r::write_probe_mark(full.path(), mark_of(big_gl, r::FactsProbe::Full)) && r::probe_level(full.path(), big_gl, &found) == r::FactsProbe::Minimal);
    const std::string text = failed_text(full.path());
    std::printf("    four class records and two probe records at their bounds: %zu bytes\n", text.size());
    JAGE_CHECK(text.size() < 8192);
    for (int i = 1; i <= 4; ++i) JAGE_CHECK(r::guarded_failure(full.path(), "driver " + std::to_string(i), "1.0") == r::DeviceClass::Gl32);
    JAGE_CHECK(r::probe_level(full.path(), big_vk) == r::FactsProbe::Minimal && r::probe_level(full.path(), big_gl, &found) == r::FactsProbe::Minimal);
    JAGE_CHECK(found.device == std::string(127, 'd') && found.hardware.size() == 64 && found.os.size() == 160);
    JAGE_CHECK(r::probe_device_text("", "akita", "Pixel 8a") == "akita Pixel 8a" && r::probe_device_text("Google", "", "") == "Google");
    JAGE_CHECK(r::probe_device_text(std::string(100, 'b'), std::string(100, 'p'), "m").size() == 128);
    // a file of class records alone and the one object of an earlier engine read as before
    const jage::test::TempDir old("probe-failed-old");
    const std::string one = r::guard_text({r::DeviceClass::Gl31, "old driver", "1.0", {}});
    JAGE_CHECK(fs::write_text(fs::join(old.path(), r::kGuardFailedFileName), one));
    JAGE_CHECK(r::guarded_failure(old.path(), "old driver", "1.0") == r::DeviceClass::Gl31 && r::probe_level(old.path(), gl) == r::FactsProbe::Full);
    JAGE_CHECK(fs::write_text(fs::join(old.path(), r::kGuardFailedFileName), "[" + one + "]"));
    JAGE_CHECK(r::guarded_failure(old.path(), "old driver", "1.0") == r::DeviceClass::Gl31 && r::probe_level(old.path(), gl) == r::FactsProbe::Full);
}

// A guard file of an older engine is removed unrecorded: moving it would drop the current engine's records.
JAGE_TEST(device_class, a_guard_of_another_engine_version_leaves_the_probe_records) {
    const jage::test::TempDir dir("probe-guard");
    const r::ProbeRecord gl = probe_id(r::GraphicsChoice::Gles, "1.1");
    JAGE_CHECK(r::write_failed_class(dir.path(), {r::DeviceClass::Gl32, "gl driver", "1.1", {}}));
    JAGE_CHECK(r::write_probe_mark(dir.path(), mark_of(gl, r::FactsProbe::Full)) && r::probe_level(dir.path(), gl) == r::FactsProbe::Minimal);
    JAGE_CHECK(r::write_guard(dir.path(), {r::DeviceClass::Vk13Bounded, "vk driver", "1.0", {}}));
    JAGE_CHECK(r::guarded_failure(dir.path(), "vk driver", "1.1") == r::DeviceClass::None);
    r::GuardRecord left;
    JAGE_CHECK(!r::read_guard(dir.path(), left));
    JAGE_CHECK(r::guarded_failure(dir.path(), "gl driver", "1.1") == r::DeviceClass::Gl32);
    JAGE_CHECK(r::probe_level(dir.path(), gl) == r::FactsProbe::Minimal && r::guarded_failure(dir.path(), "vk driver", "1.0") == r::DeviceClass::None);
}

// choose_start_class asks each API's level, marks the probe, runs it at that level and ends the mark; a named class runs full and unmarked.
JAGE_TEST(device_class, the_start_marks_each_probe_and_passes_its_level) {
    std::vector<std::string> log;
    const auto api_name = [](r::GraphicsChoice api) { return std::string(api == r::GraphicsChoice::Vulkan ? "vulkan" : "gles"); };
    const auto level_name = [](r::FactsProbe l) { return std::string(r::facts_probe_name(l)); };
    r::StartQuery q;
    q.packs.spirv = q.packs.gles = true;
    q.packs.classes = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    q.probe_level = [&](r::GraphicsChoice api, r::ProbeRecord&) {
        log.push_back("level " + api_name(api));
        return api == r::GraphicsChoice::Gles ? r::FactsProbe::Minimal : r::FactsProbe::Full;
    };
    q.probe_begins = [&](r::GraphicsChoice api, r::FactsProbe level, bool retry) { log.push_back("begin " + api_name(api) + " " + level_name(level) + (retry ? " retry" : "")); };
    q.probe_ended = [&](r::GraphicsChoice api, r::FactsProbe level) { log.push_back("end " + api_name(api) + " " + level_name(level)); };
    q.vulkan_facts = [&](r::DeviceFacts&, r::FactsProbe level) { log.push_back("facts vulkan " + level_name(level)); return false; };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe level) { log.push_back("facts gles " + level_name(level)); f = gles_only(32); return true; };
    r::StartChoice c = r::choose_start_class(q);
    for (const std::string& l : log) std::printf("    %s\n", l.c_str());
    JAGE_CHECK((log == std::vector<std::string>{"level vulkan", "begin vulkan full", "facts vulkan full", "end vulkan full", "level gles", "begin gles minimal", "facts gles minimal", "end gles minimal"}));
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl30 && c.gles_level == r::FactsProbe::Minimal && c.vulkan_level == r::FactsProbe::Full && c.vulkan_probed && c.gles_probed);
    // a named class: no level, no mark, the full probe
    log.clear();
    q.named = r::DeviceClass::Gl31;
    c = r::choose_start_class(q);
    JAGE_CHECK((log == std::vector<std::string>{"facts gles full"}) && c.selection.cls == r::DeviceClass::Gl31 && c.gles_level == r::FactsProbe::Full);
    // the choice gles never asks Vulkan
    log.clear();
    q.named = r::DeviceClass::None;
    q.choice = r::GraphicsChoice::Gles;
    c = r::choose_start_class(q);
    JAGE_CHECK((log == std::vector<std::string>{"level gles", "begin gles minimal", "facts gles minimal", "end gles minimal"}) && !c.vulkan_probed);
}

// After a GL facts probe died the start asks GL without the indexed probe, takes gl30 alone and says so first.
JAGE_TEST(device_class, a_minimal_gl_start_takes_gl30_alone_and_says_what_it_skipped) {
    r::DeviceFacts skipped = gles_only(32);
    skipped.probes_skipped = true;
    r::StartQuery q;
    std::string error;
    JAGE_CHECK(r::read_graphics_packs(jage::core::json::Value(jage::core::json::Object{}), q.packs, error));
    q.probe_level = [](r::GraphicsChoice api, r::ProbeRecord& found) {
        if (api != r::GraphicsChoice::Gles) return r::FactsProbe::Full;
        found.fresh = true;
        found.healthy = 3;
        return r::FactsProbe::Minimal;
    };
    q.vulkan_facts = [](r::DeviceFacts&, r::FactsProbe) { return false; };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe) { f = skipped; return true; };
    const r::StartChoice c = r::choose_start_class(q);
    for (const std::string& n : c.selection.notes) std::printf("    %s\n", n.c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl30 && c.gles_level == r::FactsProbe::Minimal && c.gles_fresh && !c.vulkan_fresh && c.selection.probe_stepped);
    JAGE_CHECK(!c.selection.notes.empty() && c.selection.notes[0] == "OpenGL ES facts probe: died in an earlier start; asked without the indexed sampler probe, for gl30 alone (healthy starts 3 of 10)");
    JAGE_CHECK(any_note(c.selection, "gl32: not asked after a facts probe that died") && any_note(c.selection, "gl31: not asked after a facts probe that died"));
    const std::vector<r::Requirement> req = r::class_requirements(r::DeviceClass::Gl32, skipped);
    JAGE_CHECK(!req.empty() && req.back().name == "indexed sampler array probe" && req.back().value == "skipped" && !req.back().met);
    const std::string report = r::class_report(skipped, r::DeviceClass::Gl30);
    std::printf("    %s\n", report.c_str());
    JAGE_CHECK(contains(report, "indexed sampler array probe (skipped, needs compiled)"));
}

// An API whose probe died at the minimal level too is not asked; the dialog's headline names the driver, the other API still runs where allowed.
JAGE_TEST(device_class, an_api_whose_probe_died_twice_is_not_asked_and_the_dialog_names_it) {
    int gl_calls = 0, vk_calls = 0;
    r::FactsProbe vk_level = r::FactsProbe::Full, gl_level = r::FactsProbe::None;
    r::StartQuery q;
    q.packs.gles = true;
    q.packs.classes = {r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    q.probe_level = [&](r::GraphicsChoice api, r::ProbeRecord& found) {
        found.device = "Google akita Pixel 8a";
        found.hardware = "mali";
        return api == r::GraphicsChoice::Vulkan ? vk_level : gl_level;
    };
    q.vulkan_facts = [&](r::DeviceFacts& f, r::FactsProbe level) {
        ++vk_calls;
        f = r::heap_device_facts();
        if (level == r::FactsProbe::Minimal) {
            f.dynamic_rendering = f.synchronization2 = f.maintenance4 = f.timeline_semaphore = f.host_query_reset = false;
            f.runtime_descriptor_array = f.partially_bound = f.sampled_image_update_after_bind = f.storage_buffer_update_after_bind = f.update_unused_while_pending = false;
            f.probes_skipped = true;
        }
        return true;
    };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe) { ++gl_calls; f = gles_only(31); return true; };
    r::StartChoice c = r::choose_start_class(q);
    std::string message = r::no_class_message(c.selection);
    std::printf("    %s\n", message.c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::None && gl_calls == 0 && !c.gles_probed && c.gles_level == r::FactsProbe::None);
    JAGE_CHECK(any_note(c.selection, "OpenGL ES facts probe: died in two earlier starts on Google akita Pixel 8a, driver mali; OpenGL ES is not asked on this engine version"));
    JAGE_CHECK(!any_note(c.selection, "no OpenGL ES 3 context") && any_note(c.selection, "the build ships no Vulkan shaders"));
    JAGE_CHECK(message.starts_with("the graphics driver of this device did not start\n"));
    // Vulkan not asked with a GL pack: a GL class
    q.packs.spirv = true;
    q.packs.classes = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    vk_level = r::FactsProbe::None;
    gl_level = r::FactsProbe::Full;
    c = r::choose_start_class(q);
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl31 && vk_calls == 0 && gl_calls == 1 && !c.vulkan_probed && !any_note(c.selection, "no Vulkan driver"));
    // Vulkan not asked with the choice vulkan: the dialog, OpenGL ES never asked
    q.choice = r::GraphicsChoice::Vulkan;
    c = r::choose_start_class(q);
    message = r::no_class_message(c.selection);
    JAGE_CHECK(c.selection.cls == r::DeviceClass::None && gl_calls == 1 && !c.gles_probed && message.starts_with("the graphics driver of this device did not start"));
    // minimal Vulkan facts on a Vulkan-only build meet no class: the same headline
    q.choice = r::GraphicsChoice::Auto;
    q.packs.gles = false;
    q.packs.classes = {r::DeviceClass::Vk13Bounded};
    vk_level = r::FactsProbe::Minimal;
    c = r::choose_start_class(q);
    message = r::no_class_message(c.selection);
    std::printf("    %s\n", message.c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::None && vk_calls == 1 && c.vulkan_level == r::FactsProbe::Minimal && message.starts_with("the graphics driver of this device did not start"));
    JAGE_CHECK(!c.selection.notes.empty() && c.selection.notes[0].starts_with("Vulkan facts probe: died in an earlier start; asked without the 1.2 and 1.3 feature structures"));
}

// The real files over starts: a probe that dies twice ends in the dialog; one that dies once runs minimal, counts ten healthy starts and asks in full again.
JAGE_TEST(device_class, three_starts_over_the_real_files_end_in_the_dialog_and_a_healthy_one_recovers) {
    const std::string engine = "1.0";
    bool dies = false, died = false;
    std::string folder;
    std::int64_t probe_ns = 0, healthy_ns = 0;
    r::StartQuery q;
    q.packs.gles = true;
    q.packs.classes = {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    std::optional<r::GraphicsChoice> credited_api;
    q.probe_level = [&](r::GraphicsChoice api, r::ProbeRecord& found) {
        r::ProbeRecord credit;
        const r::FactsProbe level = r::probe_level(folder, r::probe_identity(api, engine), &found, nullptr, &credit);
        if (credit.fresh) credited_api = credit.api;
        if (credited_api == api) found.fresh = true;
        return level;
    };
    q.probe_begins = [&](r::GraphicsChoice api, r::FactsProbe level, bool retry) {
        r::ProbeRecord m = r::probe_identity(api, engine);
        m.level = level;
        m.retry = retry;
        JAGE_CHECK(r::write_probe_mark(folder, m));
    };
    q.probe_ended = [&](r::GraphicsChoice api, r::FactsProbe level) {
        if (!died) JAGE_CHECK(r::probe_returned(folder, r::probe_identity(api, engine), level));
    };
    q.gles_facts = [&](r::DeviceFacts& f, r::FactsProbe level) {
        died = dies;
        if (dies) return false;
        f = *gles32_facts();
        if (level == r::FactsProbe::Minimal) { f.indexed_samplers = false; f.probes_skipped = true; }
        return true;
    };
    const auto start = [&](bool die) {
        dies = die;
        died = false;
        credited_api.reset();
        const auto from = std::chrono::steady_clock::now();
        const r::StartChoice c = r::choose_start_class(q);
        probe_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count();
        return c;
    };
    const jage::test::TempDir dead("probe-starts-dead");
    folder = dead.path();
    r::StartChoice c = start(true);
    JAGE_CHECK(has_mark(folder) && c.gles_level == r::FactsProbe::Full);
    c = start(true);
    JAGE_CHECK(has_mark(folder) && c.gles_level == r::FactsProbe::Minimal && c.gles_fresh);
    c = start(false);
    const std::string message = r::no_class_message(c.selection);
    std::printf("    start 3: %s\n", message.c_str());
    JAGE_CHECK(c.selection.cls == r::DeviceClass::None && c.gles_level == r::FactsProbe::None && c.gles_fresh && !c.gles_probed && message.starts_with("the graphics driver of this device did not start"));
    // a second phone: the full probe dies once, ten healthy minimal starts, then the full probe again
    const jage::test::TempDir healthy("probe-starts-healthy");
    folder = healthy.path();
    c = start(true);
    for (std::uint32_t s = 2; s <= 11; ++s) {
        c = start(false);
        JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl30 && c.gles_level == r::FactsProbe::Minimal && c.gles_fresh == (s == 2) && !has_mark(folder));
        const auto from = std::chrono::steady_clock::now();
        JAGE_CHECK(r::note_healthy_start(folder, r::probe_identity(r::GraphicsChoice::Gles, engine)));
        healthy_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count();
    }
    std::printf("    a minimal start: %.3f ms from its record to its class; a healthy start's count: %.3f ms\n", static_cast<double>(probe_ns) / 1e6, static_cast<double>(healthy_ns) / 1e6);
    c = start(false);
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl32 && c.gles_level == r::FactsProbe::Full && c.gles_retry && any_note(c.selection, "OpenGL ES facts probe: asked in full again after 10 healthy starts"));
    c = start(false);
    std::printf("    a start with no record: %.3f ms from its record to its class\n", static_cast<double>(probe_ns) / 1e6);
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Gl32 && c.gles_level == r::FactsProbe::Full && !c.gles_retry && c.selection.notes.empty() && failed_text(folder).find("\"api\"") == std::string::npos);
    // a GL mark found by the Vulkan probe's call: the GL note of that start is fresh; a Vulkan class taken leaves GL credited and unasked
    q.packs.spirv = true;
    q.packs.classes = {r::DeviceClass::Vk13Bounded, r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30};
    bool vulkan_class = false;
    q.vulkan_facts = [&](r::DeviceFacts& f, r::FactsProbe) {
        if (!vulkan_class) return false;
        f = tb311fu();
        return true;
    };
    const jage::test::TempDir dual("probe-starts-dual");
    folder = dual.path();
    c = start(true);
    JAGE_CHECK(has_mark(folder) && c.vulkan_probed && c.gles_level == r::FactsProbe::Full);
    c = start(false);
    JAGE_CHECK(c.gles_fresh && c.gles_level == r::FactsProbe::Minimal && !c.vulkan_fresh && c.selection.cls == r::DeviceClass::Gl30 && credited_api == r::GraphicsChoice::Gles);
    const jage::test::TempDir taken("probe-starts-taken");
    folder = taken.path();
    c = start(true);
    vulkan_class = true;
    c = start(false);
    JAGE_CHECK(c.selection.cls == r::DeviceClass::Vk13Bounded && !c.gles_probed && !c.vulkan_fresh && credited_api == r::GraphicsChoice::Gles && !has_mark(folder));
    JAGE_CHECK(r::probe_level(folder, r::probe_identity(r::GraphicsChoice::Gles, engine)) == r::FactsProbe::Minimal);
    // an empty folder and a folder that is a file: the neutral answers, no crash
    const r::ProbeRecord gl = probe_id(r::GraphicsChoice::Gles);
    JAGE_CHECK(r::probe_level("", gl) == r::FactsProbe::Full && !r::write_probe_mark("", mark_of(gl, r::FactsProbe::Full)) && !r::probe_returned("", gl, r::FactsProbe::Full));
    JAGE_CHECK(!r::note_healthy_start("", gl) && !r::write_guard("", {r::DeviceClass::Gl31, "d", "1.0", {}}) && !r::write_failed_class("", {r::DeviceClass::Gl31, "d", "1.0", {}}));
    JAGE_CHECK(r::guarded_failure("", "d", "1.0") == r::DeviceClass::None);
    const jage::test::TempDir odd("probe-starts-odd");
    const std::string plain = fs::join(odd.path(), "plain");
    JAGE_CHECK(fs::write_text(plain, "a file"));
    JAGE_CHECK(r::probe_level(plain, gl) == r::FactsProbe::Full && !r::write_probe_mark(plain, mark_of(gl, r::FactsProbe::Full)) && !r::write_failed_class(plain, {r::DeviceClass::Gl31, "d", "1.0", {}}));
    // the failed file cannot be written: the mark stays and the stepped level is answered for this start
    JAGE_CHECK(fs::create_directories(fs::join(odd.path(), r::kGuardFailedFileName)));
    JAGE_CHECK(r::write_probe_mark(odd.path(), mark_of(gl, r::FactsProbe::Full)));
    r::ProbeRecord found;
    bool stored = true;
    JAGE_CHECK(r::probe_level(odd.path(), gl, &found, &stored) == r::FactsProbe::Minimal && !stored && found.fresh && has_mark(odd.path()));
}

namespace {
bool asks_for_the_native_device() { return r::create_device(r::DeviceDesc{}) != nullptr; }
bool tries_the_native_device() { return jage::test::try_create_native_device() == nullptr; }
bool asks_for_the_null_device() {
    r::DeviceDesc dd;
    dd.prefer_native = false;
    return r::create_device(dd) != nullptr;
}
}  // namespace

// The null device in a native one's place is told to the probe that runs, with the reason; the null device asked for is not.
JAGE_TEST(device_class, a_probe_whose_native_device_is_missing_is_not_drawn) {
    if (r::native_backend() == r::Backend::Null) return;
    std::string before;
    const bool was_set = jage::platform::get_env("JAGE_RHI_NO_NATIVE_DEVICE", before);
    JAGE_CHECK(jage::platform::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
    for (const jage::core::ProbeFn fn : {&asks_for_the_native_device, &tries_the_native_device}) {
        const jage::core::ProbeRun run = jage::core::run_probe(jage::core::Probe{"native", "test", fn});
        JAGE_CHECK(run.ok && run.not_drawn.find("JAGE_RHI_NO_NATIVE_DEVICE=1 hides it. Run without it") != std::string::npos);
    }
    const jage::core::ProbeRun null = jage::core::run_probe(jage::core::Probe{"null", "test", &asks_for_the_null_device});
    JAGE_CHECK(null.ok && null.not_drawn.empty());
    JAGE_CHECK(was_set ? jage::platform::set_env("JAGE_RHI_NO_NATIVE_DEVICE", before) : jage::platform::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));
    // what a person can do, for the two reasons a D3D12 device gives of its own
    JAGE_CHECK(r::d3d12_runtime::layer_help(false) == "install Graphics Tools (Settings, Optional features)" && r::d3d12_runtime::layer_help(true).find("build tree") != std::string::npos);
    JAGE_CHECK(r::d3d12_runtime::given_up_text("renderer/one").starts_with("the probe renderer/one lost the graphics device") && r::d3d12_runtime::given_up_text("").ends_with("Restart the program."));
}

JAGE_TEST(device_class, a_windows_too_old_for_the_shipped_d3d12_runtime_names_the_build_it_needs) {
    namespace rt = r::d3d12_runtime;
    using Build = std::pair<std::uint32_t, std::uint32_t>;
    constexpr Build takes[] = {{18363, 1350}, {18363, 2212}, {19041, 789}, {19042, 789}, {19043, 985}, {19045, 7846}, {22000, 1}, {26100, 4061}};
    constexpr Build refuses[] = {{17763, 6893}, {18362, 1350}, {18363, 1349}, {19041, 788}, {19042, 508}, {10240, 20000}};
    for (const auto& [build, revision] : takes) JAGE_CHECK(rt::loader_shortfall(build, revision).empty());
    for (const auto& [build, revision] : refuses) {
        const std::string why = rt::loader_shortfall(build, revision);
        JAGE_CHECK(why.find("build " + std::to_string(build) + "." + std::to_string(revision)) != std::string::npos);
        JAGE_CHECK(why.find("18363.1350") != std::string::npos && why.find("19041.789") != std::string::npos);
    }
    JAGE_CHECK(rt::kSdkVersion == 621 && std::string_view(rt::kSdkPath) == ".\\D3D12\\");
    // the backend's reason reaches the message a player shows, and a working start clears it
    if (!r::native_devices_hidden()) {
        const std::string before = r::no_native_device_message();
        r::note_native_device_failure("a reason");
        JAGE_CHECK(r::no_native_device_message() == before + ": a reason");
        r::note_native_device_failure({});
        JAGE_CHECK(r::no_native_device_message() == before);
    }
}

// What a person reads where a Windows game gets no device: one case for the machine's facts, in English and German, and the facts in one line for the log.
JAGE_TEST(device_class, a_refused_direct3d_start_names_what_the_computer_has_and_what_the_game_needs) {
    using Case = r::Direct3DCase;
    const auto facts = [](std::uint32_t build, std::uint32_t revision, bool own, std::string_view card, std::uint32_t model, std::uint32_t tier) {
        r::Direct3DFacts f;
        f.build = build;
        f.revision = revision;
        f.own_runtime = own;
        f.card = card;
        f.shader_model = model;
        f.binding_tier = tier;
        return f;
    };
    const std::string card = "NVIDIA GeForce GTX 1070";
    r::Direct3DFacts gone = facts(26100, 4061, true, card, 0, 0), refused = facts(26100, 4061, false, "Intel(R) HD Graphics 4000", 0, 0), both = facts(18362, 1, true, card, 0x65, 3);
    gone.missing_file = "C:\\Games\\Tide\\D3D12\\D3D12Core.dll";
    both.missing_file = gone.missing_file;
    refused.card_error = "DXGI_ERROR_UNSUPPORTED (0x887A0004)";
    const struct { r::Direct3DFacts facts; Case what; std::string_view english, german, log; } rows[] = {
        {facts(19045, 6216, false, card, 0x65, 3), Case::OldWindows, "You have Windows 10, the game needs Windows 11.", "Du hast Windows 10, das Spiel braucht Windows 11.", "Windows build 19045.6216, no Direct3D 12 runtime with the program, NVIDIA GeForce GTX 1070, Shader Model 6.5 of 6.6, resource binding tier 3 of 3"},
        {facts(20348, 1, false, "", 0, 0), Case::OldWindows, "You have Windows Server 2022, the game needs Windows 11.", "Du hast Windows Server 2022", "no graphics card"},
        {facts(18363, 1000, true, card, 0x65, 3), Case::MissingUpdates, "Your Windows 10 lacks updates the game needs.", "Deinem Windows 10 fehlen Updates", "build 18363.1000"},
        {both, Case::MissingUpdates, "Windows Update", "Windows Update", "is missing"},
        {gone, Case::MissingFile, "A file of the game is missing: D3D12\\D3D12Core.dll. Install the game again", "Eine Datei des Spiels fehlt: D3D12\\D3D12Core.dll. Installiere das Spiel neu", "C:\\Games\\Tide\\D3D12\\D3D12Core.dll is missing"},
        {facts(26100, 4061, false, card, 0x65, 3), Case::OldCard, "You have NVIDIA GeForce GTX 1070, the game needs a card with DirectX 12 and Shader Model 6.6. Install all Windows updates and the newest driver", "Installiere alle Windows-Updates und den neuesten Treiber", "Shader Model 6.5 of 6.6"},
        {facts(19045, 6216, true, card, 0x66, 2), Case::OldCard, "Install the newest driver from the card's maker. If the game still does not start then, the card is too old for it.", "Startet das Spiel auch dann nicht, ist die Karte zu alt", "resource binding tier 2 of 3"},
        {refused, Case::OldCard, "You have Intel(R) HD Graphics 4000", "neuesten Treiber", "Intel(R) HD Graphics 4000 gives no device at feature level 12_0 (DXGI_ERROR_UNSUPPORTED (0x887A0004))"},
        {facts(26100, 4061, false, "", 0, 0), Case::NoCard, "shows no graphics card with DirectX 12, and the game needs one", "zeigt keine Grafikkarte mit DirectX 12, und das Spiel braucht eine", "no graphics card"},
        {facts(0, 0, false, "", 0, 0), Case::NoCard, "graphics card", "Grafikkarte", "Windows build unknown"},
    };
    for (const auto& row : rows) {
        const r::DeviceRefusal said = r::direct3d_refusal(row.facts);
        const std::string log = r::direct3d_facts_text(row.facts), program = r::direct3d_program_shortfall(row.facts);
        const bool right = r::direct3d_case(row.facts) == row.what && said.english.find(row.english) != std::string::npos && said.german.find(row.german) != std::string::npos && (log.find(row.log) != std::string::npos || program.find(row.log) != std::string::npos);
        if (!right) std::printf("    %s\n    %s\n    %s\n    %s\n", said.english.c_str(), said.german.c_str(), log.c_str(), program.c_str());
        JAGE_CHECK(right);
        // the cause in plain words: no number of an error and no build number in what a person reads first
        JAGE_CHECK(said.english.find("0x") == std::string::npos && said.english.find("19045") == std::string::npos && said.english.find("tier") == std::string::npos);
        JAGE_CHECK(program.empty() == (row.what == Case::OldCard || row.what == Case::NoCard));
    }
}

JAGE_TEST(device_class, a_refused_vulkan_or_metal_start_names_what_the_computer_has_and_what_the_game_needs) {
    const struct { r::VulkanFacts facts; std::string_view english, german; } rows[] = {
        {{}, "Vulkan is not installed on this computer, and the game needs Vulkan 1.3", "ist Vulkan nicht installiert, und das Spiel braucht Vulkan 1.3"},
        {{true, false, "", 0}, "No Vulkan driver on this computer finds a graphics card", "Kein Vulkan-Treiber auf diesem Computer findet eine Grafikkarte"},
        {{true, true, "Intel HD 520", 0x0102}, "You have Intel HD 520 with Vulkan 1.2, the game needs Vulkan 1.3", "Du hast Intel HD 520 mit Vulkan 1.2, das Spiel braucht Vulkan 1.3"},
        {{true, true, "AMD Radeon", 0x0103}, "The driver of your graphics card refuses this game. You have AMD Radeon", "lehnt dieses Spiel ab. Du hast AMD Radeon"},
    };
    for (const auto& row : rows) {
        const r::DeviceRefusal said = r::vulkan_refusal(row.facts);
        JAGE_CHECK(said.english.find(row.english) != std::string::npos && said.german.find(row.german) != std::string::npos);
        JAGE_CHECK(said.english.find("mesa-vulkan-drivers") != std::string::npos && said.german.find("mesa-vulkan-drivers") != std::string::npos);
    }
    JAGE_CHECK(r::metal_refusal("", true).english == "This Mac offers no Metal graphics, and the game needs Metal 3: a Mac with an M1 chip or newer.");
    JAGE_CHECK(r::metal_refusal("", false).german == "Dieses Gerät bietet keine Metal-Grafik, und das Spiel braucht Metal 3: ein iPhone oder iPad mit A14-Chip oder neuer.");
    JAGE_CHECK(r::metal_refusal("Apple A12 GPU", false).english == "The graphics of this device are too old for this game. You have Apple A12 GPU, the game needs Metal 3: an iPhone or iPad with an A14 chip or newer.");
    JAGE_CHECK(r::metal_refusal("Intel Iris", true).german == "Die Grafik dieses Macs ist zu alt für dieses Spiel. Du hast Intel Iris, das Spiel braucht Metal 3: einen Mac mit M1-Chip oder neuer.");
    // the text of a failure stands for the thread's last start and goes with the next one
    if (r::native_devices_hidden() || r::native_backend() == r::Backend::Vulkan) return;
    r::note_native_device_failure("a reason", {"English", "Deutsch"});
    JAGE_CHECK(r::device_refusal().english == "English" && r::device_refusal().german == "Deutsch");
    r::note_native_device_failure({});
    JAGE_CHECK(r::device_refusal().empty());
}
