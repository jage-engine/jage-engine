// source: own, manual 38 "The sky-view table on the GPU"
#include "jage/renderer/sky_tables.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/schema/types.hpp"
#include "jage/shaders/compiler.hpp"

#include <algorithm>
#include <span>
#include <string>

namespace jage::renderer {
namespace {
namespace r = rhi;
namespace rg = rendergraph;

// sky_tables.slang's push block
struct SkyTablePush {
    float altitude = 2, horizon_zenith = 0, sun_illuminance = 0, moon_illuminance = 0;
    float sun_frame[4] = {0, 1, 0, 0};
    float moon_frame[4] = {0, -1, 0, 0};
    float shade_base = 0, shade_top = 0, shade_light = 1, airglow = 0;
    float scale = 1, shade_beam = 1, pad1 = 0, pad2 = 0;
    std::uint32_t width = weather::AtmosphereTables::kViewW, height = weather::AtmosphereTables::kViewH, pad3 = 0, pad4 = 0;
};
static_assert(sizeof(SkyTablePush) == 96, "SkyTablePush mirrors sky_tables.slang");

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

std::vector<schema::Color> texels(const std::vector<weather::Vec3>& v) {
    std::vector<schema::Color> out(v.size());
    for (std::size_t i = 0; i < v.size(); ++i) out[i] = schema::Color{v[i].x, v[i].y, v[i].z, 1.0f};
    return out;
}
}  // namespace

shaders::CompileRequest sky_table_request(r::Device& dev) {
    shaders::CompileRequest req;
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "weather"), "sky_tables.slang");
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.entry = "csSkyView";
    req.stage = shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    req.site = "renderer/sky_tables.cpp";
    return req;
}

namespace {
struct SkyTableCompute {
    shaders::CompileResult result;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
    r::PipelineHandle pipeline;
    [[nodiscard]] std::uint32_t slot(std::string_view name) const { for (const r::ShaderBinding& b : bindings) if (b.name == name) return b.slot; return r::kNoParameterSlot; }
};

bool build_sky_table_compute(r::Device& dev, std::string_view pipeline_name, SkyTableCompute& s) {
    const r::Capabilities& caps = dev.capabilities();
    if (caps.backend == r::Backend::Null) return false;
    if (!caps.compute || !caps.storage_textures) return false;
    if (!dev.supports_format(r::Format::RGBA32Float, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear | r::TextureUsage::Storage)) {
        core::emit(core::Severity::Warning, "renderer", "sky_tables (csSkyView): RGBA32Float linear storage textures unavailable; using CPU sky table");
        return false;
    }
    s.result = shaders::compile(sky_table_request(dev));
    if (!s.result.ok) { core::emit(core::Severity::Error, "renderer", "sky_tables.slang csSkyView: " + s.result.diagnostics); return false; }
    for (const shaders::Binding& b : s.result.bindings) s.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    std::uint32_t tg[3] = {1, 1, 1};
    if (s.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) tg[i] = s.result.threadgroup[static_cast<std::size_t>(i)];
    const r::ComputeEntryNeeds needs = r::compute_entry_needs("csSkyView", s.result.compute_storage_buffers, s.result.compute_storage_images, tg, s.result.shared_memory_bytes);
    if (!r::compute_family_supported(caps, "sky_tables", {&needs, 1}, "CPU sky table", "renderer")) return false;
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = s.result.code;
    sd.entry = shaders::entry_function_name("csSkyView");
    sd.bindings = s.bindings;
    for (int i = 0; i < 3; ++i) sd.threadgroup[i] = tg[i];
    sd.code_hash = s.result.key;
    sd.name = pipeline_name;
    s.object = dev.create_shader(sd);
    if (s.object == nullptr) return false;
    r::ComputePipelineDesc cd;
    cd.compute = s.object.get();
    cd.name = pipeline_name;
    s.pipeline = dev.create_compute_pipeline(cd);
    return s.pipeline.valid();
}
}  // namespace

struct GpuSkyTables::Compiled : SkyTableCompute {};

bool census_sky_tables(rhi::Device& dev) {
    SkyTableCompute compiled;
    if (!build_sky_table_compute(dev, "sky-tables", compiled)) return false;
    dev.destroy(compiled.pipeline);
    return true;
}

GpuSkyTables::GpuSkyTables(Renderer& r, std::string_view prefix, bool internal)
    : renderer_(r), prefix_(prefix), pass_name_(prefix_ + "-sky-view"), view_name_(prefix_ + "-sky-view-gpu"), air_name_(prefix_ + "-sky-view-air-gpu"),
      input_name_(prefix_ + "-sky-table-input"), pipeline_name_(prefix_ + "-sky-tables"), ambient_pass_name_(prefix_ + "-sky-view-ambient"),
      ambient_name_(prefix_ + "-sky-view-ambient-gpu"), ambient_air_name_(prefix_ + "-sky-view-ambient-air-gpu"), internal_(internal) {}

GpuSkyTables::~GpuSkyTables() {
    build_.reset();
    for (const std::uint64_t id : {view_, air_, ambient_, ambient_air_, transmittance_, multiple_, ground_, params_}) if (id != 0) (void)renderer_.destroy_texture(id);
    if (graph_) graph_->release();
    if (shader_ && shader_->pipeline.valid()) renderer_.device().destroy(shader_->pipeline);
}

bool GpuSkyTables::available() {
    if (tried_) return ok_;
    r::Device& dev = renderer_.device();
    if (!shader_) shader_ = std::make_unique<Compiled>();
    if (!build_.ready(dev, [this] { (void)build_sky_table_compute(renderer_.device(), pipeline_name_, *shader_); })) return false;
    tried_ = true;
    if (!shader_->pipeline.valid()) { shader_.reset(); return false; }
    const auto storage = [&](const std::string& name) {
        return internal_ ? renderer_.create_internal_storage_texture(name, weather::AtmosphereTables::kViewW, weather::AtmosphereTables::kViewH)
                         : renderer_.create_storage_texture(name, weather::AtmosphereTables::kViewW, weather::AtmosphereTables::kViewH);
    };
    view_ = storage(view_name_);
    air_ = storage(air_name_);
    if (view_ == 0 || air_ == 0) { dev.destroy(shader_->pipeline); shader_.reset(); return false; }
    graph_ = std::make_unique<rg::Graph>(dev);
    graph_->set_gpu_timing(rg::GpuTiming::On);
    ok_ = true;
    return true;
}

void GpuSkyTables::make() {
    if (available() || tried_) return;
    build_.wait();
    (void)available();
}

bool GpuSkyTables::upload(const weather::AtmosphereTables& t) {
    std::vector<schema::Color> transmittance = texels(t.transmittance), ground = texels(t.ground_sky);
    for (std::size_t i = 0; i < transmittance.size(); ++i) transmittance[i].a = t.kept[i];
    static_assert(weather::AtmosphereTables::kOnwardN == weather::AtmosphereTables::kGroundSkyN);
    for (std::size_t i = 0; i < ground.size(); ++i) ground[i].a = t.onward[i];
    std::vector<schema::Color> multiple = texels(t.multiple);  // the rows of the moments under those of the light
    for (const weather::AtmosphereTables::Moments& m : t.moments) multiple.push_back(schema::Color{m.lean, m.flat, 0, 1});
    const auto put = [&](std::uint64_t& id, const char* name, std::uint32_t w, std::uint32_t h, const std::vector<schema::Color>& px) {
        if (id == 0) id = internal_ ? renderer_.create_internal_float_texture(prefix_ + name, w, h) : renderer_.create_texture(prefix_ + name, w, h, TextureFormat::RGBAFloat, true, false);
        RuntimeTexture* tex = renderer_.runtime_texture(id);
        return tex != nullptr && tex->set_pixels(px) && renderer_.apply_texture(id);
    };
    const weather::Atmosphere& a = t.atmosphere;
    const auto f = [](double v) { return static_cast<float>(v); };
    const std::vector<schema::Color> params = {
        {f(a.planet_radius), f(a.top_radius), f(a.rayleigh_height), f(a.mie_height)},
        {a.rayleigh_scattering.x, a.rayleigh_scattering.y, a.rayleigh_scattering.z, f(a.mie_scattering)},
        {a.mie_tint.x, a.mie_tint.y, a.mie_tint.z, f(a.haze_scattering)},
        {a.ozone_absorption.x, a.ozone_absorption.y, a.ozone_absorption.z, f(a.mie_absorption)},
        {f(a.ozone_center), f(a.ozone_width), f(a.mie_g), f(a.fog_layer)},
        {f(a.fog_layer_height), f(a.fog_layer_albedo), 0, 0},
        {a.ground_albedo.x, a.ground_albedo.y, a.ground_albedo.z, 0},
        {0, 0, 0, 0}};
    return put(transmittance_, "-gpu-transmittance", weather::AtmosphereTables::kTransmittanceW, weather::AtmosphereTables::kTransmittanceH, transmittance) &&
           put(multiple_, "-gpu-multiple", weather::AtmosphereTables::kMultiW, 2 * weather::AtmosphereTables::kMultiH, multiple) &&
           put(ground_, "-gpu-ground-sky", weather::AtmosphereTables::kGroundSkyN, 1, ground) && put(params_, "-gpu-atmosphere", 8, 1, params);
}

bool GpuSkyTables::build(const Request& q) {
    if (!available() || !q.tables) return false;
    if (q.tables.get() != uploaded_) {
        if (!upload(*q.tables)) return false;
        uploaded_ = q.tables.get();
        held_ = q.tables;
    }
    SkyTablePush push;
    push.altitude = q.frame.altitude;
    push.horizon_zenith = static_cast<float>(q.frame.horizon_zenith);
    push.sun_illuminance = q.first_illuminance;
    push.moon_illuminance = q.second_illuminance;
    for (int i = 0; i < 3; ++i) { push.sun_frame[i] = static_cast<float>(q.frame.first[i]); push.moon_frame[i] = static_cast<float>(q.frame.second[i]); }
    push.moon_frame[3] = q.frame.second_lights ? 1.0f : 0.0f;
    push.shade_base = static_cast<float>(q.shade.base);
    push.shade_top = static_cast<float>(q.shade.top);
    push.shade_light = static_cast<float>(q.shade.light);
    push.shade_beam = static_cast<float>(q.shade.beam);
    push.airglow = q.airglow;
    push.scale = q.scale;
    if (q.ambient && (ambient_ == 0 || ambient_air_ == 0)) {
        const auto storage = [&](const std::string& name) {
            return internal_ ? renderer_.create_internal_storage_texture(name, weather::AtmosphereTables::kViewW, weather::AtmosphereTables::kViewH)
                             : renderer_.create_storage_texture(name, weather::AtmosphereTables::kViewW, weather::AtmosphereTables::kViewH);
        };
        if (ambient_ == 0) ambient_ = storage(ambient_name_);
        if (ambient_air_ == 0) ambient_air_ = storage(ambient_air_name_);
        if (ambient_ == 0 || ambient_air_ == 0) return false;
    }
    rg::Graph& g = *graph_;
    renderer_.begin_ahead(g);
    const Renderer::StorageTarget view = renderer_.storage_texture(view_), air = renderer_.storage_texture(air_);
    const rg::TextureId tv = g.import_texture(view.texture, *view.state, view_name_);
    const rg::TextureId ta = g.import_texture(air.texture, *air.state, air_name_);
    rg::TextureId inputs[4];
    const std::uint64_t ids[4] = {transmittance_, multiple_, ground_, params_};
    std::vector<rg::ResourceUse> reads;
    for (int i = 0; i < 4; ++i) {
        inputs[i] = g.import_texture(renderer_.texture_handle(ids[i]), r::ResourceState::ShaderRead, input_name_);
        reads.push_back({inputs[i], rg::Access::ShaderRead});
    }
    rg::PassDesc p;
    p.name = pass_name_;
    p.reads = std::move(reads);
    p.writes = {{tv, rg::Access::ShaderWrite}, {ta, rg::Access::ShaderWrite}};
    p.side_effects = true;
    const Compiled* s = shader_.get();
    p.execute = [s, push, tv, ta, inputs](rg::PassContext& ctx) {
        ctx.list.set_pipeline(s->pipeline);
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        const char* names[4] = {"gTransmittance", "gMultiple", "gGround", "gParams"};
        for (int i = 0; i < 4; ++i) ctx.list.set_parameter_texture(r::BindingKind::Texture, s->slot(names[i]), ctx.texture(inputs[i]), r::TextureRange{0, 1});
        ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->slot("gSkyView"), ctx.texture(tv), r::TextureRange{0, 1});
        ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->slot("gSkyAir"), ctx.texture(ta), r::TextureRange{0, 1});
        ctx.list.dispatch((push.width + 7) / 8, (push.height + 7) / 8, 1);
    };
    (void)g.add_pass(std::move(p));
    g.export_resource(tv, r::ResourceState::ShaderRead);
    g.export_resource(ta, r::ResourceState::ShaderRead);
    // the same pass again with the ambient light's frame and illuminances
    Renderer::StorageTarget kept{}, kept_air{};
    if (q.ambient) {
        kept = renderer_.storage_texture(ambient_);
        kept_air = renderer_.storage_texture(ambient_air_);
        const rg::TextureId kv = g.import_texture(kept.texture, *kept.state, ambient_name_);
        const rg::TextureId ka = g.import_texture(kept_air.texture, *kept_air.state, ambient_air_name_);
        SkyTablePush second = push;
        second.altitude = q.ambient_frame.altitude;
        second.horizon_zenith = static_cast<float>(q.ambient_frame.horizon_zenith);
        second.sun_illuminance = q.ambient_first;
        second.moon_illuminance = q.ambient_second;
        for (int i = 0; i < 3; ++i) { second.sun_frame[i] = static_cast<float>(q.ambient_frame.first[i]); second.moon_frame[i] = static_cast<float>(q.ambient_frame.second[i]); }
        second.moon_frame[3] = q.ambient_frame.second_lights ? 1.0f : 0.0f;
        rg::PassDesc ap;
        ap.name = ambient_pass_name_;
        for (const rg::TextureId id : inputs) ap.reads.push_back({id, rg::Access::ShaderRead});
        ap.writes = {{kv, rg::Access::ShaderWrite}, {ka, rg::Access::ShaderWrite}};
        ap.side_effects = true;
        ap.execute = [s, second, kv, ka, inputs](rg::PassContext& ctx) {
            ctx.list.set_pipeline(s->pipeline);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&second), sizeof second));
            const char* names[4] = {"gTransmittance", "gMultiple", "gGround", "gParams"};
            for (int i = 0; i < 4; ++i) ctx.list.set_parameter_texture(r::BindingKind::Texture, s->slot(names[i]), ctx.texture(inputs[i]), r::TextureRange{0, 1});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->slot("gSkyView"), ctx.texture(kv), r::TextureRange{0, 1});
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->slot("gSkyAir"), ctx.texture(ka), r::TextureRange{0, 1});
            ctx.list.dispatch((second.width + 7) / 8, (second.height + 7) / 8, 1);
        };
        (void)g.add_pass(std::move(ap));
        g.export_resource(kv, r::ResourceState::ShaderRead);
        g.export_resource(ka, r::ResourceState::ShaderRead);
    }
    for (const rg::TextureId id : inputs) g.export_resource(id, r::ResourceState::ShaderRead);
    if (!renderer_.submit_ahead(g)) return false;
    *view.state = r::ResourceState::ShaderRead;
    *air.state = r::ResourceState::ShaderRead;
    if (q.ambient) { *kept.state = r::ResourceState::ShaderRead; *kept_air.state = r::ResourceState::ShaderRead; }
    double ms = 0;
    for (const rg::PassStats& ps : g.frame_data().passes) if ((ps.name == pass_name_ || ps.name == ambient_pass_name_) && ps.gpu_ns > 0) ms += static_cast<double>(ps.gpu_ns) / 1e6;
    if (ms > 0) gpu_ms_ = ms;
    last_ = q;
    return true;
}

bool GpuSkyTables::read(std::vector<float>& rgb, bool air) {
    std::vector<float> rgba;
    const std::uint64_t id = air ? air_ : view_;
    if (id == 0 || !renderer_.read_storage_texture(id, rgba)) return false;
    rgb.resize(rgba.size() / 4 * 3);
    for (std::size_t i = 0; i < rgba.size() / 4; ++i) { rgb[i * 3] = rgba[i * 4]; rgb[i * 3 + 1] = rgba[i * 4 + 1]; rgb[i * 3 + 2] = rgba[i * 4 + 2]; }
    return true;
}

}  // namespace jage::renderer
