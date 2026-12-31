// vfx.floor, the expansion by vertex capture (manual 31 "Drawing"): vsExpand, vsExpandMesh and vsExpandIndices
// captured on the GL classes against csExpand, csExpandMesh and csExpandIndices on the native device, record for record.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/components.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/scene.hpp"
#include "jage/vfx/vfx.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace vfx = jage::vfx;

namespace {

struct Lcg {
    std::uint64_t s;
    float next(float lo, float hi) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return lo + (hi - lo) * static_cast<float>((s >> 40) & 0xFFFFFFu) / 16777216.0f;
    }
    std::uint32_t word() { s = s * 6364136223846793005ull + 1442695040888963407ull; return static_cast<std::uint32_t>(s >> 32); }
};

void put3(float* d, float x, float y, float z, float w) { d[0] = x; d[1] = y; d[2] = z; d[3] = w; }
float bits_float(std::uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }

// a camera at (1, 2, 8) looking down -z, its axes, the render origin and sizes without a limit; `mode` and `align` as ParticleRenderer's
vfx::ExpandParams params(std::uint32_t count, std::uint32_t mode, std::uint32_t align, bool sheet, bool roll) {
    vfx::ExpandParams e{};
    put3(e.right, 1, 0, 0, 0);
    put3(e.up, 0, 1, 0, 0);
    put3(e.forward, 0, 0, -1, 0);
    put3(e.camera, 1, 2, 8, 0);
    put3(e.local_rot, 0.1830127f, 0.1830127f, 0.0f, 0.9659258f);
    put3(e.pivot_mode, 0.1f, -0.2f, 0.05f, static_cast<float>(mode));
    put3(e.stretch, 1.5f, 0.25f, 0.5f, static_cast<float>(align));
    put3(e.sizes, 0.0f, 1e30f, 0.5773503f, 0.0f);
    put3(e.sheet, 4, 2, sheet ? 1.0f : 0.0f, 0);
    e.counts[0] = count; e.counts[1] = 4; e.counts[2] = roll ? 1u : 0u; e.counts[3] = 6;
    put3(e.camera_velocity, 0.5f, 0.0f, -1.0f, 0);
    put3(e.origin, 0.25f, -0.5f, 0.125f, 0);
    e.ring[0] = 0; e.ring[1] = count;
    return e;
}

std::vector<vfx::ExpandRecord> records(std::uint32_t count, std::uint64_t seed) {
    Lcg g{seed};
    std::vector<vfx::ExpandRecord> out(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        vfx::ExpandRecord& rc = out[i];
        put3(rc.a, g.next(-4, 4), g.next(-1, 5), g.next(-6, 2), g.next(-3.1f, 3.1f));
        put3(rc.b, g.next(0.05f, 1.5f), g.next(0.05f, 1.5f), g.next(0.05f, 1.5f), bits_float(g.word()));
        // every fifth particle stands still: a stretched one then faces along the camera's up
        const bool still = i % 5u == 4u;
        put3(rc.c, still ? 0.0f : g.next(-3, 3), still ? 0.0f : g.next(-3, 3), still ? 0.0f : g.next(-3, 3), g.next(0, 7.99f));
        // alive with both flips across the set, every seventh dead
        const std::uint32_t flags = (i % 7u == 6u ? 0u : 4u) | (i & 3u);
        put3(rc.d, g.next(-3.1f, 3.1f), g.next(-3.1f, 3.1f), bits_float(flags), 0);
    }
    return out;
}

// the mesh particles' mesh: a box's eight corners and two of its faces
void mesh(vfx::ExpandProbe& p) {
    Lcg g{77};
    for (std::uint32_t v = 0; v < 8; ++v) {
        rn::GpuVertex gv{};
        gv.px = (v & 1u) != 0 ? 0.5f : -0.5f; gv.py = (v & 2u) != 0 ? 0.5f : -0.5f; gv.pz = (v & 4u) != 0 ? 0.5f : -0.5f;
        const float l = std::sqrt(gv.px * gv.px + gv.py * gv.py + gv.pz * gv.pz);
        gv.nx = gv.px / l; gv.ny = gv.py / l; gv.nz = gv.pz / l;
        gv.tx = 1; gv.tw = 1;
        gv.u0 = g.next(0, 1); gv.v0 = g.next(0, 1); gv.u1 = g.next(0, 1); gv.v1 = g.next(0, 1);
        gv.color = g.word();
        p.mesh.push_back(gv);
    }
    p.mesh_indices = {0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5};
    p.params.counts[1] = 8;
    p.params.counts[3] = 12;
}

struct Case { const char* name; vfx::ExpandProbe probe; };

std::vector<Case> cases() {
    std::vector<Case> out;
    constexpr std::uint32_t kCount = 200;
    const char* const align_names[] = {"view", "world", "local", "facing", "velocity"};
    for (std::uint32_t align = 0; align < 5; ++align)
        out.push_back({align_names[align], {params(kCount, 0, align, align % 2u == 0u, align != 1u), records(kCount, 100 + align), {}, {}}});
    out.push_back({"stretched", {params(kCount, 1, 0, true, true), records(kCount, 200), {}, {}}});
    out.push_back({"horizontal", {params(kCount, 2, 0, false, true), records(kCount, 300), {}, {}}});
    out.push_back({"vertical", {params(kCount, 3, 0, true, true), records(kCount, 400), {}, {}}});
    Case m{"mesh", {params(64, 4, 0, true, true), records(64, 500), {}, {}}};
    mesh(m.probe);
    out.push_back(std::move(m));
    return out;
}

// the largest float deviation relative to max(1, |reference|) over every word but the colour, which may differ by one level a channel
double compare(const std::vector<rn::GpuVertex>& a, const std::vector<rn::GpuVertex>& b, bool& colours) {
    double worst = a.size() == b.size() ? 0.0 : 1e30;
    colours = a.size() == b.size();
    for (std::size_t v = 0; v < a.size() && v < b.size(); ++v) {
        float fa[16], fb[16];
        std::memcpy(fa, &a[v], 64);
        std::memcpy(fb, &b[v], 64);
        for (int k = 0; k < 16; ++k) {
            if (k == 14) continue;
            const double d = std::fabs(static_cast<double>(fa[k]) - static_cast<double>(fb[k])) / std::max(1.0, std::fabs(static_cast<double>(fb[k])));
            worst = std::max(worst, std::isnan(d) ? 1e30 : d);
        }
        for (int c = 0; c < 4; ++c) colours = colours && std::abs(static_cast<int>((a[v].color >> (8 * c)) & 255u) - static_cast<int>((b[v].color >> (8 * c)) & 255u)) <= 1;
    }
    return worst;
}

}  // namespace

JAGE_TEST(floor, quad_motion_keeps_binary16_bits_and_the_flipbook_byte) {
    jage::test::QuietDevices quiet;
    auto dev = jage::test::create_native_device("motion-bits", true, "particle displacement");
    if (!dev) return;
    constexpr std::uint32_t count = 4;
    vfx::ExpandProbe probe{params(count, 0, 0, true, true), records(count, 91), {}, {}};
    probe.params.camera_velocity[3] = 1;
    put3(probe.records[0].c, 1, -2, 0, 0.25f);
    put3(probe.records[1].c, 0x1p-24f, -0x1p-14f, 0x1.ff8p-15f, 0.25f);
    put3(probe.records[2].c, 1 + 0x1p-11f, 1 + 3 * 0x1p-11f, -3 * 0x1p-25f, 0.25f);
    put3(probe.records[3].c, 65504, -70000, 70000, 0.25f);
    std::vector<rn::GpuVertex> vertices;
    std::vector<std::uint32_t> indices;
    bool captured = false;
    std::string error;
    const bool ok = vfx::run_expand_probe(*dev, probe, vertices, indices, captured, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && vertices.size() == count * 4);
    if (!ok || vertices.size() != count * 4) return;
    const auto check = [&](std::size_t i, std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        const auto& vertex = vertices[i * 4];
        const auto a = std::bit_cast<std::uint32_t>(vertex.tw);
        const auto b = std::bit_cast<std::uint32_t>(vertex.anim_blend);
        JAGE_CHECK(a == (0xc0000000u | x | ((y & 4095u) << 16)));
        JAGE_CHECK(b == (0x34000000u | (y >> 12) | (z << 4)));
    };
    check(0, 0x3c00, 0xc000, 0);
    check(1, 1, 0x8400, 0x03ff);
    check(2, 0x3c00, 0x3c02, 0x8002);
    check(3, 0x7bff, 0xfbff, 0x7bff);
}

// Each captured expansion equals the compute expansion of the same records within the bound (relative 1e-5,
// colours one level a channel), the mesh particles' indices exactly
JAGE_TEST(floor, captured_expansion_equals_cs_expand_record_for_record) {
    jage::test::QuietDevices quiet;
    const std::vector<Case> all = cases();
    constexpr double kBound = 1e-5;
    std::vector<std::vector<rn::GpuVertex>> compute(all.size());
    std::vector<std::vector<std::uint32_t>> compute_indices(all.size());
    if (std::unique_ptr<r::Device> dev = jage::test::create_native_device("floor-expand", true, "csExpand")) {
        bool by_compute = true;
        for (std::size_t i = 0; i < all.size() && by_compute; ++i) {
            bool captured = true;
            std::string error;
            const bool ok = vfx::run_expand_probe(*dev, all[i].probe, compute[i], compute_indices[i], captured, error);
            if (!ok) std::printf("    %s: %s\n", all[i].name, error.c_str());
            // the native device of a forced GL class captures as the classes below: it has no csExpand to compare with
            if (ok && captured) { by_compute = false; continue; }
            JAGE_CHECK(ok && !captured);
            bool finite = true;
            for (const rn::GpuVertex& v : compute[i]) finite = finite && std::isfinite(v.px) && std::isfinite(v.py) && std::isfinite(v.pz) && std::isfinite(v.u0);
            JAGE_CHECK(finite);
        }
        if (by_compute) {
            std::printf("    %s: csExpand over %zu cases\n", dev->capabilities().device_name.c_str(), all.size());
        } else {
            for (std::vector<rn::GpuVertex>& c : compute) c.clear();
            for (std::vector<std::uint32_t>& c : compute_indices) c.clear();
            std::printf("    %s expands by vertex capture and has no csExpand: the captured expansions are not compared with it\n", dev->capabilities().device_name.c_str());
        }
    }
    for (const r::DeviceClass cls : {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "the captured expansion");
        if (dev == nullptr) continue;
        double worst = 0;
        for (std::size_t i = 0; i < all.size(); ++i) {
            std::vector<rn::GpuVertex> got;
            std::vector<std::uint32_t> indices;
            bool captured = false;
            std::string error;
            const bool ok = vfx::run_expand_probe(*dev, all[i].probe, got, indices, captured, error);
            if (!ok) std::printf("    %s: %s\n", all[i].name, error.c_str());
            JAGE_CHECK(ok && captured);
            if (compute[i].empty()) continue;
            bool colours = false;
            const double d = compare(got, compute[i], colours);
            if (d > kBound || !colours || indices != compute_indices[i]) std::printf("    %s: %.3g from csExpand, colours %d, indices %d\n", all[i].name, d, colours, indices == compute_indices[i]);
            JAGE_CHECK(d <= kBound && colours && indices == compute_indices[i]);
            worst = std::max(worst, d);
        }
        std::printf("    %s captured: %.3g from csExpand at most over %zu cases%s\n", r::device_class_name(cls).data(), worst, all.size(), compute[0].empty() ? " (no compute device here)" : "");
    }
}

// VFX: a device of every GL class simulates every emitter on the CPU, expands a pass per emitter by capture into
// the emitter's own buffers, keeps no GPU records and compacts in no mode; an update before its first frame may still name the GPU path.
JAGE_TEST(floor, a_gl_device_of_every_class_simulates_on_the_cpu_and_expands_a_pass_per_emitter) {
    if (!jage::jobs::started()) jage::jobs::start();
    for (const r::DeviceClass cls : {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "the particles' CPU form");
        if (dev == nullptr) continue;
        const std::uint64_t messages = r::validation_count_in_process().messages;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        vfx::attach_renderer(renderer);
        const bool simulates = vfx::gpu_simulates(renderer);
        const bool compacts = vfx::set_gpu_compaction(renderer, vfx::GpuCompaction::On) && vfx::gpu_compacts(renderer);
        jage::ecs::World w;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, w, ts, error));
        vfx::link_vfx_components();
        // two emitters that ask for the GPU path and one for the CPU path
        jage::ecs::Entity emitters[3];
        for (int i = 0; i < 3; ++i) {
            emitters[i] = w.create<jage::scene::Transform, vfx::ParticleEmitter>();
            w.get<jage::scene::Transform>(emitters[i])->position = {-0.5f + 0.5f * static_cast<float>(i), 1.2f, 0.5f};
            vfx::ParticleEmitter& m = *w.get<vfx::ParticleEmitter>(emitters[i]);
            m.auto_random_seed = false;
            m.seed = 7 + static_cast<std::uint32_t>(i);
            m.playing = true;
            m.path = i < 2 ? vfx::ParticlePath::Gpu : vfx::ParticlePath::Cpu;
            m.max_particles = 500;
            m.start_lifetime = vfx::constant(1);
            m.emission_rate = vfx::constant(120);
            m.start_size = vfx::constant(0.1f);
        }
        vfx::System& sys = vfx::system_for(w);
        // told of a GPU path before the renderer's first frame, the first update takes it; the source draws none of it and says so
        sys.set_gpu(true);
        jage::scene::TransformSystem transforms;
        // a small frame: the software rasteriser fills it in a fraction of the test scene's time
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = 160;
        settings.height = 90;
        std::vector<std::uint8_t> img;
        bool first_on_gpu = false;
        for (int f = 0; f < 6; ++f) {
            (void)transforms.update(w);
            sys.update(1.0f / 60.0f, 1);
            if (f == 0) first_on_gpu = sys.gpu_path(emitters[0]) && sys.gpu_path(emitters[1]) && !sys.gpu_path(emitters[2]);
            JAGE_CHECK(renderer.render_to_image(w, settings, img, error));
        }
        const bool on_gpu = sys.gpu_path(emitters[0]) || sys.gpu_path(emitters[1]) || sys.gpu_path(emitters[2]);
        std::size_t live = 0;
        for (const jage::ecs::Entity e : emitters) if (const auto* d = w.get_read<vfx::ParticleData>(e)) live += d->particles.size();
        const vfx::ParticleArenaBytes bytes = vfx::particle_arena_bytes(renderer);
        // one more frame through a graph of the test's own: its passes
        (void)transforms.update(w);
        sys.update(1.0f / 60.0f, 1);
        r::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.format = dev->capabilities().hdr_targets && dev->supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)
                        ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "vfx-floor-target";
        const r::TextureHandle target = dev->create_texture(td);
        std::size_t expand_passes = 0, simulate_passes = 0;
        {
            jage::rendergraph::Graph graph(*dev);
            dev->begin_frame();
            graph.begin();
            const jage::rendergraph::TextureId id = graph.import_texture(target, r::ResourceState::Common, "vfx-floor-target");
            renderer.render(w, graph, id, settings);
            graph.export_resource(id, r::ResourceState::Common);
            JAGE_CHECK(graph.compile());
            graph.execute();
            dev->end_frame();
            dev->wait_idle();
            for (const jage::rendergraph::PassStats& p : graph.frame_data().passes) {
                if (p.name.starts_with("vfx-expand")) ++expand_passes;
                if (p.name == "vfx-simulate") ++simulate_passes;
            }
            graph.release();
        }
        dev->destroy(target);
        const std::uint64_t layer = r::validation_count_in_process().messages - messages;
        std::printf("    %s: GPU simulation %d, compacts when asked %d; on the GPU path in the first update %d, after six frames %d, %zu particles on the CPU, %u GPU emitters; records %llu, "
                    "vertices %llu, indices %llu bytes; %zu vfx-expand passes, %zu vfx-simulate passes, %llu layer messages\n",
                    r::device_class_name(cls).data(), simulates ? 1 : 0, compacts ? 1 : 0, first_on_gpu ? 1 : 0, on_gpu ? 1 : 0, live, sys.stats().gpu_emitters,
                    static_cast<unsigned long long>(bytes.records), static_cast<unsigned long long>(bytes.vertices), static_cast<unsigned long long>(bytes.indices), expand_passes, simulate_passes,
                    static_cast<unsigned long long>(layer));
        JAGE_CHECK(!simulates && !compacts);
        JAGE_CHECK(first_on_gpu && !on_gpu && live > 20 && sys.stats().gpu_emitters == 0 && sys.gpu_updates().empty());
        // three targets of 64 quads, four vertices of 64 bytes each
        JAGE_CHECK(bytes.records == 0 && bytes.vertices == 3ull * 64 * 4 * sizeof(rn::GpuVertex) && bytes.indices == 0);
        JAGE_CHECK(expand_passes == 3 && simulate_passes == 0 && layer == 0);
        vfx::release_system(w);
        vfx::detach_renderer(renderer);
    }
    jage::jobs::stop();
}

namespace {
// Forwarding device without float colour targets (hdr_targets false, RGBA16Float not renderable), recording any RGBA16Float target creation.
class NoFloatTargetsDevice final : public r::Device {
public:
    explicit NoFloatTargetsDevice(std::unique_ptr<r::Device> inner) : inner_(std::move(inner)), caps_(inner_->capabilities()) { caps_.hdr_targets = false; }
    [[nodiscard]] const r::Capabilities& capabilities() const noexcept override { return caps_; }
    [[nodiscard]] bool validation() const noexcept override { return inner_->validation(); }
    [[nodiscard]] bool supports_format(r::Format f, std::uint32_t u) const noexcept override {
        if (f == r::Format::RGBA16Float && (u & r::TextureUsage::RenderTarget) != 0) return false;
        return inner_->supports_format(f, u);
    }
    void begin_frame() override { inner_->begin_frame(); }
    void end_frame() override { inner_->end_frame(); }
    void reclaim_deferred() override { inner_->reclaim_deferred(); }
    [[nodiscard]] std::uint64_t frame_index() const noexcept override { return inner_->frame_index(); }
    [[nodiscard]] std::uint32_t frames_in_flight() const noexcept override { return inner_->frames_in_flight(); }
    [[nodiscard]] r::FrameStats frame_stats() const noexcept override { return inner_->frame_stats(); }
    [[nodiscard]] r::UploadStats upload_stats() const noexcept override { return inner_->upload_stats(); }
    bool fill_buffer(r::BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override { return inner_->fill_buffer(h, offset, bytes); }
    bool in_device_memory(r::BufferHandle h) const noexcept override { return inner_->in_device_memory(h); }
    void join_frame(std::uint64_t frame) noexcept override { inner_->join_frame(frame); }
    void count_ui_uploads(std::uint64_t bytes) noexcept override { inner_->count_ui_uploads(bytes); }
    void count_ui_image_copies(std::uint64_t bytes, std::uint32_t copies, std::uint32_t deferred, std::uint32_t skipped) noexcept override { inner_->count_ui_image_copies(bytes, copies, deferred, skipped); }
    [[nodiscard]] r::BufferHandle create_buffer(const r::BufferDesc& d, std::span<const std::uint8_t> i = {}) override { return inner_->create_buffer(d, i); }
    [[nodiscard]] r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> i = {}) override {
        if (d.format == r::Format::RGBA16Float && (d.usage & (r::TextureUsage::RenderTarget | r::TextureUsage::CopyDest)) != 0) forbidden_targets_.push_back(std::string(d.name));
        return inner_->create_texture(d, i);
    }
    [[nodiscard]] r::SamplerHandle create_sampler(const r::SamplerDesc& d) override { return inner_->create_sampler(d); }
    [[nodiscard]] std::unique_ptr<r::ShaderObject> create_shader(const r::ShaderDesc& d) override { return inner_->create_shader(d); }
    [[nodiscard]] r::PipelineHandle create_graphics_pipeline(const r::GraphicsPipelineDesc& d) override { return inner_->create_graphics_pipeline(d); }
    [[nodiscard]] r::PipelineHandle create_compute_pipeline(const r::ComputePipelineDesc& d) override { return inner_->create_compute_pipeline(d); }
    [[nodiscard]] bool make_listed(r::PipelineHandle h, const r::GraphicsPipelineDesc& d) override { return inner_->make_listed(h, d); }
    void keep_ahead(r::PipelineHandle h) override { inner_->keep_ahead(h); }
    void keep_ahead(const r::ShaderDesc& d, std::unique_ptr<r::ShaderObject> sh) override { inner_->keep_ahead(d, std::move(sh)); }
    [[nodiscard]] std::size_t kept_ahead() const noexcept override { return inner_->kept_ahead(); }
    [[nodiscard]] r::QueryPoolHandle create_query_pool(std::uint32_t n) override { return inner_->create_query_pool(n); }
    bool clear_at_creation(r::TextureHandle t, r::ResourceState a) override { return inner_->clear_at_creation(t, a); }
    void destroy(r::BufferHandle h) override { inner_->destroy(h); }
    void destroy(r::TextureHandle h) override { inner_->destroy(h); }
    void destroy(r::SamplerHandle h) override { inner_->destroy(h); }
    void destroy(r::PipelineHandle h) override { inner_->destroy(h); }
    void destroy(r::QueryPoolHandle h) override { inner_->destroy(h); }
    [[nodiscard]] bool alive(r::BufferHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] bool alive(r::TextureHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] bool alive(r::SamplerHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] bool alive(r::PipelineHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] std::uint32_t bindless_index(r::BufferHandle h) const noexcept override { return inner_->bindless_index(h); }
    [[nodiscard]] std::uint32_t bindless_index(r::TextureHandle h) const noexcept override { return inner_->bindless_index(h); }
    [[nodiscard]] std::uint32_t bindless_index(r::SamplerHandle h) const noexcept override { return inner_->bindless_index(h); }
    [[nodiscard]] std::uint32_t bindless_alias(std::uint32_t idx, std::uint32_t w) override { return inner_->bindless_alias(idx, w); }
    [[nodiscard]] std::uint32_t bindless_alias_again(std::uint32_t idx, std::uint32_t w) override { return inner_->bindless_alias_again(idx, w); }
    void bindless_unalias(std::uint32_t a) override { inner_->bindless_unalias(a); }
    void bindless_window_release(std::uint32_t w) override { inner_->bindless_window_release(w); }
    [[nodiscard]] std::uint32_t bindless_free(std::uint32_t w) const noexcept override { return inner_->bindless_free(w); }
    [[nodiscard]] bool rebind_bindless(std::uint32_t idx, r::TextureHandle to) override { return inner_->rebind_bindless(idx, to); }
    [[nodiscard]] r::TextureDesc texture_desc(r::TextureHandle h) const noexcept override { return inner_->texture_desc(h); }
    [[nodiscard]] std::uint64_t buffer_size(r::BufferHandle h) const noexcept override { return inner_->buffer_size(h); }
    [[nodiscard]] void* map(r::BufferHandle h) override { return inner_->map(h); }
    void unmap(r::BufferHandle h) override { inner_->unmap(h); }
    [[nodiscard]] r::CommandList* create_command_list(r::QueueType q, std::string_view n = {}) override { return inner_->create_command_list(q, n); }
    void destroy_command_list(r::CommandList* l) override { inner_->destroy_command_list(l); }
    std::uint64_t submit(r::QueueType q, std::span<r::CommandList* const> ls) override { return inner_->submit(q, ls); }
    [[nodiscard]] std::uint64_t completed_value(r::QueueType q) const noexcept override { return inner_->completed_value(q); }
    [[nodiscard]] std::uint64_t submitted_value(r::QueueType q) const noexcept override { return inner_->submitted_value(q); }
    void wait(r::QueueType q, std::uint64_t v) override { inner_->wait(q, v); }
    void queue_wait(r::QueueType w, r::QueueType sig, std::uint64_t v) override { inner_->queue_wait(w, sig, v); }
    void wait_idle() override { inner_->wait_idle(); }
    [[nodiscard]] std::uint64_t gpu_errors() const noexcept override { return inner_->gpu_errors(); }
    [[nodiscard]] std::uint64_t gpu_recovery_errors() const noexcept override { return inner_->gpu_recovery_errors(); }
    [[nodiscard]] std::uint64_t refused_submits() const noexcept override { return inner_->refused_submits(); }
    [[nodiscard]] std::string lost_reason() const override { return inner_->lost_reason(); }
    [[nodiscard]] r::TimelineObjects timeline_objects() const override { return inner_->timeline_objects(); }
    [[nodiscard]] std::vector<r::MemoryUse> memory_by_name() const override { return inner_->memory_by_name(); }
    [[nodiscard]] std::uint64_t allocated_bytes() const noexcept override { return inner_->allocated_bytes(); }
    void set_frame_gpu_span_enabled(bool on) noexcept override { inner_->set_frame_gpu_span_enabled(on); }
    [[nodiscard]] bool frame_gpu_span(std::uint64_t f, std::uint64_t& ns) const override { return inner_->frame_gpu_span(f, ns); }
    [[nodiscard]] bool resolve_timestamps(r::QueryPoolHandle p, std::span<std::uint64_t> out) override { return inner_->resolve_timestamps(p, out); }
    [[nodiscard]] r::SwapchainHandle create_swapchain(const r::SwapchainDesc& d) override { return inner_->create_swapchain(d); }
    void resize_swapchain(r::SwapchainHandle sc, std::uint32_t w, std::uint32_t h) override { inner_->resize_swapchain(sc, w, h); }
    void destroy_swapchain(r::SwapchainHandle sc) override { inner_->destroy_swapchain(sc); }
    void set_vsync_count(r::SwapchainHandle sc, std::uint32_t c) override { inner_->set_vsync_count(sc, c); }
    [[nodiscard]] std::uint32_t vsync_count(r::SwapchainHandle sc) const noexcept override { return inner_->vsync_count(sc); }
    [[nodiscard]] r::TextureHandle acquire_image(r::SwapchainHandle sc) override { return inner_->acquire_image(sc); }
    [[nodiscard]] std::uint32_t swapchain_quarter_turns(r::SwapchainHandle sc) const noexcept override { return inner_->swapchain_quarter_turns(sc); }
    void present(r::SwapchainHandle sc) override { inner_->present(sc); }
    [[nodiscard]] bool set_present_time(r::SwapchainHandle sc, std::int64_t ns) override { return inner_->set_present_time(sc, ns); }
    [[nodiscard]] bool supports_external_images() const noexcept override { return inner_->supports_external_images(); }
    [[nodiscard]] r::TextureHandle import_external_image(void* b, r::ExternalImageInfo& info) override { return inner_->import_external_image(b, info); }
    void release_external_images() override { inner_->release_external_images(); }
    [[nodiscard]] r::ExternalImageStats external_image_stats() const noexcept override { return inner_->external_image_stats(); }
    void prepare_external_image_draw(r::Format c, std::uint32_t s) override { inner_->prepare_external_image_draw(c, s); }
    void set_table_sampler(std::uint32_t idx, r::SamplerHandle s) override { inner_->set_table_sampler(idx, s); }
    [[nodiscard]] std::string pipeline_cache_directory() const override { return inner_->pipeline_cache_directory(); }
    void pipeline_cache_flush() override { inner_->pipeline_cache_flush(); }
    [[nodiscard]] const std::vector<std::string>& forbidden_targets() const noexcept { return forbidden_targets_; }
private:
    std::unique_ptr<r::Device> inner_;
    r::Capabilities caps_;
    std::vector<std::string> forbidden_targets_;
};
}  // namespace

JAGE_TEST(floor, scene_and_bench_take_ldr_target_without_float_colour_targets) {
    std::unique_ptr<r::Device> raw = jage::test::create_native_device("vfx-no-hdr", true, "VFX without float colour targets");
    if (!raw) return;
    if (!jage::jobs::started()) jage::jobs::start();
    NoFloatTargetsDevice dev(std::move(raw));
    vfx::SceneOptions so;
    so.frames = 12;
    so.width = 64;
    so.height = 36;
    vfx::SceneReport rep;
    std::string error;
    const bool scene_ok = vfx::run_scene(&dev, so, rep, error);
    vfx::BenchReport brep;
    const bool bench_ok = vfx::bench(&dev, 200, 4, brep, error);
    // Also render one prepass-requested frame through a graph of our own: LDR target, no depth-normals prepass, no RGBA16Float target.
    bool prepass_ran = true, graph_ok = false;
    {
        rn::Renderer renderer(dev);
        JAGE_CHECK(renderer.init(error));
        vfx::attach_renderer(renderer);
        jage::ecs::World w;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, w, ts, error));
        vfx::link_vfx_components();
        const jage::ecs::Entity em = w.create<jage::scene::Transform, vfx::ParticleEmitter>();
        w.get<jage::scene::Transform>(em)->position = {0.0f, 1.2f, 0.5f};
        vfx::ParticleEmitter& m = *w.get<vfx::ParticleEmitter>(em);
        m.playing = true;
        m.path = vfx::ParticlePath::Gpu;
        m.max_particles = 100;
        m.start_lifetime = vfx::constant(1);
        m.emission_rate = vfx::constant(60);
        vfx::System& sys = vfx::system_for(w);
        sys.set_gpu(vfx::gpu_simulates(renderer));
        jage::scene::TransformSystem transforms;
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = 64;
        settings.height = 36;
        settings.depth_normals_prepass = true;
        r::TextureDesc td;
        td.width = settings.width;
        td.height = settings.height;
        td.format = dev.capabilities().hdr_targets && dev.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)
                        ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "vfx-no-hdr-target";
        const r::TextureHandle target = dev.create_texture(td);
        (void)transforms.update(w);
        sys.update(1.0f / 60.0f, 1);
        jage::rendergraph::Graph graph(dev);
        dev.begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, r::ResourceState::Common, "vfx-no-hdr-target");
        renderer.render(w, graph, id, settings);
        graph.export_resource(id, r::ResourceState::Common);
        graph_ok = graph.compile();
        if (graph_ok) graph.execute();
        dev.end_frame();
        dev.wait_idle();
        prepass_ran = renderer.stats().depth_normals;
        graph.release();
        dev.destroy(target);
        vfx::release_system(w);
        vfx::detach_renderer(renderer);
    }
    std::printf("    no-hdr run_scene=%d bench=%d graph=%d prepass=%d forbidden_rgba16f_targets=%zu\n",
                scene_ok ? 1 : 0, bench_ok ? 1 : 0, graph_ok ? 1 : 0, prepass_ran ? 1 : 0, dev.forbidden_targets().size());
    for (const std::string& name : dev.forbidden_targets()) std::printf("    forbidden RGBA16Float target: %s\n", name.c_str());
    JAGE_CHECK(scene_ok && !rep.rgba.empty() && bench_ok && graph_ok && !prepass_ran && dev.forbidden_targets().empty());
    jage::jobs::stop();
}

// A replayed pipeline list carries capture_outputs on gl31 and gl30, so drawing emitters in play builds no capture pipeline.
JAGE_TEST(floor, replayed_pipeline_list_builds_no_capture_pipeline_in_play) {
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 64;
    settings.height = 36;
    settings.msaa = 1;
    settings.scene_clipmap = rn::SceneClipmapTier::Off;
    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        std::vector<std::uint8_t> list;
        {
            std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "capture pipeline census");
            if (dev == nullptr) continue;
            rn::Renderer renderer(*dev);
            std::string error;
            JAGE_CHECK(renderer.init(error));
            r::record_pipelines(true);
            JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
            list = r::recorded_pipelines();
            r::record_pipelines(false);
        }
        std::size_t listed_capture = 0;
        for (const r::ListedPipeline& lp : r::describe_pipeline_list(list))
            if (!lp.capture_outputs.empty()) ++listed_capture;
        const auto run_play = [&](bool replay, std::size_t& replayed_out) -> std::size_t {
            std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "capture pipeline replay");
            if (dev == nullptr) return 0;
            replayed_out = replay ? r::replay_pipelines(*dev, list) : 0;
            rn::Renderer renderer(*dev);
            std::string error;
            r::note_objects(true);
            (void)r::take_noted_objects();
            JAGE_CHECK(renderer.init(error));
            vfx::attach_renderer(renderer);
            jage::ecs::World w;
            rn::TestScene ts;
            JAGE_CHECK(rn::build_test_scene(renderer, w, ts, error));
            vfx::link_vfx_components();
            const jage::ecs::Entity em = w.create<jage::scene::Transform, vfx::ParticleEmitter>();
            w.get<jage::scene::Transform>(em)->position = {0.0f, 1.0f, 0.5f};
            vfx::ParticleEmitter& m = *w.get<vfx::ParticleEmitter>(em);
            m.auto_random_seed = false;
            m.seed = 7;
            m.playing = true;
            m.path = vfx::ParticlePath::Cpu;
            m.max_particles = 200;
            m.start_lifetime = vfx::constant(1);
            m.emission_rate = vfx::constant(120);
            m.start_size = vfx::constant(0.1f);
            vfx::System& sys = vfx::system_for(w);
            jage::scene::TransformSystem transforms;
            std::vector<std::uint8_t> img;
            for (int f = 0; f < 2; ++f) {
                (void)transforms.update(w);
                sys.update(1.0f / 60.0f, 1);
                JAGE_CHECK(renderer.render_to_image(w, settings, img, error));
            }
            const std::vector<r::NotedObject> noted = r::take_noted_objects();
            r::note_objects(false);
            std::size_t built = 0;
            for (const r::NotedObject& o : noted)
                if (o.kind == "pipeline" && o.name == "vfx-particles-capture") ++built;
            vfx::release_system(w);
            vfx::detach_renderer(renderer);
            return built;
        };
        std::size_t replayed = 0, cold_replayed = 0;
        const std::size_t built_replayed = run_play(true, replayed);
        const std::size_t built_cold = run_play(false, cold_replayed);
        std::printf("    %s: %zu listed capture pipelines, replayed %zu, built in play %zu (without replay %zu)\n",
                    r::device_class_name(cls).data(), listed_capture, replayed, built_replayed, built_cold);
        JAGE_CHECK(listed_capture >= 3 && replayed > 0 && built_replayed == 0 && built_cold > 0);
    }
    jage::jobs::stop();
}
