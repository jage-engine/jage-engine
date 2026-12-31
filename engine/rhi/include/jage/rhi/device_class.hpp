#pragma once
// Device classes, their requirements, the driver list and the class a start takes (manual 08, "Device classes").
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::rhi {

[[nodiscard]] std::string_view device_class_name(DeviceClass c) noexcept;  // "vk13-heap", "vk13-bounded", "vk11", "gl32", "gl31", "gl30", "webgpu", "none"
[[nodiscard]] bool parse_device_class(std::string_view text, DeviceClass& out) noexcept;
[[nodiscard]] std::string_view binding_model_name(BindingModel b) noexcept;
[[nodiscard]] bool is_vulkan_class(DeviceClass c) noexcept;
[[nodiscard]] bool is_gl_class(DeviceClass c) noexcept;
// Strongest first within an API: Heap, Vk13Bounded, Vk11, Gl32, Gl31, Gl30, then WebGpu, the one class of the WebGPU device.
[[nodiscard]] std::span<const DeviceClass> device_classes() noexcept;
// The classes a device of `b` runs in this build: every class on the null device, vk13-heap and vk13-bounded on Vulkan, gl32, gl31 and gl30 on GL, webgpu on WebGPU, vk13-heap on the others.
[[nodiscard]] std::span<const DeviceClass> backend_classes(Backend b) noexcept;
// The classes the native backend of this build runs, the ones a start can take; empty without a native backend.
[[nodiscard]] std::span<const DeviceClass> native_classes() noexcept;

// A version as Vulkan packs it (major 10 bits, minor 10, patch 12); drivers of ARM and Imagination report their version the same way.
[[nodiscard]] constexpr std::uint32_t make_version(std::uint32_t major, std::uint32_t minor, std::uint32_t patch) noexcept { return (major << 22) | (minor << 12) | patch; }
[[nodiscard]] std::string version_text(std::uint32_t packed);
[[nodiscard]] bool parse_version(std::string_view text, std::uint32_t& packed) noexcept;  // "1.1.170", "1.3", "3"

// What a driver reports, the input of the class decision and of the driver list.
struct DeviceFacts {
    // identity: the GPU and the product (ro.product.brand, ro.product.name, ro.product.model, the API level on Android)
    std::uint32_t vendor_id = 0;
    std::string device_name, brand, product, model;
    std::uint32_t android_api = 0;
    // Vulkan: the physical device, its features and per-stage limits
    bool vulkan = false;
    std::uint32_t vulkan_api = 0, driver_version = 0;
    bool dynamic_rendering = false, synchronization2 = false, timeline_semaphore = false, host_query_reset = false, maintenance4 = false;
    bool runtime_descriptor_array = false, partially_bound = false, sampled_image_update_after_bind = false, storage_buffer_update_after_bind = false;
    bool update_unused_while_pending = false, sampled_image_array_dynamic_indexing = false, storage_buffer_array_dynamic_indexing = false;
    bool shader_draw_parameters = false;
    std::uint32_t sampled_images = 0, samplers = 0, storage_buffers = 0, storage_images = 0, bound_sets = 0;
    std::uint32_t stage_resources = 0;  // maxPerStageResources; 0: not reported
    // OpenGL ES: the context's version as major * 10 + minor (30, 31, 32) and its strings
    bool gles = false;
    std::uint32_t gl_version = 0;
    std::string gl_vendor, gl_renderer;
    std::uint32_t texture_units = 0;
    bool color_buffer_half_float = false, program_binaries = false;
    bool gpu_shader5 = false;       // the driver lists GL_EXT_gpu_shader5
    bool indexed_samplers = false;  // the driver compiled the indexed sampler array probe (manual 08, "OpenGL ES device")
    bool probes_skipped = false;    // a minimal facts probe or device: the optional probes did not run (manual 08, "Start guard")
    // WebGPU: the adapter's limits a stage and a pipeline reach (manual 08, "WebGPU device")
    bool webgpu = false;
    std::uint32_t webgpu_textures = 0, webgpu_samplers = 0, webgpu_storage_buffers = 0, webgpu_bind_groups = 0, webgpu_color_bytes = 0;
};
// The facts the null device reports by default: a Vulkan 1.3 device with every feature of the heap class.
[[nodiscard]] DeviceFacts heap_device_facts();

// One requirement of a class against the device: what it needs and what the device has.
struct Requirement {
    std::string name, needed, value;
    bool met = false;
};
[[nodiscard]] std::vector<Requirement> class_requirements(DeviceClass c, const DeviceFacts& facts);
[[nodiscard]] bool meets_class(DeviceClass c, const DeviceFacts& facts);
// The names of the unmet requirements of `c`, comma separated; empty when the device meets it.
[[nodiscard]] std::string missing_requirements(DeviceClass c, const DeviceFacts& facts);
// The strongest class of `allowed` the device meets, None when it meets none.
[[nodiscard]] DeviceClass strongest_class(const DeviceFacts& facts, std::span<const DeviceClass> allowed);
// "the device takes <class>; for <stronger> it lacks ..." for each stronger class of the same API, the line of the device check's warning.
[[nodiscard]] std::string class_report(const DeviceFacts& facts, DeviceClass taken);

// The per-stage limits the bounded tables were compiled for: the TB311FU's Mali-G52 (manual 08, "Device classes").
inline constexpr std::uint32_t kBoundedSampledImages = 256, kBoundedSamplers = 128, kBoundedStorageBuffers = 35, kBoundedStorageImages = 21, kBoundedSets = 7;
// What the fixed arrays of a bounded class hold inside the per-stage limits, capped at the kBounded* limits; textures lose what maxPerStageResources leaves no room for.
struct BoundedTables {
    std::uint32_t textures = 0, samplers = 0, buffers = 0;
};
[[nodiscard]] BoundedTables bounded_table_sizes(const DeviceFacts& facts);
// What the webgpu class asks of an adapter: the defaults of the WebGPU specification's limits table (manual 08, "WebGPU device").
inline constexpr std::uint32_t kWebGpuTextures = 16, kWebGpuSamplers = 16, kWebGpuStorageBuffers = 8, kWebGpuBindGroups = 4, kWebGpuColorBytes = 32;
inline constexpr std::uint32_t kBoundedMinTextures = 16;  // fewer textures in the fixed arrays and the device meets no bounded class

// A table of limits a device takes the minimum with (manual 08, "Limit profiles").
struct LimitProfile {
    std::string_view name;
    std::uint32_t sampled_images = 0, samplers = 0, storage_buffers = 0, storage_images = 0, bound_sets = 0;
    std::uint32_t sample_counts = 0;          // bit n: 2^n samples
    std::uint32_t max_compute_invocations = 0;
    bool draw_count = false;                  // multiDrawIndirect and maxDrawIndirectCount above 1
};
[[nodiscard]] const LimitProfile* find_limit_profile(std::string_view name) noexcept;
[[nodiscard]] std::span<const LimitProfile> limit_profiles() noexcept;
// The facts after a limit profile: every per-stage limit the minimum of the two.
[[nodiscard]] DeviceFacts limited_facts(const DeviceFacts& facts, const LimitProfile& profile);
// The capabilities of `cls` over a device's: what the class takes away, never what the device lacks.
void apply_class_capabilities(Capabilities& caps, DeviceClass cls, const DeviceFacts& facts);
void apply_limit_profile(Capabilities& caps, const LimitProfile& profile);
// What a class and a limit profile (or none) leave of a device that has every capability: what they take away and nothing a driver lacks.
[[nodiscard]] Capabilities full_class_capabilities(DeviceClass cls, const LimitProfile* profile);
// Capability names of the quality registry (`.capabilities`): true when the device has it; unknown names are true.
[[nodiscard]] bool capability_present(const Capabilities& caps, std::string_view name, bool& known) noexcept;
// Reports `name` false; false when the name is none of capability_present's flags (bindless_tables is the binding model, no flag).
bool turn_capability_off(Capabilities& caps, std::string_view name) noexcept;

// The class every later create_device of the process takes when neither DeviceDesc::device_class nor JAGE_RHI_DEVICE_CLASS names one,
// and the capabilities it turns off: the player's choice at start (manual 08, "Selection at start").
void set_process_device_class(DeviceClass cls, std::vector<std::string> capabilities_off);
// The class create_device forces for `desc`: the description's, else the environment's, else the process's; None: the device's own.
[[nodiscard]] DeviceClass forced_device_class(const DeviceDesc& desc, std::string& error);
[[nodiscard]] std::string forced_limit_profile(const DeviceDesc& desc);
[[nodiscard]] std::vector<std::string> forced_capabilities_off(const DeviceDesc& desc);

// The Vulkan driver's facts without a device: an instance, the best physical device with a graphics and compute queue, its features and limits.
// False without a Vulkan 1.1 loader or device, and in a build without the Vulkan backend. Minimal: a 1.1 instance without the 1.2 and 1.3 features.
[[nodiscard]] bool vulkan_device_facts(DeviceFacts& out, bool allow_software = false, FactsProbe level = FactsProbe::Full);
// The OpenGL ES driver's facts from a device of no class started and ended for them: version, vendor, units, extensions.
// False without an OpenGL ES 3 context, and in a build without the GL backend. Minimal: a 3.0 context without the indexed sampler probe.
[[nodiscard]] bool gles_device_facts(DeviceFacts& out, FactsProbe level = FactsProbe::Full);
// ro.product.brand, .name, .model and the API level on Android; nothing elsewhere.
void fill_android_identity(DeviceFacts& facts);

// The driver list (manual 08, "Driver list"): rows that deny an API, cap the class or turn capabilities off for matching devices.
struct VersionRange {
    bool set = false;
    std::uint32_t min = 0, below = 0xFFFFFFFFu;  // min <= value < below
};
struct DriverRow {
    std::string vendor, device, brand, product, model;  // vendor: a decimal or 0x id, or a glob of the vendor's name; the others globs
    VersionRange android_api, vulkan_api, driver_version, gl_version;
    std::string deny, allow;               // "vulkan" or "gles"
    DeviceClass max_class = DeviceClass::None;  // None: no cap
    std::vector<std::string> off;          // capability names reported false
    std::string reason, source;
    std::string origin;                    // "engine" or the project file it came from
    std::size_t number = 0;                // its place in that file, from 1
    [[nodiscard]] int specificity() const noexcept;  // the fields it names
};
struct DriverList {
    std::vector<DriverRow> rows;
};
// Reads a list; false with `error` naming the row. A row without reason or source, or without an action, is an error.
[[nodiscard]] bool parse_driver_list(std::string_view json, std::string_view origin, DriverList& out, std::string& error);
[[nodiscard]] std::string_view engine_driver_list_text() noexcept;  // engine/rhi/data/android_drivers.json, compiled in
[[nodiscard]] bool engine_driver_list(DriverList& out, std::string& error);
// `over`'s rows after `base`'s: a project list adds rows, its allow rows can lift the engine's denials.
[[nodiscard]] DriverList merge_driver_lists(const DriverList& base, const DriverList& over);
// The project's rows: the JSON file player.android_drivers names, relative to the project folder; true with no rows when it names none.
// `file` is that name; false with `error` for a path outside the project, a file that does not read or a row the parser refuses.
[[nodiscard]] bool read_project_driver_list(const core::json::Value& project_settings, std::string_view project_root, DriverList& out, std::string& file, std::string& error);
// player.android_graphics_classes: the shader packs an Android build makes and the classes their devices may take (manual 08, "Selection at start").
struct GraphicsPacks {
    bool spirv = false;                 // vulkan-heap or vulkan-bounded listed: the SPIR-V pack
    bool gles = false;                  // gles or gles-indexed listed: the GLSL ES pack
    std::vector<DeviceClass> classes;   // vk13-heap for vulkan-heap, vk13-bounded for vulkan-bounded, gl31 and gl30 for gles, gl32 for gles-indexed
};
// Absent: vulkan-bounded, gles and gles-indexed. False names the value that is not a list of distinct pack names.
[[nodiscard]] bool read_graphics_packs(const core::json::Value& project_settings, GraphicsPacks& out, std::string& error);
[[nodiscard]] bool glob_match(std::string_view pattern, std::string_view text) noexcept;  // '*' and '?', case-insensitive
[[nodiscard]] bool row_matches(const DriverRow& row, const DeviceFacts& facts, bool vulkan) noexcept;
// What the list decides for one device: each verdict names the row that made it.
struct DriverVerdict {
    bool vulkan_denied = false, gles_denied = false;
    DeviceClass max_vulkan = DeviceClass::None, max_gles = DeviceClass::None;  // the class rows' caps per API; None: no cap
    std::vector<std::string> off_vulkan, off_gles;  // the capabilities the rows of each API turn off
    std::vector<std::string> notes;  // one line per row that acted, with its reason and source
};
[[nodiscard]] DriverVerdict judge_driver(const DriverList& list, const DeviceFacts& vulkan_facts, const DeviceFacts& gl_facts);
// The engine list's GL cap for an OpenGL ES driver's facts, the one a GL device obeys without the selection (manual 08, "Driver list"): the
// weakest class of the engine's matching GL rows, None without one; `row` names the row with its reason and source.
[[nodiscard]] DeviceClass gles_class_cap(const DeviceFacts& gl_facts, std::string* row = nullptr);

// The class a start takes (manual 08, "Selection at start"), from the setting, the list, the packs the build ships and the guard.
enum class GraphicsChoice : std::uint8_t { Auto, Vulkan, Gles };
[[nodiscard]] bool parse_graphics_choice(std::string_view text, GraphicsChoice& out) noexcept;
struct SelectionInput {
    GraphicsChoice choice = GraphicsChoice::Auto;
    const DeviceFacts* vulkan = nullptr;  // null: no Vulkan driver
    const DeviceFacts* gles = nullptr;    // null: no OpenGL ES 3 context
    std::span<const DeviceClass> packs;   // the classes the build ships shaders for
    const DriverList* list = nullptr;
    DeviceClass failed = DeviceClass::None;  // the class of an unfinished start or a failed program the guard found for this driver
    std::string failed_reason;               // the failed program's sentence; empty for a start that died
    FactsProbe vulkan_level = FactsProbe::Full, gles_level = FactsProbe::Full;  // the level each API's facts probe ran at; None: not asked
    std::vector<std::string> probe_notes;    // the facts probes' lines, first in the notes
};
struct Selection {
    DeviceClass cls = DeviceClass::None;
    std::vector<std::string> off;   // capabilities the list turns off
    std::vector<std::string> notes; // why: the probes, the list's rows, the guard, each class passed over and what it lacked
    bool probe_stepped = false;     // an API ran minimal or was not asked
};
[[nodiscard]] Selection select_device_class(const SelectionInput& in);
// The text of the dialog a device without a class shows: the table's sentence, then why each class was passed over.
[[nodiscard]] std::string no_class_message(const Selection& s);

// The start guard (manual 08, "Start guard"): a file in the player's data folder that outlives a start which died before its first frame.
struct GuardRecord {
    DeviceClass cls = DeviceClass::None;
    std::string driver;  // the driver's identity: vendor, device name and driver version
    std::string engine;
    std::string reason;  // empty for a start that never presented a frame, else what failed
};
[[nodiscard]] std::string driver_identity(const DeviceFacts& facts);
[[nodiscard]] std::string guard_text(const GuardRecord& r);
[[nodiscard]] bool parse_guard(std::string_view text, GuardRecord& out) noexcept;
// The class a start takes after a guard file names `failed`: one step down, Vulkan to gl32, then gl31 and gl30; None below gl30.
[[nodiscard]] DeviceClass step_down(DeviceClass failed) noexcept;
inline constexpr std::string_view kGuardFileName = "graphics-start.json", kGuardFailedFileName = "graphics-failed.json";
// Writes the guard file into `directory` before a device of `r.cls` is made; false when it cannot be written.
[[nodiscard]] bool write_guard(std::string_view directory, const GuardRecord& r);
// The guard file of an earlier start that never presented a frame; false when there is none or it does not read.
[[nodiscard]] bool read_guard(std::string_view directory, GuardRecord& out);
// Removes the guard file after the first presented frame.
void clear_guard(std::string_view directory);
// Adds the record of `r.driver` to graphics-failed.json or replaces it: one record per driver, at most four, newest last; records of another
// engine version than `r.engine` are dropped. False when the file cannot be written.
[[nodiscard]] bool write_failed_class(std::string_view directory, const GuardRecord& r);
// The class an unfinished start or a failed program failed with on this driver and engine version, None when none did; its reason into `reason`.
// A guard file found is moved into graphics-failed.json, which keeps the step down for the driver until the engine version changes.
[[nodiscard]] DeviceClass guarded_failure(std::string_view directory, std::string_view driver, std::string_view engine, std::string* reason = nullptr);

[[nodiscard]] std::string_view facts_probe_name(FactsProbe p) noexcept;  // "full", "minimal", "none"
inline constexpr std::uint32_t kProbeHealthyStarts = 10;

// A facts probe that is running (graphics-probe.json) or that died (a record of graphics-failed.json), keyed by API.
struct ProbeRecord {
    GraphicsChoice api = GraphicsChoice::Gles;  // Vulkan or Gles; Auto is refused by every function below
    FactsProbe level = FactsProbe::Full;        // the mark: the level that runs; the record: the level the next start runs (Minimal or None)
    bool retry = false;                         // the mark: the one full probe after the healthy starts; the record: that probe died too
    std::uint32_t healthy = 0;                  // the record: starts at Minimal that reached their first frame, at most kProbeHealthyStarts
    std::string engine, os;                     // core::version_string() and ro.build.fingerprint (at most 160 bytes; empty off Android)
    std::string device, hardware;               // "brand product model" (at most 128 bytes) and ro.hardware.egl or ro.hardware.vulkan (at most 64)
    bool fresh = false;                         // not stored: probe_level made this record from a mark in this start
};
// The identity fields of this device for `api`; empty strings off Android.
[[nodiscard]] ProbeRecord probe_identity(GraphicsChoice api, std::string_view engine);
// The non-empty parts joined by one space, cut to 128 bytes at a UTF-8 boundary.
[[nodiscard]] std::string probe_device_text(std::string_view brand, std::string_view product, std::string_view model);
inline constexpr std::string_view kProbeFileName = "graphics-probe.json";
[[nodiscard]] bool write_probe_mark(std::string_view directory, const ProbeRecord& r);
// The level for `id.api`; a mark found goes first into its own API's record, `credited` (fresh when made), false `stored` if unwritten.
// `found` is the API's record when there is one. Full for an empty directory and for Auto (manual 08, "Start guard").
[[nodiscard]] FactsProbe probe_level(std::string_view directory, const ProbeRecord& id, ProbeRecord* found = nullptr, bool* stored = nullptr, ProbeRecord* credited = nullptr);
// The probe of `id.api` returned: the mark goes; after a full probe the API's record goes too. False when the mark could not be removed.
[[nodiscard]] bool probe_returned(std::string_view directory, const ProbeRecord& id, FactsProbe level);
// A start at Minimal reached its first frame: its record counts one healthy start. False when the file did not write.
[[nodiscard]] bool note_healthy_start(std::string_view directory, const ProbeRecord& id);
// The level every later create_device of the process runs its GL device at: the player's start after a minimal probe.
void set_process_facts_probe(FactsProbe level);
[[nodiscard]] FactsProbe process_facts_probe() noexcept;

// An Android start's choice with its probes (manual 08, "Selection at start"): GL before the selection where the guard steps a Vulkan
// class down, else only where no Vulkan class is taken; `named` (--device-class) takes that class alone without the guard.
struct StartQuery {
    GraphicsChoice choice = GraphicsChoice::Auto;
    GraphicsPacks packs;
    DeviceClass named = DeviceClass::None;
    const DriverList* list = nullptr;
    std::function<bool(DeviceFacts&, FactsProbe)> vulkan_facts, gles_facts;
    std::function<DeviceClass(const std::string& driver, std::string& reason)> guarded;  // the guard's failed class and its reason for a driver identity
    // The facts probes' marks (manual 08, "Start guard"); each may be empty, none is called for a named class.
    std::function<FactsProbe(GraphicsChoice api, ProbeRecord& found)> probe_level;
    std::function<void(GraphicsChoice api, FactsProbe level, bool retry)> probe_begins;
    std::function<void(GraphicsChoice api, FactsProbe level)> probe_ended;
};
struct StartChoice {
    Selection selection;
    std::string driver;           // the identity of the driver of the class taken, for the guard file
    bool vulkan_probed = false, gles_probed = false;  // the facts callback was called
    FactsProbe vulkan_level = FactsProbe::Full, gles_level = FactsProbe::Full;
    bool vulkan_fresh = false, gles_fresh = false;   // the record was made from a mark in this start
    bool vulkan_retry = false, gles_retry = false;   // this start asked in full again
    std::string error;            // a refusal before any probe: a named class the build ships no shaders for
    std::string failed_reason;    // the guard's record was a failed program: its sentence
};
[[nodiscard]] StartChoice choose_start_class(const StartQuery& q);

}  // namespace jage::rhi

JAGE_FP_STRICT_END
