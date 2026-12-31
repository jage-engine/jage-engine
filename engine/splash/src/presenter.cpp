// The GPU splash: shaders engine/shaders/library/splash/*.slang, passes through the render graph.
#include "jage/splash/presenter.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <source_location>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/platform/file.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/splash/stage_requests.hpp"

namespace jage::splash {
namespace {
namespace r = jage::rhi;
namespace rg = jage::rendergraph;

struct BlurPush { std::uint32_t source, sampler; float inv_size[2]; float direction[2]; float falloff; std::int32_t radius; };
static_assert(sizeof(BlurPush) == 32);
struct CompositePush {
    float screen[2]; std::uint32_t sampler, flags;
    float background[4];
    float background_map[4];
    float logo_rect[4];
    float engine_rect[4];
    std::uint32_t background_texture, logo_texture, engine_texture, scene_texture;
    float weights[4];
    std::uint32_t strip_texture;
    float strip_scale, strip_offset, strip_edge;
};
static_assert(sizeof(CompositePush) == 128 && sizeof(CompositePush) <= r::kMaxPushConstantBytes);
struct LoadingPush {
    float screen[2]; std::uint32_t sampler, flags;
    float image_map[4];
    float bar[4];
    float indicator[4];
    float text_rect[4];
    float color[4];
    float params[4];
    std::uint32_t image_texture, text_texture;
    float bar_alpha, text_alpha;
};
static_assert(sizeof(LoadingPush) == 128 && sizeof(LoadingPush) <= r::kMaxPushConstantBytes);
constexpr std::uint32_t kLoadingImage = 1, kLoadingBar = 2, kLoadingIndicator = 4, kLoadingText = 8;
constexpr std::uint32_t kFlagBackground = 1, kFlagLogo = 2, kFlagEngine = 4, kFlagScene = 8, kFlagSceneLinear = 16, kFlagDarkOnLight = 32, kFlagStrip = 64;

r::BindingKind kind_of(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}
}  // namespace

struct Presenter::Program {
    struct Stage { shaders::CompileResult result; std::vector<r::ShaderBinding> bindings; std::unique_ptr<r::ShaderObject> object; };
    Stage vs, fs;
};

namespace {
std::string stage_file_name(std::string_view file, std::string_view entry, shaders::Target target) {
    return std::string(file.substr(0, file.rfind('.'))) + "." + std::string(entry) + "." + std::string(shaders::target_name(target)) + ".bin";
}
bool build_stage(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, Presenter::Program::Stage& out, std::string& error, std::source_location where = std::source_location::current()) {
    const shaders::Target target = r::shader_target(dev);
    // a player's layout ships the stage compiled: no compiler and no cache is asked before the first frame
    std::vector<std::uint8_t> shipped;
    const shaders::UncheckedAnswers for_a_frame;
    const std::string shipped_file = platform::join(platform::join(platform::join(shaders::engine_library_path(), "splash"), "precompiled"), stage_file_name(file, entry, target));
    if (!platform::read_file(shipped_file, shipped) || !shaders::read_stage_entry(shipped, out.result)) out.result = shaders::compile(stage_request(file, entry, stage == r::ShaderStage::Vertex, target, shaders::site_of(where)));
    if (!out.result.ok) { error = "splash shader " + std::string(file) + ": " + out.result.diagnostics; return false; }
    out.bindings.clear();
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage;
    sd.code = out.result.code;
    sd.entry = entry;
    sd.bindings = out.bindings;
    sd.code_hash = out.result.key;
    sd.name = "splash";
    out.object = dev.create_shader(sd);
    if (out.object == nullptr) { error = "splash: create_shader failed"; return false; }
    return true;
}
// Whether an answer is there without a compile: in a pack, the shader cache or the engine's own set.
bool is_stored(const shaders::CompileRequest& request) {
    shaders::KeyInputs asked;
    shaders::CompileResult there;
    std::string error;
    return shaders::key_inputs(request, asked, error) && shaders::read_entry(asked.key, there, request.profile);
}
r::PipelineHandle fullscreen_pipeline(r::Device& dev, const Presenter::Program& p, r::Format format, std::string_view name, bool blended = false) {
    r::GraphicsPipelineDesc pd;
    pd.vertex = p.vs.object.get();
    pd.fragment = p.fs.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_formats[0] = format;
    if (blended) {
        // the pass writes premultiplied colour over the frame
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = pd.blend[0].src_alpha = r::BlendFactor::One;
        pd.blend[0].dst_color = pd.blend[0].dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
    }
    pd.name = name;
    return dev.create_graphics_pipeline(pd);
}
}  // namespace

bool precompile_stages(shaders::Target target, std::string_view directory, std::string& error) {
    if (!platform::create_directories(directory)) { error = "cannot create " + std::string(directory); return false; }
    const std::vector<StageName>& names = stage_names();
    const std::vector<shaders::CompileResult> results = shaders::compile_batch(stage_requests(target, "splash precompile"));
    for (std::size_t i = 0; i < names.size(); ++i) {
        const StageName& s = names[i];
        const shaders::CompileResult& r = results[i];
        if (!r.ok) { error = "splash shader " + std::string(s.file) + " " + std::string(s.entry) + ": " + r.diagnostics; return false; }
        const std::string path = platform::join(directory, stage_file_name(s.file, s.entry, target));
        const std::vector<std::uint8_t> bytes = shaders::stage_entry(r);
        std::vector<std::uint8_t> there;
        if (platform::read_file(path, there) && there == bytes) continue;
        if (!platform::write_file(path, bytes)) { error = "cannot write " + path; return false; }
    }
    return true;
}

void census_stages(const rhi::Device& device) {
    (void)shaders::compile_batch(stage_requests(r::shader_target(device), "splash census"));
}

Presenter::Presenter(r::Device& device) : dev_(device) {}

Presenter::~Presenter() {
    loading_build_.reset();
    programs_build_.reset();
    if (coming_pipeline_.valid()) dev_.destroy(coming_pipeline_);
    if (coming_composite_.valid()) dev_.destroy(coming_composite_);
    if (!ready_ && !blur_pipeline_.valid() && composite_pipelines_.empty()) return;
    dev_.wait_idle();
    auto drop = [&](Image& i) { if (i.texture.valid()) dev_.destroy(i.texture); i.texture = {}; };
    for (Image& i : logos_) drop(i);
    drop(engine_);
    drop(strip_);
    drop(loading_image_);
    drop(status_);
    for (int s = 0; s < 2; ++s) { drop(background_[s]); drop(blur_temp_[s]); drop(blurred_[s]); }
    if (blur_pipeline_.valid()) dev_.destroy(blur_pipeline_);
    for (auto& [f, p] : composite_pipelines_) dev_.destroy(p);
    for (auto& [f, p] : loading_pipelines_) dev_.destroy(p);
    if (linear_.valid()) dev_.destroy(linear_);
    if (point_.valid()) dev_.destroy(point_);
}

r::PipelineHandle Presenter::composite_pipeline(r::Format format) {
    if (coming_composite_.valid()) composite_pipelines_[coming_composite_format_] = std::exchange(coming_composite_, {});
    const auto it = composite_pipelines_.find(format);
    if (it != composite_pipelines_.end()) return it->second;
    const r::PipelineHandle p = fullscreen_pipeline(dev_, *composite_, format, "splash-composite");
    composite_pipelines_[format] = p;
    return p;
}

bool Presenter::build_programs(bool blurs, std::string& error) {
    if (blurs && (!build_stage(dev_, "splash_blur.slang", "vsMain", r::ShaderStage::Vertex, blur_->vs, error) || !build_stage(dev_, "splash_blur.slang", "fsBlur", r::ShaderStage::Fragment, blur_->fs, error))) return false;
    if (!build_stage(dev_, "splash_composite.slang", "vsMain", r::ShaderStage::Vertex, composite_->vs, error) || !build_stage(dev_, "splash_composite.slang", "fsComposite", r::ShaderStage::Fragment, composite_->fs, error)) return false;
    if (blurs) {
        blur_pipeline_ = fullscreen_pipeline(dev_, *blur_, r::Format::RGBA8Unorm, "splash-blur");
        if (!blur_pipeline_.valid()) { error = "splash: blur pipeline"; return false; }
    }
    return true;
}

bool Presenter::init(const SplashSettings& settings, const SplashImages& images, std::string& error) { return start(settings, images, false, r::Format::Unknown, error); }

bool Presenter::init_beside(const SplashSettings& settings, const SplashImages& images, r::Format format, std::string& error) { return start(settings, images, true, format, error); }

bool Presenter::start(const SplashSettings& settings, const SplashImages& images, bool beside, r::Format format, std::string& error) {
    JAGE_PROFILE_ZONE("splash.init", "splash");
    settings_ = settings;
    blur_ = std::make_unique<Program>();
    composite_ = std::make_unique<Program>();
    // the blur only for a background image it blurs: a first start compiles nothing a frame never draws with
    const bool blurs = settings.blur_background && (images.background.width > 0 || images.background_portrait.width > 0);
    std::vector<shaders::CompileRequest> missing;
    if (shaders::compiler_available()) {
        const shaders::Target target = r::shader_target(dev_);
        const std::string precompiled = platform::join(platform::join(shaders::engine_library_path(), "splash"), "precompiled");
        for (std::size_t i = blurs ? 0 : 2; i < 4; ++i) {
            if (!platform::exists(platform::join(precompiled, stage_file_name(stage_names()[i].file, stage_names()[i].entry, target))))
                missing.push_back(stage_request(stage_names()[i].file, stage_names()[i].entry, stage_names()[i].vertex, target, "splash init"));
        }
    }
    if (beside && !std::all_of(missing.begin(), missing.end(), is_stored)) {
        (void)programs_build_.ready(dev_, [this, blurs, format, asked = std::move(missing)] {
            (void)shaders::compile_stages(asked);
            if (!build_programs(blurs, programs_error_)) return;
            coming_composite_ = fullscreen_pipeline(dev_, *composite_, format, "splash-composite");
            coming_composite_format_ = format;
            if (!coming_composite_.valid()) programs_error_ = "splash: composite pipeline";
        });
    } else {
        if (missing.size() > 1) shaders::precompile_batch(missing);
        if (!build_programs(blurs, error)) return false;
    }
    r::SamplerDesc sd;
    sd.u = sd.v = sd.w = r::AddressMode::ClampToEdge;
    sd.name = "splash-linear";
    linear_ = dev_.create_sampler(sd);
    sd.min = sd.mag = sd.mip = r::Filter::Nearest;
    sd.name = "splash-point";
    point_ = dev_.create_sampler(sd);
    loading_source_ = images.loading;
    if (images.status.width > 0) upload(images.status, status_, "splash-status");
    logos_.assign(images.logos.size(), Image{});
    for (std::size_t i = 0; i < images.logos.size(); ++i) upload(images.logos[i], logos_[i], "splash-logo");
    upload(images.engine, engine_, "splash-engine-logo");
    upload(images.strip.image, strip_, "splash-logo-strip");
    strip_row_ = images.strip.row;
    upload(images.background, background_[0], "splash-background");
    upload(images.background_portrait, background_[1], "splash-background-portrait");
    for (int s = 0; s < 2; ++s) {
        if (!background_[s].texture.valid() || !settings_.blur_background) continue;
        r::TextureDesc td;
        td.width = background_[s].width;
        td.height = background_[s].height;
        td.format = r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.residency = r::BindlessResidency::Global;
        td.name = "splash-blur-temp";
        blur_temp_[s].texture = dev_.create_texture(td);
        td.name = "splash-blurred";
        blurred_[s].texture = dev_.create_texture(td);
        blur_temp_[s].width = blurred_[s].width = td.width;
        blur_temp_[s].height = blurred_[s].height = td.height;
    }
    ready_ = true;
    return true;
}

void Presenter::upload(const assets::Image& img, Image& out, const char* name) {
    if (img.width == 0 || img.height == 0 || img.pixels.size() != static_cast<std::size_t>(img.width) * img.height * 4) return;
    r::TextureDesc td;
    td.width = img.width;
    td.height = img.height;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.residency = r::BindlessResidency::Global;  // the splash draws in any bindless window
    td.name = name;
    td.upload_state = r::ResourceState::CopyDest;  // out.state: transitioned before its first draw
    out.texture = dev_.create_texture(td, premultiplied(img).pixels);  // the shaders blend premultiplied colour
    out.state = r::ResourceState::CopyDest;
    out.width = img.width;
    out.height = img.height;
    ++stats_.textures;
}

bool Presenter::build_loading(Program& out, std::string& error) {
    return build_stage(dev_, "splash_loading.slang", "vsMain", r::ShaderStage::Vertex, out.vs, error) && build_stage(dev_, "splash_loading.slang", "fsLoading", r::ShaderStage::Fragment, out.fs, error);
}

void Presenter::prepare_loading_beside(r::Format format) {
    if (!ready_ || loading_ || loading_build_.started()) return;
    loading_coming_ = std::make_unique<Program>();
    coming_format_ = format;
    (void)loading_build_.ready(dev_, [this] {
        if (!build_loading(*loading_coming_, coming_error_)) return;
        coming_pipeline_ = fullscreen_pipeline(dev_, *loading_coming_, coming_format_, "splash-loading", true);
        if (!coming_pipeline_.valid()) coming_error_ = "splash: loading pipeline";
    });
}

bool Presenter::prepare_loading(r::Format format, std::string& error) {
    if (!ready_) { error = "splash presenter not initialised"; return false; }
    programs_build_.finish();
    if (!programs_error_.empty()) loading_error_ = programs_error_;
    if (!loading_error_.empty()) { error = loading_error_; return false; }
    if (!loading_) {
        auto program = std::make_unique<Program>();
        if (loading_coming_) {
            loading_build_.finish();
            program = std::move(loading_coming_);
            if (!coming_error_.empty()) { error = loading_error_ = coming_error_; return false; }
            loading_pipelines_[coming_format_] = std::exchange(coming_pipeline_, {});
        } else if (!build_loading(*program, error)) {
            loading_error_ = error;
            return false;
        }
        loading_ = std::move(program);
        upload(loading_source_, loading_image_, "splash-loading");
        loading_source_ = assets::Image{};
    }
    if (!loading_pipelines_.contains(format)) {
        const r::PipelineHandle p = fullscreen_pipeline(dev_, *loading_, format, "splash-loading", true);
        if (!p.valid()) { error = "splash: loading pipeline"; return false; }
        loading_pipelines_[format] = p;
    }
    // the composite's stages ship with the layout, in no pack or cache a pipeline list's replay reads
    if (!composite_pipeline(format).valid()) { error = "splash: composite pipeline"; return false; }
    return true;
}

void Presenter::set_loading_source(const assets::Image& image) {
    if (!loading_image_.texture.valid()) loading_source_ = image;
}

void Presenter::set_engine_logo(const assets::Image& image, const LogoStrip& strip) {
    for (Image* i : {&engine_, &strip_}) { if (i->texture.valid()) dev_.destroy(i->texture); *i = Image{}; }
    upload(image, engine_, "splash-engine-logo");
    upload(strip.image, strip_, "splash-logo-strip");
    strip_row_ = strip.row;
}

void Presenter::set_status(const assets::Image& image) {
    if (status_.texture.valid()) dev_.destroy(status_.texture);
    status_ = Image{};
    upload(image, status_, "splash-status");
}

void Presenter::release_logos() {
    for (Image& i : logos_) { if (i.texture.valid()) dev_.destroy(i.texture); i = Image{}; }
    for (Image* i : {&engine_, &strip_}) { if (i->texture.valid()) dev_.destroy(i->texture); *i = Image{}; }
}

void Presenter::record_loading(rg::Graph& g, rg::TextureId target, r::Format target_format, const FrameParams& f) {
    const LoadingParts parts = loading_parts(settings_, f, loading_image_.texture.valid() || loading_source_.width > 0, status_.texture.valid());
    if (!parts.any() || loading_build_.pending()) return;
    std::string error;
    if (!prepare_loading(target_format, error)) return;
    LoadingPush push{};
    push.screen[0] = static_cast<float>(f.width);
    push.screen[1] = static_cast<float>(f.height);
    push.sampler = dev_.bindless_index(linear_);
    std::vector<rg::ResourceUse> reads;
    auto rect = [](float* out, const Rect& rc) { out[0] = static_cast<float>(rc.x0); out[1] = static_cast<float>(rc.y0); out[2] = static_cast<float>(rc.x1); out[3] = static_cast<float>(rc.y1); };
    if (parts.image && loading_image_.texture.valid()) {
        const double cover = cover_scale(f.width, f.height, loading_image_.width, loading_image_.height);
        const double kx = 1.0 / (cover * loading_image_.width), ky = 1.0 / (cover * loading_image_.height);
        push.image_map[0] = static_cast<float>(kx);
        push.image_map[1] = static_cast<float>(ky);
        push.image_map[2] = static_cast<float>(0.5 - f.width * kx * 0.5);
        push.image_map[3] = static_cast<float>(0.5 - f.height * ky * 0.5);
        push.flags |= kLoadingImage;
        push.image_texture = dev_.bindless_index(loading_image_.texture);
        reads.push_back(rg::ResourceUse{import(g, loading_image_, "splash-loading"), rg::Access::ShaderRead});
    }
    if (parts.bar) {
        push.flags |= kLoadingBar;
        rect(push.bar, parts.layout.bar);
    }
    if (parts.indicator) {
        push.flags |= kLoadingIndicator;
        push.indicator[0] = static_cast<float>(parts.layout.indicator_x);
        push.indicator[1] = static_cast<float>(parts.layout.indicator_y);
        push.indicator[2] = static_cast<float>(parts.layout.indicator_radius);
        push.indicator[3] = static_cast<float>(parts.layout.indicator_half_width);
    }
    if (parts.text) {
        push.flags |= kLoadingText;
        rect(push.text_rect, parts.text_rect);
        push.text_texture = dev_.bindless_index(status_.texture);
        reads.push_back(rg::ResourceUse{import(g, status_, "splash-status"), rg::Access::ShaderRead});
    }
    for (int i = 0; i < 3; ++i) push.color[i] = static_cast<float>(parts.rgb[static_cast<std::size_t>(i)]);
    push.color[3] = static_cast<float>(parts.visible);
    push.params[0] = static_cast<float>(parts.progress);
    push.params[1] = static_cast<float>(parts.head_cos);
    push.params[2] = static_cast<float>(parts.head_sin);
    push.params[3] = static_cast<float>(kLoadingTrackAlpha);
    push.bar_alpha = static_cast<float>(parts.bar_alpha);
    push.text_alpha = static_cast<float>(parts.text_alpha);
    const r::PipelineHandle pipe = loading_pipelines_[target_format];
    rg::PassDesc p;
    p.name = "splash-loading";
    p.reads = std::move(reads);
    rg::PassAttachment over{target, {}};
    over.load = r::LoadOp::Load;
    p.colors = {over};
    p.side_effects = true;
    const std::uint32_t w = f.width, h = f.height;
    p.execute = [pipe, push, w, h](rg::PassContext& ctx) {
        ctx.list.set_pipeline(pipe);
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)g.add_pass(std::move(p));
    ++stats_.loading_passes;
}

rg::TextureId Presenter::import(rg::Graph& g, Image& image, const char* name) {
    const rg::TextureId id = g.import_texture(image.texture, image.state, name);
    g.export_resource(id, r::ResourceState::ShaderRead);
    image.state = r::ResourceState::ShaderRead;
    return id;
}

void Presenter::record(rg::Graph& g, rg::TextureId target, r::Format target_format, const FrameParams& f, rg::TextureId scene, bool scene_linear) {
    if (!ready_) return;
    JAGE_PROFILE_ZONE("splash.record", "splash");
    if (programs_build_.pending() || !programs_error_.empty()) {
        if (!programs_build_.pending()) loading_error_ = programs_error_;
        const std::array<double, 3> colour = background_rgb(settings_);
        rg::PassDesc p;
        p.name = "splash-colour";
        rg::PassAttachment over{target, {}};
        for (std::size_t i = 0; i < colour.size(); ++i) over.clear[i] = static_cast<float>(colour[i]);
        p.colors = {over};
        p.side_effects = true;
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
        ++stats_.colour_passes;
        return;
    }
    const bool shown = settings_.show_splash;
    const int slot = f.portrait && background_[1].texture.valid() ? 1 : 0;
    const bool has_background = shown && background_[slot].texture.valid();
    rg::TextureId background;
    std::uint32_t bg_w = 0, bg_h = 0;
    if (has_background) {
        bg_w = background_[slot].width;
        bg_h = background_[slot].height;
        if (settings_.blur_background && blurred_[slot].texture.valid()) {
            if (!blur_done_[slot]) {
                const rg::TextureId src = import(g, background_[slot], "splash-background");
                const rg::TextureId temp = import(g, blur_temp_[slot], "splash-blur-temp");
                background = import(g, blurred_[slot], "splash-blurred");
                double sx = 0, sy = 0;
                blur_sigma(bg_w, bg_h, sx, sy);
                const std::uint32_t point = dev_.bindless_index(point_);
                const std::uint32_t w = bg_w, h = bg_h;
                const r::PipelineHandle pipe = blur_pipeline_;
                auto blur_pass = [&](const char* name, rg::TextureId in, rg::TextureId out, Image& source, float dx, float dy, double sigma) {
                    rg::PassDesc p;
                    p.name = name;
                    p.reads = {rg::ResourceUse{in, rg::Access::ShaderRead}};
                    p.colors = {rg::PassAttachment{out, {}}};
                    const r::TextureHandle source_texture = source.texture;
                    // source: own, manual 16 "Drawing"
                    const float falloff = static_cast<float>(-0.5 / (sigma * sigma));
                    BlurPush push{dev_.bindless_index(source_texture), point, {1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h)}, {dx, dy}, falloff, blur_radius(sigma)};
                    p.execute = [pipe, push, w, h](rg::PassContext& ctx) {
                        ctx.list.set_pipeline(pipe);
                        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
                        ctx.list.set_scissor(r::Rect{0, 0, w, h});
                        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                        ctx.list.draw(3, 1, 0, 0);
                    };
                    (void)g.add_pass(std::move(p));
                    ++stats_.blur_passes;
                };
                blur_pass("splash-blur-x", src, temp, background_[slot], 1, 0, sx);
                blur_pass("splash-blur-y", temp, background, blur_temp_[slot], 0, 1, sy);
                blur_done_[slot] = true;
            } else {
                background = import(g, blurred_[slot], "splash-blurred");
            }
        } else {
            background = import(g, background_[slot], "splash-background");
        }
    }
    CompositePush push{};
    push.screen[0] = static_cast<float>(f.width);
    push.screen[1] = static_cast<float>(f.height);
    push.sampler = dev_.bindless_index(linear_);
    push.flags = settings_.style == SplashStyle::DarkOnLight ? kFlagDarkOnLight : 0u;
    push.background[0] = std::clamp(settings_.background_color.r, 0.0f, 1.0f);
    push.background[1] = std::clamp(settings_.background_color.g, 0.0f, 1.0f);
    push.background[2] = std::clamp(settings_.background_color.b, 0.0f, 1.0f);
    push.background[3] = static_cast<float>(overlay_strength(static_cast<double>(settings_.overlay_opacity)));
    std::vector<rg::ResourceUse> reads;
    if (has_background) {
        const double cover = cover_scale(f.width, f.height, bg_w, bg_h) * f.background_scale;
        const double kx = 1.0 / (cover * bg_w), ky = 1.0 / (cover * bg_h);
        push.background_map[0] = static_cast<float>(kx);
        push.background_map[1] = static_cast<float>(ky);
        push.background_map[2] = static_cast<float>(0.5 - f.width * kx * 0.5);
        push.background_map[3] = static_cast<float>(0.5 - f.height * ky * 0.5);
        push.flags |= kFlagBackground;
        push.background_texture = dev_.bindless_index(settings_.blur_background && blurred_[slot].texture.valid() ? blurred_[slot].texture : background_[slot].texture);
        reads.push_back(rg::ResourceUse{background, rg::Access::ShaderRead});
    }
    auto rect = [](float* out, const Rect& rc) { out[0] = static_cast<float>(rc.x0); out[1] = static_cast<float>(rc.y0); out[2] = static_cast<float>(rc.x1); out[3] = static_cast<float>(rc.y1); };
    if (shown && f.logo.visible && f.logo.logo >= 0 && static_cast<std::size_t>(f.logo.logo) < logos_.size() && logos_[static_cast<std::size_t>(f.logo.logo)].texture.valid() && f.logo.alpha > 0) {
        Image& logo = logos_[static_cast<std::size_t>(f.logo.logo)];
        reads.push_back(rg::ResourceUse{import(g, logo, "splash-logo"), rg::Access::ShaderRead});
        push.flags |= kFlagLogo;
        push.logo_texture = dev_.bindless_index(logo.texture);
        rect(push.logo_rect, f.logo.rect);
        push.weights[0] = static_cast<float>(f.logo.alpha);
    }
    if (shown && f.engine.visible && engine_.texture.valid() && f.engine.alpha > 0) {
        reads.push_back(rg::ResourceUse{import(g, engine_, "splash-engine-logo"), rg::Access::ShaderRead});
        push.flags |= kFlagEngine;
        push.engine_texture = dev_.bindless_index(engine_.texture);
        rect(push.engine_rect, f.engine.rect);
        push.weights[1] = static_cast<float>(f.engine.alpha);
        if (f.engine_strip != 0 && strip_.texture.valid()) {
            const StripMap map = strip_map(engine_.height, strip_.height, strip_row_, f.engine_strip);
            reads.push_back(rg::ResourceUse{import(g, strip_, "splash-logo-strip"), rg::Access::ShaderRead});
            push.flags |= kFlagStrip;
            push.strip_texture = dev_.bindless_index(strip_.texture);
            push.strip_scale = static_cast<float>(map.scale);
            push.strip_offset = static_cast<float>(map.offset);
            push.strip_edge = static_cast<float>(map.edge);
            push.weights[3] = static_cast<float>(map.shift);
        }
    }
    rg::TextureId scene_id = scene;
    push.weights[2] = static_cast<float>(f.scene_weight);
    if (scene.valid() && f.scene_weight > 0) {
        reads.push_back(rg::ResourceUse{scene, rg::Access::ShaderRead});
        push.flags |= kFlagScene | (scene_linear ? kFlagSceneLinear : 0u);
    } else {
        scene_id = {};
    }
    const r::PipelineHandle pipe = composite_pipeline(target_format);
    rg::PassDesc p;
    p.name = "splash";
    p.reads = std::move(reads);
    p.colors = {rg::PassAttachment{target, {}}};
    p.side_effects = true;
    const std::uint32_t w = f.width, h = f.height;
    p.execute = [pipe, push, w, h, scene_id](rg::PassContext& ctx) {
        CompositePush pc = push;
        if (scene_id.valid()) pc.scene_texture = ctx.device.bindless_index(ctx.texture(scene_id));
        ctx.list.set_pipeline(pipe);
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&pc), sizeof pc));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)g.add_pass(std::move(p));
    ++stats_.composite_passes;
    if (f.loading.alpha > 0) record_loading(g, target, target_format, f);
}

bool Presenter::render_to_image(const FrameParams& f, std::vector<std::uint8_t>& out, std::string& error, const std::vector<std::uint8_t>* scene_rgba) {
    if (!ready_) { error = "splash presenter not initialised"; return false; }
    if (f.width == 0 || f.height == 0) { error = "empty frame"; return false; }
    r::TextureDesc td;
    td.width = f.width;
    td.height = f.height;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "splash-target";
    const r::TextureHandle target = dev_.create_texture(td);
    r::TextureHandle scene;
    if (scene_rgba != nullptr && scene_rgba->size() == static_cast<std::size_t>(f.width) * f.height * 4) {
        r::TextureDesc sd = td;
        sd.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
        sd.name = "splash-scene";
        sd.upload_state = r::ResourceState::CopyDest;  // the graph imports it in CopyDest
        scene = dev_.create_texture(sd, *scene_rgba);
    }
    const std::uint32_t row = f.width * 4, pitch = r::texture_copy_pitch(row);
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * f.height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "splash-readback";
    const r::BufferHandle readback = dev_.create_buffer(rb);
    dev_.begin_frame();
    bool ok = false;
    {
        rg::Graph graph(dev_);
        graph.begin();
        const rg::TextureId target_id = graph.import_texture(target, r::ResourceState::Common, "splash-target");
        const rg::TextureId scene_id = scene.valid() ? graph.import_texture(scene, r::ResourceState::CopyDest, "splash-scene") : rg::TextureId{};
        record(graph, target_id, r::Format::RGBA8Unorm, f, scene_id, false);
        graph.export_resource(target_id, r::ResourceState::CopySource);
        if (graph.compile()) {
            graph.execute();
            dev_.wait_idle();
            r::CommandList* cl = dev_.create_command_list(r::QueueType::Graphics, "splash-readback");
            cl->begin();
            r::TextureRegion all;
            cl->copy_texture_to_buffer(target, all, readback, 0, pitch);
            cl->end();
            r::CommandList* lists[] = {cl};
            const std::uint64_t fence = dev_.submit(r::QueueType::Graphics, lists);
            dev_.wait(r::QueueType::Graphics, fence);
            out.resize(static_cast<std::size_t>(f.width) * f.height * 4);
            const void* mapped = dev_.map(readback);
            if (mapped != nullptr) {
                for (std::uint32_t y = 0; y < f.height; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * row, static_cast<const std::uint8_t*>(mapped) + static_cast<std::size_t>(y) * pitch, row);
                ok = true;
            }
            dev_.unmap(readback);
            dev_.destroy_command_list(cl);
        } else {
            error = "splash render graph did not compile";
        }
        dev_.end_frame();
        dev_.wait_idle();
        graph.release();
    }
    dev_.destroy(target);
    if (scene.valid()) dev_.destroy(scene);
    dev_.destroy(readback);
    if (ok) for (std::size_t i = 3; i < out.size(); i += 4) out[i] = 255;
    if (!ok && error.empty()) error = "splash readback failed";
    return ok;
}

}  // namespace jage::splash
