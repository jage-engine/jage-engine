#include <algorithm>
// Checks the JAGE_PLATFORM_DIR=external_fixture build: modes explicit, lacks, record, record2, read (rhi.external_platform).
#include <csignal>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#if defined(JAGE_EXTERNAL_FIXTURE_JOLT)
#include <Jolt/Jolt.h>
#include <Jolt/Core/Mutex.h>
#include <Jolt/Core/Semaphore.h>
#if !defined(JPH_PLATFORM_BLUE) || !defined(JAGE_FIXTURE_JOLT_HOOK)
#error "Jolt was not given the fixture's platform hook"
#endif
#endif

#include "jage/platform/entry.hpp"
#include "common/external_faults.hpp"
#include "forwarding_device.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/timing.hpp"
#include "jage/core/version.hpp"
#include "jage/persist/updater.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/termination.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"

namespace r = jage::rhi;
namespace p = jage::platform;
namespace sh = jage::shaders;

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
jage::platform::CapabilityInfo explicit_query(jage::platform::Capability) { return {false, "explicit", "explicit adapter"}; }
sh::CompileRequest request(const std::string& file, const char* entry, sh::Stage stage, const std::string& extra_search = {}) {
    sh::CompileRequest req;
    req.source_path = file;
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    if (!extra_search.empty()) req.search_paths.push_back(extra_search);
    req.entry = entry;
    req.stage = stage;
    req.target = sh::Target::Glsl;
    req.profile = "low";
    return req;
}
std::size_t lines(const std::string& text) { std::size_t n = 0; for (char c : text) n += c == '\n' ? 1u : 0u; return n; }

// What the fixture's C library lacks reads back as not available, and Jolt runs on the platform's own hook.
int check_lacks(const std::string& dir) {
    check(!p::termination_signals_available(), "the platform reports its C signals as not available");
    const std::uint32_t before = p::termination_count();
    p::install_termination_handler();
    using Handler = void (*)(int);
    const Handler term = std::signal(SIGTERM, SIG_DFL);
    p::request_termination();
    p::restore_termination_handler();
    check(term == SIG_DFL && p::termination_count() == before + 1, "an install takes no signal handler, a request still counts");
    namespace c = jage::core;
    c::CalmWait none;
    check(!c::load_average_available() && c::load_average_1min() < 0 && c::load_average_1min_at_hand() < 0 && c::load_now() < 0 &&
              c::calm_wait_text(c::machine_timing(), none).ends_with("load not available"),
          "the platform reports its load average as not available");
    c::TimingEnvironment injected = c::machine_timing();
    injected.load_available = true;
    check(c::calm_wait_text(injected, none).ends_with("load unknown"), "an injected environment's load line follows that environment, not the machine");
    const std::string pipe = p::join(dir, "pipe");
    check(p::create_directories(dir) && !p::fifos_available() && !p::make_fifo(pipe) && !p::exists(pipe), "the platform reports named pipes as not available and makes none");
    bool reported = false, volumes_reported = false;
    for (const std::string& line : p::platform_report()) {
        reported = reported || line == "c-library signals not available, load-average not available, fifos not available";
        volumes_reported = volumes_reported || line == "named-volumes yes";
    }
    check(reported, "jage platform names what the C library lacks");
    check(volumes_reported, "jage platform reports named volumes when declared");
#if defined(JAGE_EXTERNAL_FIXTURE_JOLT)
    const int hook_before = g_jage_fixture_jolt_hook_locks.load();
    {
        JPH::Mutex mutex;
        mutex.lock();
        mutex.unlock();
        JPH::Semaphore semaphore;
        semaphore.Release(1);
        semaphore.Acquire(1);
    }
    check(g_jage_fixture_jolt_hook_locks.load() >= hook_before + 2, "Jolt's mutex and semaphore are made through the platform's hook");
#endif
    std::printf("lacks: %d failed\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    jage::platform::quiet_system_error_boxes(jage::platform::CrashReports::Off);
    if (argc < 3) { std::printf("usage: check explicit|lacks|record|record2|read <cache dir> [<project dir>]\n"); return 2; }
    const std::string_view mode = argv[1];
    if (mode == "lacks") return check_lacks(argv[2]);
    sh::set_cache_directory(argv[2]);
    if (mode == "explicit") {
        p::register_adapter(p::Adapter{p::AdapterInfo{p::PlatformId::Unknown, "Explicit", "explicit", "", false, false, 1.0f}, &explicit_query});
        r::register_external_backend(r::ExternalBackendDesc{"explicit", &r::testing::create_forwarding_null_device, true});
        check(p::adapter().backend == "explicit", "an explicit adapter registration before the first query wins");
        check(r::has_external_backend() && r::backend_name(r::Backend::External) == "explicit" && r::reference_suffix(r::Backend::External) == ".explicit" && r::native_backend() == r::Backend::External, "an explicit backend registration before the first query wins");
        r::unregister_external_backend();
        check(!r::has_external_backend() && r::reference_suffix(r::Backend::External).empty() && r::native_backend() != r::Backend::External, "an explicit removal stays removed");
        std::printf("explicit: %d failed\n", g_failures);
        return g_failures == 0 ? 0 : 1;
    }
    if (argc < 4) { std::printf("the %s mode needs the project directory\n", argv[1]); return 2; }
    const std::string project = argv[3];
    sh::set_project_root(project);
    check(p::adapter().backend == "fixture" && p::adapter().console && p::adapter().platform == p::PlatformId::External && p::platform_name(p::PlatformId::External) == "fixture"
          && p::in_scope(p::parse_scope("windows,fixture")), "the fixture adapter is the build's adapter, its platform the external one by the descriptor's name");
    namespace d = jage::core::platform_descriptor;
    check(sh::default_profile() == d::kShaderProfile && d::kShaderProfile == "low", "the shader profile a request without one compiles for is the descriptor's");
    check(d::kExternal && d::kName == "fixture" && d::kFamily == "console" && d::kGraphics == "external" && d::kShaderTarget == "glsl" && d::kStorePatchesContent && d::kNamedVolumes
          && p::named_volumes_available() && jage::core::build_platform().starts_with("fixture-"), "the fixture's descriptor is the build's platform descriptor");
    check(jage::persist::store_patches_content("") && jage::persist::store_patches_content("fixture") && !jage::persist::store_patches_content("macos"), "the build's store patches its content, also for an updater that names no platform");
    check(!p::has(p::Capability::Windowing) && p::capability(p::Capability::Store).reason == "the fixture platform carries no services", "capabilities come from the fixture adapter");
    check(r::native_backend() == r::Backend::External && r::backend_name(r::Backend::External) == "fixture" && r::reference_suffix(r::Backend::External) == ".fixture", "the fixture backend is the native backend with its own reference suffix");
    std::unique_ptr<r::Device> dev = r::create_device(r::DeviceDesc{});
    check(dev != nullptr && dev->capabilities().backend == r::Backend::External && r::shader_target(*dev) == sh::Target::Glsl, "create_device picks the fixture backend, which asks for GLSL");
    if (dev == nullptr) return 1;
    std::string dir;
    std::vector<std::uint8_t> out, ref;
    std::string error;
    check(p::get_env("JAGE_RHI_REFERENCE_DIR", dir) && r::render_reference(*dev, r::reference_cases()[0], out, error) && p::read_file(p::join(dir, "clear.rgba"), ref) && r::compare_reference(out, ref, 1) == 0, "the clear reference matches through the fixture backend");
    check(!sh::compiler_available(), "the shader pipeline is cache-only");
    if (mode == "record") {
        std::string before_hidden;
        const bool had_hidden = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", before_hidden);
        check(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"), "set JAGE_RHI_NO_NATIVE_DEVICE=1");
        const std::vector<r::Backend> hidden_backends = r::available_backends();
        const bool ext_listed = std::find(hidden_backends.begin(), hidden_backends.end(), r::Backend::External) != hidden_backends.end();
        check(r::native_devices_hidden() && r::native_backend() == r::Backend::External && !ext_listed, "JAGE_RHI_NO_NATIVE_DEVICE=1 hides the native fixture backend in available_backends");
        const std::string hidden_msg = r::no_native_device_message();
        check(hidden_msg.find("fixture") != std::string::npos && hidden_msg.find("JAGE_RHI_NO_NATIVE_DEVICE=1") != std::string::npos, "no_native_device_message names the fixture backend and the switch");
        std::unique_ptr<r::Device> fallback = r::create_device(r::DeviceDesc{});
        check(fallback != nullptr && fallback->capabilities().backend == r::Backend::Null, "create_device falls back to Null while the native fixture backend is hidden");
        {
            jage::core::ThreadErrorScope errors;
            r::DeviceDesc named;
            named.backend = r::Backend::External;
            named.prefer_native = false;
            check(r::create_device(named) == nullptr && errors.errors() == 1 && errors.first_error().find("JAGE_RHI_NO_NATIVE_DEVICE=1") != std::string_view::npos, "asking for the hidden native fixture backend by name is refused naming the switch");
        }
        if (had_hidden) (void)p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", before_hidden);
        else (void)p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE");
    }
    {
        r::DeviceDesc vdd;
        vdd.validation = true;
        std::unique_ptr<r::Device> vdev = r::create_device(vdd);
        const std::uint8_t dummy_code[4] = {1, 2, 3, 4};
        const r::ShaderBinding fs_b[] = {{"gBlock", r::BindingKind::ConstantBuffer, 0, 0, 16, false}};
        r::ShaderDesc vsd, fsd;
        vsd.stage = r::ShaderStage::Vertex; vsd.code = dummy_code; vsd.code_hash = 0x3089'1001ull; vsd.name = "fixture-unset-vs";
        fsd.stage = r::ShaderStage::Fragment; fsd.code = dummy_code; fsd.bindings = fs_b; fsd.code_hash = 0x3089'1002ull; fsd.name = "fixture-unset-fs";
        auto vs = vdev ? vdev->create_shader(vsd) : nullptr;
        auto fs = vdev ? vdev->create_shader(fsd) : nullptr;
        r::GraphicsPipelineDesc gpd;
        gpd.vertex = vs.get(); gpd.fragment = fs.get(); gpd.color_count = 1; gpd.color_formats[0] = r::Format::RGBA8Unorm; gpd.name = "fixture-unset";
        const r::PipelineHandle pipe = vdev ? vdev->create_graphics_pipeline(gpd) : r::PipelineHandle{};
        r::TextureDesc td; td.width = td.height = 4; td.format = r::Format::RGBA8Unorm; td.usage = r::TextureUsage::RenderTarget; td.name = "fixture-rt";
        const r::TextureHandle rt = vdev ? vdev->create_texture(td) : r::TextureHandle{};
        r::BufferDesc bd; bd.size = 64; bd.usage = r::BufferUsage::Constant; bd.memory = r::MemoryKind::Upload; bd.name = "fixture-cb";
        const r::BufferHandle cb = vdev ? vdev->create_buffer(bd) : r::BufferHandle{};
        struct Cap {
            std::string text;
            static void on(const jage::core::Diagnostic& d, void* u, void*) {
                if (d.severity >= jage::core::Severity::Error && d.subsystem == "rhi") static_cast<Cap*>(u)->text.append(d.message).append("\n");
            }
        } cap;
        bool unset_reported = false, set_clean = false;
        if (vdev && pipe.valid() && rt.valid() && cb.valid()) {
            r::CommandList* cl = vdev->create_command_list(r::QueueType::Graphics, "fixture-unset-cl");
            r::RenderPassDesc rp; rp.color_count = 1; rp.colors[0].texture = rt; rp.colors[0].load = r::LoadOp::Clear; rp.colors[0].store = r::StoreOp::Store;
            jage::core::set_diagnostic_listener(&Cap::on, &cap, nullptr);
            vdev->begin_frame();
            cl->begin();
            cl->begin_render_pass(rp);
            cl->set_pipeline(pipe);
            cl->draw(3, 1, 0, 0);
            unset_reported = cap.text.find("fixture-unset") != std::string::npos && cap.text.find("gBlock") != std::string::npos;
            cap.text.clear();
            cl->set_parameter_buffer(r::BindingKind::ConstantBuffer, 0, cb, 0);
            cl->draw(3, 1, 0, 0);
            set_clean = cap.text.empty();
            cl->end_render_pass();
            cl->end();
            vdev->submit(r::QueueType::Graphics, {&cl, 1});
            vdev->end_frame();
            jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
            vdev->destroy_command_list(cl);
        }
        check(unset_reported && set_clean, "validated external backend reports an unset declared buffer parameter and accepts it once set");
    }

    // A mounted named volume mirroring the project's vol_shaders/ folder exercises volume-qualified paths end to end.
    struct FixtureVolumeTree final : p::MountedTree {
        explicit FixtureVolumeTree(std::string backing) : root(std::move(backing)) {}
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            return !rel.empty() && p::read_file(p::join(root, rel), out);
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            if (rel.empty()) { out.directory = true; out.size = 0; out.modified_ns = 1; return true; }
            return p::stat(p::join(root, rel), out);
        }
        bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
        std::string root;
    };
    p::mount("vol:/", std::make_shared<FixtureVolumeTree>(project));
    struct UnmountVolume { ~UnmountVolume() { p::unmount("vol:/"); } } unmount_volume;
    std::string folded, fold_err, vol_full, vol_rel;
    const p::ResolvedRoot vol_root("vol:/");
    check(p::is_absolute("vol:/vol_shaders/vol_flat.slang") && p::is_absolute("vol:/") && !p::is_absolute("vol:rel") && !p::is_absolute("lib:rhi/flat.slang"),
          "named volume paths are absolute and bare colons stay relative");
    check(p::join("vol:/", "vol_shaders/vol_flat.slang") == "vol:/vol_shaders/vol_flat.slang" &&
          p::join("vol:/dir", "vol:/vol_shaders/vol_flat.slang") == "vol:/vol_shaders/vol_flat.slang",
          "join does not double a volume-qualified path onto a root");
    check(p::normalize("vol:/vol_shaders/../vol_shaders/./vol_flat.slang") == "vol:/vol_shaders/vol_flat.slang" &&
          p::normalize("vol:/a/..") == "vol:/" && p::normalize("vol:/..") == "vol:/" &&
          p::parent_path("vol:/a") == "vol:/" && p::parent_path("vol:/") == "vol:/" &&
          p::absolute_path("vol:/vol_shaders/../vol_shaders/vol_flat.slang") == "vol:/vol_shaders/vol_flat.slang",
          "normalize, parent_path and absolute_path preserve the volume root");
    check(!p::fold_relative("vol:/vol_shaders/vol_flat.slang", folded, fold_err) && fold_err.find("is absolute") != std::string::npos &&
          vol_root.inside("vol_shaders/vol_flat.slang", vol_full, fold_err) && vol_full == "vol:/vol_shaders/vol_flat.slang" &&
          vol_root.relative_of("vol:/vol_shaders", vol_rel, fold_err) && vol_rel == "vol_shaders" &&
          !vol_root.relative_of("other:/vol_shaders", vol_rel, fold_err),
          "relative checks refuse volume-qualified paths and contain paths below a volume root");
    check(sh::inside_shader_roots("vol:/vol_shaders/vol_flat.slang", {"vol:/vol_shaders"}) &&
          sh::inside_shader_roots("vol:/vol_shaders/missing.slang", {"vol:/vol_shaders"}) &&
          !sh::inside_shader_roots("vol:/vol_shaders/../outside.slang", {"vol:/vol_shaders"}) &&
          !sh::inside_shader_roots("other:/vol_shaders/vol_flat.slang", {"vol:/vol_shaders"}),
          "shader roots accept paths below a named volume and refuse cross-volume or climbing paths");

    const std::string lib = p::join(sh::engine_library_path(), "rhi");
    const sh::CompileRequest engine_vs = request(p::join(lib, "flat.slang"), "vsMain", sh::Stage::Vertex);
    const sh::CompileRequest project_vs = request(p::join(project, "project_flat.slang"), "vsMain", sh::Stage::Vertex, project);
    const sh::CompileRequest chain_vs = request(p::join(project, "project_chain.slang"), "vsMain", sh::Stage::Vertex, p::join(project, "modules") + "/");  // two modules of one folder, the folder spelled with a slash
    const sh::CompileRequest vol_vs = request("vol:/vol_shaders/vol_flat.slang", "vsMain", sh::Stage::Vertex, "vol:/vol_shaders");
    const sh::CompileRequest engine_fs = request(p::join(lib, "flat.slang"), "fsMain", sh::Stage::Fragment);
    if (mode == "record") {
        const sh::CompileResult a = sh::compile(engine_vs), b = sh::compile(project_vs), c = sh::compile(chain_vs);
        sh::set_project_root("vol:/");
        const sh::CompileResult v = sh::compile(vol_vs);
        sh::set_project_root(project);
        check(!a.ok && a.missing && a.diagnostics.find("carries no shader compiler") != std::string::npos && !b.ok && !c.ok &&
              !v.ok && v.missing && v.diagnostics.find("carries no shader compiler") != std::string::npos,
              "misses fail with the diagnostic of a program without the compiler");
        std::string text;
        check(p::read_text(sh::missing_requests_file(), text) && lines(text) == 4 && text.find(sh::request_line(engine_vs)) != std::string::npos, "the misses are recorded in missing.txt");
        check(text.find("project:project_flat.slang") != std::string::npos && text.find("project:vol_shaders/vol_flat.slang") != std::string::npos &&
              text.find(project) == std::string::npos && text.find("vol:/") == std::string::npos, "the project and volume shaders are recorded relative to their project roots");
        sh::CompileRequest back;
        check(sh::parse_request_line(sh::request_line(engine_vs), back) && back.source_path == engine_vs.source_path && back.entry == engine_vs.entry && back.target == sh::Target::Glsl && back.profile == "low" && back.search_paths == engine_vs.search_paths, "a recorded line reads back as the same request");
    } else if (mode == "record2") {
        check(!sh::compile(engine_fs).ok, "another process misses another shader");
        std::string text;
        check(p::read_text(sh::missing_requests_file(), text) && lines(text) == 5 && text.find(sh::request_line(engine_vs)) != std::string::npos && text.find(sh::request_line(engine_fs)) != std::string::npos, "missing.txt keeps the earlier process's misses and adds the new one");
        check(!sh::compile(engine_vs).ok && p::read_text(sh::missing_requests_file(), text) && lines(text) == 5, "a request already in missing.txt is not recorded twice");
        sh::CompileRequest debug_vs = engine_vs;
        debug_vs.debug_info = true;
        const sh::CompileResult refused = sh::compile(debug_vs);
        check(!refused.ok && refused.diagnostics.find("debug compile") != std::string::npos && p::read_text(sh::missing_requests_file(), text) && lines(text) == 5, "a debug request is refused and not recorded");
    } else {
        for (const sh::CompileRequest* req : {&engine_vs, &project_vs, &engine_fs, &chain_vs}) {
            const sh::CompileResult res = sh::compile(*req);
            check(res.ok && res.from_cache && std::string(res.code.begin(), res.code.end()).starts_with("#version") && !res.bindings.empty(), "after shader-precompile the request is a cache hit with GLSL code and bindings");
        }
        sh::set_project_root("vol:/");
        const sh::CompileResult vol_res = sh::compile(vol_vs);
        sh::set_project_root(project);
        check(vol_res.ok && vol_res.from_cache && std::string(vol_res.code.begin(), vol_res.code.end()).starts_with("#version") && !vol_res.bindings.empty(),
              "after shader-precompile the volume-qualified request is a cache hit with GLSL code and bindings");
        const sh::CompileResult vs_res = sh::compile(engine_vs), fs_res = sh::compile(engine_fs);
        r::ShaderDesc vsd;
        vsd.stage = r::ShaderStage::Vertex;
        vsd.code = vs_res.code;
        vsd.entry = "vsMain";
        vsd.name = "flat-vs";
        r::ShaderDesc fsd;
        fsd.stage = r::ShaderStage::Fragment;
        fsd.code = fs_res.code;
        fsd.entry = "fsMain";
        fsd.name = "flat-fs";
        std::unique_ptr<r::ShaderObject> vs_obj = dev->create_shader(vsd), fs_obj = dev->create_shader(fsd);
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs_obj.get();
        pd.fragment = fs_obj.get();
        pd.color_formats[0] = r::Format::RGBA8Unorm;
        pd.name = "refused";
        r::external_faults::refuse_next_graphics_pipeline();
        {
            jage::core::ThreadErrorScope errors;
            const r::PipelineHandle refused = dev->create_graphics_pipeline(pd);
            const r::PipelineHandle made = dev->create_graphics_pipeline(pd);
            check(!refused.valid() && made.valid() && errors.errors() == 1 && errors.first_error().find("create_graphics_pipeline refused") != std::string_view::npos &&
                  errors.first_error().find("failed: ") != std::string_view::npos,
                  "external_faults::refuse_next_graphics_pipeline refuses one pipeline naming its reason and lets the next succeed");
            if (made.valid()) dev->destroy(made);
        }
    }
    std::printf("%s: %d failed\n", std::string(mode).c_str(), g_failures);
    return g_failures == 0 ? 0 : 1;
}
