#include "view_sources.hpp"

#include <algorithm>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/shader_wait.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/schema/types.hpp"

namespace jage::editor {

constinit core::Registry<ViewSource> view_source_registry{"editor view sources", "editor", [](const ViewSource& v) noexcept { return v.scheme; }};

namespace {
bool visible(const ui::HostWindow& window) {
    platform::WindowState state;
    return !window.window || !platform::window_state(window.window, state) || (state.visible && !state.occluded);
}
}  // namespace

struct ViewAssets {
    std::unique_ptr<renderer::StreamedAssets> stream;
    std::vector<std::uint64_t> ids;
    std::uint64_t index = 0;
    std::uint32_t group = 0;
    bool pending = false;
};

bool ViewFrame::load(Session& session, std::span<const std::uint64_t> ids) const {
    if (!session.project()) return false;
    auto& stream = assets.stream;
    std::string error;
    if (!stream) {
        stream = std::make_unique<renderer::StreamedAssets>(renderer, *session.project());
        assets.index = session.assets_written();
        if (!stream->start_beside(error)) {
            core::emit(core::Severity::Error, "editor", error);
            stream.reset();
            return false;
        }
    } else if (assets.index != session.assets_written()) {
        assets.index = session.assets_written();
        stream->refresh_beside();
    }
    if (!stream->poll(error)) {
        core::emit(core::Severity::Error, "editor", error);
        return false;
    }
    if (!std::ranges::equal(ids, assets.ids)) {
        const auto previous = assets.group++;
        if (!ids.empty()) stream->want(assets.group, ids);
        if (!assets.ids.empty()) stream->release(previous);
        assets.ids.assign(ids.begin(), ids.end());
    }
    stream->register_graph_schemas();
    stream->upload(wait ? renderer::FrameTime{} : renderer::FrameTime{.left_ns = 2'000'000});
    assets.pending = stream->index_under_way() || stream->counters().replacing || !stream->ready(assets.group, renderer::LoadDetail::Whole);
    return !assets.pending;
}

struct ViewImages::Slot {
    const ViewSource& entry;
    rhi::Device& device;
    const std::uint64_t key;
    const std::string_view zone;
    std::set<const ui::HostWindow*> windows;
    bool painted = false, drawn = false, first = true, pending = true;
    ViewInfo asked{};
    std::uint32_t remaining = 0;
    ShaderWait shaders;
    std::unique_ptr<renderer::RendererStart> start;
    std::unique_ptr<renderer::Renderer> renderer;
    std::unique_ptr<CommandState> state;
    ViewAssets assets;
    std::shared_ptr<ViewDisplay> display;
    std::unique_ptr<rendergraph::Graph> graph;
    rhi::TextureHandle shown;

    Slot(const ViewSource& source, rhi::Device& dev, std::string_view name)
        : entry(source), device(dev), key(core::fnv1a64(name) | 1u),
          zone(schema::intern_text(schema::intern("editor.view." + std::string(name)))) {}

    ~Slot() {
        graph.reset();
        if (shown.valid()) device.destroy(shown);
        state.reset();
        retire_view(std::move(start), std::move(renderer), std::move(assets.stream));
    }

    bool ready(bool wait, bool live, std::string& error) {
        if (renderer != nullptr) return display->program != nullptr;
        if (!start) {
            start = std::make_unique<renderer::RendererStart>(device);
            display = std::make_shared<ViewDisplay>();
            start->also([transfer = display](renderer::Renderer& r) { transfer->make(r); });
            if (!wait) start->begin("Prepare a window view");
        }
        if (!wait && !start->done()) return false;
        renderer = start->take(error);
        start.reset();
        if (!renderer) return false;
        if (!display->program) {
            error = "cannot prepare the view display shader: " + display->error;
            return false;
        }
        graph = std::make_unique<rendergraph::Graph>(device);
        if (live) {
            renderer->set_checks_follow(true);
            renderer->set_threaded_pipelines(true, 0);
            renderer->set_sky_beside(true);
        }
        return true;
    }

    void render(Session& session, const std::string& name, bool wait) {
        const ViewInfo info = entry.describe(session, name, true);
        if (!pending && info == asked) return;
        const core::ScopedZone scope(zone, "editor");
        if (info != asked) remaining = 0;
        asked = info;
        pending = false;
        const auto fail = [&](const std::string& error) { core::emit(core::Severity::Warning, "editor", name + ": " + error); };
        const auto limit = device.capabilities().max_texture_size;
        if (!info.width || !info.height) return;
        if (info.width > limit || info.height > limit) { fail("choose a view size up to " + std::to_string(limit) + " pixels per side"); return; }
        std::string error;
        if (!ready(wait, !wait || session.in_window(), error)) {
            if (!error.empty()) fail(error);
            else pending = start != nullptr;
            return;
        }
        renderer::RenderSettings settings;
        settings.width = info.width;
        settings.height = info.height;
        settings.exposure_at_once = true;
        assets.pending = false;
        ecs::World* world = entry.prepare(session, name, {*renderer, settings, std::exchange(first, false), wait, state, assets});
        if (assets.pending) { pending = true; return; }
        if (!world) return;
        settings.width = info.width;
        settings.height = info.height;
        settings.environment_beside = settings.reflection_probes_beside = !wait;
        graph->begin();
        rhi::TextureDesc desc;
        desc.width = info.width;
        desc.height = info.height;
        desc.format = rhi::Format::RGBA16Float;
        desc.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
        desc.name = "editor-view-scene";
        const auto scene = graph->create_texture(desc);
        renderer->render(*world, *graph, scene, settings);
        const auto& stats = renderer->stats();
        const bool held = shaders.frame(*renderer, stats.stand_in_waiting != 0 || stats.view_waiting != 0) ||
                          stats.exposure_unmetered || renderer->environment_comes() || renderer->unsettled();
        if (held) renderer->note_partial_picture();
        desc.name = "editor-view-display";
        desc.format = rhi::Format::RGBA8Unorm;
        desc.usage |= rhi::TextureUsage::CopySource;
        rhi::TextureHandle next = shown;
        const bool resize = !shown.valid() || device.texture_desc(shown).width != info.width || device.texture_desc(shown).height != info.height;
        if (!held && resize) next = device.create_texture(desc);
        if (!held && !next.valid()) { graph->release(); fail("could not create the view texture, try a smaller size"); return; }
        const auto target = held ? graph->create_texture(desc) :
            graph->import_texture(next, resize ? rhi::ResourceState::Undefined : rhi::ResourceState::ShaderRead, desc.name);
        display->record(*renderer, *graph, scene, target, info.width, info.height);
        graph->export_resource(target, rhi::ResourceState::ShaderRead);
        if (!graph->compile()) {
            graph->release();
            if (!held && resize) device.destroy(next);
            fail("the render graph could not compile");
            return;
        }
        graph->execute();
        if (held) { pending = true; remaining = 0; return; }
        if (resize && shown.valid()) device.destroy(shown);
        shown = next;
        renderer->start_is_over();
        if (remaining == 0) remaining = std::max(1u, renderer->still_frames());
        pending = --remaining != 0 || stats.exposure_waits || renderer->reflection_probes_due();
    }
};

ViewImages::ViewImages(Session& session) : session_(session) {}
ViewImages::~ViewImages() = default;

void ViewImages::use_device(rhi::Device* device) {
    if (device && device->capabilities().backend == rhi::Backend::Null) device = nullptr;
    if (device_ != device) slots_.clear();
    device_ = device;
}

bool ViewImages::resolve(const ViewSource& entry, std::string_view source, ui::TextureRef& out) {
    if (!entry.describe || !entry.prepare) return false;
    const ViewInfo info = entry.describe(session_, source, device_ != nullptr);
    if (!device_ || !info.width || !info.height) return false;
    auto it = slots_.find(source);
    if (it == slots_.end()) it = slots_.emplace(source, std::make_unique<Slot>(entry, *device_, source)).first;
    out = {it->second->key, info.width, info.height};
    return true;
}

void ViewImages::painted(const ui::HostWindow& window, const ui::DrawList& list) {
    if (slots_.empty()) return;
    const bool seen = visible(window);
    for (auto& [name, slot] : slots_) {
        const bool present = std::ranges::any_of(list.batches(), [&](const ui::DrawBatch& batch) { return batch.texture == slot->key; });
        slot->painted = seen && present;
        if (present) slot->windows.insert(&window);
        else slot->windows.erase(&window);
    }
}

void ViewImages::begin_frame() {
    for (auto& [name, slot] : slots_) slot->drawn = false;
}

bool ViewImages::stale(const ui::HostWindow& window) const {
    for (const auto& [name, slot] : slots_) {
        if (!slot->windows.contains(&window)) continue;
        if (!visible(window)) return false;
        if (slot->start && !slot->start->done()) continue;
        if (slot->pending || slot->entry.describe(session_, name, true) != slot->asked) return true;
    }
    return false;
}

void ViewImages::draw(ui::CanvasRenderer& canvas) {
    for (auto& [name, slot] : slots_) {
        if (slot->painted && !std::exchange(slot->drawn, true)) slot->render(session_, name, false);
    }
    show(canvas);
}

void ViewImages::picture() {
    for (auto& [name, slot] : slots_) {
        if (!slot->painted) continue;
        const auto until = platform::monotonic_ns() + ShaderWait::kPictureNs;
        do {
            device_->begin_frame();
            slot->render(session_, name, true);
            device_->end_frame();
        } while (slot->pending && platform::monotonic_ns() < until);
        if (slot->pending) core::emit(core::Severity::Warning, "editor", name + ": the view did not settle for the screenshot");
    }
}

void ViewImages::show(ui::CanvasRenderer& canvas) const {
    for (const auto& [name, slot] : slots_) {
        if (!slot->painted) continue;
        if (slot->shown.valid()) canvas.set_external_image(slot->key, slot->shown);
        else canvas.await_external_image(slot->key);
    }
}

void ViewImages::retain(const std::set<std::string, std::less<>>& active, ui::CanvasRenderer* canvas) {
    for (auto it = slots_.begin(); it != slots_.end();) {
        if (active.contains(it->first)) { ++it; continue; }
        if (canvas) canvas->set_external_image(it->second->key, {});
        it = slots_.erase(it);
    }
}

rhi::TextureHandle ViewImages::texture(std::string_view source) const {
    const auto it = slots_.find(source);
    return it != slots_.end() ? it->second->shown : rhi::TextureHandle{};
}

}  // namespace jage::editor
