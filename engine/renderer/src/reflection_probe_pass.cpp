// source: boost2013, w3c2026, own, manual 15 "Realtime probes"

// Reflection probes on the GPU: content, prefiltered chains, refresh and time slicing, the atlas update.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include "shader_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr int kMaxProbeShift = 12;

struct ProbeRange {
    float peak = 0;
    bool faint = false;

    void include(float channel) {
        peak = std::max(peak, channel);
        if (channel > 0 && channel < 0x1p-14f) faint = true;
    }

    int shift() const {
        if (!faint && peak >= 0x1p-10f) return 0;
        int stops = kMaxProbeShift;
        while (stops > 0 && std::ldexp(peak, stops) > 64512.0f) --stops;
        return stops;
    }
};

// mirrors ProbePush in probe_bake.slang
struct ProbePush {
    std::uint32_t source = 0, face_size = 0, target_size = 0, clamp_ldr = 0, origin_x = 0, origin_y = 0;
    float intensity = 1;
    std::uint32_t pad = 0;
};
static_assert(sizeof(ProbePush) == 32, "ProbePush mirrors probe_bake.slang");
// mirrors BakePush in environment_bake.slang
struct BakePush {
    std::uint32_t target_size = 0, source = 0, source_size = 0, source_mips = 0, mip = 0, origin_x = 0, origin_y = 0, ambient_mode = 0;
    float intensity = 1;
    std::uint32_t pad0 = 0, pad1 = 0, pad2 = 0;
    float sky[4] = {}, equator[4] = {}, ground[4] = {};
};
static_assert(sizeof(BakePush) == 96, "BakePush mirrors environment_bake.slang");

// JAGE's capture faces in strip order +X, -X, +Y, -Y, +Z, -Z (probe_bake.slang holds the same table)
constexpr float kFaceForward[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
constexpr float kFaceUp[6][3] = {{0, 1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}};

// step codes of a probe update
constexpr int kStepFace = 0;          // 0..5: one face
constexpr int kStepAllFaces = 10;     // the six faces
constexpr int kStepSource = 20;       // the octahedral raster and the source's mips
constexpr int kStepConvolve = 30;     // 30 + m: chain mip m
constexpr int kBands = 4;
constexpr int kStepBand = kStepConvolve - kBands;  // one band of chain mip 1
constexpr int kStepCopy = 40;         // staging into the chain: the update becomes visible
constexpr int kStepFinish = 41;       // the chain was written directly: the update is visible

constexpr std::int64_t kProbeWaitNs = 20'000'000'000;  // a capture beside the frames waits this long at most for its light and its shaders
constexpr std::uint32_t kProbeQuietFrames = 2;         // with nothing more on its way around an On Awake probe, before it is captured again
constexpr std::uint32_t kProbeFacesPerFrame = 6;       // of the captures drawn once: each face beside the frames has a graph of its own
constexpr std::uint32_t kProbeStepsPerFrame = 4;       // of the Baked and Custom probes' new content beside the frames, over all of them
constexpr std::size_t kProbeUploadBytes = std::size_t{8} << 20;  // of one probe's faces a step
constexpr std::uint32_t kProbeWorkIdleFrames = 120;
bool probe_late(std::int64_t asked_ns) { return platform::monotonic_ns() - asked_ns >= kProbeWaitNs; }
std::uint32_t blit_program_of(r::Format atlas) { return atlas == r::Format::RG11B10Float ? 0u : atlas == r::Format::RGBA16Float ? 1u : 2u; }

std::uint64_t mix(std::uint64_t h, std::uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h; }

// One frame unsliced, nine with all faces at once, fourteen with a face per frame.
std::vector<std::vector<int>> schedule(ReflectionProbeTimeSlicing slicing) {
    std::vector<std::vector<int>> s;
    if (slicing == ReflectionProbeTimeSlicing::NoTimeSlicing) {
        std::vector<int> all = {kStepAllFaces, kStepSource};
        for (int m = 1; m < static_cast<int>(kReflectionProbeMips); ++m) all.push_back(kStepConvolve + m);
        all.push_back(kStepConvolve);
        all.push_back(kStepCopy);
        s.push_back(all);
        return s;
    }
    if (slicing == ReflectionProbeTimeSlicing::IndividualFaces) for (int f = 0; f < 6; ++f) s.push_back({kStepFace + f});
    else s.push_back({kStepAllFaces});
    s.push_back({kStepSource});
    for (int band = 0; band < kBands; ++band) s.push_back({kStepBand + band});
    s.push_back({kStepConvolve + 2});
    auto& tail = s.emplace_back();
    for (int m = 3; m < static_cast<int>(kReflectionProbeMips); ++m) tail.push_back(kStepConvolve + m);
    tail.push_back(kStepConvolve);
    s.push_back({kStepCopy});
    return s;
}

// R11G11B10 unsigned floats (5-bit exponent, 6 or 5 bit mantissa, no sign)
float small_float(std::uint32_t bits, int mantissa_bits) {
    const std::uint32_t e = bits >> mantissa_bits, m = bits & ((1u << mantissa_bits) - 1u);
    if (e == 0) return std::ldexp(static_cast<float>(m), -14 - mantissa_bits);
    if (e == 31) return m == 0 ? 1e30f : 0.0f;
    return std::ldexp(1.0f + static_cast<float>(m) / static_cast<float>(1u << mantissa_bits), static_cast<int>(e) - 15);
}
float half_bits(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, mant = h & 1023;
    float v;
    if (exp == 0) v = std::ldexp(static_cast<float>(mant), -24);
    else if (exp == 31) v = mant ? 0.0f : 1e30f;
    else v = std::ldexp(static_cast<float>(mant | 1024), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}

// The baked faces, box-filtered down to the probe's size, in the format its faces texture has.
void stage_probe_faces(StagedProbeFaces& out) {
    const assets::Image& img = *out.image;
    const std::uint32_t face = out.face;
    const auto texel = [&](std::uint32_t x, std::uint32_t y, int c) -> float {
        const std::size_t i = (static_cast<std::size_t>(y) * img.width + x) * 4 + static_cast<std::size_t>(c);
        if (img.format == assets::PixelFormat::RGBA32F) { float v; std::memcpy(&v, img.pixels.data() + i * 4, 4); return v; }
        if (img.format == assets::PixelFormat::RGBA16) { std::uint16_t v; std::memcpy(&v, img.pixels.data() + i * 2, 2); return static_cast<float>(v) / 65535.0f; }
        const float v = static_cast<float>(img.pixels[i]) / 255.0f;
        return img.srgb && c < 3 ? assets::srgb_to_linear(v) : v;
    };
    std::vector<float> filtered = downsample_probe_strip(img.height, face, texel);
    out.shift = 0;
    if (out.hdr && !out.srgb) {
        ProbeRange range;
        for (std::size_t i = 0; i < filtered.size(); ++i) if ((i & 3u) != 3u) range.include(filtered[i]);
        out.shift = range.peak > 0 ? range.shift() : 0;
        if (out.shift > 0)
            for (std::size_t i = 0; i < filtered.size(); ++i) if ((i & 3u) != 3u) filtered[i] = std::ldexp(filtered[i], out.shift);
    }
    const std::size_t row = std::size_t{face} * 6 * (out.srgb ? 4u : 8u);
    out.pitch = static_cast<std::uint32_t>((row + 255u) & ~std::size_t{255});
    out.rows.assign(std::size_t{out.pitch} * face, 0);
    const std::size_t channels = std::size_t{face} * 6 * 4;
    for (std::uint32_t y = 0; y < face; ++y) {
        std::uint8_t* to = out.rows.data() + std::size_t{y} * out.pitch;
        const float* from = filtered.data() + y * channels;
        for (std::size_t i = 0; i < channels; ++i) {
            if (!out.srgb) { const std::uint16_t h = assets::half_from_float(from[i]); std::memcpy(to + i * 2, &h, 2); continue; }
            const float c = std::clamp(from[i], 0.0f, 1.0f);
            const float enc = (i & 3u) < 3u ? (c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f) : c;
            to[i] = static_cast<std::uint8_t>(std::clamp(enc, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
    out.image.reset();
}
}  // namespace

void Renderer::release_probe(ProbeGpu& g) {
    leave_probe_work(g);
    if (g.chain.valid()) { device_.destroy(g.chain); g.chain = {}; }
}

void Renderer::destroy_probe_work(ProbeWork& w) {
    for (r::TextureHandle* t : {&w.faces, &w.source, &w.staging}) if (t->valid()) { device_.destroy(*t); *t = {}; }
}

// A set of working copies that lies free, else a new one.
bool Renderer::take_probe_work(ProbeGpu& g) {
    if (g.work == nullptr) {
        const auto free = std::ranges::find_if(probe_work_, [&](const auto& w) { return !w->taken && w->face_size == g.face_size && w->faces_format == g.faces_format && w->ready(device_); });
        g.work = free != probe_work_.end() ? free->get() : probe_work_.emplace_back(std::make_unique<ProbeWork>()).get();
        g.work->taken = true;
    }
    ProbeWork& w = *g.work;
    // A sliced or continuous capture may span several frames and queues.
    for (std::size_t q = 0; q < w.submitted.size(); ++q) camera_submitted_[q] = std::max(camera_submitted_[q], w.submitted[q]);
    r::TextureDesc d;
    d.format = g.faces_format;
    d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    if (!w.faces.valid()) {
        w.face_size = g.face_size;
        w.faces_format = g.faces_format;
        d.width = g.face_size * 6; d.height = g.face_size;
        d.name = "probe-work-faces";
        w.faces = device_.create_texture(d);
        d.format = env_half_format_;
        d.width = d.height = g.layout.height;
        d.mips = static_cast<std::uint32_t>(std::bit_width(g.layout.height));
        d.name = "probe-work-source";
        w.source = device_.create_texture(d);
    }
    if (g.live && !w.staging.valid()) {
        d.format = env_half_format_;
        d.width = g.layout.width; d.height = g.layout.height;
        d.mips = 1;
        d.name = "probe-work-chain";
        w.staging = device_.create_texture(d);
    }
    if (w.faces.valid() && w.source.valid() && (!g.live || w.staging.valid())) return true;
    destroy_probe_work(w);
    std::erase_if(probe_work_, [&](const auto& one) { return one.get() == g.work; });
    g.work = nullptr;
    return false;
}

void Renderer::submit_probe_work(ProbeWork& work, rg::Graph& graph) {
    graph.execute();
    for (std::size_t q = 0; q < work.submitted.size(); ++q) {
        const auto value = graph.submitted(static_cast<r::QueueType>(q));
        work.submitted[q] = std::max(work.submitted[q], value);
        camera_submitted_[q] = std::max(camera_submitted_[q], value);
    }
}

void Renderer::leave_probe_work(ProbeGpu& g) {
    if (g.work == nullptr) return;
    g.work->taken = false;
    g.work->left_frame = frame_;
    g.work = nullptr;
}

void Renderer::trim_probe_work() {
    ProbeWork* spare = nullptr;
    for (const auto& w : probe_work_) {
        if (w->taken || !w->ready(device_) || frame_ - w->left_frame >= kProbeWorkIdleFrames) continue;
        if (!spare || frame_ - w->left_frame < frame_ - spare->left_frame) spare = w.get();
    }
    std::erase_if(probe_work_, [&](const auto& w) {
        if (w->taken || w.get() == spare || !w->ready(device_)) return false;
        destroy_probe_work(*w);
        return true;
    });
}

void Renderer::drop_next_probe(std::uint64_t entity) {
    const auto it = probe_next_.find(entity);
    if (it == probe_next_.end()) return;
    release_probe(*it->second);
    probe_next_.erase(it);
}

r::Format Renderer::probe_upload_format_for(const RenderSettings& settings) const noexcept {
    if (!scene_hdr_active(settings)) return r::Format::RGBA8Srgb;
    return env_half_format_;
}

r::Format Renderer::probe_atlas_format_for(const RenderSettings& settings) const noexcept {
    if (!scene_hdr_active(settings)) return r::Format::RGBA8Srgb;
    const std::uint32_t need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    if (!settings.reflection_probe_atlas_rgba16f && device_.supports_format(r::Format::RG11B10Float, need)) return r::Format::RG11B10Float;
    if (device_.supports_format(r::Format::RGBA16Float, need)) return r::Format::RGBA16Float;
    return r::Format::RGBA8Srgb;
}

void Renderer::release_world_probes() {
    planar_gpu_.clear();
    planar_frame_.clear();
    for (auto* probes : {&probe_gpu_, &probe_next_}) { for (auto& [id, g] : *probes) release_probe(*g); probes->clear(); }
    probe_every_frame_warned_.clear();
    {
        std::lock_guard lock(probe_mutex_);
        arrivals_ = {};
        probe_captures_.clear();
    }
    probe_atlas_.reset();  // the atlas cache is keyed by probe entity; prepare_reflection_probes rebuilds the atlas and its texture
}

void Renderer::destroy_reflection_probes() {
    for (auto* probes : {&probe_gpu_, &probe_next_}) { for (auto& [id, g] : *probes) release_probe(*g); probes->clear(); }
    for (const auto& w : probe_work_) destroy_probe_work(*w);
    probe_work_.clear();
    if (probe_atlas_tex_.valid()) device_.destroy(probe_atlas_tex_);
    if (probe_atlas_old_.valid()) device_.destroy(probe_atlas_old_);
    for (auto& [side, image] : planar_images_) device_.destroy(image.handle);
    planar_images_.clear();
    planar_gpu_.clear();
    planar_frame_.clear();
    probe_atlas_tex_ = {};
    probe_atlas_old_ = {};
    probe_graph_.reset();
}

// One render graph for the probe passes whose caller waits; its lists, pools and heap are reused.
rg::Graph& Renderer::probe_graph() JAGE_LIFETIMEBOUND {
    if (probe_graph_ == nullptr) probe_graph_ = std::make_unique<rg::Graph>(device_);
    return *probe_graph_;
}

// The finished picture of a probe, what the atlas copies from; `live`: a new one is made beside it.
bool Renderer::ensure_probe_chain(ProbeGpu& g, std::uint32_t face_size, bool live, r::Format faces_format) {
    if (g.face_size == face_size && g.faces_format == faces_format && g.chain.valid() && g.live == live) return true;
    release_probe(g);
    g.face_size = face_size;
    g.faces_format = faces_format;
    g.live = live;
    g.layout = probe_chain_layout(face_size);
    r::TextureDesc d;
    d.format = env_half_format_;
    d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    d.width = g.layout.width; d.height = g.layout.height;
    d.name = "probe-chain";
    g.chain = device_.create_texture(d);
    g.chain_state = r::ResourceState::Common;
    g.texture_id = ++probe_texture_ids_;
    g.update_count = 0;
    g.has_content = false;
    g.frame_step = -1;
    return g.chain.valid();
}

bool Renderer::capture_probe_faces(ecs::World& world, const RenderSettings& settings, const ExtractedReflectionProbe& probe, ProbeGpu& g, std::uint32_t first_face, std::uint32_t faces, bool beside) {
    // the main camera's history stays: a capture neither moves velocities nor fades LODs
    const ExtractedCamera main_camera = camera_;
    const float saved_exposure = frame_pre_exposure_;
    const auto fade_states = lod_fade_states_;
    const Mat4 prev_vp = prev_view_projection_;
    const bool had_prev = has_prev_camera_;
    const PostSettings post = post_;
    RenderSettings cs = settings;
    cs.width = cs.height = g.face_size;
    cs.msaa = 1;                         // one sample per capture texel
    cs.post = false;
    cs.aa_method = AaMethod::None;
    cs.debug_view = 0;
    cs.shadow_distance = probe.probe.shadow_distance;  // the probe's Shadow Distance overrides the quality setting
    cs.environment_beside = beside && settings.environment_beside;  // what a capture shades with stays in its probe: one at once bakes the newest
    capture_frame_ev100_ = probe_frame_ev100(settings);
    screen_msaa_ = temporal_asked(settings) ? 1u : std::min(settings.msaa, screen_samples(main_camera));
    capturing_ = true;
    capture_beside_ = beside;
    capture_plants_ = !probe.probe.exclude_vegetation;
    const std::uint32_t plant_commands = vegetation_commands_.load(std::memory_order_relaxed);  // the camera's of the frame before
    bool ok = true;
    for (std::uint32_t f = first_face; f < first_face + faces && ok; ++f) {
        Camera cam;
        cam.fov = 90;
        cam.near_plane = probe.probe.near_clip;
        cam.far_plane = probe.probe.far_clip;
        cam.layers = probe.probe.culling_mask;
        cam.clear_flags = probe.probe.clear_flags == ReflectionProbeClearFlags::Skybox ? CameraClearFlags::Skybox : CameraClearFlags::SolidColor;
        cam.clear_color = probe.probe.background;
        cam.msaa = 1;
        cam.exposure_mode = ExposureMode::Fixed; cam.ev100 = static_cast<float>(kReferenceEv100 - g.capture_shift); cam.exposure_compensation = 0;
        cam.post_processing = false;
        const schema::Vec3 fwd{kFaceForward[f][0], kFaceForward[f][1], kFaceForward[f][2]}, up{kFaceUp[f][0], kFaceUp[f][1], kFaceUp[f][2]};
        const schema::Vec3 right = cross(fwd, up);
        Mat4 w;
        for (int row = 0; row < 3; ++row) {
            const float rr[3] = {right.x, right.y, right.z}, uu[3] = {up.x, up.y, up.z}, ff[3] = {fwd.x, fwd.y, fwd.z};
            w.at(row, 0) = rr[row]; w.at(row, 1) = uu[row]; w.at(row, 2) = -ff[row];
        }
        w.at(0, 3) = probe.position.x; w.at(1, 3) = probe.position.y; w.at(2, 3) = probe.position.z;
        capture_camera_.camera = cam;
        capture_camera_.world = w;
        capture_camera_.valid = true;
        capture_x_ = f * g.face_size;
        rg::Graph& graph = beside ? next_camera_graph() : probe_graph();
        if (!beside) graph.begin();
        wait_for_cameras(graph);  // the faces draw what copies outside the graph wrote (order_after, staged textures, skinning)
        const std::size_t uploads = store_pending_.size();
        const rg::TextureId target = graph.import_texture(g.work->faces, g.work->faces_state, "probe-faces");
        render(world, graph, target, cs);
        graph.export_resource(target, r::ResourceState::ShaderRead);
        if (graph.compile()) {
            submit_probe_work(*g.work, graph);
        } else {
            ok = false;
            recover_store_uploads(uploads);
        }
        if (!beside) device_.wait_idle();
        if (ok) g.work->faces_state = r::ResourceState::ShaderRead;
    }
    capturing_ = capture_beside_ = capture_plants_ = false;
    vegetation_commands_.store(plant_commands, std::memory_order_relaxed);
    capture_x_ = 0;
    camera_ = main_camera;
    frame_pre_exposure_ = saved_exposure;
    lod_fade_states_ = fade_states;
    prev_view_projection_ = prev_vp;
    has_prev_camera_ = had_prev;
    post_ = post;
    return ok;
}

bool Renderer::run_probe_steps(ProbeGpu& g, const ExtractedReflectionProbe& probe, std::span<const int> steps, bool beside) {
    if (steps.empty()) return true;
    rg::Graph& graph = beside ? next_camera_graph() : probe_graph();
    if (!beside) graph.begin();
    wait_for_cameras(graph);
    const std::uint32_t n = g.face_size, source_size = g.layout.height, source_mips = static_cast<std::uint32_t>(std::bit_width(source_size));
    ProbeWork& w = *g.work;
    rg::TextureId faces_id, source_id, target_id, chain_id;
    auto faces = [&] { if (!faces_id.valid()) faces_id = graph.import_texture(w.faces, w.faces_state, "probe-faces"); return faces_id; };
    auto source = [&] { if (!source_id.valid()) source_id = graph.import_texture(w.source, w.source_state, "probe-source"); return source_id; };
    auto chain = [&] { if (!chain_id.valid()) chain_id = graph.import_texture(g.chain, g.chain_state, "probe-chain"); return chain_id; };
    auto target = [&] { if (!target_id.valid()) target_id = g.live ? graph.import_texture(w.staging, w.staging_state, "probe-chain-staging") : chain(); return target_id; };
    auto name = [&](std::string text) { probe_pass_names_.push_back(std::move(text)); return std::string_view(probe_pass_names_.back()); };
    for (const int step : steps) {
        ++probe_chain_passes_;
        if (step == kStepSource) {
            // Octahedral raster at mip 0 size: the six faces resampled, or a Custom probe's cube as a cube sky.
            r::TextureDesc rd;
            rd.width = rd.height = source_size;
            rd.format = env_raster_format_;
            rd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            rd.name = "probe-raster";
            const rg::TextureId raster = graph.create_texture(rd);
            rg::PassDesc rp;
            rp.name = name("probe-raster");
            rg::PassAttachment ra;
            ra.texture = raster;
            ra.load = r::LoadOp::Clear;
            ra.store = r::StoreOp::Store;
            rp.colors = {ra};
            if (g.type == ReflectionProbeType::Custom) {
                SkyboxMaterial cube;
                cube.shader = std::string(kCubeSky);
                cube.textures["cube"] = "probe-cube";
                SkyInputs in;
                in.textures["cube"] = g.cube;
                in.sampler = textures_->sampler();
                const GpuSkyParams params = sky_params(&cube, in);
                const r::BufferHandle sky = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), r::BufferUsage::Constant, "probe-cube-sky");
                const rg::BufferId sky_id = graph.import_buffer(sky, r::ResourceState::Common, "probe-cube-sky");
                rp.reads = {rg::ResourceUse{sky_id, rg::Access::ShaderRead}};
                rp.execute = [this, sky_id, source_size, params](rg::PassContext& ctx) {
                    ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(source_size), static_cast<float>(source_size), 0, 1});
                    ctx.list.set_scissor(r::Rect{0, 0, source_size, source_size});
                    ctx.list.set_pipeline(bake_raster_->pipeline());
                    bind_sky_block(ctx.list, slot_bake_raster_sky_, ctx.buffer(sky_id), params);
                    BakePush b;
                    b.target_size = source_size;
                    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                    ctx.list.draw(3, 1, 0, 0);
                };
            } else {
                const rg::TextureId f = faces();
                rp.reads = {rg::ResourceUse{f, rg::Access::ShaderRead}};
                const PostProgram* prog = probe_faces_program_;
                const std::uint32_t clamp_ldr = (!probe.probe.hdr || g.faces_format == r::Format::RGBA8Srgb) ? 1u : 0u;
                rp.execute = [this, prog, f, n, source_size, clamp_ldr](rg::PassContext& ctx) {
                    ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(source_size), static_cast<float>(source_size), 0, 1});
                    ctx.list.set_scissor(r::Rect{0, 0, source_size, source_size});
                    ctx.list.set_pipeline(prog->pipeline());
                    ProbePush push;
                    push.source = device_.bindless_index(ctx.texture(f));
                    push.face_size = n; push.target_size = source_size; push.clamp_ldr = clamp_ldr;
                    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                    ctx.list.draw(3, 1, 0, 0);
                };
            }
            (void)graph.add_pass(std::move(rp));
            const rg::TextureId src = source();
            for (std::uint32_t m = 0; m < source_mips; ++m) {
                const std::uint32_t size = std::max(source_size >> m, 1u);
                rg::PassDesc p;
                p.name = name("probe-source-" + std::to_string(m));
                rg::PassAttachment a;
                a.texture = src;
                a.mip = m;
                a.load = r::LoadOp::Clear;
                a.clear[3] = 0.0f;
                a.store = r::StoreOp::Store;
                p.colors = {a};
                p.reads = {rg::ResourceUse{raster, rg::Access::ShaderRead}};
                const PostProgram* prog = bake_sky_;
                p.execute = [this, prog, raster, size, m, source_size](rg::PassContext& ctx) {
                    ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1});
                    ctx.list.set_scissor(r::Rect{0, 0, size, size});
                    ctx.list.set_pipeline(prog->pipeline());
                    BakePush b;
                    b.target_size = size; b.mip = m;
                    b.source = device_.bindless_index(ctx.texture(raster));
                    b.source_size = source_size;
                    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                    ctx.list.draw(3, 1, 0, 0);
                };
                (void)graph.add_pass(std::move(p));
            }
        } else if (step >= kStepBand && step < kStepConvolve + static_cast<int>(kReflectionProbeMips)) {
            // Filter one mip into its padded square.
            const bool banded = step < kStepConvolve;
            const auto m = banded ? 1u : static_cast<std::uint32_t>(step - kStepConvolve);
            if (m >= g.layout.mips) continue;
            const rg::TextureId src = source(), dst = target();
            const std::uint32_t padded = g.layout.size[m], x0 = g.layout.offset[m];
            const std::uint32_t rows = banded ? padded / kBands : padded;
            const std::uint32_t y = banded ? static_cast<std::uint32_t>(step - kStepBand) * rows : 0u;
            const r::Rect area{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y), padded, rows};
            if (m != 0) probe_filter_texels_ += std::uint64_t{area.width} * area.height;
            rg::PassDesc p;
            p.name = name("probe-convolve-" + std::to_string(m));
            rg::PassAttachment a;
            a.texture = dst;
            a.load = g.target_cleared ? r::LoadOp::Load : r::LoadOp::Clear;  // the update's first write clears: no stale texels
            a.store = r::StoreOp::Store;
            a.clear[0] = a.clear[1] = a.clear[2] = 0; a.clear[3] = 1;
            g.target_cleared = true;
            p.colors = {a};
            p.reads = {rg::ResourceUse{src, rg::Access::ShaderRead}};
            const PostProgram* prog = bake_convolve_;
            p.execute = [this, prog, src, padded, x0, area, m, source_size, source_mips](rg::PassContext& ctx) {
                ctx.list.set_viewport(r::Viewport{static_cast<float>(x0), 0, static_cast<float>(padded), static_cast<float>(padded), 0, 1});
                ctx.list.set_scissor(area);
                ctx.list.set_pipeline(prog->pipeline());
                BakePush b;
                b.target_size = padded; b.mip = m; b.origin_x = x0; b.origin_y = 0;
                b.source = device_.bindless_index(ctx.texture(src));
                b.source_size = source_size; b.source_mips = source_mips;
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(p));
        } else if (step == kStepCopy) {
            const rg::TextureId src = target(), dst = chain();
            rg::PassDesc p;
            p.name = name("probe-chain-copy");
            p.queue = beside ? r::QueueType::Graphics : r::QueueType::Copy;  // the frame before may still read the chain, on the graphics queue
            p.reads = {rg::ResourceUse{src, rg::Access::CopySource}};
            p.writes = {rg::ResourceUse{dst, rg::Access::CopyDest}};
            p.side_effects = true;
            p.execute = [src, dst](rg::PassContext& ctx) { r::TextureRegion all; ctx.list.copy_texture(ctx.texture(src), all, ctx.texture(dst), all); };
            (void)graph.add_pass(std::move(p));
        }
    }
    for (const auto& [id, state] : {std::pair<rg::TextureId, r::ResourceState*>{faces_id, &w.faces_state}, {source_id, &w.source_state}, {chain_id, &g.chain_state}}) {
        if (!id.valid()) continue;
        graph.export_resource(id, r::ResourceState::ShaderRead);
        *state = r::ResourceState::ShaderRead;
    }
    if (g.live && target_id.valid()) { graph.export_resource(target_id, r::ResourceState::ShaderRead); w.staging_state = r::ResourceState::ShaderRead; }
    const bool ok = graph.compile();
    if (ok) {
        submit_probe_work(*g.work, graph);
    }
    if (!beside) device_.wait_idle();
    for (const int step : steps) {
        if (ok && (step == kStepCopy || step == kStepFinish)) {
            ++g.update_count;
            g.has_content = true;
            g.inverse_scale = std::ldexp(1.0f, -g.capture_shift);
        }
    }
    return ok;
}

// the whole stops a picture of this frame is stored brighter by, so a dark room keeps its light in the atlas
int Renderer::probe_capture_stops(const RenderSettings& settings, bool& automatic, bool& metered) const {
    // Probes run before this frame resolves the camera's histogram.
    automatic = settings.auto_exposure && camera_.camera.exposure_mode == ExposureMode::Auto && scene_hdr_active(settings);
    metered = automatic && exposure_started_ && exposure_camera_ == camera_.entity && std::isfinite(exposure_ev100_);
    const int stops = metered ? static_cast<int>(std::clamp(kReferenceEv100 - exposure_ev100_, 0.0, double(kMaxProbeShift)))
                              : std::ilogb(unmetered_pre_exposure(camera_.camera));
    return std::clamp(stops, 0, kMaxProbeShift);
}

bool Renderer::probe_programs_ready(bool cube) const {
    bool ready = true;
    const PostProgram* needed[] = {probe_faces_program_, bake_sky_, bake_convolve_, probe_blit_program_[blit_program_of(probe_atlas_format_)], cube ? bake_raster_ : nullptr};
    for (const PostProgram* p : needed) if (p != nullptr && !p->ready_off_frame()) ready = false;
    return ready;
}

// A Baked or Custom probe's new content while the frames show what the probe holds: faces made on a worker, then a copy or a step of its chain a frame.
bool Renderer::renew_probe_beside(const ExtractedReflectionProbe& p, ProbeGpu& shown, const ProbeWant& want, std::uint32_t& steps) {
    const std::uint64_t entity = p.entity;
    if (const auto it = probe_next_.find(entity); it != probe_next_.end()) {
        const ProbeGpu& n = *it->second;
        if (n.type != want.type || n.content_key != want.key || n.face_size != want.face || n.faces_format != want.format) drop_next_probe(entity);
    }
    std::unique_ptr<ProbeGpu>& slot = probe_next_[entity];
    if (slot == nullptr) {
        slot = std::make_unique<ProbeGpu>();
        slot->face_size = want.face;
        slot->faces_format = want.format;
        slot->type = want.type;
        slot->content_key = want.key;
        slot->cube = want.cube;
        slot->ask = ++probe_asks_;
        slot->asked_ns = platform::monotonic_ns();
        if (want.image != nullptr) {
            slot->staged = std::make_shared<StagedProbeFaces>();
            slot->staged->image = want.image;
            slot->staged->face = want.face;
            slot->staged->hdr = p.probe.hdr;
            slot->staged->srgb = want.format == r::Format::RGBA8Srgb;
            jobs::run(jobs::JobDesc{.name = "renderer.probe_faces", .subsystem = "renderer", .fn = [s = slot->staged] { stage_probe_faces(*s); s->done.store(true, std::memory_order_release); }, .top_level = true, .background = true});
        }
    }
    ProbeGpu& n = *slot;
    const auto comes = [&n] { return !probe_late(n.asked_ns); };
    if (steps != 0 && !n.chain.valid()) {
        --steps;
        if (ensure_probe_chain(n, want.face, false, want.format)) return comes();
        drop_next_probe(entity);
        return false;
    }
    if (steps == 0 || !probe_programs_ready(want.type == ReflectionProbeType::Custom) || (n.staged != nullptr && !n.staged->done.load(std::memory_order_acquire))) return comes();
    --steps;
    if (!take_probe_work(n)) { drop_next_probe(entity); return false; }
    if (n.staged != nullptr && n.rows < n.face_size) {
        StagedProbeFaces& s = *n.staged;
        const std::uint32_t first = n.rows, count = std::min(n.face_size - first, std::max(1u, static_cast<std::uint32_t>(kProbeUploadBytes / s.pitch))), width = n.face_size * 6, pitch = s.pitch;
        const r::BufferHandle rows = frame_buffer(std::span<const std::uint8_t>(s.rows).subspan(std::size_t{first} * pitch, std::size_t{count} * pitch), r::BufferUsage::CopySource, "probe-faces-staging");
        rg::Graph& graph = next_camera_graph();
        wait_for_cameras(graph);
        const rg::TextureId faces = graph.import_texture(n.work->faces, n.work->faces_state, "probe-faces");
        rg::PassDesc c;
        c.name = "probe-faces-upload";
        c.writes = {rg::ResourceUse{faces, rg::Access::CopyDest}};
        c.side_effects = true;
        c.execute = [faces, rows, first, count, width, pitch](rg::PassContext& ctx) {
            r::TextureRegion band;
            band.y = first; band.width = width; band.height = count;
            ctx.list.copy_buffer_to_texture(rows, 0, pitch, ctx.texture(faces), band);
        };
        (void)graph.add_pass(std::move(c));
        graph.export_resource(faces, r::ResourceState::ShaderRead);
        if (!graph.compile()) return comes();
        submit_probe_work(*n.work, graph);
        n.work->faces_state = r::ResourceState::ShaderRead;
        n.capture_shift = s.shift;
        n.rows += count;
        if (n.rows == n.face_size) n.frame_step = 0;
        return comes();
    }
    // the source, then a mip of the chain a frame; the last one ends it
    const int step = std::max(n.frame_step, 0), last = static_cast<int>(n.layout.mips);
    std::vector<int> now = {step == 0 ? kStepSource : kStepConvolve + step - 1};
    if (step == last) now.push_back(kStepFinish);
    if (!run_probe_steps(n, p, now, true)) return comes();
    n.frame_step = step + 1;
    if (step < last) return comes();
    n.frame_step = -1;
    n.staged.reset();
    n.fade_ask = std::exchange(n.ask, 0u);
    n.bare = shown.bare && !shown.has_content;
    if (shown.has_content) { n.fade_from_ns = shown.fade_from_ns; n.share = shown.share; }
    leave_probe_work(n);
    release_probe(shown);
    shown = std::move(n);
    probe_next_.erase(entity);
    return false;
}

// Where a frame was shown without a probe's content, the first one takes over from the sky's reflection.
bool Renderer::fade_probes_in(const RenderSettings& settings) {
    const bool fades = settings.reflection_probes_beside && settings.reflection_probe_fade > 0;
    const std::int64_t now = platform::monotonic_ns();
    bool under_way = false;
    for (auto& [id, slot] : probe_gpu_) {
        ProbeGpu& g = *slot;
        if (!g.has_content) { g.bare = fades; g.fade_from_ns = 0; g.share = 1; continue; }
        if (std::exchange(g.bare, false) && fades) g.fade_from_ns = now;
        if (g.fade_from_ns == 0) continue;
        g.share = fades ? static_cast<float>(std::clamp(static_cast<double>(now - g.fade_from_ns) / 1e9 / static_cast<double>(settings.reflection_probe_fade), 0.0, 1.0)) : 1.0f;
        if (g.share >= 1) g.fade_from_ns = 0;
        else under_way = true;
    }
    return under_way;
}

bool Renderer::probe_may_start(ProbeGpu& g, const RenderSettings& settings, bool patient) {
    if (patient && g.ask == 0) {
        g.ask = ++probe_asks_;
        g.asked_frame = frame_;
        g.asked_ns = platform::monotonic_ns();
        g.environment.reset();
    }
    const bool ready = probe_programs_ready(false);
    if (!ready || !patient || probe_late(g.asked_ns)) return ready;
    if (g.asked_frame == frame_) return false;  // this frame names the environment of the scene the probe is in
    if (!g.environment) g.environment = env_asked_change_;
    return env_shown_change_ != 0 && (settings.environment_amortised || static_cast<std::int32_t>(env_shown_change_ - *g.environment) >= 0);
}

// Whether a program its faces lacked at their last draw is still in the making; another's, or a camera's, holds no capture.
bool Renderer::probe_lacks_programs(const ProbeGpu& g) const {
    return jobs_left(g.programs) != 0 || (g.passes && r::lazy_work().unfinished != 0) || physical_waits_.load(std::memory_order_relaxed);
}

Renderer::ProbeWaits Renderer::reflection_probe_waits() const {
    std::lock_guard lock(probe_mutex_);
    ProbeWaits w = probe_waits_;
    w.programs = static_cast<std::uint32_t>(jobs_left(probe_programs_));
    if (w.programs != 0) w.lacks += (w.lacks.empty() ? "" : ", ") + std::to_string(w.programs) + (w.programs == 1 ? " program: " : " programs, first ") + first_job_left(probe_programs_);
    if (w.lacks.empty() && w.captures != 0) w.lacks = "its next step";
    return w;
}

bool Renderer::reflection_probes_go_on() const {
    std::lock_guard lock(probe_mutex_);
    if (probe_goes_on_) return true;
    if (probe_programs_.empty() && !probe_passes_) return false;
    return jobs_left(probe_programs_) == 0 && (!probe_passes_ || r::lazy_work().unfinished == 0);
}

bool Renderer::probe_captures_open(std::uint32_t asked) const noexcept {
    const auto of = [asked](std::uint32_t ask) { return ask != 0 && static_cast<std::int32_t>(ask - asked) <= 0; };
    for (const auto* probes : {&probe_gpu_, &probe_next_})
        for (const auto& [id, g] : *probes) if ((of(g->ask) && !probe_late(g->asked_ns)) || (g->fade_from_ns != 0 && of(g->fade_ask))) return true;
    return false;
}

schema::Vec3 Renderer::probe_place(const ExtractedReflectionProbe& p) const {
    const schema::Vec3& at = p.position;
    const core::Vec3d origin = world_origin_double();
    const core::Vec3d place = probe_grid_.level()
        ? probe_grid_.from_local({at.x + render_origin_.x, at.y + render_origin_.y, at.z + render_origin_.z})
        : core::Vec3d{origin.x + static_cast<double>(at.x), origin.y + static_cast<double>(at.y), origin.z + static_cast<double>(at.z)};
    // Round in the authored frame so a change of origin preserves the capture's place.
    const auto whole = [](double v) { return static_cast<float>(std::round(v * 1024.0) / 1024.0); };
    return {whole(place.x), whole(place.y), whole(place.z)};
}

namespace {
bool around(const schema::Vec3& at, float reach, const std::vector<local_shadows::Box>& boxes) {
    return std::ranges::any_of(boxes, [&](const local_shadows::Box& b) {
        return b.lo.x <= at.x + reach && b.hi.x >= at.x - reach && b.lo.y <= at.y + reach && b.hi.y >= at.y - reach && b.lo.z <= at.z + reach && b.hi.z >= at.z - reach;
    });
}
std::array<std::uint32_t, 12> probe_view(const ReflectionProbe& r, const schema::Vec3& at) {
    const auto of = [](float v) { return std::bit_cast<std::uint32_t>(v); };
    return {of(at.x), of(at.y), of(at.z), of(r.near_clip), of(r.far_clip), of(r.shadow_distance), of(r.background.r), of(r.background.g), of(r.background.b), of(r.background.a), r.culling_mask, static_cast<std::uint32_t>(r.clear_flags)};
}
}  // namespace

void Renderer::set_scene_arrivals(std::span<const local_shadows::Box> entered, std::vector<local_shadows::Box> coming, std::vector<local_shadows::Box> ground) {
    std::lock_guard lock(probe_mutex_);
    arrivals_.coming = std::move(coming);
    arrivals_.ground = std::move(ground);
    if (!wants_scene_arrivals()) { arrivals_.entered.clear(); return; }  // a probe that wakes later is captured with them
    for (const local_shadows::Box& b : entered) {
        if (arrivals_.entered.size() < 64) { arrivals_.entered.push_back(b); continue; }
        local_shadows::Box& all = arrivals_.entered.back();
        all = {{std::min(all.lo.x, b.lo.x), std::min(all.lo.y, b.lo.y), std::min(all.lo.z, b.lo.z)}, {std::max(all.hi.x, b.hi.x), std::max(all.hi.y, b.hi.y), std::max(all.hi.z, b.hi.z)}};
    }
}

// Assets, parts of a streamed world or plants a capture of the probe would lack now.
bool Renderer::on_its_way(const ExtractedReflectionProbe& p, const SceneArrivals& arrivals) const {
    return awaited_pending_.load(std::memory_order_relaxed) != 0 || (!p.probe.exclude_vegetation && vegetation_source_ != nullptr && vegetation_source_->grows()) ||
           (!arrivals.coming.empty() && around(probe_place(p), p.probe.far_clip, arrivals.coming));
}

// An On Awake probe is captured again when what came around it since its capture stands, or where the view follows it when it was moved.
bool Renderer::probe_outdated(ProbeGpu& g, const ExtractedReflectionProbe& p, const RenderSettings& settings, const SceneArrivals& arrivals) {
    if (!arrivals.entered.empty() && around(probe_place(p), p.probe.far_clip, arrivals.entered)) {
        if (!std::exchange(g.lacks, true)) g.lacks_from_ns = platform::monotonic_ns();
        g.quiet = 0;
    }
    if (!g.awoken || g.frame_step >= 0) return false;
    if (g.lacks) g.quiet = on_its_way(p, arrivals) ? 0 : g.quiet + 1;
    return (g.lacks && g.quiet >= kProbeQuietFrames) || (settings.reflection_probes_follow && g.view != probe_view(p.probe, probe_place(p)));
}

void Renderer::note_probe_capture(ProbeGpu& g, const ExtractedReflectionProbe& p, const SceneArrivals& arrivals) {
    g.view = probe_view(p.probe, probe_place(p));
    g.lacks = on_its_way(p, arrivals);
    g.quiet = 0;
    g.lacks_from_ns = platform::monotonic_ns();
}

void Renderer::prepare_reflection_probes(ecs::World& world, const RenderSettings& settings) {
    probe_pass_names_.clear();
    trim_probe_work();
    std::uint32_t faces_rendered = 0, patient_faces = 0, beside_steps = kProbeStepsPerFrame;
    const bool beside = settings.reflection_probes_beside;
    const bool renews = beside && jobs::started();
    bool comes = false;
    probes_come_.store(false, std::memory_order_release);
    probe_chain_passes_ = 0;
    probe_filter_texels_ = 0;
    // Recreate the atlas when its format or maximum side changes.
    const std::uint32_t device_max = std::max(device_.capabilities().max_texture_size, 16u);
    const std::uint32_t atlas_max = settings.reflection_probe_atlas_max == 0 ? device_max : std::clamp(settings.reflection_probe_atlas_max, 16u, device_max);
    const r::Format format = probe_atlas_format_for(settings);
    stats_.probe_atlas_format = format;
    const bool rebuild = probe_atlas_ == nullptr || atlas_max != probe_atlas_max_ || format != probe_atlas_format_ || !probe_atlas_tex_.valid();
    if (probe_atlas_old_.valid() && (rebuild || !probe_atlas_pending_)) {
        device_.destroy(probe_atlas_old_);
        probe_atlas_old_ = {};
    }
    if (rebuild) {
        probe_atlas_pending_ = false;
        probe_atlas_ = std::make_unique<ProbeAtlas>(atlas_max);
        probe_atlas_max_ = atlas_max;
        probe_atlas_format_ = format;
        if (probe_atlas_tex_.valid()) device_.destroy(probe_atlas_tex_);
        r::TextureDesc d;
        d.width = d.height = 1;
        d.format = format;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
        d.name = "reflection-probe-atlas";
        probe_atlas_tex_ = device_.create_texture(d);
        probe_atlas_state_ = r::ResourceState::Common;
    } else if (probe_atlas_pending_) probe_atlas_->retry_blits(probe_frame_.blits);
    const std::vector<ExtractedReflectionProbe>& probes = extractor_.reflection_probes;
    SceneArrivals arrivals;
    std::map<std::uint64_t, std::vector<std::uint32_t>> requested_ids;
    std::vector<std::uint64_t> refused;
    {
        std::lock_guard lock(probe_mutex_);
        probe_world_ = world.id();
        if (!settings.neutral_light) {
            arrivals.entered = std::exchange(arrivals_.entered, {});
            arrivals.coming = arrivals_.coming;
            arrivals.ground = arrivals_.ground;
        }
        poll_probe_copies();
        for (auto it = probe_pending_.begin(); it != probe_pending_.end();) {
            auto& [id, request] = *it++;
            if (!request.world) request.world = world.id();
            if (request.world != world.id()) continue;
            const auto* probe = world.get_read<ReflectionProbe>(ecs::Entity::from_id(request.entity));
            if (!probe || probe->type != ReflectionProbeType::Realtime) {
                refused.push_back(request.entity);
                answer_probe(id, ReflectionProbeStatus::Refused);
                continue;
            }
            if (request.submitted || settings.neutral_light) continue;
            const auto active = probe_gpu_.find(request.entity);
            if (active != probe_gpu_.end() && active->second->frame_step >= 0 && std::ranges::find(active->second->renders, id) != active->second->renders.end()) continue;
            requested_ids[request.entity].push_back(id);
        }
    }
    for (auto entity : refused)
        core::emit(core::Severity::Warning, "renderer", "reflection probe " + std::to_string(entity) + " is gone or no longer Realtime");
    if (settings.neutral_light) {
        for (auto& [id, g] : probe_gpu_) if (g->frame_step < 0) leave_probe_work(*g);
        // the probes keep what they hold of the scene's light; no frame reads or takes one
        probe_frame_.records.clear();
        probe_frame_.blits.clear();
        probe_frame_.grew = false;
        probe_records_.clear();
        probe_record_ids_.clear();
        {
            std::lock_guard lock(probe_mutex_);
            probe_waits_ = {};
            probe_programs_.clear();
            probe_passes_ = probe_goes_on_ = false;
        }
        stats_.reflection_probes = stats_.reflection_probe_stand_ins = stats_.reflection_probes_visible = stats_.probe_faces = stats_.probe_chains = stats_.probe_blits = 0;
        stats_.probe_atlas_grew = false;
        return;
    }
    bool settle = false, lack = false, due = false, again_at_once = false;
    ProbeWaits waiting;
    std::vector<std::weak_ptr<PipelineJob>> lacked_programs;
    bool lacked_passes = false, goes_on = false;
    const auto waits_for = [&waiting](std::string_view what) {
        if (waiting.lacks.find(what) == std::string::npos) waiting.lacks.append(waiting.lacks.empty() ? "" : ", ").append(what);
    };
    bool making_good = std::ranges::any_of(probe_gpu_, [](const auto& e) { return e.second->ground_made_good && e.second->frame_step >= 0; });  // one probe at a time
    // probes that are gone release their textures
    for (auto it = probe_gpu_.begin(); it != probe_gpu_.end();) {
        const bool alive = std::any_of(probes.begin(), probes.end(), [&](const ExtractedReflectionProbe& p) { return p.entity == it->first; });
        if (alive) { ++it; continue; }
        release_probe(*it->second);
        drop_next_probe(it->first);
        it = probe_gpu_.erase(it);
    }
    const std::uint32_t resolution_cap = std::clamp(std::bit_floor(std::max(settings.reflection_probe_max_resolution, 16u)), 16u, 2048u);
    bool automatic = false, metered = false;
    const int stops = probe_capture_stops(settings, automatic, metered);
    const double frame_ev = probe_frame_ev100(settings);
    for (const ExtractedReflectionProbe& p : probes) {
        std::unique_ptr<ProbeGpu>& slot = probe_gpu_[p.entity];
        if (slot == nullptr) slot = std::make_unique<ProbeGpu>();
        ProbeGpu& g = *slot;
        if (p.probe.type != ReflectionProbeType::Realtime) {
            if (g.frame_step >= 0 || g.ask != 0) {
                g.frame_step = -1;
                g.ask = 0;
                g.awoken = g.held = g.begun = false;
                g.renders.clear();
            }
            leave_probe_work(g);
        }
        if (p.probe.type == ReflectionProbeType::Baked) {
            const auto it = probe_faces_bound_.find(p.probe.baked_texture.id);
            if (it == probe_faces_bound_.end()) note_missing_part(p.probe.baked_texture.id, kProbeFacesPart);
            if (p.probe.baked_texture.id == 0 || it == probe_faces_bound_.end() || it->second->height == 0 || it->second->width != it->second->height * 6) { drop_next_probe(p.entity); g.has_content = false; g.content_key = 0; g.type = p.probe.type; continue; }
            const std::uint64_t key = mix(mix(p.probe.baked_texture.id, probe_bound_at_[p.probe.baked_texture.id]), p.probe.hdr ? 1u : 0u);
            if (g.type == p.probe.type && g.content_key == key && g.faces_format == probe_upload_format_for(settings) && g.has_content) { drop_next_probe(p.entity); continue; }
            // the baked faces, box-filtered down to the profile's resolution cap
            const std::uint32_t face = std::min(std::bit_floor(it->second->height), resolution_cap);
            if (renews) {
                comes = renew_probe_beside(p, g, ProbeWant{p.probe.type, key, face, 0, probe_upload_format_for(settings), it->second}, beside_steps) || comes;
                continue;
            }
            const core::LoadWait held("the cube of a Baked reflection probe");
            drop_next_probe(p.entity);
            if (!ensure_probe_chain(g, face, false, probe_upload_format_for(settings)) || !take_probe_work(g)) continue;
            g.type = p.probe.type;
            g.content_key = key;
            g.target_cleared = false;
            StagedProbeFaces staged;
            staged.image = it->second;
            staged.face = face;
            staged.hdr = p.probe.hdr;
            staged.srgb = g.faces_format == r::Format::RGBA8Srgb;
            stage_probe_faces(staged);
            g.capture_shift = staged.shift;
            r::BufferDesc bd;
            bd.size = staged.rows.size();
            bd.memory = r::MemoryKind::Upload;
            bd.usage = r::BufferUsage::CopySource;
            bd.name = "probe-faces-staging";
            const r::BufferHandle sb = device_.create_buffer(bd, staged.rows);
            r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "probe-faces-upload");
            cl->begin();
            const r::TextureBarrier to_copy[] = {{g.work->faces, g.work->faces_state, r::ResourceState::CopyDest}};
            cl->barrier(to_copy, {});
            r::TextureRegion region;
            cl->copy_buffer_to_texture(sb, 0, staged.pitch, g.work->faces, region);
            cl->end();
            r::CommandList* lists[] = {cl};
            device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists));
            device_.destroy_command_list(cl);
            device_.destroy(sb);
            g.work->faces_state = r::ResourceState::CopyDest;
            std::vector<int> steps = {kStepSource};
            for (int m = 0; m < static_cast<int>(kReflectionProbeMips); ++m) steps.push_back(kStepConvolve + m);
            steps.push_back(kStepFinish);
            (void)run_probe_steps(g, p, steps, false);
            leave_probe_work(g);
        } else if (p.probe.type == ReflectionProbeType::Custom) {
            const auto it = probe_cubemaps_.find(p.probe.custom_cubemap.id);
            if (it == probe_cubemaps_.end()) note_missing_part(p.probe.custom_cubemap.id, kProbeCubePart);
            const std::uint32_t cube = it == probe_cubemaps_.end() || textures_->find(it->second) == 0 ? 0u : device_.bindless_alias(textures_->find(it->second), r::kBindlessGlobalWindow);  // the cube draws as a sky: global range
            const std::uint32_t cube_face = it == probe_cubemaps_.end() ? 0u : textures_->size(it->second)[0];
            if (p.probe.custom_cubemap.id == 0 || cube == 0 || cube_face == 0) { drop_next_probe(p.entity); g.has_content = false; g.content_key = 0; g.type = p.probe.type; continue; }
            const std::uint64_t key = mix(mix(p.probe.custom_cubemap.id, probe_bound_at_[p.probe.custom_cubemap.id]), cube);
            if (g.type == p.probe.type && g.content_key == key && g.has_content) { drop_next_probe(p.entity); continue; }
            const std::uint32_t face = std::clamp(std::bit_floor(cube_face), 16u, resolution_cap);
            note_sky_texture(cube, textures_->texture(it->second));
            if (renews) {
                comes = renew_probe_beside(p, g, ProbeWant{p.probe.type, key, face, cube, probe_upload_format_for(settings), nullptr}, beside_steps) || comes;
                continue;
            }
            const core::LoadWait held("the cube of a Custom reflection probe");
            drop_next_probe(p.entity);
            if (!ensure_probe_chain(g, face, false, probe_upload_format_for(settings)) || !take_probe_work(g)) continue;
            g.type = p.probe.type;
            g.content_key = key;
            g.capture_shift = 0;
            g.cube = cube;
            g.target_cleared = false;
            std::vector<int> steps = {kStepSource};
            for (int m = 0; m < static_cast<int>(kReflectionProbeMips); ++m) steps.push_back(kStepConvolve + m);
            steps.push_back(kStepFinish);
            (void)run_probe_steps(g, p, steps, false);
            leave_probe_work(g);
        } else {
            // Realtime: refresh mode and time slicing
            drop_next_probe(p.entity);
            const std::uint32_t face = std::min(std::clamp(std::bit_floor(std::max(p.probe.resolution, 16u)), 16u, 2048u), resolution_cap);
            const std::uint64_t key = mix(mix(face, p.probe.hdr ? 1u : 0u), static_cast<std::uint64_t>(p.probe.type));
            const r::Format want_faces = env_half_format_;  // what a capture draws in: the copy into the faces converts nothing
            if (g.type != p.probe.type || g.content_key != key || g.faces_format != want_faces || !g.live || !g.chain.valid()) {
                g.face_size = 0;  // recreate: a new texture identity
                if (!ensure_probe_chain(g, face, true, want_faces)) continue;
                g.type = p.probe.type;
                g.content_key = key;
                g.awoken = g.bare_ground = false;
            }
            ReflectionProbeRefreshMode mode = p.probe.refresh_mode;
            if (mode == ReflectionProbeRefreshMode::EveryFrame && !settings.reflection_probe_every_frame) {
                mode = ReflectionProbeRefreshMode::OnAwake;
                if (!probe_every_frame_warned_[p.entity]) {
                    probe_every_frame_warned_[p.entity] = true;
                    const std::string msg = "reflection probe " + std::to_string(p.entity) + ": EveryFrame refresh is off in this profile; the probe refreshes OnAwake";
                    core::emit(core::Severity::Warning, "renderer", msg);
                }
            }
            // Only a capture drawn once takes a turn and asks the host for more frames.
            const bool patient = beside && (mode != ReflectionProbeRefreshMode::EveryFrame || !g.has_content);
            const auto req = requested_ids.find(p.entity);
            const bool requested = req != requested_ids.end() && !req->second.empty();
            const bool once = mode == ReflectionProbeRefreshMode::OnAwake, scripted = mode == ReflectionProbeRefreshMode::ViaScripting, each = mode == ReflectionProbeRefreshMode::EveryFrame;
            if (!each && g.frame_step < 0) leave_probe_work(g);
            // a render asked for waits for the ground around the probe; any capture begun without some of it is made good once when it is there
            if (!settle) probe_grid_.update(world);
            const bool ground_near = !arrivals.ground.empty() && around(probe_place(p), p.probe.far_clip, arrivals.ground), ground_comes = scripted && ground_near;
            if (!requested || !ground_comes) g.ground_from_ns = 0;
            else if (g.ground_from_ns == 0) g.ground_from_ns = platform::monotonic_ns();
            const bool called = requested && (!ground_comes || probe_late(g.ground_from_ns));
            if ((g.frame_step >= 0 || std::exchange(g.ground_unknown, false)) && ground_near && !g.ground_made_good) g.bare_ground = true;
            // a probe that stands elsewhere now has no picture to make good, and a capture that makes one good gives way to a new one
            const bool elsewhere = scripted && (g.bare_ground || g.ground_made_good) && g.view != probe_view(p.probe, probe_place(p));
            if (elsewhere) g.bare_ground = false;
            if (g.ground_made_good && g.frame_step >= 0 && (elsewhere || each || called)) { g.frame_step = -1; g.ask = 0; g.held = false; leave_probe_work(g); }
            const bool made_good = scripted && g.bare_ground && !ground_comes && g.frame_step < 0 && !making_good;
            bool again = (once && probe_outdated(g, p, settings, arrivals)) || made_good;
            if (again && !beside) again = !std::exchange(again_at_once, true);  // one cube a frame here too
            settle = true;
            if (g.frame_step < 0) {
                const int shift = p.probe.hdr && want_faces != r::Format::RGBA8Srgb ? std::clamp(stops, 0, kMaxProbeShift) : 0;
                // the first metering renews what was captured a stop or more off it, which the shift alone misses where it is capped
                const bool adjust = g.awaiting_meter && metered && (shift != g.capture_shift || std::fabs(frame_ev - g.capture_ev100) >= 1.0);
                if (metered) g.awaiting_meter = false;
                const bool start = again || (once && (!g.awoken || adjust)) || each || (scripted && g.begun) || called;
                if (!start) {
                    g.ask = 0;
                } else if ((scene_clipmap_ && scene_clipmap_->first_part_comes()) || (beside && !probe_may_start(g, settings, patient))) {  // its cells hold another place until this frame's passes ran
                    if (once) g.awoken = false;  // the next frame asks again
                    g.begun = g.begun || !scripted;
                } else {
                    g.capture_shift = shift;
                    g.capture_ev100 = frame_ev;
                    g.awaiting_meter = automatic && !metered && once;
                    g.frame_step = 0;
                    g.plan = schedule(p.probe.time_slicing);
                    g.target_cleared = false;
                    g.awoken = true;
                    note_probe_capture(g, p, arrivals);
                    g.held = false;
                    if (!patient) g.asked_ns = g.lacks_from_ns;
                    g.ground_made_good = made_good && again && !called;
                    making_good = making_good || g.ground_made_good;
                    g.bare_ground = ground_near;
                    g.ground_unknown = !wants_scene_arrivals();
                    g.begun = false;
                    g.renders.clear();
                    if (called) { g.renders = std::move(req->second); requested_ids.erase(req); }
                }
            }
            if (g.frame_step >= 0) {
                // A continuous capture can become the last one between any two steps.
                if (patient && g.ask == 0) g.ask = ++probe_asks_;
                const std::vector<int> frame_steps = g.plan[static_cast<std::size_t>(g.frame_step)];
                std::vector<int> chain_steps;
                std::uint32_t faces = 0;
                for (const int s : frame_steps) {
                    if (s == kStepAllFaces) faces = 6;
                    else if (s >= kStepFace && s < kStepFace + 6) faces = 1;
                    else chain_steps.push_back(s);
                }
                const bool waits = beside && faces != 0;
                // faces that lacked a program are drawn again when those they lacked are made; the captures of many probes take turns
                const bool turn = !patient || patient_faces == 0 || patient_faces + faces <= kProbeFacesPerFrame;
                bool whole = !waits || (turn && (!g.held || !probe_lacks_programs(g) || probe_late(g.asked_ns)));
                whole = whole && take_probe_work(g);
                if (whole && faces != 0) {
                    std::vector<std::shared_ptr<PipelineJob>> lacked;
                    const std::uint64_t misses = r::lazy_misses(), asked = r::lazy_work().asked;
                    capture_lacks_ = waits ? &lacked : nullptr;
                    whole = capture_probe_faces(world, settings, p, g, faces == 6 ? 0u : static_cast<std::uint32_t>(frame_steps[0] - kStepFace), faces, beside);
                    capture_lacks_ = nullptr;
                    if (whole) faces_rendered += faces;
                    if (waits) {
                        if (patient) patient_faces += faces;
                        g.programs.assign(lacked.begin(), lacked.end());
                        g.passes = pipeline_maker_ != nullptr && (r::lazy_misses() != misses || r::lazy_work().asked != asked);
                        if (patient) make_first(lacked);
                        g.held = (!g.programs.empty() || g.passes || physical_waits_.load(std::memory_order_relaxed)) && !probe_late(g.asked_ns);
                        whole = whole && !g.held;
                    }
                }
                if (whole) {
                    if (run_probe_steps(g, p, chain_steps, beside)) ++g.frame_step;
                }
                if (g.frame_step == static_cast<int>(g.plan.size())) {
                    g.frame_step = -1;
                    if (!g.renders.empty()) {
                        std::lock_guard lock(probe_mutex_);
                        for (const auto id : g.renders) {
                            if (const auto it = probe_pending_.find(id); it != probe_pending_.end()) {
                                it->second.signals = g.work->submitted;
                                it->second.submitted = true;
                            }
                        }
                    }
                    if (!each) leave_probe_work(g);
                    g.fade_ask = std::exchange(g.ask, 0u);
                    g.captured_ns = platform::wall_ns();
                    g.renders.clear();
                }
            }
            const bool to_come = patient && g.ask != 0 && !probe_late(g.asked_ns);
            comes = comes || to_come || (requested && !called);
            if (requested && !called) waits_for("the ground around it");
            if (to_come) {
                ++waiting.captures;
                const bool passes = g.frame_step < 0 && !probe_programs_ready(false), held = g.frame_step >= 0 && g.held;
                if (held) lacked_programs.insert(lacked_programs.end(), g.programs.begin(), g.programs.end());
                lacked_passes = lacked_passes || passes || (held && g.passes);
                goes_on = goes_on || (!passes && !held);
                if (passes) waits_for("the passes that filter it");
                else if (held && g.passes) waits_for("the engine's own passes");
                else if (held && g.programs.empty()) waits_for("the sky's own light");
                else if (g.frame_step < 0) waits_for("the light of its scene");
                else if (!held) waits_for("its next step");
            }
            const bool lacks = once ? g.lacks : scripted && g.bare_ground;
            lack = lack || (lacks && !probe_late(g.lacks_from_ns));
            due = due || (once && ((g.lacks && g.quiet != 0) || (!beside && g.frame_step >= 0))) || (scripted && g.bare_ground && !ground_comes);  // the rest of a sliced capture
        }
    }
    if (comes && waiting.captures == 0 && waiting.lacks.empty()) waits_for("the cube of a Baked or Custom probe");
    if (fade_probes_in(settings)) { comes = true; waits_for("its fade from the sky's reflection"); }
    if (due) waits_for("a second capture with what came around it");
    probes_lack_.store(lack, std::memory_order_release);
    probes_due_.store(due, std::memory_order_release);
    probes_settle_.store(settle, std::memory_order_release);
    {
        std::lock_guard lock(probe_mutex_);
        probe_waits_ = std::move(waiting);
        probe_programs_ = std::move(lacked_programs);
        probe_passes_ = lacked_passes;
        probe_goes_on_ = goes_on || due;
        probe_captures_.clear();
        for (const ExtractedReflectionProbe& p : probes) {
            const ProbeGpu& g = *probe_gpu_[p.entity];
            if (p.probe.type != ReflectionProbeType::Realtime) continue;
            const auto asked = requested_ids.find(p.entity);
            probe_captures_[p.entity] = {g.has_content ? g.captured_ns : 0, g.frame_step >= 0 || g.ask != 0 || (asked != requested_ids.end() && !asked->second.empty())};
        }
    }
    probes_come_.store(comes, std::memory_order_release);
    // The camera's visible probes and the atlas update.
    const float aspect = camera_.camera.aspect > 0 ? camera_.camera.aspect : static_cast<float>(settings.width) / static_cast<float>(std::max(1u, settings.height));
    const Mat4 view = camera_.world.inverse_rigid();
    const Mat4 projection = camera_projection(camera_.camera, aspect);
    std::vector<std::uint32_t> visible = visible_reflection_probes(probes, Frustum::from(projection * view), settings.reflection_probe_rotation, 0xFFFFFFFFu);
    // the frame's placed mirrors come first in the list, past the cap of the others
    choose_planar_probes(settings);
    const std::uint32_t planar = static_cast<std::uint32_t>(planar_frame_.size());
    std::vector<ExtractedReflectionProbe> with_planar;
    if (planar != 0) {
        for (const PlanarFrame& f : planar_frame_) with_planar.push_back(f.box);
        with_planar.insert(with_planar.end(), probes.begin(), probes.end());
        for (std::uint32_t& i : visible) i += planar;
        for (std::uint32_t i = planar; i-- > 0;) visible.insert(visible.begin(), i);
    }
    const std::vector<ExtractedReflectionProbe>& shown = planar != 0 ? with_planar : probes;
    std::vector<ProbeAtlasInput> inputs;
    std::map<std::uint64_t, ProbeAtlasInput> current;
    for (const ExtractedReflectionProbe& p : probes) {
        const ProbeGpu& g = *probe_gpu_[p.entity];
        ProbeAtlasInput in;
        in.id = p.entity;
        in.has_texture = g.has_content;
        in.texture = g.texture_id;
        in.size = g.face_size;
        in.update_count = g.update_count;
        in.intensity = p.probe.intensity;
        in.every_frame = p.probe.type == ReflectionProbeType::Realtime && settings.reflection_probe_every_frame && p.probe.refresh_mode == ReflectionProbeRefreshMode::EveryFrame;
        current[p.entity] = in;
    }
    for (const PlanarFrame& f : planar_frame_) {
        // one revision for good: the atlas asks for a picture when it places the mirror or its intensity changes, the interval for the others
        current[f.box.entity] = ProbeAtlasInput{f.box.entity, true, f.box.entity, f.side / 4, 1, f.probe.probe.intensity, false};
    }
    for (const std::uint32_t i : visible) inputs.push_back(current[shown[i].entity]);
    const std::uint32_t cap = std::min(settings.max_reflection_probes + planar, kMaxVisibleReflectionProbes);
    probe_frame_ = probe_atlas_->update(inputs, cap, current, static_cast<std::int64_t>(frame_));
    probe_records_.clear();
    probe_record_ids_.clear();
    probe_inverse_scales_.clear();
    // the shader reads the share as the fraction of the mip count (lighting.slang probe_share)
    const auto record = [this](const ExtractedReflectionProbe& p, const ProbeAtlasRecord& rec) {
        GpuReflectionProbe g = gpu_reflection_probe(p, rec);
        // a placed mirror has no capture of its own to fade in
        if (const auto own = probe_gpu_.find(rec.id); own != probe_gpu_.end()) g.position[3] += std::copysign((1.0f - own->second->share) * 0.5f, g.position[3]);
        return g;
    };
    for (const ProbeAtlasRecord& rec : probe_frame_.records) {
        probe_records_.push_back(record(shown[visible[rec.input]], rec));
        probe_record_ids_.push_back(rec.id);
        if (rec.input < planar) planar_record(probe_records_.back(), planar_gpu_[planar_frame_[rec.input].probe.entity].lookup);
        probe_inverse_scales_.push_back(rec.input < planar ? -planar_gpu_[planar_frame_[rec.input].probe.entity].inverse_scale : probe_gpu_[rec.id]->inverse_scale);
    }
    // a mirror's squares are filled by its own passes
    std::erase_if(probe_frame_.blits, [&](const ProbeAtlasBlit& b) {
        if ((b.id & kPlanarProbeId) == 0) return false;
        for (PlanarFrame& f : planar_frame_) f.moved = f.moved || f.box.entity == b.id;
        return true;
    });
    // a visible probe the cap drops reads the nearest kept probe's capture through its own box: its room keeps a room's light, never the sky
    std::uint32_t stand_ins = 0;
    for (std::uint32_t j = 0; probe_frame_.records.size() < visible.size() && j < visible.size() && !probe_frame_.records.empty() && probe_records_.size() < kMaxVisibleReflectionProbes; ++j) {
        if (std::any_of(probe_frame_.records.begin(), probe_frame_.records.end(), [&](const ProbeAtlasRecord& rec) { return rec.input == j; })) continue;
        if (j < planar) continue;
        const ExtractedReflectionProbe& dropped = shown[visible[j]];
        const ProbeAtlasRecord* nearest = nullptr;
        float best = 0;
        for (const ProbeAtlasRecord& rec : probe_frame_.records) {
            if (rec.input < planar) continue;
            const schema::Vec3& c = shown[visible[rec.input]].center;
            const float d = (c.x - dropped.center.x) * (c.x - dropped.center.x) + (c.y - dropped.center.y) * (c.y - dropped.center.y) + (c.z - dropped.center.z) * (c.z - dropped.center.z);
            if (nearest == nullptr || d < best) { nearest = &rec; best = d; }
        }
        if (nearest == nullptr) continue;
        ProbeAtlasRecord r = *nearest;
        r.input = j;
        probe_records_.push_back(record(dropped, r));
        probe_record_ids_.push_back(dropped.entity);
        probe_inverse_scales_.push_back(probe_gpu_[nearest->id]->inverse_scale);
        ++stand_ins;
    }
    const bool retry_growth = probe_atlas_old_.valid();
    if (probe_frame_.grew) {
        // The frame clears the new texture and copies the previous atlas into its corner.
        r::TextureDesc d;
        d.width = probe_frame_.width; d.height = probe_frame_.height;
        d.format = probe_atlas_format_;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
        d.name = "reflection-probe-atlas";
        const r::TextureHandle grown = device_.create_texture(d);
        if (grown.valid()) {
            if (retry_growth) device_.destroy(probe_atlas_tex_);  // two grows without a draw: keep the original as the source
            else {
                probe_atlas_old_ = probe_atlas_tex_;
                probe_atlas_old_state_ = probe_atlas_state_;
            }
            probe_atlas_tex_ = grown;
            probe_atlas_state_ = r::ResourceState::Common;
        }
    }
    if (retry_growth) {
        const r::TextureDesc old = device_.texture_desc(probe_atlas_old_);
        probe_frame_.old_width = old.width;
        probe_frame_.old_height = old.height;
        probe_frame_.grew = true;
    }
    probe_atlas_pending_ = probe_frame_.grew || !probe_frame_.blits.empty();
    stats_.reflection_probes = static_cast<std::uint32_t>(probe_frame_.records.size());
    stats_.reflection_probe_stand_ins = stand_ins;
    stats_.reflection_probes_visible = static_cast<std::uint32_t>(std::min<std::size_t>(visible.size(), cap));
    stats_.probe_faces = faces_rendered;
    stats_.probe_chains = probe_chain_passes_;
    stats_.probe_blits = static_cast<std::uint32_t>(probe_frame_.blits.size());
    stats_.probe_atlas_grew = probe_frame_.grew;
}

rg::TextureId Renderer::add_probe_atlas_passes(rg::Graph& graph) {
    rg::TextureId atlas = graph.import_texture(probe_atlas_tex_, probe_atlas_state_, "reflection-probe-atlas");
    if (capturing_ || !probe_atlas_pending_) {
        graph.export_resource(atlas, r::ResourceState::ShaderRead, probe_atlas_state_);
        return atlas;
    }
    graph.export_resource(atlas, r::ResourceState::ShaderRead, probe_atlas_state_, [this] { probe_atlas_pending_ = false; });
    if (probe_frame_.grew) {
        // The bigger atlas (made by prepare_reflection_probes), cleared, the old content copied into its corner.
        const rg::TextureId grown = atlas;
        {
            rg::PassDesc p;
            p.name = "probe-atlas-clear";
            rg::PassAttachment a;
            a.texture = grown;
            a.load = r::LoadOp::Clear;
            a.store = r::StoreOp::Store;
            a.clear[0] = a.clear[1] = a.clear[2] = 0; a.clear[3] = 1;
            p.colors = {a};
            p.execute = [](rg::PassContext&) {};
            (void)graph.add_pass(std::move(p));
        }
        if (probe_frame_.old_width != 1 && probe_atlas_old_.valid()) {
            const rg::TextureId old = graph.import_texture(probe_atlas_old_, probe_atlas_old_state_, "reflection-probe-atlas-old");
            rg::PassDesc p;
            p.name = "probe-atlas-grow";
            p.queue = r::QueueType::Copy;
            p.reads = {rg::ResourceUse{old, rg::Access::CopySource}};
            p.writes = {rg::ResourceUse{grown, rg::Access::CopyDest}};
            p.side_effects = true;
            const std::uint32_t w = probe_frame_.old_width, h = probe_frame_.old_height;
            p.execute = [old, grown, w, h](rg::PassContext& ctx) {
                r::TextureRegion src;
                src.width = w; src.height = h;
                r::TextureRegion dst;
                ctx.list.copy_texture(ctx.texture(old), src, ctx.texture(grown), dst);
            };
            (void)graph.add_pass(std::move(p));
            graph.export_resource(old, r::ResourceState::ShaderRead, probe_atlas_old_state_);
        }
    }
    // the blits: each updated probe's mips from its chain, times its intensity
    std::map<std::uint64_t, rg::TextureId> chains;
    const PostProgram* prog = probe_blit_program_[blit_program_of(probe_atlas_format_)];
    if (prog == nullptr) return atlas;
    for (const ProbeAtlasBlit& b : probe_frame_.blits) {
        const auto git = probe_gpu_.find(b.id);
        if (git == probe_gpu_.end() || !git->second->chain.valid()) continue;
        ProbeGpu& g = *git->second;
        if (!chains.contains(b.id)) chains[b.id] = graph.import_texture(g.chain, g.chain_state, "probe-chain");
        const rg::TextureId chain = chains[b.id];
        probe_pass_names_.push_back("probe-atlas-blit-" + std::to_string(b.id) + "-" + std::to_string(b.mip));
        rg::PassDesc p;
        p.name = probe_pass_names_.back();
        rg::PassAttachment a;
        a.texture = atlas;
        a.load = r::LoadOp::Load;
        a.store = r::StoreOp::Store;
        p.colors = {a};
        p.reads = {rg::ResourceUse{chain, rg::Access::ShaderRead}};
        const std::uint32_t chain_x = g.layout.offset[b.mip];
        p.execute = [this, prog, chain, b, chain_x](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{static_cast<float>(b.x), static_cast<float>(b.y), static_cast<float>(b.size), static_cast<float>(b.size), 0, 1});
            ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(b.x), static_cast<std::int32_t>(b.y), b.size, b.size});
            ctx.list.set_pipeline(prog->pipeline());
            ProbePush push;
            push.source = device_.bindless_index(ctx.texture(chain));
            push.face_size = chain_x;
            push.origin_x = b.x; push.origin_y = b.y;
            push.intensity = b.intensity;
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        };
        (void)graph.add_pass(std::move(p));
    }
    for (auto& [id, chain] : chains) { graph.export_resource(chain, r::ResourceState::ShaderRead); probe_gpu_[id]->chain_state = r::ResourceState::ShaderRead; }
    return atlas;
}

std::uint32_t Renderer::ask_probe(std::uint64_t world, std::uint64_t entity) {
    std::lock_guard lock(probe_mutex_);
    while (!next_probe_render_ || probe_pending_.contains(next_probe_render_) || probe_answers_.contains(next_probe_render_)) ++next_probe_render_;
    const std::uint32_t id = next_probe_render_++;
    probe_pending_.emplace(id, ProbeRequest{world ? world : probe_world_, entity});
    pending_probe_requests_.fetch_add(1, std::memory_order_release);
    return id;
}

std::uint32_t Renderer::render_reflection_probe(std::uint64_t entity) {
    return ask_probe(0, entity);
}

std::uint32_t Renderer::render_reflection_probe(const ecs::World& world, std::uint64_t entity) {
    const auto* probe = world.get_read<ReflectionProbe>(ecs::Entity::from_id(entity));
    if (!probe || probe->type != ReflectionProbeType::Realtime) {
        core::emit(core::Severity::Warning, "renderer", "reflection probe " + std::to_string(entity) + " needs a live Realtime probe");
        return 0;
    }
    return ask_probe(world.id(), entity);
}

void Renderer::answer_probe(std::uint32_t id, ReflectionProbeStatus status) const {
    const auto it = probe_pending_.find(id);
    if (it == probe_pending_.end()) return;
    probe_answers_[id] = {it->second.world, status};
    probe_pending_.erase(it);
    pending_probe_requests_.fetch_sub(1, std::memory_order_release);
    probe_history_.push_back(id);
    if (probe_history_.size() > 1024) {
        probe_answers_.erase(probe_history_.front());
        probe_history_.pop_front();
    }
}

bool Renderer::probe_copy_done(const ProbeRequest& request) const {
    if (!request.submitted) return false;
    for (std::size_t q = 0; q < request.signals.size(); ++q)
        if (request.signals[q] && device_.completed_value(static_cast<r::QueueType>(q)) < request.signals[q]) return false;
    return true;
}

void Renderer::poll_probe_copies() const {
    for (auto it = probe_pending_.begin(); it != probe_pending_.end();) {
        const auto& [id, request] = *it++;
        if (probe_copy_done(request)) answer_probe(id, ReflectionProbeStatus::Finished);
    }
}

void Renderer::cancel_probe_requests(std::uint64_t world, std::uint64_t entity, std::vector<std::uint64_t>& refused) {
    std::lock_guard lock(probe_mutex_);
    if (!entity && world == probe_world_) {
        probe_world_ = 0;
        probe_captures_.clear();
    }
    for (auto it = probe_pending_.begin(); it != probe_pending_.end();) {
        const auto& [id, request] = *it++;
        if ((world && request.world != world) || (entity && request.entity != entity)) continue;
        const bool done = probe_copy_done(request);
        if (!done) refused.push_back(request.entity);
        answer_probe(id, done ? ReflectionProbeStatus::Finished : ReflectionProbeStatus::Refused);
    }
}

ReflectionProbeStatus Renderer::reflection_probe_status(std::uint32_t render_id, std::uint64_t world_id) const noexcept {
    std::lock_guard lock(probe_mutex_);
    poll_probe_copies();
    if (const auto it = probe_pending_.find(render_id); it != probe_pending_.end() && (!world_id || it->second.world == world_id))
        return ReflectionProbeStatus::Pending;
    if (const auto it = probe_answers_.find(render_id); it != probe_answers_.end() && (!world_id || it->second.world == world_id))
        return it->second.status;
    return ReflectionProbeStatus::Refused;
}

bool Renderer::reflection_probe_finished(std::uint32_t render_id) const noexcept {
    return reflection_probe_status(render_id) == ReflectionProbeStatus::Finished;
}

namespace {
// copies a texture's mip 0 into host memory (rows at D3D12's 256-byte pitch), synchronously
bool read_texture(r::Device& device, r::TextureHandle t, r::ResourceState state, std::uint32_t width, std::uint32_t height, std::uint32_t bytes_per_texel, std::vector<std::uint8_t>& out) {
    const std::uint32_t row = width * bytes_per_texel, pitch = (row + 255u) & ~255u;
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "probe-readback";
    const r::BufferHandle readback = device.create_buffer(rb);
    r::CommandList* cl = device.create_command_list(r::QueueType::Graphics, "probe-readback");
    cl->begin();
    const r::TextureBarrier to[] = {{t, state, r::ResourceState::CopySource}};
    cl->barrier(to, {});
    r::TextureRegion all;
    cl->copy_texture_to_buffer(t, all, readback, 0, pitch);
    const r::TextureBarrier back[] = {{t, r::ResourceState::CopySource, state}};
    cl->barrier(back, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    device.wait(r::QueueType::Graphics, device.submit(r::QueueType::Graphics, lists));
    const auto* p = static_cast<const std::uint8_t*>(device.map(readback));
    if (p != nullptr) {
        out.resize(static_cast<std::size_t>(row) * height);
        for (std::uint32_t y = 0; y < height; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * row, p + static_cast<std::size_t>(y) * pitch, row);
    }
    device.unmap(readback);
    device.destroy_command_list(cl);
    device.destroy(readback);
    return p != nullptr;
}
}  // namespace

bool Renderer::read_reflection_probe(std::uint64_t entity, ReflectionProbeReadback& out) {
    const auto it = probe_gpu_.find(entity);
    if (it == probe_gpu_.end() || !it->second->chain.valid()) return false;
    const ProbeGpu& g = *it->second;
    out.has_content = g.has_content;
    out.update_count = g.update_count;
    out.layout = g.layout;
    out.inverse_scale = g.inverse_scale;
    std::vector<std::uint8_t> bytes;
    if (!read_texture(device_, g.chain, g.chain_state, g.layout.width, g.layout.height, 8, bytes)) return false;
    out.chain.resize(bytes.size() / 2);
    std::memcpy(out.chain.data(), bytes.data(), bytes.size());
    return true;
}

bool Renderer::read_probe_atlas(ProbeAtlasReadback& out) {
    if (!probe_atlas_tex_.valid() || probe_atlas_ == nullptr) return false;
    const r::TextureDesc d = device_.texture_desc(probe_atlas_tex_);
    const bool packed = d.format == r::Format::RG11B10Float;
    const bool srgb8 = d.format == r::Format::RGBA8Srgb;
    std::vector<std::uint8_t> bytes;
    if (!read_texture(device_, probe_atlas_tex_, probe_atlas_state_, d.width, d.height, (packed || srgb8) ? 4u : 8u, bytes)) return false;
    out.width = d.width; out.height = d.height; out.format = d.format;
    out.rgb.resize(static_cast<std::size_t>(d.width) * d.height * 3);
    for (std::size_t i = 0; i < static_cast<std::size_t>(d.width) * d.height; ++i) {
        if (packed) {
            std::uint32_t v;
            std::memcpy(&v, bytes.data() + i * 4, 4);
            out.rgb[i * 3] = small_float(v & 0x7FFu, 6); out.rgb[i * 3 + 1] = small_float((v >> 11) & 0x7FFu, 6); out.rgb[i * 3 + 2] = small_float(v >> 22, 5);
        } else if (srgb8) {
            for (int c = 0; c < 3; ++c) out.rgb[i * 3 + static_cast<std::size_t>(c)] = assets::srgb_to_linear(static_cast<float>(bytes[i * 4 + static_cast<std::size_t>(c)]) / 255.0f);
        } else {
            for (int c = 0; c < 3; ++c) { std::uint16_t h; std::memcpy(&h, bytes.data() + i * 8 + static_cast<std::size_t>(c) * 2, 2); out.rgb[i * 3 + static_cast<std::size_t>(c)] = half_bits(h); }
        }
    }
    out.records = probe_records_;
    out.inverse_scales = probe_inverse_scales_;
    out.ids = probe_record_ids_;
    return true;
}

bool Renderer::read_cluster_probes(std::vector<std::uint32_t>& out) {
    if (!cluster_probe_buffer_.valid()) return false;
    const std::uint64_t bytes = device_.buffer_size(cluster_probe_buffer_);
    r::BufferDesc rb;
    rb.size = bytes;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "cluster-probe-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "cluster-probe-readback");
    cl->begin();
    const r::BufferBarrier bb[] = {{cluster_probe_buffer_, r::ResourceState::Common, r::ResourceState::CopySource}};
    cl->barrier({}, bb);
    cl->copy_buffer(cluster_probe_buffer_, 0, readback, 0, bytes);
    const r::BufferBarrier back[] = {{cluster_probe_buffer_, r::ResourceState::CopySource, r::ResourceState::Common}};
    cl->barrier({}, back);
    cl->end();
    r::CommandList* lists[] = {cl};
    device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists));
    out.resize(static_cast<std::size_t>(bytes / 4));
    const void* p = device_.map(readback);
    if (p != nullptr) std::memcpy(out.data(), p, static_cast<std::size_t>(bytes));
    device_.unmap(readback);
    device_.destroy_command_list(cl);
    device_.destroy(readback);
    return p != nullptr;
}

bool Renderer::capture_reflection_probe(ecs::World& world, const RenderSettings& settings, std::uint64_t entity, assets::Image& faces, std::string& error) {
    if (!ready_) { error = "renderer not initialised"; return false; }
    for (ProceduralSource* s : procedural_sources_) s->begin_frame(*this, world, settings);
    extractor_.set_mesh_parts(&mesh_parts_, mesh_parts_version_);
    extractor_.set_sprite_bindings(&sprite_bindings_, sprite_version_, kSpriteQuadMeshId, kSpriteGridMeshId, kSpriteMaterialId, kSpriteMaskMaterialId);
    extractor_.set_sorting_layers(&sprite_settings_);
    extractor_.set_impostors(settings.impostors ? &impostor_spheres_ : nullptr, impostor_serial_, kImpostorQuadMeshId);
    {
        extract_held_snapshot_.clear();
        const std::uint64_t hv = hold_version_.load(std::memory_order_acquire);
        if (held_count_.load(std::memory_order_acquire) != 0) {
            const std::lock_guard lock(held_mutex_);
            if (const auto it = held_by_world_.find(world.id()); it != held_by_world_.end()) extract_held_snapshot_ = it->second;
        }
        extractor_.set_held_entities(extract_held_snapshot_.empty() ? nullptr : &extract_held_snapshot_, hv);
        extractor_.set_held_parts(held_parts_world_ == world.id() ? std::span<const HeldPart>(held_parts_) : std::span<const HeldPart>());
    }
    extractor_.set_presented_hidden({});
    stats_.extract = extractor_.extract(world, extracted_, lights_, camera_, true);
    extract_rebuilt_ = extract_rebuilt_ || stats_.extract.rebuilt_chunks > 0;
    report_short_renderers(world);
    apply_frame_override(settings);
    if (extractor_.world_changed()) reset_world_state();
    follow_scene_origin(world);
    append_draws();
    resolve_instance_materials();
    append_hlod_proxies();
    if (!camera_.valid) { camera_.camera = Camera{}; camera_.world = Mat4::translation(0, 1, 5); camera_.valid = true; }
    rebase_to_render_origin();
    presented_ = PresentedFrame{};  // a capture draws the extracted transforms
    presented_index_.clear();
    update_store(false);
    const ExtractedReflectionProbe* probe = nullptr;
    for (const ExtractedReflectionProbe& p : extractor_.reflection_probes) if (p.entity == entity) probe = &p;
    if (probe == nullptr) { error = "no enabled ReflectionProbe on entity " + std::to_string(entity); return false; }
    const std::uint32_t cap = std::clamp(std::bit_floor(std::max(settings.reflection_probe_max_resolution, 16u)), 16u, 2048u);
    const std::uint32_t face = std::min(std::clamp(std::bit_floor(std::max(probe->probe.resolution, 16u)), 16u, 2048u), cap);
    ProbeGpu g;
    const r::Format faces_fmt = env_half_format_;
    if (!ensure_probe_chain(g, face, false, faces_fmt) || !take_probe_work(g)) { release_probe(g); error = "probe textures failed"; return false; }
    device_.begin_frame();
    {
        const std::vector<r::TextureBarrier> fresh = textures_->pending_barriers();
        if (!fresh.empty()) { r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "texture-uploads"); cl->begin(); cl->barrier(fresh, {}); cl->end(); r::CommandList* lists[] = {cl}; device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists)); device_.destroy_command_list(cl); }
    }
    submit_uploads();  // what a source changed in begin_frame (the sky's table)
    ++frame_;
    for (const r::BufferHandle& b : frame_buffers_[frame_ % 3]) device_.destroy(b);
    frame_buffers_[frame_ % 3].clear();
    reset_cluster_rings();
    upload_terrain_sample(settings);
    std::vector<std::uint8_t> bytes;
    const bool srgb_faces = faces_fmt == r::Format::RGBA8Srgb;
    const auto capture = [&] {
        return capture_probe_faces(world, settings, *probe, g, 0, 6, false) &&
               read_texture(device_, g.work->faces, g.work->faces_state, face * 6, face, srgb_faces ? 4u : 8u, bytes);
    };
    bool read = capture();
    if (read && probe->probe.hdr && !srgb_faces) {
        ProbeRange range;
        for (std::size_t i = 0; i < bytes.size(); i += 8) {
            std::uint16_t rgb[3];
            std::memcpy(rgb, bytes.data() + i, sizeof rgb);
            for (const auto channel : rgb) range.include(half_bits(channel));
        }
        g.capture_shift = range.shift();
        if (g.capture_shift > 0) read = capture();
    }
    device_.end_frame();
    device_.wait_idle();
    release_probe(g);
    if (!read) { error = "probe capture failed"; return false; }
    faces.width = face * 6; faces.height = face;
    faces.format = assets::PixelFormat::RGBA32F;
    faces.srgb = false;
    faces.pixels.resize(static_cast<std::size_t>(faces.width) * faces.height * 16);
    for (std::size_t i = 0; i < static_cast<std::size_t>(faces.width) * faces.height * 4; ++i) {
        float v = 0.0f;
        if (srgb_faces) {
            const float raw = static_cast<float>(bytes[i]) / 255.0f;
            v = (i & 3) != 3 ? assets::srgb_to_linear(raw) : raw;
        } else {
            std::uint16_t h;
            std::memcpy(&h, bytes.data() + i * 2, 2);
            v = std::ldexp(half_bits(h), -g.capture_shift);
        }
        if ((!probe->probe.hdr || srgb_faces) && (i & 3) != 3) v = std::clamp(v, 0.0f, 1.0f);
        if ((i & 3) == 3) v = 1.0f;
        std::memcpy(faces.pixels.data() + i * 4, &v, 4);
    }
    return true;
}

Renderer::ProbeCaptures Renderer::reflection_probe_captures(std::uint64_t entity) const {
    std::lock_guard lock(probe_mutex_);
    const auto it = probe_captures_.find(entity);
    ProbeCaptures out = it != probe_captures_.end() ? it->second : ProbeCaptures{};
    out.capturing = out.capturing || std::ranges::any_of(probe_pending_, [&](const auto& entry) { return entry.second.entity == entity && entry.second.world == probe_world_ && !entry.second.submitted; });
    return out;
}

bool Renderer::reflection_probe_captured(std::uint64_t entity) const noexcept {
    const auto it = probe_gpu_.find(entity);
    return it != probe_gpu_.end() && it->second != nullptr && it->second->has_content;
}

}  // namespace jage::renderer
