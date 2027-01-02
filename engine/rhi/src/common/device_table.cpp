// What real devices answered, as data (manual 08, "Device tables").
#include "jage/rhi/device_table.hpp"

#include <algorithm>
#include <utility>

#include "jage/core/json_members.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/shader_code.hpp"

namespace jage::rhi {
namespace {

using core::json::Value;

constexpr std::string_view kTablesFormat = "jage-device-tables";
constexpr int kTablesVersion = 1;

// Reports: no program depends on it. Decides: another value may ask for other programs.
enum class Role : std::uint8_t { Reports, Decides };
struct Flag {
    std::string_view name;
    bool Capabilities::*member;
    Role role;
};
constexpr Flag kFlags[] = {
    {"storage_buffers_graphics", &Capabilities::storage_buffers_graphics, Role::Decides},
    {"compute_buffers", &Capabilities::compute_buffers, Role::Decides},
    {"indirect_draws", &Capabilities::indirect_draws, Role::Decides},
    {"base_instance", &Capabilities::base_instance, Role::Decides},
    {"hdr_targets", &Capabilities::hdr_targets, Role::Decides},
    {"vertex_capture", &Capabilities::vertex_capture, Role::Decides},
    {"texture_gather", &Capabilities::texture_gather, Role::Decides},
    {"independent_blend", &Capabilities::independent_blend, Role::Decides},
    {"program_binaries", &Capabilities::program_binaries, Role::Reports},
    {"link_worker", &Capabilities::link_worker, Role::Reports},
    {"unified_memory", &Capabilities::unified_memory, Role::Reports},
    {"bindless", &Capabilities::bindless, Role::Decides},
    {"timestamps", &Capabilities::timestamps, Role::Reports},
    {"frame_gpu_span", &Capabilities::frame_gpu_span, Role::Reports},
    {"transient_attachments", &Capabilities::transient_attachments, Role::Reports},
    {"async_copy", &Capabilities::async_copy, Role::Reports},
    {"copy_whole_mips", &Capabilities::copy_whole_mips, Role::Reports},
    {"async_compute", &Capabilities::async_compute, Role::Reports},
    {"mesh_shaders", &Capabilities::mesh_shaders, Role::Decides},
    {"raytracing", &Capabilities::raytracing, Role::Decides},
    {"shader_barycentrics", &Capabilities::shader_barycentrics, Role::Decides},
    {"software", &Capabilities::software, Role::Decides},
    {"sampler_lod_bias", &Capabilities::sampler_lod_bias, Role::Decides},
    {"storage_textures", &Capabilities::storage_textures, Role::Decides},
    {"depth_resolve_min", &Capabilities::depth_resolve_min, Role::Decides},
    {"depth_resolve_farthest", &Capabilities::depth_resolve_farthest, Role::Decides},
    {"wireframe_fill", &Capabilities::wireframe_fill, Role::Decides},
    {"fragment_storage_textures", &Capabilities::fragment_storage_textures, Role::Decides},
    {"compute", &Capabilities::compute, Role::Decides},
    {"draw_count", &Capabilities::draw_count, Role::Decides},
    {"device_scope_atomics", &Capabilities::device_scope_atomics, Role::Decides},
    {"non_uniform_textures", &Capabilities::non_uniform_textures, Role::Decides},
};
struct Limit {
    std::string_view name;
    std::uint32_t Capabilities::*small;
    std::uint64_t Capabilities::*large;
    Role role;
};
constexpr Limit kLimits[] = {
    {"copy_queue_family", &Capabilities::copy_queue_family, nullptr, Role::Reports},
    {"table_textures", &Capabilities::table_textures, nullptr, Role::Decides},
    {"table_global", &Capabilities::table_global, nullptr, Role::Decides},
    {"vendor_id", &Capabilities::vendor_id, nullptr, Role::Reports},
    {"device_id", &Capabilities::device_id, nullptr, Role::Reports},
    {"device_memory", nullptr, &Capabilities::device_memory, Role::Reports},
    {"max_texture_size", &Capabilities::max_texture_size, nullptr, Role::Decides},
    {"max_texture_layers", &Capabilities::max_texture_layers, nullptr, Role::Decides},
    {"sample_counts", &Capabilities::sample_counts, nullptr, Role::Decides},
    {"storage_offset_alignment", nullptr, &Capabilities::storage_offset_alignment, Role::Reports},
    {"max_storage_range", nullptr, &Capabilities::max_storage_range, Role::Decides},
    {"max_compute_invocations", &Capabilities::max_compute_invocations, nullptr, Role::Decides},
    {"max_compute_shared_bytes", &Capabilities::max_compute_shared_bytes, nullptr, Role::Decides},
    {"max_compute_storage_blocks", &Capabilities::max_compute_storage_blocks, nullptr, Role::Decides},
    {"max_compute_image_uniforms", &Capabilities::max_compute_image_uniforms, nullptr, Role::Decides},
};
std::uint64_t limit_of(const Capabilities& c, const Limit& l) noexcept { return l.small != nullptr ? c.*l.small : c.*l.large; }

struct UsageName {
    std::uint32_t bit;
    std::uint32_t asked;  // the bit and what supports_format demands with it
    std::string_view name, phrase;
};
constexpr UsageName kUsages[] = {
    {TextureUsage::Sampled, TextureUsage::Sampled, "sampled", "sampled"},
    {TextureUsage::SampledLinear, TextureUsage::Sampled | TextureUsage::SampledLinear, "filtered", "sampled with a filter"},
    {TextureUsage::Storage, TextureUsage::Storage, "storage", "written by shaders"},
    {TextureUsage::StorageRead, TextureUsage::Storage | TextureUsage::StorageRead, "storage-read", "read and written by shaders"},
    {TextureUsage::RenderTarget, TextureUsage::RenderTarget, "target", "a colour target"},
    {TextureUsage::DepthStencil, TextureUsage::DepthStencil, "depth", "a depth target"},
};

bool parse_binding(std::string_view text, BindingModel& out) noexcept {
    for (const BindingModel b : {BindingModel::Heap, BindingModel::BoundedTables, BindingModel::TextureSlots})
        if (binding_model_name(b) == text) { out = b; return true; }
    return false;
}

}  // namespace

DeviceTable device_table(const Device& device, std::string_view date) {
    DeviceTable t;
    t.date = std::string(date);
    t.capabilities = device.capabilities();
    for (std::size_t i = 1; i < t.usages.size(); ++i)
        for (const UsageName& u : kUsages)
            if (device.supports_format(static_cast<Format>(i), u.asked)) t.usages[i] |= u.bit;
    return t;
}

Value device_table_json(const DeviceTable& t) {
    const Capabilities& c = t.capabilities;
    core::json::Object caps;
    caps.emplace_back("device_class", Value(device_class_name(c.device_class)));
    caps.emplace_back("binding", Value(binding_model_name(c.binding)));
    for (const Flag& f : kFlags) {
        if (!t.copy_report && (f.member == &Capabilities::async_copy || f.member == &Capabilities::copy_whole_mips)) continue;
        caps.emplace_back(std::string(f.name), Value(c.*f.member));
    }
    for (const Limit& l : kLimits) {
        if (l.small == &Capabilities::copy_queue_family && c.copy_queue_family == ~0u) continue;
        caps.emplace_back(std::string(l.name), Value(limit_of(c, l)));
    }
    core::json::Object formats;
    for (std::size_t i = 1; i < t.usages.size(); ++i) {
        std::string names;
        for (const UsageName& u : kUsages)
            if ((t.usages[i] & u.bit) != 0) names += (names.empty() ? "" : " ") + std::string(u.name);
        if (!names.empty()) formats.emplace_back(std::string(format_name(static_cast<Format>(i))), Value(std::move(names)));
    }
    return Value(core::json::Object{{"device", Value(c.device_name)}, {"date", Value(t.date)}, {"driver", Value(c.driver_version)}, {"backend", Value(backend_name(c.backend))},
                                    {"shader_code", Value(shaders::target_name(shader_target(c.shader_code)))}, {"capabilities", Value(std::move(caps))}, {"formats", Value(std::move(formats))}});
}

bool read_device_table(const Value& v, DeviceTable& out, std::string& error) {
    namespace json = core::json;
    DeviceTable t;
    Capabilities& c = t.capabilities;
    std::string backend, code;
    if (!json::object_at(v, "a device table", error) || !json::string_member(v, "device", "a device table", c.device_name, error)) return false;
    const std::string where = "the table of " + c.device_name;
    if (!json::string_member(v, "date", where, t.date, error) || !json::string_member(v, "driver", where, c.driver_version, error) || !json::string_member(v, "backend", where, backend, error) ||
        !json::string_member(v, "shader_code", where, code, error)) return false;
    if (!parse_backend(backend, c.backend)) { error = where + " names no backend: " + backend; return false; }
    shaders::Target target{};
    if (!shaders::parse_target(code, target)) { error = where + " names no shader code: " + code; return false; }
    c.shader_code = shaders::target_info(target).code;
    const Value* const caps = v.find("capabilities");
    if (caps == nullptr || !json::object_at(*caps, where + ", capabilities,", error)) { if (caps == nullptr) error = where + " has no capabilities"; return false; }
    t.copy_report = caps->find("async_copy") != nullptr;
    c.async_copy = c.backend == Backend::Metal || c.backend == Backend::D3D12;
    for (const auto& [name, value] : caps->as_object()) {
        const std::string at = where + ", " + name + ",";
        if (name == "device_class") {
            if (!parse_device_class(value.as_string(), c.device_class)) { error = at + " is no class"; return false; }
            continue;
        }
        if (name == "binding") {
            if (!parse_binding(value.as_string(), c.binding)) { error = at + " is no binding model"; return false; }
            continue;
        }
        const Flag* const flag = std::find_if(std::begin(kFlags), std::end(kFlags), [&](const Flag& f) { return f.name == name; });
        if (flag != std::end(kFlags)) {
            if (value.type() != json::Type::Bool) { error = at + " is neither true nor false"; return false; }
            c.*flag->member = value.as_bool();
            continue;
        }
        const Limit* const limit = std::find_if(std::begin(kLimits), std::end(kLimits), [&](const Limit& l) { return l.name == name; });
        if (limit == std::end(kLimits)) { error = at + " is no capability"; return false; }
        if (value.type() != json::Type::Int || value.as_int() < 0 || (limit->small != nullptr && value.as_int() > 0xFFFFFFFFll)) { error = at + " is out of range"; return false; }
        if (limit->small != nullptr) c.*limit->small = static_cast<std::uint32_t>(value.as_int());
        else c.*limit->large = static_cast<std::uint64_t>(value.as_int());
    }
    const Value* const formats = v.find("formats");
    if (formats == nullptr || !json::object_at(*formats, where + ", formats,", error)) { if (formats == nullptr) error = where + " has no formats"; return false; }
    for (const auto& [name, usages] : formats->as_object()) {
        std::size_t i = 1;
        while (i < t.usages.size() && format_name(static_cast<Format>(i)) != name) ++i;
        if (i == t.usages.size()) { error = where + " names no format: " + name; return false; }
        const std::string text = usages.as_string();
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find(' ', at), text.size());
            const std::string_view named = std::string_view(text).substr(at, end - at);
            const UsageName* const usage = std::find_if(std::begin(kUsages), std::end(kUsages), [&](const UsageName& n) { return n.name == named; });
            if (usage == std::end(kUsages)) { error = where + ", " + name + ", names no usage: " + std::string(named); return false; }
            t.usages[i] |= usage->bit;
            at = end + 1;
        }
    }
    out = std::move(t);
    return true;
}

bool parse_device_tables(std::string_view text, std::vector<DeviceTable>& out, std::string& error) {
    namespace json = core::json;
    out.clear();
    Value v;
    json::ParseError perr;
    if (!json::parse(text, v, perr) || v.type() != json::Type::Object) { error = "the device tables are no JSON object"; return false; }
    std::int64_t version = 0;
    const Value* tables = nullptr;
    if (json::string_or_empty(v, "format") != kTablesFormat || !json::int_member(v, "version", "the device tables", version, error) || version != kTablesVersion) {
        if (error.empty()) error = "the device tables are not of format " + std::string(kTablesFormat) + " " + std::to_string(kTablesVersion);
        return false;
    }
    if (!json::array_member(v, "tables", "the device tables", tables, error)) return false;
    for (const Value& t : tables->as_array())
        if (!read_device_table(t, out.emplace_back(), error)) { out.clear(); return false; }
    return true;
}

std::string device_tables_text(std::span<const DeviceTable> tables) {
    core::json::Array list;
    for (const DeviceTable& t : tables) list.push_back(device_table_json(t));
    return core::json::write(Value(core::json::Object{{"format", Value(kTablesFormat)}, {"version", Value(kTablesVersion)}, {"tables", Value(std::move(list))}}));
}

bool engine_device_tables(ShaderCode code, std::vector<DeviceTable>& out, std::string& error) {
    if (!parse_device_tables(engine_device_tables_text(), out, error)) return false;
    std::erase_if(out, [&](const DeviceTable& t) { return t.capabilities.shader_code != code; });
    return true;
}

bool census_device_table(std::string_view source, DeviceTable& out, std::string& error) {
    const auto* target = shaders::target_for_graphics(backend_name(native_backend()));
    if (!target) { error = "this system has no graphics backend with shaders"; return false; }
    std::vector<DeviceTable> tables;
    if (!engine_device_tables(target->code, tables, error)) return false;
    std::string held;
    for (auto& table : tables) {
        const auto& name = table.capabilities.device_name;
        if (name == source) { out = std::move(table); return true; }
        held += (held.empty() ? "" : ", ") + name;
    }
    if (!source.ends_with(".json")) {
        error = "the engine has no table of a device " + std::string(source) + " for this system" + (held.empty() ? "" : ", it has " + held) + ". Or give a .json file from jage rhi-info --table";
        return false;
    }
    const std::string file(source);
    std::string text;
    if (!platform::read_text(file, text)) { error = "cannot read device table " + file; return false; }
    if (!parse_device_tables(text, tables, error)) { error = file + ": " + error; return false; }
    std::erase_if(tables, [&](const DeviceTable& t) { return t.capabilities.shader_code != target->code; });
    if (tables.size() != 1) {
        error = file + ": keep exactly one table for " + std::string(shaders::target_name(shader_target(target->code))) + ", found " + std::to_string(tables.size());
        return false;
    }
    if (tables.front().capabilities.backend != native_backend()) {
        error = file + ": the table must use the " + std::string(backend_name(native_backend())) + " backend";
        return false;
    }
    out = std::move(tables.front());
    return true;
}

std::vector<std::string> table_differences(const DeviceTable& table, const DeviceTable& device) {
    std::vector<std::string> out;
    const Capabilities& t = table.capabilities;
    const Capabilities& d = device.capabilities;
    if (t.binding != d.binding) out.push_back("binding " + std::string(binding_model_name(d.binding)));
    for (const Flag& f : kFlags)
        if (f.role == Role::Decides && t.*f.member != d.*f.member) out.push_back((d.*f.member ? "with " : "without ") + std::string(f.name));
    for (const Limit& l : kLimits) {
        if (l.role != Role::Decides) continue;
        const std::uint64_t has = limit_of(d, l), wants = limit_of(t, l);
        if (l.name == "sample_counts" ? (has & wants) != wants : has < wants) out.push_back(std::string(l.name) + " " + std::to_string(has) + " instead of " + std::to_string(wants));
    }
    for (std::size_t i = 1; i < table.usages.size(); ++i)
        for (const UsageName& u : kUsages)
            if (((table.usages[i] ^ device.usages[i]) & u.bit) != 0)
                out.push_back(std::string(format_name(static_cast<Format>(i))) + ((device.usages[i] & u.bit) != 0 ? " " : " not ") + std::string(u.phrase));
    return out;
}

TableMatch closest_table(std::span<const DeviceTable> tables, const DeviceTable& device) {
    TableMatch best;
    for (const DeviceTable& t : tables) {
        if (t.capabilities.shader_code != device.capabilities.shader_code) continue;
        std::vector<std::string> d = table_differences(t, device);
        if (best.device.empty() || d.size() < best.differences.size()) best = TableMatch{t.capabilities.device_name, std::move(d)};
    }
    return best;
}

}  // namespace jage::rhi
