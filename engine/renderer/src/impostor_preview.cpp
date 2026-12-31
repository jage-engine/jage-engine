// A tree beside its impostor at the distance where the impostor takes over: `jage impostor preview` and the editor's inspectors.
// source: own, manual 15 "One impostor for a whole tree"
#include "jage/renderer/impostor_preview.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/group_impostor.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/sorting_layers.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::uint32_t kFrame = 1080;    // the frame's height, whose pixels the picture keeps
constexpr float kTanHalf = 0.57735027f;   // of a vertical field of view of 60 degrees
constexpr float kPast = 0.995f;           // of the height the impostor takes over at: it stands alone

bool read_tree(const Value& tree, scene::Document& doc, scene::LocalId& root, std::string& error) {
    std::vector<scene::Issue> issues;
    if (!doc.entity_from_json(tree, {}, "preview", issues) || doc.roots().empty()) { error = issues.empty() ? std::string("the tree does not read") : issues.front().text(); return false; }
    root = doc.roots().front();
    return true;
}
std::uint64_t mesh_bytes(const GpuMesh& mesh) {
    std::uint64_t bytes = 0;
    for (const GpuLod& l : mesh.lods) bytes += std::uint64_t{l.vertex_count} * sizeof(GpuVertex) + l.index_bytes();
    return bytes;
}
// The sun and the camera of the picture, the camera at `distance` from `point` and a little above it.
void light_and_camera(ecs::World& world, const schema::Vec3& point, float distance, float size) {
    const ecs::TypeId sun_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
    const ecs::Entity sun = world.create(sun_types);
    world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-40, 55, 0);
    Light* light = world.get<Light>(sun);
    light->kind = LightKind::Directional;
    set_reference_intensity(*light, 2.5f);
    light->color = {1, 0.95f, 0.85f, 1};
    light->shadows = true;
    const ecs::TypeId camera_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    const ecs::Entity eye = world.create(camera_types);
    constexpr float kUp = 0.13917310f, kOut = 0.99026807f, kSin = 0.5f, kCos = 0.86602540f;  // 8 degrees up, 30 round
    scene::Transform* t = world.get<scene::Transform>(eye);
    t->position = {point.x + kSin * kOut * distance, point.y + kUp * distance, point.z + kCos * kOut * distance};
    t->rotation = quat_from_euler_degrees(-8, 30, 0);
    Camera* camera = world.get<Camera>(eye);
    camera->fov = 60;
    camera->clear_flags = CameraClearFlags::SolidColor;
    camera->clear_color = {0.45f, 0.55f, 0.7f, 1};
    camera->near_plane = std::max(0.01f, distance * 0.01f);
    camera->far_plane = distance + size * 4;
}

}  // namespace

bool draw_impostor_preview(rhi::Device& device, scene::Project& project, assets::Database& db, const Value& tree, std::optional<float> screen_fraction, std::string_view profile,
                           ImpostorPreview& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    scene::Document doc;
    scene::LocalId root;
    if (!read_tree(tree, doc, root, error)) return false;
    scene::PrefabCache prefabs;
    const scene::PrefabLoader load = scene::project_prefab_loader(project, prefabs);
    ImpostorSwitch on;
    if (!switch_impostor(doc, root, true, screen_fraction, load, database_mesh_boxes(db), on, error)) return false;
    for (const scene::Command& c : on.commands) if (const scene::Result r = scene::apply(doc, c); !r.ok) { error = r.reason; return false; }
    scene::Document expanded;
    std::vector<scene::Issue> issues;
    if (!scene::expand_prefabs(doc, load, expanded, issues, prefabs)) { error = issues.empty() ? std::string("its prefabs do not expand") : issues.front().text(); return false; }

    // the group alone at the origin, once as it is and once as the meshes its last height shows
    const scene::Entity* stands = expanded.find(on.groups.front().entity);
    if (stands == nullptr) { error = "the LOD group is not in the expanded tree"; return false; }
    Value group_json = expanded.entity_json(stands->id);
    scene::Document as_impostor, as_meshes;
    scene::LocalId group_id, meshes_id;
    if (!read_tree(group_json, as_impostor, group_id, error) || !read_tree(group_json, as_meshes, meshes_id, error)) return false;
    for (scene::Document* d : {&as_impostor, &as_meshes}) for (const char* type : {"Transform", "AffineTransform", "Enabled"}) d->find(d->roots().front())->components.erase(type);
    const DocumentLodMembers members(as_impostor);
    ImpostorRequest request;
    if (!read_group_impostor(as_impostor, members, *as_impostor.find(group_id), request, error)) return false;
    LodGroup group;
    std::vector<schema::Issue> read_issues;
    if (!schema::from_json(*schema::find_type("LodGroup"), as_impostor.find(group_id)->components.at("LodGroup"), &group, read_issues, scene::scene_ref_codec())) { error = "its LodGroup does not read"; return false; }
    const float height = group_impostor_height(group, request.component.screen_fraction) * kPast;
    std::uint32_t shown = 0;
    while (shown + 1 < group.levels.size() && group.levels[shown].screen_height > height) ++shown;
    std::set<std::uint64_t> meshes;
    for (const DocumentLodMembers::Member& m : members.of(group_id)) {
        scene::Entity* e = as_meshes.find(m.entity);
        e->components.erase("LodMember");
        if (m.level != shown) { e->components.erase("MeshRenderer"); continue; }
        MeshRenderer mr;
        if (const auto it = e->components.find("MeshRenderer"); it != e->components.end() && schema::from_json(*schema::find_type("MeshRenderer"), it->second, &mr, read_issues, scene::scene_ref_codec()) && mr.mesh.id != 0) meshes.insert(mr.mesh.id);
    }
    for (const char* type : {"LodGroup", "Impostor"}) as_meshes.find(meshes_id)->components.erase(type);

    Renderer renderer(device);
    if (!renderer.init(error)) return false;
    RenderSettings settings;
    std::vector<std::string> said;
    const Value* profile_settings = nullptr;
    for (const scene::Profile& p : project.profiles()) if (p.name == profile) profile_settings = &p.settings;
    (void)apply_renderer_json(renderer, project_renderer_json(project.settings(), profile_settings, profile), project.folder(), settings, said);
    settings.width = settings.height = kFrame;
    renderer.configure_stencil(settings.stencil || project_uses_stencil(project.folder()));
    const float distance = group.size * std::pow(2.0f, settings.lod_bias) / (2 * height * kTanHalf);
    const std::uint32_t side = std::min(kFrame, std::max<std::uint32_t>(64, core::saturate_cast<std::uint32_t>(std::ceil(static_cast<double>(height) * std::pow(2.0, -static_cast<double>(settings.lod_bias)) * kFrame * 0.6)) * 2));
    out.picture = {};
    out.picture.width = side * 2;
    out.picture.height = side;
    out.picture.pixels.resize(std::size_t{side} * 2 * side * 4);
    Object drawn[2];
    for (int half = 0; half < 2; ++half) {
        const scene::Document& d = half == 0 ? as_meshes : as_impostor;
        if (!bind_project_assets(renderer, project, db, d, error, &settings)) return false;
        ecs::World world;
        const scene::Instantiated made = scene::instantiate(d, world);
        for (const scene::Issue& i : made.issues) said.push_back(i.text());
        light_and_camera(world, group.reference_point, distance, group.size);
        world.advance_tick();
        renderer.reset_history();
        std::vector<std::uint8_t> frame;
        for (std::uint32_t f = 0; f == 0 || f < renderer.still_frames(); ++f) if (!renderer.render_to_image(world, settings, frame, error)) return false;
        const std::size_t at = (kFrame - side) / 2;
        for (std::size_t y = 0; y < side; ++y)
            std::copy_n(frame.begin() + static_cast<std::ptrdiff_t>(((at + y) * kFrame + at) * 4), std::size_t{side} * 4, out.picture.pixels.begin() + static_cast<std::ptrdiff_t>((y * side * 2 + (half == 0 ? 0 : side)) * 4));
        drawn[half].emplace_back("triangles", Value(static_cast<std::int64_t>(renderer.stats().triangles)));
        drawn[half].emplace_back("draws", Value(static_cast<std::int64_t>(renderer.stats().draws)));
    }
    std::uint64_t bytes = 0;
    for (const std::uint64_t id : meshes) if (const GpuMesh* m = renderer.meshes().mesh(renderer.bound_mesh(id)); m != nullptr) bytes += mesh_bytes(*m);
    drawn[0].emplace_back("bytes", Value(static_cast<std::int64_t>(bytes)));
    std::vector<ProjectImpostor> baked;
    ImpostorRequest asked = request;
    asked.name = stands->name;
    if (!derive_impostors(db, std::span<const ImpostorRequest>(&asked, 1), profile, baked, error, ImpostorDerivation{.renderer = &renderer}) || baked.empty()) return false;
    drawn[1].emplace_back("bytes", Value(static_cast<std::int64_t>(assets::impostor_texture_bytes(baked.front().textures))));
    drawn[1].emplace_back("frames", Value(static_cast<std::int64_t>(baked.front().blob.settings.frames)));
    drawn[1].emplace_back("frame_size", Value(static_cast<std::int64_t>(baked.front().blob.settings.frame_size)));
    for (const std::string& i : baked.front().issues) said.push_back(i);

    Array stays, notes;
    for (const ImpostorSwitch::Stay& s : on.stays) stays.emplace_back(Value(Object{{"entity", Value(s.entity)}, {"what", Value(s.what)}}));
    for (const std::string& s : said) notes.emplace_back(s);
    out.report = Value(Object{{"entity", Value(stands->name)}, {"groups", Value(static_cast<std::int64_t>(on.groups.size()))}, {"level", Value(static_cast<std::int64_t>(request.level))},
                              {"shown", Value(static_cast<std::int64_t>(shown))}, {"levels", Value(static_cast<std::int64_t>(group.levels.size()))}, {"parts", Value(static_cast<std::int64_t>(request.parts.size()))},
                              {"screen_height", Value(static_cast<double>(height))}, {"distance_m", Value(static_cast<double>(distance))}, {"side", Value(static_cast<std::int64_t>(side))},
                              {"mesh", Value(std::move(drawn[0]))}, {"impostor", Value(std::move(drawn[1]))}, {"stays", Value(std::move(stays))}, {"issues", Value(std::move(notes))}});
    return true;
}

int cmd_impostor_preview(std::span<const std::string_view> args, core::Progress& progress) {
    static const char* const kUsage = "usage: jage impostor preview <project> <prefab|scene|tree.json> [--entity <id or name>] [--screen-fraction <0..1>] [--profile <name>] --out <png> [--report <file>] [--progress]\n";
    std::string png, report, profile, entity;
    std::optional<float> fraction;
    if (args.size() < 3) { std::printf("%s", kUsage); return 2; }
    for (std::size_t i = 3; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        if (args[i] == "--progress") continue;
        if (args[i] == "--out" && has) png = std::string(args[++i]);
        else if (args[i] == "--report" && has) report = std::string(args[++i]);
        else if (args[i] == "--profile" && has) profile = std::string(args[++i]);
        else if (args[i] == "--entity" && has) entity = std::string(args[++i]);
        else if (args[i] == "--screen-fraction" && has) {
            const std::string text(args[++i]);
            char* end = nullptr;
            const float f = std::strtof(text.c_str(), &end);
            if (end == text.c_str() || *end != '\0' || !(f >= 0 && f <= 1)) { std::printf("--screen-fraction takes a number from 0 to 1\n"); return 2; }
            fraction = f;
        } else { std::printf("unknown argument %s\n%s", std::string(args[i]).c_str(), kUsage); return 2; }
    }
    if (png.empty()) { std::printf("%s", kUsage); return 2; }
    scene::Project project;
    std::string error;
    if (!project.open(args[1], error)) { progress.print("%s\n", error.c_str()); return 1; }
    const shaders::ProjectRootScope root_scope(project.resolved_root());
    Value tree;
    if (args[2].ends_with(".json")) {
        std::string text;
        core::json::ParseError at;
        if (!platform::read_text(std::string(args[2]), text) || !core::json::parse(text, tree, at)) { progress.print("%s is no tree this command reads\n", std::string(args[2]).c_str()); return 1; }
    } else {
        std::string name(args[2]);
        if (const scene::DocumentEntry* entry = project.document_by_path(name); entry != nullptr) name = entry->name;
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (!project.load_document(name, doc, issues, error)) { progress.print("cannot load %s: %s\n", name.c_str(), error.c_str()); return 1; }
        const scene::Entity* e = entity.empty() ? (doc.is_prefab() && !doc.roots().empty() ? doc.find(doc.roots().front()) : nullptr) : doc.find(scene::LocalId::parse(entity));
        if (e == nullptr && !entity.empty()) e = doc.find_name(entity);
        if (e == nullptr) { progress.print(entity.empty() ? "%s is a scene: name its tree with --entity\n" : "%s has no such entity\n", name.c_str()); return 1; }
        tree = doc.entity_json(e->id);
    }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    assets::Database db(project.resolved_root());
    if (!db.open()) { progress.print("the project's asset database did not open\n"); return 1; }
    db.set_listing(assets::Listing::Refuse);
    if (const std::string refusal = assets::unlisted_refusal(db); !refusal.empty()) { progress.print("%s\n", refusal.c_str()); return 1; }
    db.scan();
    rhi::DeviceDesc dd;
    dd.name = "jage-impostor-preview";
    const std::unique_ptr<rhi::Device> device = rhi::create_device(dd);
    if (device == nullptr || device->capabilities().backend == rhi::Backend::Null) { progress.print("no native backend\n"); return 1; }
    ImpostorPreview preview;
    if (!draw_impostor_preview(*device, project, db, tree, fraction, profile, preview, error)) { progress.print("%s\n", error.c_str()); return 1; }
    const std::string text = core::json::write(preview.report);
    if (!platform::write_file(png, assets::encode_png(preview.picture)) || (!report.empty() && !platform::write_text(report, text + "\n"))) { progress.print("cannot write %s\n", png.c_str()); return 1; }
    progress.print("%s\n", text.c_str());
    return 0;
}

}  // namespace jage::renderer
