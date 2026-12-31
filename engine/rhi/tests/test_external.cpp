// The external-backend plug-in point: registration, selection by name and as native backend, shader code, references.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "forwarding_device.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace r = jage::rhi;
namespace p = jage::platform;

namespace {
std::atomic<int> g_created{0};
std::unique_ptr<r::Device> counting_factory(const r::DeviceDesc& desc) {
    ++g_created;
    return r::testing::create_forwarding_null_device(desc);
}
bool listed(r::Backend b) {
    const std::vector<r::Backend> all = r::available_backends();
    return std::find(all.begin(), all.end(), b) != all.end();
}
}  // namespace

JAGE_TEST(external, registers_selects_by_name_and_as_native) {
    r::unregister_external_backend();
    const r::Backend platform_native = r::native_backend();
    JAGE_CHECK(platform_native != r::Backend::External);
    JAGE_CHECK(!r::has_external_backend() && !listed(r::Backend::External));
    r::Backend parsed = r::Backend::Null;
    JAGE_CHECK(!r::parse_backend("fake", parsed));
    JAGE_CHECK(r::backend_name(r::Backend::External) == "external");

    r::register_external_backend(r::ExternalBackendDesc{"fake", &counting_factory, false});
    JAGE_CHECK(r::has_external_backend() && listed(r::Backend::External));
    JAGE_CHECK(r::backend_name(r::Backend::External) == "fake");
    JAGE_CHECK(r::reference_suffix(r::Backend::External) == ".fake");
    JAGE_CHECK(r::parse_backend("fake", parsed) && parsed == r::Backend::External);
    JAGE_CHECK(r::parse_backend("metal", parsed) && parsed == r::Backend::Metal);
    JAGE_CHECK(r::native_backend() == platform_native);  // not native: the platform's own backend stays the default

    r::DeviceDesc dd;
    dd.backend = r::Backend::External;
    dd.prefer_native = false;
    const int before = g_created.load();
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr && g_created.load() == before + 1);
    if (dev != nullptr) {
        JAGE_CHECK(dev->capabilities().backend == r::Backend::External && dev->capabilities().shader_code == r::ShaderCode::Glsl);
        JAGE_CHECK(r::shader_target(*dev) == jage::shaders::Target::Glsl);
    }

    // a native external backend is what a console build registers: prefer_native picks it
    r::register_external_backend(r::ExternalBackendDesc{"fake-native", &counting_factory, true});
    JAGE_CHECK(r::native_backend() == r::Backend::External && r::backend_name(r::Backend::External) == "fake-native" && r::reference_suffix(r::Backend::External) == ".fake-native");
    const bool hidden = r::native_devices_hidden();
    if (hidden) JAGE_CHECK(p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));
    std::unique_ptr<r::Device> native = r::create_device(r::DeviceDesc{});
    if (hidden) JAGE_CHECK(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
    JAGE_CHECK(native != nullptr && native->capabilities().backend == r::Backend::External);

    // explicit reference_suffix overrides the default ".<name>" (leading dot normalised)
    r::register_external_backend(r::ExternalBackendDesc{"fake-native", &counting_factory, true, ".fake-custom"});
    JAGE_CHECK(r::reference_suffix(r::Backend::External) == ".fake-custom");
    r::register_external_backend(r::ExternalBackendDesc{"fake-native", &counting_factory, true, "fake-alt"});
    JAGE_CHECK(r::reference_suffix(r::Backend::External) == ".fake-alt");
    for (const char* bad : {".metal", ".d3d12", ".vulkan", ".gles", ".null", ".", "../escape", "a/b"}) {
        jage::core::ThreadErrorScope bad_errors;
        r::register_external_backend(r::ExternalBackendDesc{"fake-native", &counting_factory, true, bad});
        JAGE_CHECK(bad_errors.errors() == 1 && r::reference_suffix(r::Backend::External) == ".fake-native");
    }
    {
        jage::core::ThreadErrorScope bad_name_errors;
        r::register_external_backend(r::ExternalBackendDesc{"metal", &counting_factory, false});
        JAGE_CHECK(bad_name_errors.errors() == 1 && r::reference_suffix(r::Backend::External).empty());
    }
    {
        jage::core::ThreadErrorScope ok_override;
        r::register_external_backend(r::ExternalBackendDesc{"metal", &counting_factory, false, ".fake-safe"});
        JAGE_CHECK(ok_override.errors() == 0 && r::reference_suffix(r::Backend::External) == ".fake-safe");
    }
    r::register_external_backend(r::ExternalBackendDesc{"fake-empty", nullptr, false});
    JAGE_CHECK(r::reference_suffix(r::Backend::External).empty());

    // unregistered: asking for it by kind is an error, the platform's native backend is back
    r::unregister_external_backend();
    JAGE_CHECK(r::native_backend() == platform_native && !listed(r::Backend::External) && r::reference_suffix(r::Backend::External).empty());
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    JAGE_CHECK(r::create_device(dd) == nullptr);
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
}

JAGE_TEST(external, shader_code_maps_to_the_pipeline_target) {
    JAGE_CHECK(r::shader_target(r::ShaderCode::Spirv) == jage::shaders::Target::Spirv);
    JAGE_CHECK(r::shader_target(r::ShaderCode::Metal) == jage::shaders::Target::Metal);
    JAGE_CHECK(r::shader_target(r::ShaderCode::Dxil) == jage::shaders::Target::Dxil);
    JAGE_CHECK(r::shader_target(r::ShaderCode::Glsl) == jage::shaders::Target::Glsl);
    JAGE_CHECK(r::shader_target(r::ShaderCode::Hlsl) == jage::shaders::Target::Hlsl);
    JAGE_CHECK(r::shader_target(r::ShaderCode::Wgsl) == jage::shaders::Target::Wgsl);
    JAGE_CHECK(r::shader_target(r::ShaderCode::GlslEs) == jage::shaders::Target::GlslEs);
    JAGE_CHECK(r::reference_suffix(r::Backend::Metal).empty());
    JAGE_CHECK(r::reference_suffix(r::Backend::D3D12) == ".d3d12");
    JAGE_CHECK(r::reference_suffix(r::Backend::Vulkan) == ".vulkan");
    JAGE_CHECK(r::reference_suffix(r::Backend::Null).empty() && r::reference_suffix(r::Backend::External).empty());
    r::DeviceDesc null_desc;
    null_desc.backend = r::Backend::Null;
    null_desc.prefer_native = false;
    std::unique_ptr<r::Device> null = r::create_device(null_desc);
    JAGE_CHECK(null != nullptr && null->capabilities().shader_code == r::ShaderCode::Spirv);
    std::unique_ptr<r::Device> native = r::create_device(r::DeviceDesc{});
    if (native != nullptr && native->capabilities().backend == r::Backend::Metal) JAGE_CHECK(native->capabilities().shader_code == r::ShaderCode::Metal);
    if (native != nullptr && native->capabilities().backend == r::Backend::D3D12) JAGE_CHECK(native->capabilities().shader_code == r::ShaderCode::Dxil);
}

// Clear case against the stored image; raster shaders compile for the GLSL the fake reports (low profile).
JAGE_TEST(external, reference_cases_run_through_a_registered_backend) {
    r::register_external_backend(r::ExternalBackendDesc{"fake", &counting_factory, false});
    struct Unregister { ~Unregister() { r::unregister_external_backend(); } } unregister;
    r::DeviceDesc dd;
    dd.backend = r::Backend::External;
    dd.prefer_native = false;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_RHI_REFERENCE_DIR", dir));
    std::vector<std::uint8_t> out, ref;
    std::string error;
    JAGE_CHECK(r::render_reference(*dev, r::reference_cases()[0], out, error));
    JAGE_CHECK(jage::test::read_reference(p::join(dir, "clear.rgba"), ref));
    JAGE_CHECK(r::compare_reference(out, ref, 1) == 0);

    const std::string rhi_lib = p::join(jage::shaders::engine_library_path(), "rhi");
    for (const auto& [file, entry, stage] : {std::tuple{"flat.slang", "vsMain", jage::shaders::Stage::Vertex}, std::tuple{"textured.slang", "fsMain", jage::shaders::Stage::Fragment}}) {
        jage::shaders::CompileRequest req;
        req.source_path = p::join(rhi_lib, file);
        req.search_paths.push_back(rhi_lib);
        req.entry = entry;
        req.stage = stage;
        req.target = r::shader_target(*dev);
        req.profile = "low";
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        if (!res.ok) std::printf("    %s: %s\n", file, res.diagnostics.c_str());
        JAGE_CHECK(res.ok && std::string(res.code.begin(), res.code.end()).starts_with("#version"));
    }
}

namespace {
// An external backend that keeps the default clear_at_creation and notes the GPU waits it is asked for.
class DefaultClearDevice final : public r::testing::ForwardingDevice {
public:
    using ForwardingDevice::ForwardingDevice;
    bool clear_at_creation(r::TextureHandle t, r::ResourceState after) override { return Device::clear_at_creation(t, after); }
    void queue_wait(r::QueueType waiting, r::QueueType signaling, std::uint64_t value) override {
        waits.emplace_back(waiting, signaling, value);
        ForwardingDevice::queue_wait(waiting, signaling, value);
    }
    std::vector<std::tuple<r::QueueType, r::QueueType, std::uint64_t>> waits;
};
}  // namespace

// The default clear_at_creation submits a list of its own and makes the next compute and copy submits wait for its value.
JAGE_TEST(external, the_default_clear_at_creation_orders_the_other_queues_after_it) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> inner = r::create_device(dd);
    JAGE_CHECK(inner != nullptr);
    if (inner == nullptr) return;
    DefaultClearDevice d(std::move(inner), "default-clear");
    r::TextureDesc td;
    td.width = td.height = 8;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    td.name = "default-clear";
    const r::TextureHandle t = d.create_texture(td, {});
    const std::uint64_t before = d.completed_value(r::QueueType::Graphics);
    const bool taken = d.clear_at_creation(t, r::ResourceState::ShaderRead);
    const std::uint64_t value = d.completed_value(r::QueueType::Graphics);
    const auto waited = [&](r::QueueType q) { return std::find(d.waits.begin(), d.waits.end(), std::make_tuple(q, r::QueueType::Graphics, value)) != d.waits.end(); };
    std::printf("    the default clear: graphics value %llu to %llu, %zu waits, compute %s, copy %s\n", static_cast<unsigned long long>(before), static_cast<unsigned long long>(value), d.waits.size(),
                waited(r::QueueType::Compute) ? "waits" : "does not wait", waited(r::QueueType::Copy) ? "waits" : "does not wait");
    JAGE_CHECK(taken && value == before + 1 && d.waits.size() == 2 && waited(r::QueueType::Compute) && waited(r::QueueType::Copy));
    d.destroy(t);
}

// JAGE_RHI_NO_NATIVE_DEVICE=1 hides a natively registered external backend like Metal, D3D12 and Vulkan, while leaving a non-native one explicit.
JAGE_TEST(external, no_native_device_hides_a_native_external_backend) {
    std::string before_env;
    const bool had_env = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", before_env);
    struct Restore {
        bool had;
        std::string val;
        ~Restore() {
            r::unregister_external_backend();
            if (had) (void)p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", val);
            else (void)p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE");
        }
    } restore{had_env, before_env};

    r::register_external_backend(r::ExternalBackendDesc{"fake-native", &counting_factory, true});
    JAGE_CHECK(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
    JAGE_CHECK(r::native_devices_hidden());
    JAGE_CHECK(r::native_backend() == r::Backend::External);
    JAGE_CHECK(!jage::test::graphics_device_declared());
    JAGE_CHECK(!jage::test::has_native_backend());
    JAGE_CHECK(!jage::test::has_native_backend(r::Backend::External));
    JAGE_CHECK(!jage::test::require_native_backend("native external switch check"));
    JAGE_CHECK(jage::test::create_native_device(r::DeviceDesc{}, "native external switch check") == nullptr);
    JAGE_CHECK(!listed(r::Backend::External));
    const std::string msg = r::no_native_device_message();
    JAGE_CHECK(msg.find("fake-native") != std::string::npos && msg.find("JAGE_RHI_NO_NATIVE_DEVICE=1") != std::string::npos);

    const int created_before = g_created.load();
    const std::unique_ptr<r::Device> picked = r::create_device(r::DeviceDesc{});
    JAGE_CHECK(picked != nullptr && picked->capabilities().backend == r::Backend::Null && g_created.load() == created_before);
    {
        jage::core::ThreadErrorScope errors;
        r::DeviceDesc named;
        named.backend = r::Backend::External;
        named.prefer_native = false;
        JAGE_CHECK(r::create_device(named) == nullptr && g_created.load() == created_before);
        JAGE_CHECK(errors.errors() == 1 && errors.first_error().find("JAGE_RHI_NO_NATIVE_DEVICE=1") != std::string_view::npos);
    }

    // a non-native external backend is explicit-only and stays requestable while native devices are hidden
    r::register_external_backend(r::ExternalBackendDesc{"fake-explicit", &counting_factory, false});
    JAGE_CHECK(listed(r::Backend::External));
    const std::unique_ptr<r::Device> native_pick = r::create_device(r::DeviceDesc{});
    JAGE_CHECK(native_pick != nullptr && native_pick->capabilities().backend == r::Backend::Null);
    r::DeviceDesc named;
    named.backend = r::Backend::External;
    named.prefer_native = false;
    const std::unique_ptr<r::Device> explicit_dev = r::create_device(named);
    JAGE_CHECK(explicit_dev != nullptr && explicit_dev->capabilities().backend == r::Backend::External && g_created.load() == created_before + 1);
}
