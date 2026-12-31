// source: own, manual 15 "An object in the picture"
#include "why_fields.hpp"
#include "why_frame.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#include "jage/core/profiler.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::editor {
namespace {
using namespace why;
using Decision = renderer::Renderer::CameraDecision;

struct Observation final : CommandState {
    std::string scene;
    scene::LocalId id;
    std::uint64_t project = 0, revision = 0, camera = 0, world = 0, assets = 0;
    bool game = false, requested = false;
    std::weak_ptr<WhyRead> read;
};

Observation& observation(Session& s) {
    auto& p = s.command_state("why.pixels");
    if (!p) p = std::make_unique<Observation>();
    return static_cast<Observation&>(*p);
}

scene::LocalId owner(Session& s, std::uint64_t entity) {
    if (!entity) return {};
    if (!s.playing()) return edit_mirror(s).owner_of(entity);
    if (const auto* d = s.play_document())
        for (auto id : d->all()) if (s.play_entity(id).id() == entity) return id;
    return {};
}
}  // namespace

// Kept by the view's ID pass. Nothing in a session outlives that pass's device.
struct WhyRead : CameraEvidence {
    rhi::Device* device = nullptr;
    rhi::BufferHandle buffer;
    rhi::LateReadback late;
    std::uint32_t pitch = 0, row = 0;
    std::vector<std::uint64_t> owners;
    bool copied = false, complete = false, answered = false;

    ~WhyRead() { if (buffer.valid()) device->destroy(buffer); }

    bool take() {
        if (complete) return true;
        if (!copied || device->frame_index() <= frame + device->frames_in_flight()) return false;
        late.ask(*device, buffer);
        if (!late.ready(*device)) return false;
        JAGE_PROFILE_ZONE("editor.object.pixels", "editor");
        const auto* bytes = static_cast<const std::uint8_t*>(device->map(buffer));
        if (!bytes) return false;
        const auto until = std::min(height, row + std::max(1u, 262144u / width));
        for (; row < until; ++row) {
            const auto* ids = bytes + static_cast<std::size_t>(row) * pitch;
            const auto* alone = ids + static_cast<std::size_t>(height) * pitch;
            for (std::uint32_t col = 0; col < width; ++col) {
                std::uint32_t target = 0, seen = 0;
                std::memcpy(&target, alone + col * 4, 4);
                if (!target) continue;
                ++silhouette;
                std::memcpy(&seen, ids + col * 4, 4);
                if (seen == target) {
                    if (!pixels) { x = col; y = row; }
                    ++pixels;
                } else if (!cover && seen && seen <= owners.size()) cover = owners[seen - 1];
            }
        }
        device->unmap(buffer);
        if (row < height) return false;
        device->destroy(buffer);
        buffer = {};
        std::vector<std::uint64_t>().swap(owners);
        complete = true;
        return true;
    }
};

void why_asked(Session& s) {
    auto& state = observation(s);
    if (const auto read = state.read.lock(); read && read->answered) state.read.reset();
}

bool why_wants(const Session& s, bool game) {
    const auto* state = static_cast<const Observation*>(s.find_command_state("why.pixels"));
    return state && state->requested && state->game == game;
}

std::shared_ptr<WhyRead> why_begin(Session& s, renderer::FeatureFrame& frame, std::uint32_t w, std::uint32_t h,
                                  std::vector<std::uint32_t>& slots, bool waiting, rhi::Device& device) {
    auto& state = observation(s);
    auto read = std::make_shared<WhyRead>();
    state.read = read;
    state.requested = false;
    read->device = &device;
    read->frame = device.frame_index();
    read->width = w;
    read->height = h;
    read->layers = frame.camera.camera.layers;
    const auto entity = s.playing() ? s.play_entity(state.id) : edit_mirror(s).entity(state.id);
    auto& rr = frame.renderer;
    if (entity.valid() && frame.world.alive(entity)) rr.store_slots_of(std::array{entity.id()}, slots, true);
    bool clear = false, opaque = false;
    for (const auto slot : slots) {
        const auto decision = rr.camera_decision(slot);
        if (read->decision == Decision::Unknown || decision == Decision::Submitted) read->decision = decision;
        if (slot >= rr.instances().size()) continue;
        const auto material = rr.instances()[slot].material;
        for (const auto& bucket : rr.buckets()) {
            if (bucket.material != material || bucket.outline) continue;
            if (bucket.undrawn) read->pipeline = true;
            const auto* data = rr.materials().record(material);
            if (bucket.transparent && data && data->base_color[3] == 0) clear = true;
            else opaque = true;
        }
    }
    read->transparent = clear && !opaque;
    read->pipeline = read->pipeline || waiting;
    if (!w || !h || slots.empty() || read->pipeline || read->transparent || (read->decision != Decision::Submitted && read->decision != Decision::Unknown)) {
        slots.clear();
        read->complete = true;
        return read;
    }
    read->pitch = rhi::texture_copy_pitch(w * 4);
    rhi::BufferDesc buffer;
    buffer.size = static_cast<std::uint64_t>(read->pitch) * h * 2;
    buffer.memory = rhi::MemoryKind::Readback;
    buffer.usage = rhi::BufferUsage::CopyDest;
    buffer.name = "editor-why-pixels";
    read->buffer = device.create_buffer(buffer);
    if (!read->buffer.valid()) { slots.clear(); state.requested = true; return {}; }
    read->owners.resize(rr.instances().size());
    for (std::uint32_t i = 0; i < read->owners.size(); ++i) read->owners[i] = rr.store_entity(i);
    return read;
}

void why_copy(WhyRead& read, rendergraph::Graph& graph, rendergraph::TextureId ids, rendergraph::TextureId alone) {
    namespace rg = rendergraph;
    rg::PassDesc pass;
    pass.name = "editor-why-copy";
    pass.reads = {rg::ResourceUse{ids, rg::Access::CopySource}, rg::ResourceUse{alone, rg::Access::CopySource}};
    pass.side_effects = true;
    pass.execute = [ids, alone, w = read.width, h = read.height, pitch = read.pitch, to = read.buffer](rg::PassContext& ctx) {
        rhi::TextureRegion region;
        region.width = w;
        region.height = h;
        ctx.list.copy_texture_to_buffer(ctx.texture(ids), region, to, 0, pitch);
        ctx.list.copy_texture_to_buffer(ctx.texture(alone), region, to, static_cast<std::uint64_t>(pitch) * h, pitch);
    };
    (void)graph.add_pass(std::move(pass));
    read.copied = true;
}

namespace {
void appearance(WhyQuery& q) {
    const auto mesh = q.component("MeshRenderer");
    if (!present(mesh)) {
        for (const auto* type : {"CsgCombine", "CsgBrush", "CsgBody", "SpriteRenderer", "ParticleSystem", "UiDocument", "Terrain"})
            if (present(q.component(type))) return;
        q.cause("mesh.none", "Mesh Renderer", q.name() + " has no mesh to draw. Add a Mesh Renderer and choose its Mesh.", "Add Mesh Renderer", "component.add",
                Value(Object{{"id", Value(q.object.id.str())}, {"type", Value("MeshRenderer")}}));
        return;
    }
    if (present(q.component("CsgCombine")) || present(q.component("CsgBody"))) return;
    const auto asset = q.asset(text(mesh, "mesh"));
    if (asset == WhyQuery::Asset::Loading) q.pending("mesh.loading", "Mesh", q.name() + " is still loading its Mesh.");
    else if (asset != WhyQuery::Asset::Ready) q.cause("mesh.missing", "Mesh", q.name() + " has no usable Mesh. Choose one on Mesh Renderer.");
    const auto material = text(mesh, "material");
    if (none(material)) return;
    const auto look = q.asset(material);
    if (look == WhyQuery::Asset::Loading) q.pending("material.loading", "Material", q.name() + " is still loading its Material.");
    else if (look != WhyQuery::Asset::Ready)
        q.change(look == WhyQuery::Asset::Failed ? "material.failed" : "material.missing", "MeshRenderer", "material", Value(""),
                 q.name() + (look == WhyQuery::Asset::Failed ? " has a Material that failed to load." : " has a missing Material.") +
                 " Clearing it uses the default surface.", "Clear Material");
}

void picture(WhyQuery& q) {
    if (!q.findings.empty()) return;
    auto& s = q.session;
    auto& state = observation(s);
    const bool game = q.view == "game";
    const auto world = s.world() ? s.world()->id() : 0;
    const auto camera = game ? 0 : s.camera_revision();
    const auto id = q.object.id;
    auto read = state.read.lock();
    if (state.project != s.project_revision() || state.scene != s.active()->name || state.revision != s.active()->revision || state.id != id ||
        state.game != game || state.camera != camera || state.world != world || state.assets != s.assets_revision()) {
        state.project = s.project_revision();
        state.scene = s.active()->name;
        state.revision = s.active()->revision;
        state.world = world;
        state.game = game;
        state.camera = camera;
        state.id = id;
        state.assets = s.assets_revision();
        state.read.reset();
        read.reset();
    }
    const auto refresh = [&] {
        if (game) game_view(s).redraw();
        else scene_view(s).redraw();
    };
    if (!read || !read->take()) {
        state.requested = !read;
        refresh();
        q.pending("frame.pending", "Camera", "Checking " + q.name() + " in the next finished " + (game ? "Game" : "Scene") + " frame.");
        return;
    }
    read->answered = true;
    explain_camera(q, *read);
    if (!q.findings.empty() && text(q.findings.front(), "state") == "pending") {
        state.read.reset();
        state.requested = true;
        refresh();
    }
}
}  // namespace

void explain_camera(WhyQuery& q, const CameraEvidence& picture) {
    using namespace why;
    const auto* read = &picture;
    const bool game = q.view == "game";
    q.proof = Value(Object{{"frame", Value(read->frame)}, {"pixels", Value(read->pixels)}, {"alone", Value(read->silhouette)},
        {"x", Value(static_cast<std::int64_t>(read->x))}, {"y", Value(static_cast<std::int64_t>(read->y))},
        {"width", Value(static_cast<std::int64_t>(read->width))}, {"height", Value(static_cast<std::int64_t>(read->height))}});
    if (read->transparent) {
        q.cause("material.transparent", "Base Color", q.name() + " is fully transparent. Raise the alpha of Base Color on its Material.");
    } else if (read->pipeline || read->decision == Decision::Waiting) {
        if (read->pipeline) q.pending("pipeline.loading", "Material", q.name() + " is still preparing the drawing program for its Material.");
        else q.pending("mesh.loading", "Mesh", q.name() + " is still loading its Mesh.");
    } else if (read->decision == Decision::Unknown && !read->pixels && !read->silhouette) {
        q.pending("frame.pending", "Camera", "The last frame has no drawing information for " + q.name() + " yet.");
    } else if (read->pixels) {
        q.observed = q.name() + " has " + std::to_string(read->pixels) + " pixels in the last " + (game ? "Game" : "Scene") + " frame, starting at (" +
                     std::to_string(read->x) + ", " + std::to_string(read->y) + ") from the top left.";
    } else if (read->decision == Decision::Layers) {
        const auto mask = read->layers;
        const auto bit = mask & (0u - mask);
        const auto mesh = q.component("MeshRenderer");
        if (bit && present(mesh)) {
            const auto layers = static_cast<std::uint32_t>(std::clamp(number(mesh, "layers", 1), 0.0, 4294967295.0));
            q.change("camera.layers", "MeshRenderer", "layers", Value(static_cast<std::int64_t>(layers | bit)),
                     "The camera leaves out all Layers of " + q.name() + ". Adding a layer also affects other cameras and lights.", "Add Camera Layer");
        } else q.cause("camera.layers", "Layers", "The camera leaves out all Layers of " + q.name() + ".");
    } else if (read->decision == Decision::Outside) {
        q.cause("camera.outside", "Position", q.name() + " is outside the camera picture.", "Show me where", "view.focus");
    } else if (read->decision == Decision::Level) {
        q.cause("camera.level", "Levels", q.name() + " is beyond its last visible level of detail.", "Show me where", "view.focus");
    } else if (read->decision == Decision::Hidden) {
        q.cause("camera.hidden", "Camera", "The camera left " + q.name() + " out of this view.", "Show me where", "view.focus");
    } else if (read->silhouette) {
        const auto behind = owner(q.session, read->cover);
        const auto* blocker = behind.valid() ? q.doc.find(behind) : nullptr;
        q.cause("camera.behind", "Position", q.name() + " is behind " + (blocker ? blocker->name : std::string("another surface")) + ".", "Show me where", "view.focus");
        if (blocker) q.findings.back().set("select", Value(behind.str()));
    } else q.cause("camera.empty", "Mesh", q.name() + " covered no pixel even on its own. Check its size and the direction its faces point.", "Show me where", "view.focus");
}

namespace {
JAGE_REGISTER(object_check_registry, ObjectCheck{"visible", "20.mesh", &appearance});
JAGE_REGISTER(object_check_registry, ObjectCheck{"visible", "30.picture", &picture});
}  // namespace
}  // namespace jage::editor
