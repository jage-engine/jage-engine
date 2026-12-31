// The wake field's pass (manual 37, "Wakes"): every track of the frame one ribbon built on the CPU, drawn additively into two
// camera-centred world-space levels, then their mip chains; the water material and the lake meshes read them.
#include "wake_render.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::water {

WakeShape wake_shape(OceanTier tier) {
    // fine: everything the pattern has; coarse: what its texels hold far out; Low one level of 0.75 m texels over 384 m, no mips
    if (tier == OceanTier::Low) return {{384, 512}, {0, 0}, 16};
    if (tier == OceanTier::Medium) return {{512, 1024}, {4096, 1024}, 32};
    return {{512, 2048}, {4096, 2048}, 48};
}

namespace detail {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
namespace rn = renderer;

// tan of the Kelvin wedge's half angle (19.47 degrees)
constexpr double kCusp = 0.35355339059327373;
// the period of the water's moment the ribbons carry (s): the pattern's noise repeats along a track with it, without a seam
constexpr double kMomentPeriod = 1024;
// the level centres snap to this many texels, so the pattern and its mips stay on the water as the camera moves
constexpr double kSnapTexels = 32;
// mips 0 to 4 a level, made by one dispatch (wake_mips.slang; a dispatch writes at most four storage textures)
constexpr std::uint32_t kWakeMips = 5;

constexpr r::VertexAttribute kWakeAttributes[] = {
    {0, r::VertexFormat::Float2, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float4, 8, 0, "TEXCOORD", 0}, {2, r::VertexFormat::Float4, 24, 0, "TEXCOORD", 1},
    {3, r::VertexFormat::Float, 40, 0, "TEXCOORD", 2}};
struct WakePush { float offset[2], scale, texel, hull[4], info[4]; };
static_assert(sizeof(WakePush) == 48, "WakePush mirrors wake.slang");
struct DownPush { std::uint32_t size, pad[3]; };

r::BindingKind binding_kind(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}

float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u, exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    const float v = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) : exponent == 31 ? (mantissa != 0 ? std::nanf("") : HUGE_VALF) : std::ldexp(static_cast<float>(mantissa | 1024u), static_cast<int>(exponent) - 25);
    return sign != 0 ? -v : v;
}
}  // namespace

std::uint32_t WakeField::Program::slot(std::string_view n) const {
    for (const r::ShaderBinding& b : bindings) if (b.name == n) return b.slot;
    return r::kNoParameterSlot;
}

bool append_wake_ribbon(const WakeTrack& track, const double (&anchor)[2], float coarse_texel, std::vector<WakeVertex>& vertices, std::vector<std::uint32_t>& indices, WakeRibbon& out) {
    out = {};
    if (track.samples.empty()) return false;
    const double L = std::max(0.5, static_cast<double>(track.length)), B = std::max(0.2, static_cast<double>(track.beam));
    const WakeSample& now = track.samples.front();
    const double heading = static_cast<double>(now.heading) * 3.14159265358979323846 / 180.0;
    const double fx = std::sin(heading), fz = std::cos(heading);
    // the cap ahead of the bow: room for the bow's hump and for its fade over the coarse level's texels
    const double cap = B + 2.0 + 4.0 * static_cast<double>(coarse_texel);
    const double U0 = std::max(0.5, static_cast<double>(now.speed));
    // the centre line from the cap ahead of the bow astern: positions, metres behind the bow, ages (ahead of the vessel the moment the
    // water reaches it) and speeds
    struct Point { double x, z, s, age, speed, load; };
    thread_local std::vector<Point> pts;
    pts.clear();
    const double ahead[2] = {0.5 * L + cap, 0.5 * L};
    for (const double a : ahead) pts.push_back({now.x + fx * a, now.z + fz * a, 0.5 * L - a, -a / U0, static_cast<double>(now.speed), static_cast<double>(now.propeller)});
    pts.push_back({now.x, now.z, 0.5 * L, 0.0, static_cast<double>(now.speed), static_cast<double>(now.propeller)});
    for (std::size_t i = 1; i < track.samples.size(); ++i) {
        const WakeSample& w = track.samples[i];
        const Point& p = pts.back();
        const double d = std::sqrt((w.x - p.x) * (w.x - p.x) + (w.z - p.z) * (w.z - p.z));
        if (d < 0.05 || !(static_cast<double>(w.age) > p.age)) continue;
        pts.push_back({w.x, w.z, p.s + d, static_cast<double>(w.age), static_cast<double>(w.speed), static_cast<double>(w.propeller)});
    }
    // a short track (a vessel at rest or just started) still covers its hull, its contact band and its wash's jet (at most 60 m
    // astern): straight on astern
    const double tail = L + 3.0 * B + 70.0;
    if (pts.back().s < tail) {
        const Point& last = pts.back();
        const Point& prev = pts[pts.size() - 2];
        double ax = last.x - prev.x, az = last.z - prev.z;
        const double l = std::sqrt(ax * ax + az * az);
        ax = l > 1e-9 ? ax / l : -fx;
        az = l > 1e-9 ? az / l : -fz;
        const double more = tail - last.s;
        pts.push_back({last.x + ax * more, last.z + az * more, tail, last.age, last.speed, last.load});
    }
    const std::size_t n = pts.size();
    out.oldest = static_cast<float>(pts.back().age);
    out.cap = static_cast<float>(cap);
    const double moment = std::fmod(track.time, kMomentPeriod);
    const double margin0 = std::max(3.0, 5.0 * static_cast<double>(coarse_texel));
    out.lo[0] = out.lo[1] = 1e300;
    out.hi[0] = out.hi[1] = -1e300;
    const auto base = static_cast<std::uint32_t>(vertices.size());
    for (std::size_t i = 0; i < n; ++i) {
        const Point& p = pts[i];
        const Point& a = pts[i > 0 ? i - 1 : 0];
        const Point& b = pts[i + 1 < n ? i + 1 : n - 1];
        double dx = b.x - a.x, dz = b.z - a.z;
        const double dl = std::sqrt(dx * dx + dz * dz);
        dx = dl > 1e-12 ? dx / dl : -fx;
        dz = dl > 1e-12 ? dz / dl : -fz;
        const double nx = -dz, nz = dx;
        const double sp = std::max(p.s, 0.0);
        const double half = 0.5 * B + kCusp * sp + margin0 + 0.05 * sp;
        // a mitred joint: the offsets along the bisector, the inner side kept short of the turn's centre
        double mitre = 1.0, inner_limit = 1e300, inner = 0.0;
        if (i > 0 && i + 1 < n) {
            double px = p.x - a.x, pz = p.z - a.z, qx = b.x - p.x, qz = b.z - p.z;
            const double lp = std::sqrt(px * px + pz * pz), lq = std::sqrt(qx * qx + qz * qz);
            if (lp > 1e-9 && lq > 1e-9) {
                px /= lp; pz /= lp; qx /= lq; qz /= lq;
                mitre = 1.0 / std::max(0.5, dx * px + dz * pz);
                // the turn between the segments: the chord of their unit directions, the angle for the small turns of a track
                const double angle = std::sqrt((qx - px) * (qx - px) + (qz - pz) * (qz - pz));
                if (angle > 1e-5) {
                    inner_limit = 0.85 * 0.5 * (lp + lq) / angle;
                    inner = nx * (qx - px) + nz * (qz - pz) > 0 ? 1.0 : -1.0;
                }
            }
        }
        for (const double side : {-1.0, 0.0, 1.0}) {
            double off = side * half * mitre;
            if (side != 0.0 && side == inner) off = side * std::min(half * mitre, inner_limit);
            const double x = p.x + nx * off, z = p.z + nz * off;
            out.lo[0] = std::min(out.lo[0], x); out.lo[1] = std::min(out.lo[1], z);
            out.hi[0] = std::max(out.hi[0], x); out.hi[1] = std::max(out.hi[1], z);
            vertices.push_back({static_cast<float>(x - anchor[0]), static_cast<float>(z - anchor[1]), static_cast<float>(p.s), static_cast<float>(side * half), static_cast<float>(p.age),
                                    static_cast<float>(p.speed), static_cast<float>(moment - p.age), static_cast<float>(half), static_cast<float>(dx), static_cast<float>(dz), static_cast<float>(p.load)});
        }
    }
    for (std::uint32_t i = 0; i + 1 < n; ++i) {
        const std::uint32_t a = base + i * 3, b = a + 3;
        indices.insert(indices.end(), {a, a + 1, b, a + 1, b + 1, b, a + 1, a + 2, b + 1, a + 2, b + 2, b + 1});
    }
    return true;
}

WakeRibbon wake_ribbon(const WakeTrack& track, const double (&anchor)[2], float coarse_texel) {
    WakeRibbon out;
    std::vector<WakeVertex> vertices;
    std::vector<std::uint32_t> indices;
    if (!append_wake_ribbon(track, anchor, coarse_texel, vertices, indices, out)) return out;
    out.vertices = std::move(vertices);
    out.indices = std::move(indices);
    return out;
}

// Whether a ribbon's box (world x and z, from `lo` to `hi`, a few metres about the water) widened by `margin` meets the view: false when all
// its corners lie behind the camera or beyond one side of its frustum (the clip space of the view-projection, relative to `origin`).
bool in_view(const rn::Mat4& vp, const core::Vec3d& origin, const double (&lo)[2], const double (&hi)[2], double water_y, double margin) {
    bool left = true, right = true, below = true, above = true, behind = true;
    for (int k = 0; k < 8; ++k) {
        const double x = ((k & 1) != 0 ? hi[0] + margin : lo[0] - margin) - origin.x;
        const double y = ((k & 2) != 0 ? water_y + 3.0 : water_y - 3.0) - origin.y;
        const double z = ((k & 4) != 0 ? hi[1] + margin : lo[1] - margin) - origin.z;
        double c[4];
        for (int r0 = 0; r0 < 4; ++r0) c[r0] = static_cast<double>(vp.m[r0]) * x + static_cast<double>(vp.m[4 + r0]) * y + static_cast<double>(vp.m[8 + r0]) * z + static_cast<double>(vp.m[12 + r0]);
        left = left && c[0] < -c[3];
        right = right && c[0] > c[3];
        below = below && c[1] < -c[3];
        above = above && c[1] > c[3];
        behind = behind && c[3] <= 0.0;
    }
    return !(left || right || below || above || behind);
}

WakeField::~WakeField() {
    r::Device& dev = renderer_.device();
    release_targets();
    release_rings(0);
    for (r::PipelineHandle* p : {&pipeline_, &height_pipeline_, &mips_pipeline_}) if (p->valid()) dev.destroy(*p);
    for (r::SamplerHandle* h : {&sampler_, &sampler_low_}) if (h->valid()) dev.destroy(*h);
}

bool WakeField::ensure_ready() {
    if (tried_) return ready_;
    tried_ = true;
    r::Device& dev = renderer_.device();
    std::string error;
    auto compile_req = [&](std::string_view file, std::string_view entry, shaders::Stage stage, shaders::CompileResult& res) {
        shaders::CompileRequest req;
        req.source_path = platform::join(platform::join(shaders::engine_library_path(), "water"), std::string(file));
        req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
        req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
        req.entry = std::string(entry);
        req.stage = stage;
        req.target = r::shader_target(dev);
        req.site = "water/wake_render.cpp";
        const shaders::UncheckedAnswers for_a_frame;
        res = shaders::compile(req);
        if (!res.ok) { error = std::string(file) + " " + std::string(entry) + ": " + res.diagnostics; return false; }
        return true;
    };
    auto finish_program = [&](std::string_view file, std::string_view entry, shaders::Stage stage, Program& out) {
        out.bindings.clear();
        const shaders::CompileResult& res = out.result;
        for (const shaders::Binding& b : res.bindings) out.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
        r::ShaderDesc sd;
        sd.stage = stage == shaders::Stage::Compute ? r::ShaderStage::Compute : stage == shaders::Stage::Vertex ? r::ShaderStage::Vertex : r::ShaderStage::Fragment;
        sd.code = res.code;
        sd.entry = shaders::entry_function_name(entry);
        sd.bindings = out.bindings;
        if (res.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = res.threadgroup[static_cast<std::size_t>(i)];
        sd.code_hash = res.key;
        sd.name = "water-wake";
        out.object = dev.create_shader(sd);
        if (out.object == nullptr) { error = "create_shader failed for " + std::string(file) + " " + std::string(entry); return false; }
        return true;
    };
    auto build = [&](std::string_view file, std::string_view entry, shaders::Stage stage, Program& out) {
        return compile_req(file, entry, stage, out.result) && finish_program(file, entry, stage, out);
    };
    const r::Capabilities& caps = dev.capabilities();
    fragment_mips_ = false;
    bool mips_compile_failed = false;
    if (caps.backend == r::Backend::Null) {
        fragment_mips_ = true;
    } else if (!caps.compute) {
        (void)r::compute_family_supported(caps, "water/wake_mips", {}, "fragment box-filter mips", "water");
        fragment_mips_ = true;
    } else if (!caps.storage_textures || !dev.supports_format(r::Format::RGBA16Float, r::TextureUsage::Sampled | r::TextureUsage::Storage)) {
        core::emit(core::Severity::Warning, "water", "water/wake_mips (csWakeMips): RGBA16Float storage textures unavailable; using fragment box-filter mips");
        fragment_mips_ = true;
    } else if (!compile_req("wake_mips.slang", "csWakeMips", shaders::Stage::Compute, mips_.result)) {
        mips_compile_failed = true;
    } else {
        std::uint32_t tg[3] = {1, 1, 1};
        if (mips_.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) tg[i] = mips_.result.threadgroup[static_cast<std::size_t>(i)];
        const r::ComputeEntryNeeds needs = r::compute_entry_needs("csWakeMips", mips_.result.compute_storage_buffers, mips_.result.compute_storage_images, tg, mips_.result.shared_memory_bytes);
        if (!r::compute_family_supported(caps, "water/wake_mips", {&needs, 1}, "fragment box-filter mips", "water")) {
            mips_.result = {};
            fragment_mips_ = true;
        }
    }
    if (!mips_compile_failed && fragment_mips_ && !dev.supports_format(r::Format::RGBA16Float, r::TextureUsage::Sampled | r::TextureUsage::RenderTarget)) {
        error = "the device does not render to RGBA16Float textures for wake mips";
        mips_compile_failed = true;
    }
    heights_ = caps.binding != r::BindingModel::TextureSlots && dev.supports_format(r::Format::R16Float, r::TextureUsage::Sampled | r::TextureUsage::RenderTarget);
    ready_ = !mips_compile_failed && build("wake.slang", "vsWake", shaders::Stage::Vertex, vs_) && build("wake.slang", "fsWake", shaders::Stage::Fragment, fs_) &&
             (!heights_ || build("wake.slang", "fsWakeHeight", shaders::Stage::Fragment, fs_height_)) &&
             (fragment_mips_ ? build("box_mips.slang", "vsBox", shaders::Stage::Vertex, box_vs_) && build("box_mips.slang", "fsBox", shaders::Stage::Fragment, mips_)
                             : finish_program("wake_mips.slang", "csWakeMips", shaders::Stage::Compute, mips_));
    if (ready_) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs_.object.get();
        const r::VertexBufferLayout layouts[1] = {{static_cast<std::uint32_t>(sizeof(WakeVertex)), false}};
        pd.attributes = kWakeAttributes;
        pd.vertex_buffers = layouts;
        pd.raster.cull = r::CullMode::None;
        pd.samples = 1;
        // additive: the field is the sum of the tracks
        r::BlendState add;
        add.enabled = true;
        add.src_color = add.dst_color = add.src_alpha = add.dst_alpha = r::BlendFactor::One;
        pd.blend[0] = add;
        pd.fragment = fs_.object.get();
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA16Float;
        pd.name = "water-wake";
        pipeline_ = dev.create_graphics_pipeline(pd);
        // the fine level also writes the height
        if (heights_) {
            pd.blend[1] = add;
            pd.fragment = fs_height_.object.get();
            pd.color_count = 2;
            pd.color_formats[1] = r::Format::R16Float;
            pd.name = "water-wake-height";
            height_pipeline_ = dev.create_graphics_pipeline(pd);
        }
        if (fragment_mips_) {
            r::GraphicsPipelineDesc bd;
            bd.vertex = box_vs_.object.get();
            bd.fragment = mips_.object.get();
            bd.raster.cull = r::CullMode::None;
            bd.samples = 1;
            bd.color_count = 1;
            bd.color_formats[0] = r::Format::RGBA16Float;
            bd.name = "water-wake-mips";
            mips_pipeline_ = dev.create_graphics_pipeline(bd);
        } else {
            r::ComputePipelineDesc cd;
            cd.compute = mips_.object.get();
            cd.name = "water-wake-mips";
            mips_pipeline_ = dev.create_compute_pipeline(cd);
        }
        ready_ = pipeline_.valid() && (!heights_ || height_pipeline_.valid()) && mips_pipeline_.valid();
        if (!ready_) error = "the wake field's pipelines did not build";
    }
    if (!ready_) { core::emit(core::Severity::Error, "water", "the wake field did not build, the water draws no wakes: " + error); return false; }
    // trilinear at Low (one fetch a level), anisotropic 4 at Medium and High for the grazing views
    r::SamplerDesc sd;
    sd.u = sd.v = sd.w = r::AddressMode::ClampToEdge;
    sd.name = "water-wake";
    sampler_low_ = dev.create_sampler(sd);
    sd.max_anisotropy = 4;
    sampler_ = dev.create_sampler(sd);
    return true;
}

void WakeField::release_rings(std::size_t keep) {
    r::Device& dev = renderer_.device();
    for (std::size_t v = keep; v < rings_.size(); ++v)
        for (Ring& ring : rings_[v]) for (r::BufferHandle* b : {&ring.vb, &ring.ib}) if (b->valid()) dev.destroy(*b);
    if (rings_.size() > keep) rings_.resize(keep);
}

std::uint32_t WakeField::ring_buffers() const noexcept {
    std::uint32_t n = 0;
    for (const std::vector<Ring>& view : rings_) for (const Ring& ring : view) n += (ring.vb.valid() ? 1u : 0u) + (ring.ib.valid() ? 1u : 0u);
    return n;
}

void WakeField::release_targets() {
    r::Device& dev = renderer_.device();
    for (Level* l : {&fine_, &coarse_, &height_}) { if (l->texture.valid()) dev.destroy(l->texture); *l = {}; }
}

void WakeField::ensure_targets() {
    r::Device& dev = renderer_.device();
    const auto make = [&](Level& l, std::uint32_t n, bool mips, std::string_view name, r::Format format = r::Format::RGBA16Float) {
        const std::uint32_t levels = mips ? kWakeMips : 1u;
        r::TextureDesc td;
        td.format = format;
        td.width = td.height = n;
        td.mips = levels;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget | (mips && !fragment_mips_ ? r::TextureUsage::Storage : 0u) | r::TextureUsage::CopySource | r::TextureUsage::Bindless;
        td.name = name;
        if (l.texture.valid() && dev.texture_desc(l.texture).width == n && l.mips == levels) return;
        if (l.texture.valid()) dev.destroy(l.texture);
        l.texture = dev.create_texture(td);
        l.state = r::ResourceState::Common;
        l.index = dev.bindless_index(l.texture);
        l.mips = levels;
    };
    // one level without mips at Low, two with mips above it
    const bool two = shape_.coarse.texels > 0;
    make(fine_, shape_.fine.texels, two, "water-wake-fine");
    if (heights_) make(height_, shape_.fine.texels, false, "water-wake-height", r::Format::R16Float);
    if (two) make(coarse_, shape_.coarse.texels, true, "water-wake-coarse");
    else if (coarse_.texture.valid()) { dev.destroy(coarse_.texture); coarse_ = {}; }
}

void WakeField::collect(const std::vector<WakeTrack>& tracks, const double (&camera)[3], const double (&forward)[3], double water_y, const rn::Mat4& view_projection, const core::Vec3d& origin,
                        rn::WaterWeatherTier tier, rn::WaterFrame& frame) {
    active_ = false;
    tracks_ = 0;
    draws_.clear();
    // every 120 device frames the rings beyond the most views of one device frame since the previous trim go
    const std::uint64_t device_frame = renderer_.device().frame_index();
    if (device_frame != ring_frame_) {
        peak_views_ = std::max(peak_views_, ring_views_);
        if (++trim_frames_ >= 120) { release_rings(peak_views_); peak_views_ = 0; trim_frames_ = 0; }
        idle_ = busy_ ? 0u : idle_ + 1u;
        busy_ = false;
        ring_frame_ = device_frame;
        ring_views_ = 0;
        frame_buffers_.clear();
    }
    if (tracks.empty()) {
        // a field no device frame has needed for 120 gives its textures and buffers back
        if (built() && idle_ >= 120) { release_targets(); release_rings(0); }
        return;
    }
    busy_ = true;
    idle_ = 0;
    shape_ = wake_shape(static_cast<OceanTier>(tier));
    if (!ensure_ready()) return;
    JAGE_PROFILE_ZONE("water.render.wake", "water");
    const std::int64_t t0 = platform::monotonic_ns();
    ensure_targets();
    const WakeLevelShape levels[2] = {shape_.fine, shape_.coarse};
    const std::uint32_t count = shape_.coarse.texels > 0 ? 2u : 1u;
    const WakeLevelShape& outer = levels[count - 1];
    // the levels centre where the view's axis meets the water, at most a quarter of the outer level ahead (one level: its extent)
    const double reach = (count == 2 ? 0.25 : 1.0) * static_cast<double>(outer.extent), flat = std::sqrt(forward[0] * forward[0] + forward[2] * forward[2]);
    const double ahead = forward[1] < -1e-6 ? std::min(reach, (camera[1] - water_y) / -forward[1] * flat) : 0.25 * static_cast<double>(shape_.fine.extent);
    const double camera_x = camera[0] + (flat > 1e-9 ? forward[0] / flat * std::max(ahead, 0.0) : 0.0);
    const double camera_z = camera[2] + (flat > 1e-9 ? forward[2] / flat * std::max(ahead, 0.0) : 0.0);
    for (std::uint32_t l = 0; l < count; ++l) {
        const double snap = kSnapTexels * static_cast<double>(levels[l].extent) / levels[l].texels;
        centre_[l][0] = std::floor(camera_x / snap + 0.5) * snap;
        centre_[l][1] = std::floor(camera_z / snap + 0.5) * snap;
    }
    anchor_[0] = centre_[0][0];
    anchor_[1] = centre_[0][1];
    const float coarse_texel = outer.extent / static_cast<float>(outer.texels);
    std::vector<WakeVertex>& vertices = vertices_;
    std::vector<std::uint32_t>& indices = indices_;
    vertices.clear();
    indices.clear();
    const double half_coarse = 0.5 * static_cast<double>(outer.extent);
    for (const WakeTrack& t : tracks) {
        const std::size_t vertices_before = vertices.size(), indices_before = indices.size();
        WakeRibbon rb;
        if (!append_wake_ribbon(t, anchor_, coarse_texel, vertices, indices, rb)) continue;
        // a ribbon outside the coarse level is not drawn
        // a ribbon outside the outer level or the camera's view is not drawn
        if (rb.hi[0] < centre_[count - 1][0] - half_coarse || rb.lo[0] > centre_[count - 1][0] + half_coarse || rb.hi[1] < centre_[count - 1][1] - half_coarse ||
            rb.lo[1] > centre_[count - 1][1] + half_coarse || !in_view(view_projection, origin, rb.lo, rb.hi, water_y, 2.0 * static_cast<double>(coarse_texel) + 5.0)) {
            vertices.resize(vertices_before);
            indices.resize(indices_before);
            continue;
        }
        Draw d;
        d.first = static_cast<std::uint32_t>(indices_before);
        d.count = static_cast<std::uint32_t>(indices.size() - indices_before);
        d.hull[0] = t.length; d.hull[1] = t.beam; d.hull[2] = t.bluntness; d.hull[3] = t.propeller;
        d.oldest = rb.oldest;
        d.cap = rb.cap;
        d.lo[0] = rb.lo[0]; d.lo[1] = rb.lo[1]; d.hi[0] = rb.hi[0]; d.hi[1] = rb.hi[1];
        draws_.push_back(d);
    }
    if (draws_.empty()) return;
    r::Device& dev = renderer_.device();
    // outside a device frame (edit-mode tools and headless tests; player Camera.Render opens a frame through the render gate) wait and reuse view 0
    const bool reuse = !dev.in_frame() && ring_views_ > 0;
    if (reuse) dev.wait_idle();
    const std::size_t view_index = reuse ? 0u : ring_views_++;
    if (view_index == rings_.size()) rings_.emplace_back(static_cast<std::size_t>(dev.frames_in_flight()) + 1);
    std::vector<Ring>& view = rings_[view_index];
    Ring& ring = view[device_frame % view.size()];
    const auto fill = [&](r::BufferHandle& b, std::uint64_t& capacity, const void* data, std::uint64_t bytes, std::uint32_t usage, std::string_view name) {
        if (bytes > capacity || !b.valid()) {
            if (b.valid()) dev.destroy(b);
            capacity = std::max<std::uint64_t>(std::bit_ceil(bytes), 65536);
            r::BufferDesc bd;
            bd.size = capacity;
            bd.usage = usage;
            bd.memory = r::MemoryKind::Upload;
            bd.name = name;
            b = dev.create_buffer(bd);
        }
        if (void* p = dev.map(b)) { std::memcpy(p, data, static_cast<std::size_t>(bytes)); dev.unmap(b); }
    };
    fill(ring.vb, ring.vertex_bytes, vertices.data(), vertices.size() * sizeof(WakeVertex), r::BufferUsage::Vertex, "water-wake-vertices");
    fill(ring.ib, ring.index_bytes, indices.data(), indices.size() * 4, r::BufferUsage::Index, "water-wake-indices");
    vb_ = ring.vb;
    const std::uint64_t vb_id = (std::uint64_t{vb_.index} << 32) | vb_.generation;
    if (reuse) frame_buffers_[0] = vb_id;
    else frame_buffers_.push_back(vb_id);
    ib_ = ring.ib;
    frame.wake[0] = fine_.index;
    frame.wake[1] = count > 1 ? coarse_.index : 0u;
    frame.wake[2] = dev.bindless_index(tier == rn::WaterWeatherTier::Low ? sampler_low_ : sampler_);
    frame.wake[3] = height_.index;
    for (std::uint32_t l = 0; l < count; ++l) {
        frame.wake_centre[l][0] = centre_[l][0];
        frame.wake_centre[l][1] = centre_[l][1];
        frame.wake_extent[l] = levels[l].extent;
        frame.wake_texel[l] = levels[l].extent / static_cast<float>(levels[l].texels);
    }
    tracks_ = static_cast<std::uint32_t>(draws_.size());
    active_ = true;
    build_ms_ = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
}

void WakeField::record_level(rg::Graph& g, std::uint32_t level, std::vector<rg::ResourceUse>& reads) {
    Level& lv = level == 0 ? fine_ : coarse_;
    const WakeLevelShape shape = level == 0 ? shape_.fine : shape_.coarse;
    const rg::TextureId id = g.import_texture(lv.texture, lv.state, level == 0 ? "water-wake-fine" : "water-wake-coarse");
    rg::PassDesc p;
    p.name = level == 0 ? "water-wake-fine" : "water-wake-coarse";
    rg::PassAttachment att;
    att.texture = id;
    att.clear[3] = 0.0f;
    p.colors.push_back(att);
    rg::TextureId height{};
    if (level == 0 && heights_) {
        height = g.import_texture(height_.texture, height_.state, "water-wake-height");
        rg::PassAttachment h;
        h.texture = height;
        h.clear[0] = 0.0f;
        p.colors.push_back(h);
    }
    p.side_effects = true;
    const double half = 0.5 * static_cast<double>(shape.extent);
    const double cx = centre_[level][0], cz = centre_[level][1];
    WakePush base{};
    base.offset[0] = static_cast<float>(cx - anchor_[0]);
    base.offset[1] = static_cast<float>(cz - anchor_[1]);
    base.scale = 2.0f / shape.extent;
    base.texel = shape.extent / static_cast<float>(shape.texels);
    std::vector<std::pair<WakePush, Draw>> draws;
    for (const Draw& d : draws_) {
        if (d.hi[0] < cx - half || d.lo[0] > cx + half || d.hi[1] < cz - half || d.lo[1] > cz + half) continue;
        WakePush push = base;
        std::memcpy(push.hull, d.hull, sizeof push.hull);
        push.info[0] = d.oldest;
        push.info[1] = d.cap;
        draws.emplace_back(push, d);
    }
    const r::PipelineHandle pipe = level == 0 && heights_ ? height_pipeline_ : pipeline_;
    const r::BufferHandle vb = vb_, ib = ib_;
    const std::uint32_t n = shape.texels;
    p.execute = [pipe, vb, ib, n, draws](rg::PassContext& ctx) {
        ctx.list.set_pipeline(pipe);
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(n), static_cast<float>(n), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, n, n});
        ctx.list.set_vertex_buffer(0, vb, 0);
        ctx.list.set_index_buffer(ib, r::IndexType::UInt32, 0);
        for (const auto& [push, d] : draws) {
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.draw_indexed(d.count, 1, d.first, 0, 0);
        }
    };
    (void)g.add_pass(std::move(p));
    ++passes_;
    // mips 1 to 4: each the box average of the one above (none at Low), in one dispatch or a fragment pass each
    if (lv.mips > 1 && fragment_mips_) {
        const Program* mp = &mips_;
        const r::PipelineHandle mpipe = mips_pipeline_;
        for (std::uint32_t m = 1; m < kWakeMips; ++m) {
            rg::PassDesc mpass;
            mpass.name = "water-wake-mip";
            mpass.reads.push_back({id, rg::Access::ShaderRead, r::TextureRange{m - 1, 1}});
            mpass.colors.resize(1);
            mpass.colors[0].texture = id;
            mpass.colors[0].mip = m;
            mpass.colors[0].load = r::LoadOp::DontCare;
            mpass.side_effects = true;
            const std::uint32_t size = std::max(1u, n >> m);
            mpass.execute = [mp, mpipe, id, m, size](rg::PassContext& ctx) {
                ctx.list.set_pipeline(mpipe);
                ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1});
                ctx.list.set_scissor(r::Rect{0, 0, size, size});
                ctx.list.set_parameter_texture(r::BindingKind::Texture, mp->slot("gBoxIn0"), ctx.texture(id), r::TextureRange{m - 1, 1});
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)g.add_pass(std::move(mpass));
        }
    } else if (lv.mips > 1) {
        const Program* mp = &mips_;
        const r::PipelineHandle mpipe = mips_pipeline_;
        rg::PassDesc mpass;
        mpass.name = "water-wake-mips";
        mpass.reads.push_back({id, rg::Access::ShaderRead, r::TextureRange{0, 1}});
        mpass.writes.push_back({id, rg::Access::ShaderWrite, r::TextureRange{1, kWakeMips - 1}});
        mpass.side_effects = true;
        mpass.execute = [mp, mpipe, id, n](rg::PassContext& ctx) {
            ctx.list.set_pipeline(mpipe);
            const DownPush push{n, {0, 0, 0}};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            const r::TextureHandle t = ctx.texture(id);
            ctx.list.set_parameter_texture(r::BindingKind::Texture, mp->slot("gWakeIn"), t, r::TextureRange{0, 1});
            constexpr const char* kOut[kWakeMips - 1] = {"gWakeOut1", "gWakeOut2", "gWakeOut3", "gWakeOut4"};
            for (std::uint32_t m = 1; m < kWakeMips; ++m) ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, mp->slot(kOut[m - 1]), t, r::TextureRange{m, 1});
            ctx.list.dispatch(n / 16, n / 16, 1);
        };
        (void)g.add_pass(std::move(mpass));
    }
    g.export_resource(id, r::ResourceState::ShaderRead);
    lv.state = r::ResourceState::ShaderRead;
    reads.push_back({id, rg::Access::ShaderRead});
    ids_.push_back(id);
    if (height.valid()) {
        g.export_resource(height, r::ResourceState::ShaderRead);
        height_.state = r::ResourceState::ShaderRead;
        reads.push_back({height, rg::Access::ShaderRead});
        ids_.push_back(height);
    }
}

void WakeField::record(rg::Graph& g, std::vector<rg::ResourceUse>& reads) {
    ids_.clear();
    if (!active_) return;
    record_level(g, 0, reads);
    if (shape_.coarse.texels > 0) record_level(g, 1, reads);
}

bool WakeField::read(std::uint32_t level, WakeLevelRead& out, std::uint32_t mip) {
    if (!active_ || level > 2 || (level == 1 && shape_.coarse.texels == 0) || (level == 2 && !heights_)) return false;
    Level& lv = level == 0 ? fine_ : level == 1 ? coarse_ : height_;
    if (mip >= lv.mips) return false;
    const std::uint32_t n = std::max(1u, (level == 1 ? shape_.coarse.texels : shape_.fine.texels) >> mip), channels = level == 2 ? 1u : 4u;
    r::Device& dev = renderer_.device();
    dev.wait_idle();
    const std::uint32_t pitch = r::texture_copy_pitch(n * channels * 2);
    r::BufferDesc rb;
    rb.size = std::uint64_t{pitch} * n;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "water-wake-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "water-wake-readback");
    cl->begin();
    const auto copy = [&](Level& l, std::uint64_t at, std::uint32_t row) {
        const r::TextureBarrier tb[] = {{l.texture, l.state, r::ResourceState::CopySource}};
        cl->barrier(tb, {});
        r::TextureRegion region;
        region.width = region.height = n;
        region.mip = mip;
        cl->copy_texture_to_buffer(l.texture, region, readback, at, row);
        const r::TextureBarrier back[] = {{l.texture, r::ResourceState::CopySource, l.state}};
        cl->barrier(back, {});
    };
    copy(lv, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* p = static_cast<const std::uint8_t*>(dev.map(readback));
    out = {};
    out.texels = n;
    out.centre_x = centre_[level == 1 ? 1 : 0][0];
    out.centre_z = centre_[level == 1 ? 1 : 0][1];
    out.extent = level == 1 ? shape_.coarse.extent : shape_.fine.extent;
    if (p != nullptr) {
        out.rgba.resize(std::size_t{n} * n * channels);
        for (std::uint32_t y = 0; y < n; ++y)
            for (std::uint32_t x = 0; x < n * channels; ++x) {
                std::uint16_t h;
                std::memcpy(&h, p + std::uint64_t{pitch} * y + x * 2u, 2);
                out.rgba[std::size_t{y} * n * channels + x] = half_to_float(h);
            }
    }
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(readback);
    return p != nullptr;
}

}  // namespace detail
}  // namespace jage::water
