#include "streamed_world.hpp"
#include "collider_check.hpp"
#include "held_prefabs.hpp"

#include <algorithm>
#include <unordered_set>
#include <array>
#include <cmath>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>

#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/proxy_package.hpp"
#include "jage/streaming/package.hpp"

namespace jage::editor {
namespace {

bool read_unit(void* context, std::uint32_t unit, std::vector<std::uint8_t>& out, std::string& error) {
    StreamedWorld& m = *static_cast<StreamedWorld*>(context);
    if (!m.read_package(unit, out, error)) return false;
    // the chunk's vegetation cells with it, so that its terrain's hand-over reads no file
    if (m.cells_files.table_present && unit < m.index.chunk_count() && !m.index.is_graph(unit)) {
        const streaming::ChunkRecord& r = m.index.record(unit);
        std::vector<std::uint32_t> words;
        bool present = false;
        std::string why;
        if (vegetation::read_chunk(*m.assets->project(), m.cells_files, static_cast<std::uint32_t>(r.x), static_cast<std::uint32_t>(r.z), words, present, why)) {
            std::vector<std::uint8_t> stream = vegetation::deflate_cells(words);
            const std::lock_guard lock(m.mutex);
            m.cell_streams[unit] = std::move(stream);
        }
    }
    return true;
}
bool read_proxy(void* context, std::uint32_t unit, std::vector<std::uint8_t>& out, std::string& error) {
    const StreamedWorld& m = *static_cast<const StreamedWorld*>(context);
    if (unit >= m.proxy_paths.size() || m.proxy_paths[unit].empty()) { error = "no proxy package for unit " + std::to_string(unit); return false; }
    if (!platform::read_file(m.proxy_paths[unit], out)) { error = "cannot read " + m.proxy_paths[unit]; return false; }
    return true;
}
void proxies(void* c, std::uint32_t unit, std::vector<std::uint8_t>& package, const streaming::ProxyPackage& view) {
    StreamedWorld& m = *static_cast<StreamedWorld*>(c);
    std::vector<std::span<const std::uint8_t>> cells;
    for (std::size_t i = 1; i < view.files.size(); ++i) cells.push_back(view.files[i].bytes);
    const std::span<const std::uint8_t> index = view.files.front().bytes;
    m.assets->want_proxies(unit, "chunk:" + m.index.unit_name(unit), std::move(package), index, std::move(cells));
}
bool proxies_ready(void* c, std::uint32_t unit) { return static_cast<StreamedWorld*>(c)->assets->proxies_ready(unit); }
void hurry_proxies(void* c, std::uint32_t unit) { static_cast<StreamedWorld*>(c)->assets->finish_proxies(unit); }
void drop_proxies(void* c, std::uint32_t unit) { static_cast<StreamedWorld*>(c)->assets->drop_proxies(unit); }
void sources_drawn(void* c, std::uint32_t unit, bool drawn) { StreamedWorld& m = *static_cast<StreamedWorld*>(c); m.renderer_->set_streamed_hlod_sources("chunk:" + m.index.unit_name(unit), drawn); m.stand_ins.switched(unit, drawn); m.arrivals.switched(unit, drawn); }
void want(void* c, std::uint32_t unit, std::span<const std::uint64_t> ids) { StreamedWorld& m = *static_cast<StreamedWorld*>(c); if (unit < m.index.unit_count()) m.wanted[unit].assign(ids.begin(), ids.end()); m.assets->want(unit, ids); }
void terrain_view(void* c, std::uint32_t unit, const streaming::ClientTerrain& view) {
    StreamedWorld& m = *static_cast<StreamedWorld*>(c);
    const streaming::ChunkRecord& r = m.index.record(m.index.unit_chunk(unit));
    if (m.terrain.terrain) m.terrain.terrain->want(unit, r.x, r.z, view);
    m.grounds[unit] = {static_cast<std::int32_t>(r.x), static_cast<std::int32_t>(r.z)};
    if (!m.cells) return;
    std::vector<std::uint8_t> stream;
    {
        const std::lock_guard lock(m.mutex);
        if (auto node = m.cell_streams.extract(unit); !node.empty()) stream = std::move(node.mapped());
    }
    if (stream.empty()) m.cells->load(static_cast<std::int32_t>(r.x), static_cast<std::int32_t>(r.z));
    else m.cells->admit(static_cast<std::int32_t>(r.x), static_cast<std::int32_t>(r.z), stream);
}
void prefer(void* c, std::uint32_t unit) { static_cast<StreamedWorld*>(c)->assets->prefer(unit); }
bool ready(void* c, std::uint32_t unit) { const StreamedWorld& m = *static_cast<StreamedWorld*>(c); return m.assets->ready(unit) && (!m.terrain.terrain || m.terrain.terrain->ready(unit)); }
void hurry(void* c, std::uint32_t unit) { StreamedWorld& m = *static_cast<StreamedWorld*>(c); m.assets->finish(unit); if (m.terrain.terrain) m.terrain.terrain->finish(unit); }
void renew(void* c, std::uint32_t unit) {
    StreamedWorld& m = *static_cast<StreamedWorld*>(c);
    m.assets->release(unit);
    if (m.terrain.terrain) m.terrain.terrain->renew(unit);
}
void release(void* c, std::uint32_t unit) {
    StreamedWorld& m = *static_cast<StreamedWorld*>(c);
    if (unit >= m.index.unit_count()) {
        m.assets->release(unit);
        if (m.terrain.terrain) m.terrain.terrain->drop_renewed(unit - m.index.unit_count());
        return;
    }
    m.wanted.erase(unit);
    m.assets->release(unit);
    if (m.terrain.terrain) m.terrain.terrain->release(unit);
    const auto it = m.grounds.find(unit);
    if (it == m.grounds.end()) return;
    if (m.cells) m.cells->evict(it->second.first, it->second.second);
    m.grounds.erase(it);
}

// The document's entity whose stable id is `stable`, invalid when none.
scene::LocalId by_stable(const scene::Document& doc, std::uint64_t stable) {
    for (const scene::LocalId id : doc.all()) if (doc.find(id)->stable == stable) return id;
    return {};
}

// The subtree payload with the ids `fresh` maps rewritten, in its "id" fields and its references.
void rewrite_ids(core::json::Value& v, const std::map<scene::LocalId, scene::LocalId>& fresh) {
    if (v.type() != core::json::Type::Object) return;
    const auto remap = [&](core::json::Value& cell) { if (const auto it = fresh.find(scene::LocalId::parse(cell.as_string())); it != fresh.end()) cell = core::json::Value(it->second.str()); };
    for (auto& [k, x] : v.as_object()) {
        if (k == "id" && x.type() == core::json::Type::String) {
            remap(x);
        } else if (k == "components" && x.type() == core::json::Type::Object) {
            for (auto& [type, value] : x.as_object()) if (const schema::Type* st = schema::find_type(type)) streaming::each_ref(*st, value, remap);
        } else if (k == "prefab" && x.type() == core::json::Type::Object) {
            if (core::json::Value* ovs = x.find("overrides"); ovs != nullptr && ovs->type() == core::json::Type::Object)
                for (auto& [path, value] : ovs->as_object()) {
                    scene::Override ov{path, value};
                    streaming::each_override_ref(ov, remap);
                    value = std::move(ov.value);
                }
        } else if (k == "children" && x.type() == core::json::Type::Array) {
            for (core::json::Value& c : x.as_array()) rewrite_ids(c, fresh);
        }
    }
}

void collect_ids(const core::json::Value& v, std::vector<scene::LocalId>& out) {
    if (const core::json::Value* id = v.find("id"); id != nullptr && id->type() == core::json::Type::String) out.push_back(scene::LocalId::parse(id->as_string()));
    if (const core::json::Value* c = v.find("children"); c != nullptr && c->type() == core::json::Type::Array) for (const core::json::Value& x : c->as_array()) collect_ids(x, out);
}

// The objects a command makes, not those it destroys and creates again, in either order.
void made_ids(const scene::Command& c, std::set<scene::LocalId>& out, std::set<scene::LocalId>& destroyed) {
    if (c.type == scene::CommandType::Batch) for (const scene::Command& x : c.batch) made_ids(x, out, destroyed);
    if (c.type == scene::CommandType::DestroyEntity) { out.erase(c.target); destroyed.insert(c.target); }
    if (c.type != scene::CommandType::CreateEntity && c.type != scene::CommandType::InstantiatePrefab) return;
    std::vector<scene::LocalId> ids{c.target};
    collect_ids(c.payload, ids);
    for (const scene::LocalId id : ids) if (!destroyed.contains(id)) out.insert(id);
}

void add_root(const scene::Document& doc, scene::LocalId id, std::vector<scene::LocalId>& out) {
    if (doc.find(id) == nullptr) return;
    scene::LocalId root = id;
    while (doc.find(root)->parent.valid()) root = doc.find(root)->parent;
    if (std::find(out.begin(), out.end(), root) == out.end()) out.push_back(root);
}

// a command that can change where a root stands: its Transform or WorldPosition, an override of them, a reparent, a prefab
void moved_roots(const scene::Document& doc, const scene::Command& c, std::vector<scene::LocalId>& out) {
    if (c.type == scene::CommandType::Batch) { for (const scene::Command& x : c.batch) moved_roots(doc, x, out); return; }
    if (c.type == scene::CommandType::CreateEntity) {
        const core::json::Value* id = c.target.valid() ? nullptr : c.payload.find("id");
        add_root(doc, id != nullptr ? scene::LocalId::parse(id->as_string()) : c.target, out);
        return;
    }
    const auto placing = [](std::string_view n) { return n == "Transform" || n == "WorldPosition" || n.starts_with("Transform/") || n.starts_with("WorldPosition/") || n.find("/Transform/") != std::string_view::npos || n.find("/WorldPosition/") != std::string_view::npos; };
    const bool moves = ((c.type == scene::CommandType::SetComponent || c.type == scene::CommandType::RemoveComponent || c.type == scene::CommandType::SetProperty ||
                         c.type == scene::CommandType::SetOverride || c.type == scene::CommandType::ClearOverride) && placing(c.name)) ||
                       c.type == scene::CommandType::Reparent || c.type == scene::CommandType::InstantiatePrefab;
    if (!moves || doc.find(c.target) == nullptr) return;
    scene::LocalId root = c.target;
    while (doc.find(root)->parent.valid()) root = doc.find(root)->parent;
    if (std::find(out.begin(), out.end(), root) == out.end()) out.push_back(root);
}

}  // namespace

std::map<scene::LocalId, scene::LocalId> fresh_subtree_ids(const scene::Document& target, const core::json::Value& payload) {
    std::vector<scene::LocalId> ids;
    collect_ids(payload, ids);
    std::map<scene::LocalId, scene::LocalId> fresh;
    scene::LocalId next = target.next_id();
    for (const scene::LocalId id : ids) {
        if (target.find(id) == nullptr && !target.unread_object(id, id == ids.front())) continue;
        while (target.find(next) != nullptr || std::find(ids.begin(), ids.end(), next) != ids.end()) next = target.free_id(next);
        fresh[id] = next;
        next = target.free_id(next);
    }
    return fresh;
}

void each_reference(const scene::Entity& e, const std::function<void(const std::string&)>& fn) {
    for (const auto& [type, value] : e.components) {
        const schema::Type* st = schema::find_type(type);
        if (st == nullptr) continue;
        core::json::Value copy = value;
        streaming::each_ref(*st, copy, [&](core::json::Value& cell) { fn(cell.as_string()); });
    }
    if (e.prefab != nullptr)
        for (const scene::Override& ov : e.prefab->overrides) {
            scene::Override copy = ov;
            streaming::each_override_ref(copy, [&](core::json::Value& cell) { fn(cell.as_string()); });
        }
}

void collect_subtree_ids(const core::json::Value& payload, std::vector<scene::LocalId>& out) { collect_ids(payload, out); }
void rewrite_subtree_ids(core::json::Value& payload, const std::map<scene::LocalId, scene::LocalId>& fresh) { rewrite_ids(payload, fresh); }

bool world_start_view(const scene::Document& world, Camera& view) {
    const scene::Entity* at = nullptr;
    int rank = 0;
    for (const scene::LocalId id : world.roots()) {
        const scene::Entity* e = world.find(id);
        if (!e->components.contains("Transform")) continue;
        const auto cam = e->components.find("Camera");
        const core::json::Value* main = cam != e->components.end() ? cam->second.find("main") : nullptr;
        const int r = e->components.contains("StreamingSource") ? 3 : main != nullptr && main->type() == core::json::Type::Bool && main->as_bool() ? 2 : cam != e->components.end() ? 1 : 0;
        if (r > rank) { rank = r; at = e; }
    }
    if (at == nullptr) return false;
    const core::json::Value& t = at->components.at("Transform");
    const auto numbers = [&](const char* key, std::size_t n, std::array<float, 4>& out) {
        const core::json::Value* v = t.find(key);
        if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != n) return false;
        for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = static_cast<float>(v->as_array()[i].as_double()); }
        return true;
    };
    std::array<float, 4> p{}, q{0, 0, 0, 1};
    if (!numbers("position", 3, p)) return false;
    (void)numbers("rotation", 4, q);
    view.x = p[0]; view.y = p[1]; view.z = p[2];
    // its view direction, the rotated -z
    const float fx = -2 * (q[0] * q[2] + q[3] * q[1]), fy = -2 * (q[1] * q[2] - q[3] * q[0]), fz = -(1 - 2 * (q[0] * q[0] + q[1] * q[1]));
    view.yaw = std::atan2(fx, -fz);
    view.pitch = std::asin(std::clamp(fy, -1.0f, 1.0f));
    return true;
}

StreamedWorld::~StreamedWorld() = default;
struct StreamedWorld::SpillJob {
    std::uint32_t unit = 0;
    std::uint64_t writes = 0;  // package_writes_ of the unit when its bytes were copied
    std::string path;
    std::vector<std::uint8_t> bytes;
    bool ok = false;
    jobs::Counter done;
};
StreamedWorld::Spill::~Spill() {
    if (job != nullptr) jobs::wait(job->done);
    if (!dir.empty()) (void)platform::remove_directory(dir);
}

std::string StreamedWorld::package_file(std::uint32_t unit) const {
    const std::lock_guard lock(mutex);
    if (const auto it = spilled.find(unit); it != spilled.end()) return it->second;
    return unit < paths.size() ? paths[unit] : std::string();
}

bool StreamedWorld::read_package(std::uint32_t unit, std::vector<std::uint8_t>& out, std::string& error) const {
    std::string path;
    {
        const std::lock_guard lock(mutex);
        if (const auto it = rebaked.find(unit); it != rebaked.end()) { out = it->second; return true; }
        if (const auto it = spilled.find(unit); it != spilled.end()) path = it->second;
        else if (unit < paths.size()) path = paths[unit];
    }
    if (path.empty()) { error = "no package for unit " + std::to_string(unit); return false; }
    if (pending != nullptr && !pending->ensure(unit, error)) return false;
    if (!platform::read_file(path, out)) { error = "cannot read " + path; return false; }
    return true;
}

std::uint64_t StreamedWorld::rebaked_bytes() const {
    std::uint64_t bytes = 0;
    for (const auto& [unit, cache] : statics) bytes += cache.bytes.size() + cache.terrain.size();
    const std::lock_guard lock(mutex);
    for (const auto& [unit, package] : rebaked) bytes += package.size();
    return bytes;
}

std::uint64_t StreamedWorld::statics_baked() const {
    std::uint64_t n = statics_baked_gone_;
    for (const auto& [unit, cache] : statics) n += cache.baked;
    return n;
}

std::uint64_t StreamedWorld::statics_reused() const {
    std::uint64_t n = statics_reused_gone_;
    for (const auto& [unit, cache] : statics) n += cache.reused;
    return n;
}

void StreamedWorld::release_idle() {
    if (picked_.empty() && rebaked.empty() && spill.job == nullptr) return;
    const std::uint64_t moved = residency.counters().transitions, version = s.version();
    constexpr std::uint64_t kLookAgainTicks = 120;
    if (moved == idle_transitions_ && version == idle_version_ && rebakes == idle_rebakes_ && tick - idle_tick_ < kLookAgainTicks) return;
    JAGE_PROFILE_ZONE("editor.world.release-idle", "editor");
    bool again = false;
    const auto busy = [&](std::uint32_t unit) { return behind.contains(unit) || bake_running(unit) || bake_again_.contains(unit) || ground.building.contains(unit); };
    for (auto it = picked_.begin(); it != picked_.end();) {
        const std::uint32_t unit = *it;
        const std::string document = unit_document(unit);
        const OpenDocument* d = s.document(document);
        if (d == nullptr) { it = picked_.erase(it); continue; }
        ++it;
        if (residency.state(unit) != streaming::ChunkState::Unloaded) continue;
        const auto at = shown.find(document);
        if (busy(unit) || (at != shown.end() && at->second != d->revision)) { again = true; continue; }
        if (!s.close_idle_chunk(document)) continue;
        shown.erase(document);
        picked_.erase(unit);
        ++documents_closed;
    }
    const auto left = [&](std::uint32_t unit, const std::string& path) {
        {
            const std::lock_guard lock(mutex);
            spilled[unit] = path;
            rebaked.erase(unit);
        }
        if (const auto c = statics.find(unit); c != statics.end() && !bake_running(unit)) {
            statics_baked_gone_ += c->second.baked;
            statics_reused_gone_ += c->second.reused;
            statics.erase(c);
        }
        spill_failed.erase(unit);
        ++spills;
    };
    const auto failed_now = [&](std::uint32_t unit) { spill_failed[unit] = tick; ++spill_failures; };
    // the written one leaves memory, unless a newer package took its place meanwhile
    if (spill.job != nullptr && spill.job->done.done()) {
        const std::shared_ptr<SpillJob> written = std::move(spill.job);
        spill.job.reset();
        if (!written->ok) failed_now(written->unit);
        else if (package_writes_[written->unit] == written->writes) left(written->unit, written->path);
    }
    // the main thread alone writes `rebaked`: its reads here need no lock
    std::vector<std::uint32_t> leaving;
    for (const auto& [unit, package] : rebaked) {
        if (residency.state(unit) != streaming::ChunkState::Unloaded) continue;
        if (busy(unit)) { again = true; continue; }
        const OpenDocument* d = s.document(unit_document(unit));
        if (d != nullptr && d->dirty) continue;
        // a write that failed (a full disk) is not tried at every frame
        if (const auto f = spill_failed.find(unit); f != spill_failed.end() && tick - f->second < kLookAgainTicks) continue;
        leaving.push_back(unit);
    }
    for (const std::uint32_t unit : leaving) {
        if (spill.job != nullptr) break;  // one write at a time: the rest follow at the next frames
        if (spill.dir.empty()) {
            static std::atomic<std::uint32_t> worlds{0};
            std::string dir = platform::join(platform::process_temp_directory(), "world-packages-" + std::to_string(++worlds));
            if (!platform::create_directories(dir)) { for (const std::uint32_t u : leaving) failed_now(u); break; }
            spill.dir = std::move(dir);
        }
        const std::vector<std::uint8_t>& package = rebaked.find(unit)->second;
        const std::string path = platform::join(spill.dir, std::to_string(unit) + ".jagechunk");
        // without a window the command waits anyway: written here; a failed write leaves it in memory
        if (!s.open_world_in_background || !jobs::started()) { if (platform::write_file(path, package)) left(unit, path); else failed_now(unit); continue; }
        auto job = std::make_shared<SpillJob>();
        job->unit = unit;
        job->writes = package_writes_[unit];
        job->path = path;
        job->bytes = package;
        spill.job = job;
        jobs::run(jobs::JobDesc{.name = "editor.world.spill", .subsystem = "editor", .fn = [job] { job->ok = platform::write_file(job->path, job->bytes); }, .signal = &job->done, .top_level = true, .background = true});
    }
    if (spill.job != nullptr) again = true;
    idle_tick_ = tick;
    // a bake or a build still runs for one: looked at again at the next frame
    idle_transitions_ = again ? ~std::uint64_t{0} : moved;
    idle_version_ = s.version();
    idle_rebakes_ = rebakes;
}

void StreamedWorld::close() {
    gone_->store(true, std::memory_order_release);
    if (pending != nullptr) {
        pending->stop();
        s.note_closing_pack(pending);
    }
    work.reset();
    close_components();
    if (cells != nullptr) cells_db = std::move(cells->db);
    cells.reset();
    if (terrain.terrain) terrain.terrain->close();
    residency.close();
    if (assets) assets->close();
}

bool StreamedWorld::closed() const { return components_closed() && residency.closed() && (pending == nullptr || pending->closed()) && (!assets || assets->closed()) && (!terrain.terrain || terrain.terrain->closed()) && ground.closed() && clouds_land.closed() && (spill.job == nullptr || spill.job->done.done()); }

void StreamedWorld::take_databases(std::vector<std::shared_ptr<const void>>& out) {
    if (assets != nullptr) out.push_back(assets->take_databases());
    if (cells_db != nullptr) out.push_back(std::shared_ptr<const assets::Database>(std::move(cells_db)));
    if (prepared_ == nullptr) return;
    out.push_back(std::make_shared<renderer::StreamedAssets::Databases>(std::move(prepared_->databases)));
#if JAGE_PLAYER_TERRAIN
    if (prepared_->cells_db != nullptr) out.push_back(std::shared_ptr<const assets::Database>(std::move(prepared_->cells_db)));
    if (prepared_->terrain.surface != nullptr) out.push_back(std::shared_ptr<const assets::Database>(std::move(prepared_->terrain.surface)));
#endif
}

// What the pack's bakes left out, told by them.
void StreamedWorld::take_left_out(std::span<const streaming::LeftOut> left_out) {
    for (const streaming::LeftOut& l : left_out) {
        const std::uint32_t unit = index.find_unit(l.chunk);
        if (unit == streaming::kNoChunk) continue;
        statics[unit].said.insert(l.text());
        if (l.waits) colliders_wait_.insert(unit);
    }
}

bool StreamedWorld::start(player::PreparedWorld&& prepared, ecs::World& world, renderer::Renderer& renderer, const StreamedWorldOptions& o, std::string& error) {
    JAGE_PROFILE_ZONE("editor.world.open", "editor");
    project = s.project();
    if (project == nullptr) { error = "no project"; return false; }
    name = prepared.world;
    options = o;
    const bool window = s.open_world_in_background;
    if (window) work = std::make_unique<core::Work>("Open " + name, true);
    pack_seconds = prepared.pack.seconds;
    packed_baked = prepared.pack.baked;
    packed_reused = prepared.pack.reused;
    pending = std::move(prepared.pack.pending);
    index = std::move(*prepared.index);
    s.take_world_names(std::move(prepared.pack.names));
    if (WorldEditing* e = s.world_editing(); e != nullptr && e->world == name && e->read_only != prepared.pack.newer) {
        e->read_only = prepared.pack.newer;
        if (!e->read_only.empty()) s.log(core::Severity::Warning, "editor", e->read_only + ". The world is open read only and shows its other chunks.");
    }
    if (index.has_flipped()) renderer.add_census_flipped_materials(renderer::world_index_flipped_materials(index));
    renderer.set_occlusion_graph(world, renderer::world_index_occlusion_graph(index));
    paths = std::move(prepared.paths);
    proxy_paths = std::move(prepared.proxy_paths);
    collider_meshes = std::move(prepared.pack.collider_meshes);
    mesh_digests = std::move(prepared.pack.mesh_digests);
    collider_meshes.resize(index.unit_count());
    mesh_digests.resize(index.unit_count());
    take_left_out(prepared.pack.left_out);
    const bool any_proxy = std::any_of(proxy_paths.begin(), proxy_paths.end(), [](const std::string& p) { return !p.empty(); });
    renderer_ = &renderer;
    profile = streaming::ResidencyProfile::client();
    // a command without a window answers with the finished world: it waits for a due chunk as a server does
    if (!window) profile.late = streaming::LatePolicy::Wait;
    // no prediction in the editor: the lead only covers the read and the binding, in frames
    profile.lead_ticks = o.lead_frames;
    if (o.proxy_radius >= 0) profile.proxy_radius = o.proxy_radius;
    if (!any_proxy) profile.proxy_radius = 0;
    proxy_radius = profile.proxy_radius;
    profile.commits_per_tick = std::max<std::uint32_t>(1, o.commits_per_frame);
    if (o.memory_budget != 0) profile.memory_budget = o.memory_budget;
    streaming::link_streaming_components();
    if (!place_always(world, error)) return false;
    types_seen = s.component_types();
    source = world.create<scene::Transform, scene::LocalToWorld, streaming::StreamingSource>();
    streaming::StreamingSource* src = world.get<streaming::StreamingSource>(source);
    src->activate_radius = o.activate_radius;
    src->load_radius = std::max(o.activate_radius, o.load_radius);
    // a camera on a chunk's edge neither loads nor unloads it at each frame; without a window a command answers with the finished world
    src->linger_s = window ? 0.5f : 0.0f;
    assets = std::make_unique<renderer::StreamedAssets>(renderer, *project);
    scene_view(s).watch_models(*assets);
    assets->set_follows_scenes(true);
    if (!assets->start(std::move(prepared.databases), error)) return false;
    grid = streaming::index_grid(index);
    if (const OpenDocument* d = s.document(name); d != nullptr) {
        terrain_block = d->doc->terrain();
        material_revision = d->terrain_changes->material_revision;
    }
#if JAGE_PLAYER_TERRAIN
    cells_files = prepared.cells;
#endif
    streaming::ChunkAssets ca;
    ca.want = &want;
    ca.ready = &ready;
    ca.hurry = &hurry;
    ca.prefer = &prefer;
    ca.release = &release;
    ca.renew = &renew;
    ca.proxies = &proxies;
    ca.proxies_ready = &proxies_ready;
    ca.hurry_proxies = &hurry_proxies;
    ca.drop_proxies = &drop_proxies;
    ca.sources_drawn = &sources_drawn;
    ca.terrain = &terrain_view;
    ca.context = this;
    residency.set_chunk_assets(ca);
    stand_ins.start(renderer, index);
    arrivals.start(index);
    streaming::PackageReader reader;
    reader.read = &read_unit;
    reader.read_proxy = &read_proxy;
    reader.context = this;
    if (!residency.attach(world, index, reader, profile, error)) return false;
    // what the files held as they were read: an edit saved since is not in the packages
    for (const auto& [document, seen] : prepared.document_marks) if (s.in_edited_world(document) && s.document(document) != nullptr) shown[document] = seen;
    assets_seen = prepared.index_mark;
    prefabs_seen = prefabs_at_start = prepared.prefab_mark;
#if JAGE_PLAYER_TERRAIN
    if (prepared.terrain.clouds_land) {
        weather::set_cloud_ground(world, std::move(prepared.terrain.clouds_land));
        clouds_land.start(std::move(prepared.terrain.land));
    }
#endif
    prepared_ = std::make_unique<player::PreparedWorld>(std::move(prepared));
#if JAGE_PLAYER_TERRAIN
    if (window) player::stage_world_terrain(*renderer_, *project, {}, prepared_->terrain, std::max(options.activate_radius, options.load_radius), profile.margin);
#endif
    if (!window) while (opening()) open_step();
    if (!failed.empty()) { error = failed; return false; }
    return true;
}

// One part a frame: the terrain's GPU objects, then the cells', then the far tiles, a few at a time.
void StreamedWorld::open_step() {
    JAGE_PROFILE_ZONE("editor.world.open.step", "editor");
#if JAGE_PLAYER_TERRAIN  // the server profile, whose editor the Python package holds, draws none
    constexpr std::size_t kFarTilesPerFrame = 4;
    player::PreparedWorld& p = *prepared_;
    if (s.open_world_in_background && !renderer_->device().takes_work()) return;
    std::string error;
    if (p.terrain.present && !terrain.terrain) {
        if (s.open_world_in_background && !player::step_world_terrain(*renderer_, p.terrain)) return;  // a job lays its layers out, its textures come one a frame
        if (!player::start_world_terrain(*renderer_, *project, {}, std::move(p.terrain), std::max(options.activate_radius, options.load_radius), profile.margin, terrain, error)) {
            failed = error;
            prepared_.reset();
        }
        return;
    }
    if (terrain.terrain && p.cells_error.empty() && p.cells.table_present && p.cells.quads != 0 && !cells) {
        cells = CellsView::open(*project, std::move(p.cells), std::move(p.cells_db), p.cells_table, *renderer_, terrain.terrain->near_terrain(), p.cells_error);
        p.cells.table_present = false;
        return;
    }
    if (!p.cells_error.empty()) s.log(core::Severity::Warning, "editor", "world " + name + " draws no vegetation cells: " + std::exchange(p.cells_error, {}));
    if (terrain.terrain && terrain.terrain->far_pending() != 0) {
        if (!terrain.terrain->add_far(kFarTilesPerFrame, error)) { failed = error; prepared_.reset(); }
        ++revision;
        return;
    }
#endif
    prepared_.reset();
}

// The open's row in the status bar: the chunks around the camera that are in, and what the rest waits for.
void StreamedWorld::show_progress() {
    if (work == nullptr) return;
    if (settled()) { work.reset(); return; }
    const streaming::ResidencyCounters& c = residency.counters();
    const renderer::StreamedAssetCounters a = assets->counters();
    std::uint64_t asked = 0;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) asked += residency.state(u) != streaming::ChunkState::Unloaded ? 1u : 0u;
    std::string step = opening() ? "Terrain and vegetation" : "Loading chunks";
    if (a.derivations_running != 0) step += ", " + std::to_string(a.derivations_running) + " imports running";
    if (a.in_flight != 0) step += ", " + std::to_string(a.in_flight) + " assets left";
    work->step(step, c.activated + c.loaded + c.failed, asked);
}

struct StreamedWorld::CellsBake {
    std::string folder, world, error;
    vegetation::WorldCells cells;
    std::unique_ptr<assets::Database> db;
    vegetation::PreparedTable table;
    bool levels_beside = false;
    jobs::Counter done;

    void run() {
        const schema::ReadScope scope("editor");
        scene::Project own;
        if (!own.open(folder, error) || !vegetation::open_world(own, world, cells, error)) { cells.table_present = false; return; }
        if (!cells.table_present) return;
        db = std::make_unique<assets::Database>(own.resolved_root());
        if (!db->open()) { error = "the project's asset database does not open"; return; }
        db->ensure_indexed();
        (void)vegetation::prepare_project_table(*db, cells.table, table, error, levels_beside);
    }
};

void StreamedWorld::open_cells() {
    if (!terrain.terrain || project == nullptr || renderer_ == nullptr) { cells.reset(); return; }
    if (cells_bake_ != nullptr) { cells_again_ = true; return; }
    cells_bake_ = std::make_shared<CellsBake>();
    cells_bake_->folder = std::string(project->folder());
    cells_bake_->world = name;
    cells_bake_->levels_beside = renderer_->levels_beside();
    if (!s.open_world_in_background) { cells_bake_->run(); take_cells(); return; }
    jobs::run(jobs::JobDesc{.name = "editor.cells-table", .subsystem = "editor", .fn = [bake = cells_bake_, gone = gone_] { if (!gone->load(std::memory_order_acquire)) bake->run(); }, .signal = &cells_bake_->done, .top_level = true, .background = true});
}

void StreamedWorld::take_cells() {
    if (cells_bake_ == nullptr || !cells_bake_->done.done()) return;
    const std::shared_ptr<CellsBake> b = std::exchange(cells_bake_, nullptr);
    if (std::exchange(cells_again_, false)) { open_cells(); return; }
    cells.reset();
    std::string error = b->error;
    if (error.empty() && b->cells.table_present && b->cells.quads != 0)
        cells = CellsView::open(*project, std::move(b->cells), std::move(b->db), b->table, *renderer_, terrain.terrain->near_terrain(), error);
    if (!error.empty()) s.log(core::Severity::Warning, "editor", "world " + name + " draws no vegetation cells: " + error);
    if (cells) for (const auto& [unit, chunk] : grounds) cells->load(chunk.first, chunk.second);
    ++revision;
}

// The world document's objects, prefabs expanded, in the view's world; each drawn entity maps back to the document's entity.
bool StreamedWorld::place_always(ecs::World& world, std::string& error) {
    for (const ecs::Entity e : always) if (world.alive(e)) world.destroy(e);
    always.clear();
    environment = {};
    always_owner.clear();
    stand_ins.placed();
    OpenDocument* d = s.document(name);
    if (d == nullptr) { error = "the world document " + name + " is not open"; return false; }
    const PrefabsNow prefabs(s);
    scene::Document expanded;
    std::vector<scene::Issue> issues;
    (void)scene::expand_prefabs(*d->doc, prefabs.load, expanded, issues, prefabs.cache);
    const scene::Instantiated inst = scene::instantiate(expanded, world);
    always = inst.order;
    for (std::size_t i = inst.entities.size(); i < inst.order.size(); ++i)
        if (inst.names[i] == "Environment") environment = inst.order[i];
    for (const auto& [id, e] : inst.entities) {
        scene::LocalId owner = id;
        while (owner.valid() && d->doc->find(owner) == nullptr) { const scene::Entity* x = expanded.find(owner); owner = x != nullptr ? x->parent : scene::LocalId{}; }
        always_owner[e.id()] = owner;
    }
    return true;
}

std::string StreamedWorld::unit_document(std::uint32_t unit) const { return name + "/" + index.unit_name(unit); }

std::uint32_t StreamedWorld::document_unit(std::string_view document) const {
    if (document.size() <= name.size() + 1 || !document.starts_with(name) || document[name.size()] != '/') return streaming::kNoChunk;
    std::string_view key = document.substr(name.size() + 1);
    std::uint32_t layer = 0;
    if (const std::size_t at = key.find('@'); at != std::string_view::npos) {
        const auto& layers = index.layer_names();
        const auto it = std::find(layers.begin(), layers.end(), key.substr(at + 1));
        if (it == layers.end()) return streaming::kNoChunk;
        layer = static_cast<std::uint32_t>(it - layers.begin());
        key = key.substr(0, at);
    }
    const std::uint32_t chunk = index.find(key);
    if (chunk == streaming::kNoChunk || chunk >= index.chunk_count() || layer >= index.unit_layers()) return streaming::kNoChunk;
    return layer * index.chunk_count() + chunk;
}

namespace {
void collect_doc_prefabs(const scene::Document& doc, const scene::PrefabLoader& loader, std::set<std::string>& out, std::set<std::string>& visited) {
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr || e->prefab == nullptr || e->prefab->path.empty()) continue;
        out.insert(e->prefab->path);
        if (!visited.insert(e->prefab->path).second) continue;
        if (const scene::Document* nested = loader(e->prefab->path)) collect_doc_prefabs(*nested, loader, out, visited);
    }
}

bool deps_stale_since(const std::set<std::string>& deps, const Session& s, std::uint64_t since_rev) {
    if (deps.empty()) return false;
    if (s.prefab_global_revision() > since_rev) return true;
    const auto& revs = s.prefab_path_revisions();
    for (const std::string& p : deps) {
        if (const auto it = revs.find(p); it != revs.end() && it->second > since_rev) return true;
    }
    return false;
}

bool document_prefabs_stale(const scene::Document& doc, const scene::PrefabLoader& loader, const Session& s,
                            std::uint64_t since_rev, std::set<std::string>* deps_out = nullptr) {
    std::set<std::string> deps, visited;
    collect_doc_prefabs(doc, loader, deps, visited);
    const bool hit = deps_stale_since(deps, s, since_rev);
    if (deps_out != nullptr) *deps_out = std::move(deps);
    return hit;
}

// A raw-text check: a chunk without a prefab instance is not parsed, one with a file nobody could read is.
bool folder_may_have_prefab(const std::string& dir) {
    std::vector<platform::FileInfo> objs;
    if (!platform::list_if_there(dir + "/objects", objs)) return true;
    for (const platform::FileInfo& fi : objs) {
        if (fi.directory) continue;
        std::string text;
        if (!platform::read_text(dir + "/objects/" + fi.name, text) || text.find("\"prefab\"") != std::string::npos) return true;
    }
    return false;
}
}  // namespace

bool StreamedWorld::rebake_chunk(std::uint32_t unit, std::string& error) {
    const std::string document = unit_document(unit);
    if (const OpenDocument* d = s.document(document); d != nullptr) return rebake(*d->doc, document, unit, error);
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!project->load_document(document, doc, issues, error)) return false;
    return rebake(doc, document, unit, error);
}

bool StreamedWorld::rebake(const scene::Document& doc, const std::string& document, std::uint32_t unit, std::string& error) {
    return rebake_doc(document, doc, unit, error);
}

bool StreamedWorld::rebake_doc(std::string_view doc_name, const scene::Document& doc, std::uint32_t unit, std::string& error) {
    JAGE_PROFILE_ZONE("editor.world.rebake", "editor");
    streaming::ChunkSlot slot = streaming::chunk_slot(index, index.unit_chunk(unit));
    slot.chunk = unit;
    if (terrain_block.set && unit < index.chunk_count() && !index.is_graph(unit)) { slot.grid = &grid; slot.terrain = &terrain_block; }
    std::vector<std::uint8_t> bytes;
    streaming::ClientStats stats;
    std::vector<scene::Issue> issues;
    std::string dir, why;
    if (!project->scene_path(doc_name, "", dir, why)) { error = std::string(doc_name) + " does not bake: " + why; return false; }
    const PrefabsNow prefabs(s);
    if (!streaming::bake_client_document(*project, doc, dir, slot, bytes, stats, issues, &statics[unit], &prefabs.load)) {
        error = std::string(doc_name) + " does not bake" + (issues.empty() ? std::string() : ": " + issues.front().text());
        return false;
    }
    if (renderer_ != nullptr) {
        const std::vector<std::string> flipped = renderer::collect_document_flipped_materials(*project, doc, &prefabs.load);
        if (!flipped.empty()) renderer_->add_census_flipped_materials(flipped);
    }
    keep_package(unit, std::move(bytes));
    keep_meshes(unit, stats.left_out);
    behind.erase(unit);
    ++rebakes;
    return true;
}

bool StreamedWorld::terrain_material_changed() const {
    const OpenDocument* d = s.document(name);
    return d && d->terrain_changes->material_revision != material_revision;
}

void StreamedWorld::keep_package(std::uint32_t unit, std::vector<std::uint8_t> bytes) {
    ++package_writes_[unit];
    components_changed(unit);
    const std::lock_guard lock(mutex);
    rebaked[unit] = std::move(bytes);
    spilled.erase(unit);
}

void StreamedWorld::keep_meshes(std::uint32_t unit, std::span<const streaming::LeftOut> left_out) {
    collider_meshes[unit] = statics[unit].meshes;
    mesh_digests[unit] = statics[unit].mesh_digest;
    if (std::ranges::any_of(left_out, &streaming::LeftOut::waits)) colliders_wait_.insert(unit);
    else colliders_wait_.erase(unit);
}

struct StreamedWorld::BakeProject {
    scene::Project project;
    std::once_flag once;
    bool ok = false;
    std::string error;
    [[nodiscard]] scene::Project* open(const std::string& folder) {
        std::call_once(once, [&] { ok = project.open(folder, error); });
        return ok ? &project : nullptr;
    }
};

struct StreamedWorld::ClosedBake {
    std::uint32_t unit = 0;
    std::uint64_t since = 0, revision = 0, global = 0;
    std::string document, folder, dir, error;
    std::shared_ptr<BakeProject> shared;
    std::map<std::string, std::uint64_t, std::less<>> path_revisions;
    std::optional<scene::Document> open;  // an open document as it was edited: baked itself, whatever its prefabs did
    std::map<std::string, std::vector<core::json::Value>, std::less<>> open_prefabs;  // unsaved ones by path, as their files would read
    bool known = false, hit = false, meshes = false, same = false;
    std::vector<std::uint8_t> before;  // for its meshes: the package in use, else the file it is in
    std::string before_file;
    std::uint64_t assets = 0;  // assets_seen then: an index since may hold what this bake did not find
    std::vector<streaming::LeftOut> left_out;
    std::set<std::string> deps;
    streaming::ChunkSlot slot;
    scene::WorldGrid grid;
    scene::WorldTerrain terrain;
    streaming::ClientStaticsCache statics;
    std::vector<std::uint8_t> bytes;
    std::vector<std::string> flipped;
    std::uint64_t writes = 0;  // package_writes_ of the unit at the start: another package since makes this one old
    jobs::Counter done;

    [[nodiscard]] bool stale() const {
        if (deps.empty()) return false;
        return global > since || std::ranges::any_of(deps, [&](const std::string& p) { const auto it = path_revisions.find(p); return it != path_revisions.end() && it->second > since; });
    }
    void run() {
        make();
        if (void (*const hook)(std::uint32_t) = bake_ends.load(); hook != nullptr) hook(unit);
    }
    void make() {
        const schema::ReadScope scope("editor");
        if (!open && !meshes && (known ? !stale() : !folder_may_have_prefab(dir))) return;
        scene::Project* opened = shared->open(folder);
        if (opened == nullptr) { error = shared->error; return; }
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (open) doc = std::move(*open);
        else if (!opened->load_folder(dir, doc, issues, error)) return;
        scene::PrefabCache cache;
        std::map<std::string, scene::Document, std::less<>> unsaved;
        for (const auto& [path, values] : open_prefabs) {
            scene::Document& d = unsaved[path];
            d.set_prefab(true);
            for (const core::json::Value& v : values) (void)d.entity_from_json(v, {}, path, issues);
        }
        const scene::PrefabLoader loader = [&](std::string_view path) -> const scene::Document* {
            const auto it = unsaved.find(path);
            return it != unsaved.end() ? &it->second : cache.get(*opened, path);
        };
        if (!open) {
            std::set<std::string> visited;
            deps.clear();
            collect_doc_prefabs(doc, loader, deps, visited);
            if (!meshes && !stale()) return;
        }
        if (slot.terrain != nullptr) { slot.grid = &grid; slot.terrain = &terrain; }
        streaming::ClientStats stats;
        issues.clear();
        if (!streaming::bake_client_document(*opened, doc, dir, slot, bytes, stats, issues, &statics, &loader)) {
            error = document + " does not bake" + (issues.empty() ? std::string() : ": " + issues.front().text());
            return;
        }
        flipped = renderer::collect_document_flipped_materials(*opened, doc, &loader);
        left_out = std::move(stats.left_out);
        same = meshes && (!before.empty() || platform::read_file(before_file, before)) && before == bytes;  // what it waits for is not there yet
        hit = true;
    }
};

struct StreamedWorld::MeshCheck {
    std::shared_ptr<BakeProject> shared;
    std::string folder;
    std::vector<std::vector<std::uint64_t>> meshes;
    std::vector<core::Sha256> digests;
    jobs::Counter done;
    void run() {
        const core::Work step("Reading the colliders' meshes");  // its end wakes a waiting editor
        if (scene::Project* opened = shared->open(folder); opened != nullptr) digests = streaming::collider_mesh_digests(*opened, meshes);
    }
};

bool StreamedWorld::bake_running(std::uint32_t unit) const {
    return std::ranges::any_of(closed_bakes_, [&](const auto& b) { return b->unit == unit; });
}

bool StreamedWorld::open_bake_running(std::uint32_t unit) const {
    return std::ranges::any_of(closed_bakes_, [&](const auto& b) { return b->open.has_value() && b->unit == unit; });
}

// In the window an open document bakes on a job too, for what it names newly is read and derived there; its rows stay until then.
bool StreamedWorld::show_document(ecs::World& world, OpenDocument& d, std::uint32_t unit, bool refresh, std::string& error) {
    if (!s.open_world_in_background) return rebake(d, unit, error) && (!refresh || residency.refresh(world, unit, tick, error));
    if (d.doc == nullptr) return false;
    if (open_bake_running(unit)) bake_again_.insert(unit);
    else return start_closed_bake(unit, prefabs_seen, d.doc.get(), false, error);
    return true;
}

bool StreamedWorld::start_closed_bake(std::uint32_t unit, std::uint64_t since, const scene::Document* open, bool meshes, std::string& error) {
    auto b = std::make_shared<ClosedBake>();
    if (open != nullptr) b->open.emplace(open->copy());
    b->unit = unit;
    b->since = since;
    b->meshes = meshes;
    b->assets = assets_seen;
    b->revision = s.prefab_revision();
    b->global = s.prefab_global_revision();
    b->path_revisions = s.prefab_path_revisions();
    b->document = unit_document(unit);
    b->folder = std::string(project->folder());
    if (std::string why; !project->scene_path(b->document, "", b->dir, why)) { error = b->document + " does not bake: " + why; return false; }
    b->writes = package_writes_[unit];
    if (const auto it = unit_prefab_deps.find(unit); it != unit_prefab_deps.end()) { b->known = true; b->deps = it->second; }
    for (const auto& d : s.documents()) {
        const scene::DocumentEntry* entry = d->dirty && d->doc != nullptr && d->doc->is_prefab() ? project->document(d->name) : nullptr;
        if (entry == nullptr) continue;
        std::vector<core::json::Value>& values = b->open_prefabs[entry->path];
        for (const scene::LocalId root : d->doc->roots()) values.push_back(d->doc->entity_json(root));
    }
    b->slot = streaming::chunk_slot(index, index.unit_chunk(unit));
    b->slot.chunk = unit;
    if (terrain_block.set && unit < index.chunk_count() && !index.is_graph(unit)) { b->grid = grid; b->terrain = terrain_block; b->slot.terrain = &b->terrain; }
    if (meshes) {
        b->before_file = package_file(unit);
        const std::lock_guard lock(mutex);
        if (const auto it = rebaked.find(unit); it != rebaked.end()) b->before = it->second;
    }
    b->statics = std::move(statics[unit]);
    if (bake_project_ == nullptr) bake_project_ = std::make_shared<BakeProject>();
    b->shared = bake_project_;
    closed_bakes_.push_back(b);
    if (!s.open_world_in_background) { b->run(); return true; }
    jobs::run(jobs::JobDesc{.name = "editor.chunk-bake", .subsystem = "editor", .fn = [b, gone = gone_] { if (!gone->load(std::memory_order_acquire)) b->run(); }, .signal = &b->done, .top_level = true, .background = true});
    return true;
}

void StreamedWorld::take_closed_bakes(ecs::World& world) {
    for (auto it = closed_bakes_.begin(); it != closed_bakes_.end();) {
        if (!(*it)->done.done()) { ++it; continue; }
        const std::shared_ptr<ClosedBake> b = *it;
        it = closed_bakes_.erase(it);
        statics[b->unit] = std::move(b->statics);
        const bool open = b->open.has_value();
        if (!open) unit_prefab_deps[b->unit] = std::move(b->deps);
        if (b->hit && b->assets != assets_seen) meshes_due_ = true;
        if (!b->error.empty()) { s.log(core::Severity::Warning, "editor", b->error); continue; }
        if (!b->hit) continue;
        // opened meanwhile: baked again from the open document, which the prefab changed too
        if (!open && s.document(b->document) != nullptr) { bake_again_.insert(b->unit); continue; }
        // a terrain stroke wrote the unit's package while this one was made: made again from the stroke's files, which a reader sees before they are on the disk
        if (package_writes_[b->unit] != b->writes) {
            if (open) bake_again_.insert(b->unit);
            else if (b->meshes) meshes_moved_.insert(b->unit);
            else pending_prefab_rebakes.emplace_front(b->unit, b->since);
            continue;
        }
        if (!b->flipped.empty()) renderer_->add_census_flipped_materials(b->flipped);
        keep_meshes(b->unit, b->left_out);
        ++rebakes;
        if (b->same && !behind.contains(b->unit)) continue;
        keep_package(b->unit, std::move(b->bytes));
        behind.erase(b->unit);
        std::string error;
        if (!residency.refresh(world, b->unit, tick, error)) s.log(core::Severity::Warning, "editor", error);
        ++revision;
    }
    for (auto it = bake_again_.begin(); it != bake_again_.end();) {
        const std::uint32_t unit = *it;
        if (open_bake_running(unit)) { ++it; continue; }
        it = bake_again_.erase(it);
        if (OpenDocument* d = s.document(unit_document(unit)); d != nullptr)
            if (std::string error; !show_document(world, *d, unit, true, error)) s.log(core::Severity::Warning, "editor", error);
    }
}

void StreamedWorld::check_collider_meshes(ecs::World& world) {
    const bool check_now = mesh_check_ == nullptr && std::exchange(meshes_due_, false);
    if (check_now) meshes_moved_.insert(colliders_wait_.begin(), colliders_wait_.end());
    if (check_now && std::ranges::any_of(collider_meshes, [](const auto& m) { return !m.empty(); })) {
        mesh_check_ = std::make_shared<MeshCheck>();
        if (bake_project_ == nullptr) bake_project_ = std::make_shared<BakeProject>();
        mesh_check_->shared = bake_project_;
        mesh_check_->folder = std::string(project->folder());
        mesh_check_->meshes = collider_meshes;
        if (!s.open_world_in_background) mesh_check_->run();
        else jobs::run(jobs::JobDesc{.name = "editor.collider-meshes", .subsystem = "editor", .fn = [c = mesh_check_, gone = gone_] { if (!gone->load(std::memory_order_acquire)) c->run(); }, .signal = &mesh_check_->done, .top_level = true, .background = true});
    }
    if (mesh_check_ != nullptr && mesh_check_->done.done()) {
        const std::shared_ptr<MeshCheck> check = std::exchange(mesh_check_, nullptr);
        for (std::uint32_t u = 0; u < check->digests.size(); ++u)
            if (check->meshes[u] == collider_meshes[u] && !(check->digests[u] == mesh_digests[u])) meshes_moved_.insert(u);
    }
    constexpr std::size_t kMostBakes = 2;
    for (auto it = meshes_moved_.begin(); it != meshes_moved_.end() && closed_bakes_.size() < kMostBakes;) {
        const std::uint32_t unit = *it;
        // one that is not in bakes when it comes; one whose bake runs, after it
        if (residency.state(unit) == streaming::ChunkState::Unloaded || bake_running(unit)) { ++it; continue; }
        it = meshes_moved_.erase(it);
        std::string error;
        OpenDocument* d = s.document(unit_document(unit));
        if (!(d != nullptr ? show_document(world, *d, unit, true, error) : start_closed_bake(unit, prefabs_seen, nullptr, true, error))) s.log(core::Severity::Warning, "editor", error);
        if (!s.open_world_in_background) take_closed_bakes(world);
    }
}

bool StreamedWorld::baking() const {
    return !closed_bakes_.empty() || !bake_again_.empty() || mesh_check_ != nullptr || meshes_due_ ||
           std::ranges::any_of(meshes_moved_, [&](std::uint32_t u) { return residency.state(u) != streaming::ChunkState::Unloaded; });
}

bool StreamedWorld::edits_waiting() const {
    if (baking() || cells_bake_ != nullptr) return true;
    if (opening() || residency.counters().swaps_pending != 0) return true;
    return std::ranges::any_of(s.documents(), [&](const auto& d) {
        if (!s.in_edited_world(d->name)) return false;
        const auto it = shown.find(d->name);
        return it == shown.end() ? d->dirty || d->revision != 0 : it->second != d->revision;
    });
}

bool StreamedWorld::write_values(ecs::World& world, OpenDocument& d, std::uint64_t since) {
    JAGE_PROFILE_ZONE("editor.world.values", "editor");
    // every revision the view lacks has to be one of values
    std::set<scene::LocalId> changed;
    bool update_environment = false;
    std::uint64_t next = since + 1;
    for (const OpenDocument::ValueEdit& e : d.value_edits) {
        if (e.revision < next) continue;
        if (e.revision != next) return false;
        update_environment |= e.environment;
        changed.insert(e.entities.begin(), e.entities.end());
        ++next;
    }
    if (next != d.revision + 1) return false;
    const bool placed = d.name == name;
    const std::uint32_t unit = placed ? streaming::kNoChunk : document_unit(d.name);
    static const std::vector<std::uint64_t> kNone;
    const auto held = wanted.find(unit);
    const std::span<const std::uint64_t> ids = held != wanted.end() ? held->second : kNone;
    constexpr std::uint64_t kDragTicks = 30;  // without a window a prefab saved since the last edit is read again
    if (s.in_window()) prefabs_.reset();
    else if (prefabs_ == nullptr || tick > prefabs_tick_ + kDragTicks) prefabs_ = std::make_unique<scene::PrefabCache>();
    prefabs_tick_ = tick;
    scene::PrefabCache& prefabs = prefabs_ != nullptr ? *prefabs_ : s.held_prefabs();
    const scene::PrefabLoader load = s.prefab_loader(prefabs);
    world.advance_tick();
    if (update_environment) {
        if (!placed || !world.alive(environment)) return false;
        auto* current = world.get<renderer::Environment>(environment);
        const auto it = d.doc->singletons().find("Environment");
        const auto* type = schema::find_type("Environment");
        if (!current || !type || it == d.doc->singletons().end()) return false;
        renderer::Environment updated{};
        std::vector<schema::Issue> issues;
        if (!schema::from_json(*type, it->second, &updated, issues, scene::scene_ref_codec())) return false;
        *current = updated;
    }
    for (const scene::LocalId id : changed) {
        scene::Document made;
        std::vector<scene::Issue> issues;
        if (!scene::expand_entity(*d.doc, id, load, made, issues, &prefabs) || !issues.empty()) return false;
        const auto stable_of = [&](scene::LocalId l) {
            const scene::Entity* e = made.find(l);
            if (e == nullptr) e = d.doc->find(l);
            return e != nullptr ? e->stable : std::uint64_t{0};
        };
        for (const scene::LocalId m : made.all()) {
            const scene::Entity& e = *made.find(m);
            if (placed) {
                const ecs::Entity at = ecs::find_stable(world, e.stable);
                if (!at.valid() || !always_owner.contains(at.id())) return false;
                const scene::ValueUpdate u = scene::update_values(world, at, e, [](const schema::Type&) { return true; }, stable_of);
                if (u == scene::ValueUpdate::Mismatch) return false;
            } else {
                const streaming::RowUpdate u = streaming::update_client_row(world, unit, e, stable_of, ids);
                if (u == streaming::RowUpdate::Rebake) return false;
                follow_components(world, unit, e, stable_of);
            }
        }
    }
    if (!placed) behind.insert(unit);
    ++value_edits;
    return true;
}

bool StreamedWorld::rebake(OpenDocument& d, std::uint32_t unit, std::string& error) {
    return d.doc != nullptr && rebake_doc(d.name, *d.doc, unit, error);
}

void StreamedWorld::frame(ecs::World& world) {
    JAGE_PROFILE_ZONE("editor.world.frame", "editor");
    show_progress();
    if (pending != nullptr) {
        const Camera& from = s.window_camera();
        pending->look_from(static_cast<double>(from.x), static_cast<double>(from.z));
        pending->start();
        take_left_out(pending->take_left_out());
    }
    clouds_land.frame(world);
    if (opening()) { open_step(); return; }
    std::string error;
    // an import changed the asset index: the streamed assets read it again before this frame's re-bakes ask for what it added
    if (s.publish_assets(assets_seen)) {
        meshes_due_ = true;
        assets->refresh_beside();
        for (std::uint32_t u = 0; u < index.unit_count(); ++u)
            if (residency.state(u) == streaming::ChunkState::Failed) { error.clear(); if (!residency.refresh(world, u, tick, error)) s.log(core::Severity::Warning, "editor", error); }
    }
    if (!assets->poll(error)) { s.log(core::Severity::Warning, "editor", error); error.clear(); }
    take_cells();
    take_closed_bakes(world);
    check_collider_meshes(world);
    bool refresh_all = false;
    // the world document's own objects are placed with the project's components
    if (std::exchange(types_seen, s.component_types()) != s.component_types()) {
        if (!place_always(world, error)) s.log(core::Severity::Warning, "editor", error);
        refresh_all = true;
        ++revision;
    }
    const std::uint64_t prefab_rev = s.prefab_revision();
    if (prefab_rev != prefabs_seen) {
        const std::uint64_t prev_seen = prefabs_seen;
        prefabs_seen = prefab_rev;
        bake_project_.reset();
        const PrefabsNow prefabs(s);
        if (const OpenDocument* wd = s.document(name); wd != nullptr && document_prefabs_stale(*wd->doc, prefabs.load, s, prev_seen)) {
            if (!place_always(world, error)) s.log(core::Severity::Warning, "editor", error);
            refresh_all = true;
            ++revision;
        }
        for (const auto& d : s.documents()) {
            if (!s.in_edited_world(d->name) || d->name == name) continue;
            const std::uint32_t unit = document_unit(d->name);
            if (unit == streaming::kNoChunk) continue;
            const auto it = unit_prefab_rev.find(unit);
            const std::uint64_t since = it != unit_prefab_rev.end() ? it->second : prev_seen;
            std::set<std::string> deps;
            const bool hit = document_prefabs_stale(*d->doc, prefabs.load, s, since, &deps);
            unit_prefab_deps[unit] = std::move(deps);
            unit_prefab_rev[unit] = prefab_rev;
            if (!hit) continue;
            shown[d->name] = d->revision;
            ++revision;
            error.clear();
            if (!show_document(world, *d, unit, true, error)) s.log(core::Severity::Warning, "editor", error);
        }
    }
    if (prefabs_seen != prefabs_at_start) {
        for (std::uint32_t u = 0; u < index.unit_count(); ++u) {
            if (residency.state(u) == streaming::ChunkState::Unloaded) continue;
            const auto it = unit_prefab_rev.find(u);
            const std::uint64_t since = it != unit_prefab_rev.end() ? it->second : prefabs_at_start;
            if (since == prefabs_seen) continue;
            if (const auto dit = unit_prefab_deps.find(u); dit != unit_prefab_deps.end() && !deps_stale_since(dit->second, s, since)) {
                unit_prefab_rev[u] = prefabs_seen;
                continue;
            }
            unit_prefab_rev[u] = prefabs_seen;
            pending_prefab_rebakes.emplace_back(u, since);
        }
        if (!pending_prefab_rebakes.empty()) {
            const PrefabsNow prefabs(s);
            constexpr std::size_t kMaxPrefabRebakesPerFrame = 2;
            std::size_t rebakes_now = 0;
            for (std::size_t left = pending_prefab_rebakes.size(); left != 0 && rebakes_now + closed_bakes_.size() < kMaxPrefabRebakesPerFrame; --left) {
                const auto [u, since] = pending_prefab_rebakes.front();
                pending_prefab_rebakes.pop_front();
                // one bake a unit at a time: a later change's never ends before an earlier one's
                if (s.document(unit_document(u)) == nullptr && bake_running(u)) { pending_prefab_rebakes.emplace_back(u, since); continue; }
                if (residency.state(u) == streaming::ChunkState::Unloaded) continue;
                const std::string doc_name = unit_document(u);
                if (OpenDocument* od = s.document(doc_name)) {
                    std::set<std::string> deps;
                    const bool hit = document_prefabs_stale(*od->doc, prefabs.load, s, since, &deps);
                    unit_prefab_deps[u] = std::move(deps);
                    if (!hit) continue;
                    error.clear();
                    if (!show_document(world, *od, u, true, error)) s.log(core::Severity::Warning, "editor", error);
                    ++revision;
                    ++rebakes_now;
                } else {
                    error.clear();
                    if (!start_closed_bake(u, since, nullptr, false, error)) s.log(core::Severity::Warning, "editor", error);
                    ++rebakes_now;
                }
            }
        }
    }
    for (const auto& d : s.documents()) {
        if (!s.in_edited_world(d->name)) continue;
        const std::uint64_t seq = d->revision;
        const auto it = shown.find(d->name);
        // opened since the last frame: one nothing edited shows its files' rows, an edited one does not, saved or not
        if (it == shown.end() && !d->dirty && seq == 0) { shown[d->name] = seq; continue; }
        if (it != shown.end() && it->second == seq) continue;
        // its bake is on a job: what was edited since comes over the rows that bake brings
        if (d->name != name && open_bake_running(document_unit(d->name))) continue;
        const std::uint64_t had = it != shown.end() ? it->second : seq == 0 ? ~std::uint64_t{0} : 0;  // opened since the last frame: the rows are its files'
        shown[d->name] = seq;
        ++revision;
        if (d->name == name) {
            if (write_values(world, *d, had)) continue;
            if (!place_always(world, error)) s.log(core::Severity::Warning, "editor", error);
            refresh_all = true;
            continue;
        }
        const std::uint32_t unit = document_unit(d->name);
        if (unit == streaming::kNoChunk) continue;
        if (seq != 0) written_ = unit;
        error.clear();
        if (residency.activated(unit) && write_values(world, *d, had)) continue;
        if (!show_document(world, *d, unit, true, error)) s.log(core::Severity::Warning, "editor", error);
    }
    // a unit that leaves or is made again is read from its package: that takes over the edits its rows got in place
    for (auto u = behind.begin(); u != behind.end();) {
        const std::uint32_t unit = *u++;
        if (residency.activated(unit) && !refresh_all) continue;
        error.clear();
        OpenDocument* d = s.document(unit_document(unit));
        const bool away = !residency.activated(unit);
        if (d == nullptr) behind.erase(unit);
        else if (!open_bake_running(unit) && !show_document(world, *d, unit, away, error)) s.log(core::Severity::Warning, "editor", error);
    }
    // the always-loaded set changed: every unit built against it again, a failed one too (an undo may have mended it)
    if (refresh_all)
        for (std::uint32_t u = 0; u < index.unit_count(); ++u)
            if (residency.activated(u) || residency.state(u) == streaming::ChunkState::Failed) { error.clear(); if (!residency.refresh(world, u, tick, error)) s.log(core::Severity::Warning, "editor", error); }
    const auto follow = [&](ecs::Entity e, const Camera& c) {
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = schema::Vec3{c.x, c.y, c.z};
        world.get<scene::LocalToWorld>(e)->value = scene::local_matrix(*t);
    };
    follow(source, s.window_camera());
    // clients look elsewhere: the chunks around their cameras come as well, the window's stay
    const std::size_t elsewhere = looks.size() + (s.seat() != nullptr ? 1 : 0);
    for (; lookers.size() > elsewhere; lookers.pop_back()) if (world.alive(lookers.back())) world.destroy(lookers.back());
    while (lookers.size() < elsewhere) lookers.push_back(world.instantiate(source));
    for (std::size_t i = 0; i < elsewhere; ++i) follow(lookers[i], i < looks.size() ? looks[i] : s.camera);
    follow_boxes(world);
    keep_edited();
    residency.update(world, tick);
    residency.commit(world, tick);
    stand_ins.frame(world);
    arrivals.frame(*renderer_, residency, terrain.terrain != nullptr, terrain.terrain ? terrain.terrain->building() : std::vector<std::uint32_t>{});
    release_idle();
    ++tick;
    if (residency.counters().transitions != transitions) { transitions = residency.counters().transitions; ++revision; }
    const renderer::StreamedAssetCounters bound = assets->counters();
    replacing = bound.replacing;
    if (bound.replaced != replaced) { replaced = bound.replaced; ++revision; }
}

void StreamedWorld::upload(const renderer::FrameTime& time) {
    if (!assets) return;
    const std::int64_t began = platform::monotonic_ns();
    if (terrain.terrain) terrain.terrain->upload(time.until());  // the ground first: its tiles are few
    assets->publish_models();
    renderer::FrameTime rest = time;
    if (rest.left_ns != renderer::FrameTime::kWhole) rest.left_ns = std::max<std::int64_t>(0, rest.left_ns - (platform::monotonic_ns() - began));
    assets->upload(rest);
}

bool StreamedWorld::looked_in(std::size_t look) const {
    return settled() || (!opening() && look < lookers.size() && residency.resident(lookers[look]) && residency.pending_assets() == 0 && replacing == 0);
}

void StreamedWorld::lacks(std::size_t look, ViewLacks& out) const {
    if (opening()) out.add("the world " + name + ", which opens");
    else if (!(look == kWindowLook ? settled() : looked_in(look))) {
        const std::string chunks = residency.queued_names(false);
        const std::uint32_t far = residency.pending_proxies();
        out.add(!chunks.empty() ? "chunks " + chunks : far != 0 ? "the far field of " + std::to_string(far) + " chunks" : "chunks around the camera, with their ground and the last edits");
    }
    if (const std::uint32_t broken = residency.broken(); broken != streaming::kNoChunk) out.add("chunk " + index.unit_name(broken) + ", which did not load", false);
}

bool StreamedWorld::settled() const {
    // before the first frame after the open nothing was asked of the residency yet
    return !opening() && tick != 0 && pending_prefab_rebakes.empty() && !baking() && cells_bake_ == nullptr && residency.settled() && residency.pending_assets() == 0 && residency.pending_proxies() == 0 && residency.counters().loading == 0 && replacing == 0 && assets->counters().proxy_in_flight == 0 &&
           (!terrain.terrain || terrain.terrain->counters().in_flight == 0);
}

bool StreamedWorld::hold(ecs::World& world, double seconds) {
    JAGE_PROFILE_ZONE("editor.world.hold", "editor");
    const core::BlockingLoad allowed(core::BlockingLoad::Why::HeadlessCommand, !s.open_world_in_background);
    const std::int64_t t0 = platform::monotonic_ns();
    for (;;) {
        frame(world);
        upload({.recorded = false});
        if (settled()) break;
        if (static_cast<double>(platform::monotonic_ns() - t0) / 1e9 > seconds) { hold_seconds = seconds; return false; }
        platform::sleep_ns(200'000);
    }
    hold_seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    return true;
}

bool StreamedWorld::resolve(const ecs::World& world, std::uint64_t entity, std::string& document, scene::LocalId& id, std::string_view only, std::string* opening) {
    ecs::Entity e = ecs::Entity::from_id(entity);
    for (int hops = 0; hops < 64 && e.valid() && world.alive(e); ++hops) {
        if (const auto it = always_owner.find(e.id()); it != always_owner.end()) {
            if (!it->second.valid()) return false;
            document = name;
            id = it->second;
            return true;
        }
        const scene::SceneOwner* o = world.get_read<scene::SceneOwner>(e);
        const ecs::StableId* st = world.get_read<ecs::StableId>(e);
        if (o != nullptr && st != nullptr && (o->scene & scene::kChunkOwnerBase) != 0) {
            const std::uint32_t unit = o->scene & ~scene::kChunkOwnerBase;
            if (unit < index.unit_count()) {
                std::string error;
                const std::string in = unit_document(unit);
                if (!only.empty() && in != only) return false;
                if (opening != nullptr && s.in_window() && !s.read_scene_beside(in)) { *opening = in; return false; }
                const bool was_open = s.document(in) != nullptr;
                const OpenDocument* d = s.load_scene(in, false, error);
                if (d == nullptr) { s.log(core::Severity::Warning, "editor", error); return false; }
                if (!was_open) picked_.insert(unit);
                if (const scene::LocalId hit = by_stable(*d->doc, st->value); hit.valid()) {
                    document = d->name;
                    id = hit;
                    return true;
                }
            }
        }
        e = ecs::parent_of(world, e);
    }
    return false;
}

void StreamedWorld::drawn(ecs::World& world, const std::vector<std::uint64_t>& stables, std::vector<std::uint64_t>& out) const {
    std::unordered_set<std::uint64_t> missing(stables.begin(), stables.end());
    if (missing.empty()) return;
    // one pass over the world: a lookup for each would cost their product
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t row = 0; row < v.count; ++row) if (missing.erase(v.get_read<ecs::StableId>()[row].value) != 0) out.push_back(v.entities()[row].id());
}

scene::LocalId StreamedWorld::edited(OpenDocument& d, const scene::Command& command, scene::LocalId created, bool follow_selection) {
    const std::uint32_t unit = document_unit(d.name);
    if (unit == streaming::kNoChunk) return created;
    if (index.is_graph(index.unit_chunk(unit))) { grow_box(d, index.unit_chunk(unit), command, created); return created; }
    std::vector<scene::LocalId> roots;
    moved_roots(*d.doc, command, roots);
    if (created.valid()) add_root(*d.doc, created, roots);
    if (roots.empty()) return created;
    // the conversion's ownership rule: the root's position as it expands, on the Earth in the world origin's frame
    const PrefabsNow now(s);
    streaming::PrefabSource prefabs(*project, now.load);
    streaming::EarthFrame earth;
    bool framed = false;
    std::map<scene::LocalId, std::uint32_t> target_of;
    for (const scene::LocalId root : roots) {
        const scene::Entity* re = d.doc->find(root);
        if (re == nullptr) continue;
        double x = 0, z = 0;
        // the world's origin frame, read once per edit and only for a root on the Earth
        core::json::Value on_earth;
        if (!framed && streaming::merged_component(prefabs, *re, "WorldPosition", on_earth)) {
            framed = true;
            if (const OpenDocument* wd = s.document(name)) (void)streaming::earth_frame_of(prefabs, *wd->doc, earth);
        }
        if (streaming::root_position(prefabs, *re, earth, x, z) != streaming::RootPosition::Finite) continue;
        bool outlier = false;
        const std::uint32_t chunk = streaming::owning_cell(index.grid(), x, z, outlier);
        if (chunk == streaming::kNoChunk || chunk == index.unit_chunk(unit) || index.name(chunk).empty()) continue;
        target_of[root] = unit / index.chunk_count() * index.chunk_count() + chunk;
    }
    if (target_of.empty()) return created;
    // Drop any root tied by local or stable reference to a root staying in this chunk or heading to a different one.
    std::map<std::uint64_t, scene::LocalId> by_id;
    std::map<scene::LocalId, scene::LocalId> root_of;
    for (const scene::LocalId id : d.doc->all()) {
        const scene::Entity* e = d.doc->find(id);
        by_id.emplace(e->stable, id);
        scene::LocalId r = id;
        while (d.doc->find(r)->parent.valid()) r = d.doc->find(r)->parent;
        root_of[id] = r;
    }
    std::vector<std::pair<scene::LocalId, scene::LocalId>> edges;
    for (const scene::LocalId id : d.doc->all()) {
        const scene::LocalId from_root = root_of[id];
        each_reference(*d.doc->find(id), [&](const std::string& text) {
            std::uint64_t stable = 0;
            const scene::LocalId to = scene::parse_stable_ref(text, stable) ? (by_id.contains(stable) ? by_id[stable] : scene::LocalId{}) : scene::LocalId::parse(text);
            if (!to.valid() || d.doc->find(to) == nullptr) return;
            const scene::LocalId to_root = root_of[to];
            if (from_root != to_root) edges.emplace_back(from_root, to_root);
        });
    }
    const auto dest = [&](scene::LocalId r) { const auto it = target_of.find(r); return it != target_of.end() ? it->second : streaming::kNoChunk; };
    std::set<scene::LocalId> tied_roots;
    for (bool dropped = true; dropped;) {
        dropped = false;
        for (const auto& [a, b] : edges) {
            const std::uint32_t da = dest(a), db = dest(b);
            if (da == db) continue;
            if (da != streaming::kNoChunk) { target_of.erase(a); tied_roots.insert(a); dropped = true; }
            if (db != streaming::kNoChunk) { target_of.erase(b); tied_roots.insert(b); dropped = true; }
        }
    }
    for (const scene::LocalId root : roots) {
        if (!tied_roots.contains(root)) continue;
        const scene::Entity* re = d.doc->find(root);
        if (re == nullptr) continue;
        const std::string why = re->name + " stays in " + d.name + ": a reference ties it to an entity of that chunk";
        warnings.push_back(why);
        s.log(core::Severity::Warning, "editor", why);
    }
    if (target_of.empty()) return created;
    // Group remaining roots by destination unit, preserving root order.
    std::vector<std::uint32_t> target_order;
    std::map<std::uint32_t, std::vector<scene::LocalId>> groups;
    for (const scene::LocalId root : roots) {
        const auto it = target_of.find(root);
        if (it == target_of.end()) continue;
        if (!groups.contains(it->second)) target_order.push_back(it->second);
        groups[it->second].push_back(root);
    }
    std::set<scene::LocalId> made, destroyed;
    made_ids(command, made, destroyed);
    // a group among the steps of a batch holds objects that were there before
    if (command.type != scene::CommandType::Batch && created.valid() && d.doc->find(created) != nullptr) for (const scene::LocalId id : d.doc->subtree(created)) made.insert(id);
    std::vector<scene::LocalId> landed;
    std::string landed_in;
    bool same_target = true;
    std::map<scene::LocalId, scene::LocalId> moved_ids;
    const void* from = d.doc.get();
    const bool was_active = s.active() == &d;
    for (const std::uint32_t target : target_order) {
        const std::vector<scene::LocalId>& group = groups[target];
        std::string error;
        OpenDocument* t = s.load_scene(unit_document(target), true, error);
        if (t == nullptr) {
            const scene::Entity* first = d.doc->find(group.front());
            s.log(core::Severity::Warning, "editor", "re-home of " + (first != nullptr ? first->name : group.front().str()) + ": " + error);
            continue;
        }
        std::vector<core::json::Value> payloads;
        std::vector<scene::LocalId> all_ids;
        std::vector<std::string> names;
        payloads.reserve(group.size());
        names.reserve(group.size());
        for (const scene::LocalId root : group) {
            const scene::Entity* re = d.doc->find(root);
            names.push_back(re != nullptr ? re->name : root.str());
            payloads.push_back(d.doc->entity_json(root));
            collect_ids(payloads.back(), all_ids);
        }
        // What moves keeps its id where that is free; what the command made, and what collides, gets the destination's next ones.
        const auto keeps = [&](scene::LocalId id) { return !made.contains(id) && t->doc->find(id) == nullptr && !t->doc->unread_object(id, std::find(group.begin(), group.end(), id) != group.end()); };
        std::set<scene::LocalId> reserved;
        for (const scene::LocalId id : all_ids) if (keeps(id)) reserved.insert(id);
        std::map<scene::LocalId, scene::LocalId> fresh;
        scene::LocalId next = t->doc->next_id();
        for (const scene::LocalId id : all_ids) {
            if (keeps(id) || fresh.contains(id)) continue;
            while (t->doc->find(next) != nullptr || reserved.contains(next)) next = t->doc->free_id(next);
            reserved.insert(next);
            fresh[id] = next;
        }
        if (!fresh.empty()) for (core::json::Value& payload : payloads) rewrite_subtree_ids(payload, fresh);
        std::vector<scene::Command> destroys, creates;
        destroys.reserve(group.size());
        creates.reserve(group.size());
        for (std::size_t i = 0; i < group.size(); ++i) {
            destroys.push_back(scene::cmd_destroy(group[i]));
            scene::Command create;
            create.type = scene::CommandType::CreateEntity;
            create.target = fresh.contains(group[i]) ? fresh[group[i]] : group[i];
            create.payload = std::move(payloads[i]);
            create.index = 0xFFFFFFFFu;
            creates.push_back(std::move(create));
        }
        const scene::Command destroy_cmd = destroys.size() == 1 ? std::move(destroys.front()) : scene::cmd_batch(std::move(destroys));
        const scene::Command create_cmd = creates.size() == 1 ? std::move(creates.front()) : scene::cmd_batch(std::move(creates));
        const scene::Result gone = s.apply_joined(d, destroy_cmd, true);
        if (!gone.ok) { s.log(core::Severity::Warning, "editor", "re-home of " + names.front() + ": " + gone.reason); continue; }
        const scene::Result put = s.apply_joined(*t, create_cmd, true);
        if (!put.ok) {
            (void)s.apply_joined(d, gone.inverse, true);
            s.log(core::Severity::Warning, "editor", "re-home of " + names.front() + " into " + t->name + ": " + put.reason);
            continue;
        }
        ++rehomes;
        for (const scene::LocalId root : group) landed.push_back(fresh.contains(root) ? fresh[root] : root);
        for (const scene::LocalId id : all_ids) {
            moved_ids[id] = fresh.contains(id) ? fresh[id] : id;
            s.world_editing()->landed[id] = LandedEntity{t->name, moved_ids[id]};
        }
        if (!landed_in.empty() && landed_in != t->name) same_target = false;
        landed_in = t->name;
    }
    const auto created_now = moved_ids.find(created);
    const scene::LocalId result = created_now != moved_ids.end() ? created_now->second : created;
    if (!was_active || landed.empty()) return result;
    // the selection, or the entity the edit created, follows into one document; a drag continues there under the new ids
    std::vector<scene::LocalId> left;
    for (const scene::LocalId id : s.selection()) if (d.doc->find(id) != nullptr) left.push_back(id);
    if (follow_selection && same_target && (left.empty() || created_now != moved_ids.end())) {
        OpenDocument* t = s.document(landed_in);
        std::vector<scene::LocalId> next_sel;
        for (const scene::LocalId id : s.selection())
            if (const auto it = moved_ids.find(id); it != moved_ids.end()) next_sel.push_back(it->second);
        scene::LocalId next_primary;
        if (const auto it = moved_ids.find(s.primary()); it != moved_ids.end()) next_primary = it->second;
        if (next_sel.empty() || created_now != moved_ids.end()) {
            next_sel = landed;
            next_primary = landed.back();
        } else if (!next_primary.valid()) {
            next_primary = next_sel.back();
        }
        s.set_active(landed_in);
        s.select(std::move(next_sel), next_primary);
        s.join_moved(moved_ids);
        if (t != nullptr) gizmo_document_moved(s, from, t->doc.get(), moved_ids);
    } else {
        const scene::LocalId kept_primary = std::find(left.begin(), left.end(), s.primary()) != left.end() ? s.primary() : (left.empty() ? scene::LocalId{} : left.back());
        s.select(left, kept_primary);
    }
    return result;
}

// ---- commands ------------------------------------------------------------------------------

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

std::vector<OpenDocument*> world_documents(Session& s) {
    std::vector<OpenDocument*> out;
    for (const auto& d : s.documents()) if (s.in_edited_world(d->name)) out.push_back(d.get());
    return out;
}

Value status_json(Session& s) {
    Object o;
    SceneView& v = scene_view(s);
    StreamedWorld* w = v.streamed();
    o.emplace_back("open", Value(w != nullptr));
    if (w == nullptr) {
        if (const std::string_view opens = s.opening_world(); !opens.empty()) o.emplace_back("opening", Value(std::string(opens)));
        return Value(std::move(o));
    }
    const streaming::ResidencyCounters& c = w->residency.counters();
    o.emplace_back("world", Value(w->name));
    o.emplace_back("units", whole(w->index.unit_count()));
    o.emplace_back("activated", whole(c.activated));
    o.emplace_back("loaded", whole(c.loaded));
    o.emplace_back("loading", whole(c.loading));
    o.emplace_back("failed", whole(c.failed));
    o.emplace_back("loads", whole(c.loads));
    o.emplace_back("unloads", whole(c.unloads));
    o.emplace_back("late", whole(c.late));
    o.emplace_back("pending", whole(c.pending));
    o.emplace_back("swaps_pending", whole(c.swaps_pending));
    if (w->opening()) o.emplace_back("opening", Value(w->name));
    o.emplace_back("resident_bytes", whole(c.resident_bytes));
    o.emplace_back("pending_assets", whole(w->residency.pending_assets()));
    o.emplace_back("asset_failures", whole(w->assets->counters().failed));
    o.emplace_back("stand_ins", whole(w->stand_ins.stand_ins()));
    o.emplace_back("stand_ins_hidden", whole(w->stand_ins.hidden()));
    o.emplace_back("statics_baked", whole(w->statics_baked()));
    o.emplace_back("statics_reused", whole(w->statics_reused()));
    o.emplace_back("rebaked_bytes", whole(w->rebaked_bytes()));
    o.emplace_back("spilled", whole(w->spills));
    o.emplace_back("documents_closed", whole(w->documents_closed));
    o.emplace_back("proxy_radius", whole(static_cast<std::uint64_t>(w->proxy_radius)));
    o.emplace_back("proxy_loads", whole(c.proxy_loads));
    o.emplace_back("settled", Value(w->residency.settled()));
    o.emplace_back("left_to_bake", whole(w->pending != nullptr ? w->pending->left() : 0));
    if (w->terrain.terrain) {
        const terrain::StreamedTerrainCounters t = w->terrain.terrain->counters();
        o.emplace_back("terrain", Value(Object{{"tiles", whole(t.resident)}, {"far_tiles", whole(t.far_tiles)}, {"in_flight", whole(t.in_flight)}, {"slots", whole(w->terrain.slots)},
                                               {"slot_misses", whole(t.slot_misses)}, {"failed", whole(t.failed)}, {"gpu_bytes", whole(t.gpu_bytes)}}));
    }
    Array resident;
    for (std::uint32_t u = 0; u < w->index.unit_count(); ++u) if (w->residency.activated(u)) resident.emplace_back(Value(w->index.unit_name(u)));
    o.emplace_back("resident", Value(std::move(resident)));
    const Camera cam = camera_in_grid(v.shown_world(), s.camera);
    const std::uint32_t at = w->index.locate(static_cast<double>(cam.x), static_cast<double>(cam.y), static_cast<double>(cam.z));
    o.emplace_back("camera_chunk", Value(at == streaming::kNoChunk ? std::string() : std::string(w->index.name(at))));
    const StreamedWorld::NearPart nearest = w->nearest_part(cam);
    if (nearest.chunk != streaming::kNoChunk) o.emplace_back("nearest", Value(Object{{"chunk", Value(std::string(w->index.name(nearest.chunk)))}, {"distance", Value(nearest.distance)}}));
    const ecs::World* streamed = v.stream_world();
    o.emplace_back("nothing_here", Value(streamed != nullptr && w->nothing_at(*streamed, s.camera)));
    Array kept;
    for (const std::uint32_t u : w->kept()) kept.emplace_back(Value(w->index.unit_name(u)));
    o.emplace_back("kept", Value(std::move(kept)));
    Array dirty, open;
    for (OpenDocument* d : world_documents(s)) { open.emplace_back(Value(d->name)); if (d->dirty) dirty.emplace_back(Value(d->name)); }
    o.emplace_back("documents", Value(std::move(open)));
    o.emplace_back("dirty", Value(std::move(dirty)));
    if (const WorldEditing* e = s.world_editing()) {
        o.emplace_back("undo_steps", whole(e->undo.size()));
        o.emplace_back("redo_steps", whole(e->redo.size()));
        o.emplace_back("read_only", Value(e->read_only));
    }
    o.emplace_back("rebakes", whole(w->rebakes));
    o.emplace_back("value_edits", whole(w->value_edits));
    o.emplace_back("rehomes", whole(w->rehomes));
    const StreamedWorld::ComponentCounts own = w->component_counts();
    o.emplace_back("project_components", Value(Object{{"objects", whole(own.objects)}, {"rows_made", whole(own.made)}, {"read_ms", Value(own.read_ms)}, {"frame_ms", Value(own.place_ms)}}));
    Array warnings;
    for (const std::string& x : w->warnings) warnings.emplace_back(Value(x));
    o.emplace_back("warnings", Value(std::move(warnings)));
    o.emplace_back("overlay", Value(helper_kind_on(s, HelperKind::Chunks)));
    return Value(std::move(o));
}

CommandResult world_open(Session& s, const CommandArgs& a) {
    const std::string name = a.str("world");
    if (name.empty()) return CommandResult::fail("world names the streamed world to open");
    // a world whose check has ended opens now: that end goes on with it
    if (std::optional<CommandResult> waits = s.world_prepared(name) ? std::nullopt : s.after_read("world.open", a.params); waits.has_value()) return std::move(*waits);
    // the same world again takes over what is open: a plainly opened world document, or the stream with other options
    const bool editing = s.world_editing() != nullptr;
    if (editing && s.world_editing()->world != name) return CommandResult::fail("world " + s.world_editing()->world + " is open: world.close first");
    std::string error;
    StreamedWorldOptions o;
    std::uint64_t activate = 1, load = 2, commits = 1, hold = 30, far = 0, lead = 6, kept = o.kept;
    if (!a.whole("activate", 1, 0, 64, activate, error) || !a.whole("load", 2, 0, 64, load, error) || !a.whole("commits", 1, 1, 64, commits, error) || !a.whole("lead", 6, 0, 600, lead, error) ||
        !a.whole("hold_seconds", 30, 0, 600, hold, error) || !a.whole("proxy_radius", 0, 0, 64, far, error) || !a.whole("kept", 16, 0, 1024, kept, error)) return CommandResult::fail(error);
    if (a.get("proxy_radius") != nullptr) o.proxy_radius = static_cast<std::int32_t>(far);
    o.activate_radius = static_cast<std::int32_t>(activate);
    o.load_radius = static_cast<std::int32_t>(std::max(activate, load));
    o.commits_per_frame = static_cast<std::uint32_t>(commits);
    o.lead_frames = static_cast<std::uint32_t>(lead);
    o.kept = static_cast<std::uint32_t>(kept);
    // a window goes on drawing: the world's files are read, packed and derived in the background, then this command runs again
    SceneView& v = scene_view(s);
    if (s.open_world_in_background && !v.streams(name, o) && !s.world_prepared(name)) {
        if (!s.prepare_world_open(name, a.params, error)) return CommandResult::fail(error);
        return CommandResult::success(Value(Object{{"world", Value(name)}, {"opening", Value(true)}}));
    }
    const std::int64_t t0 = platform::monotonic_ns();
    // what an interrupted conversion or save left is repaired before anything is read
    std::vector<std::string> notes;
    if (!editing && (!streaming::recover_world_swap(*s.project(), name, notes, error) || !s.repair_world_save(name, notes, error))) return CommandResult::fail(error);
    for (const std::string& n : notes) s.log(core::Severity::Info, "editor", n);
    if (!notes.empty()) s.drop_scene_read(name);  // of the files before the repair
    const bool was_open = s.document(name) != nullptr;
    OpenDocument* d = editing && was_open ? s.document(name) : s.open_scene(name, error);
    if (d == nullptr) return CommandResult::fail(error);
    const auto refuse = [&](const std::string& why) { if (!was_open) s.close_scene(name); return CommandResult::fail(why); };
    if (d->doc->kind() != scene::DocumentKind::World) return refuse(name + " is a scene, not a streamed world: jage streaming convert makes one");
    for (const char* k : {"x", "y", "z"}) if (const Value* given = a.get(k); given != nullptr && !given->is_number()) return refuse(std::string(k) + " is a number");
    if (a.get("x") != nullptr) s.camera.x = static_cast<float>(a.num("x"));
    if (a.get("y") != nullptr) s.camera.y = static_cast<float>(a.num("y"));
    if (a.get("z") != nullptr) s.camera.z = static_cast<float>(a.num("z"));
    s.camera_moved();
    if (!editing) s.begin_world_editing(name);
    s.world_editing()->edited = [&s](OpenDocument& doc, const scene::Command& c, scene::LocalId created, bool follow_selection) { StreamedWorld* w = scene_view(s).streamed(); return w != nullptr ? w->edited(doc, c, created, follow_selection) : created; };
    if (!v.streams(name, o) && !v.open_world(name, o, error)) {
        s.end_world_editing();
        return refuse(error);
    }
    // the chunks' bakes name their broken colliders, no bake reads the always-loaded set
    if (!editing) if (const OpenDocument* own = s.document(name); own != nullptr) log_collider_issues(s, *own->doc, name);
    const bool settled = v.hold_world(s.open_world_in_background ? 0.0 : static_cast<double>(hold));
    Object r;
    r.emplace_back("world", Value(name));
    if (v.streamed() == nullptr) {  // a window whose renderer still prepares its shaders: the world streams from its first frame
        r.emplace_back("opening", Value(true));
        return CommandResult::success(Value(std::move(r)));
    }
    StreamedWorld& w = *v.streamed();
    r.emplace_back("units", whole(w.index.unit_count()));
    r.emplace_back("layers", whole(w.index.unit_layers()));
    r.emplace_back("packed_baked", whole(w.packed_baked));
    r.emplace_back("packed_reused", whole(w.packed_reused));
    r.emplace_back("pack_seconds", Value(w.pack_seconds));
    r.emplace_back("hold_seconds", Value(w.hold_seconds));
    r.emplace_back("settled", Value(settled));
    r.emplace_back("open_seconds", Value(static_cast<double>(platform::monotonic_ns() - t0) / 1e9));
    r.emplace_back("activated", whole(w.residency.counters().activated));
    r.emplace_back("proxy_radius", whole(static_cast<std::uint64_t>(w.proxy_radius)));
    r.emplace_back("read_only", Value(s.world_editing()->read_only));
    return CommandResult::success(Value(std::move(r)));
}

CommandResult world_close(Session& s, const CommandArgs& a) {
    if (s.world_editing() == nullptr) return CommandResult::fail("no streamed world is open");
    const std::vector<OpenDocument*> documents = world_documents(s);
    const auto unsaved_now = static_cast<std::size_t>(std::ranges::count_if(documents, [](const OpenDocument* d) { return d->dirty; }));
    return settled_first(s, "world.close", a, UnsavedScope::World, {}, Closing{a.flag("discard"), a.flag("overwrite")}, GivesUp::First, [unsaved = unsaved_now](Session& to, const Closing& closing) {
        if (to.world_editing() == nullptr) return CommandResult::fail("the streamed world is closed already");
        std::vector<std::string> open;  // a move meanwhile may have opened a chunk more
        for (OpenDocument* d : world_documents(to)) open.push_back(d->name);
        scene_view(to).close_world();
        to.end_world_editing();
        for (const std::string& n : open) to.close_scene(n);
        Object r;
        r.emplace_back("closed", whole(open.size()));
        r.emplace_back("discarded", whole(closing.answer == UnsavedAnswer::Discard ? std::max(unsaved, closing.given_up.size()) : 0));
        return CommandResult::success(Value(std::move(r)));
    });
}

CommandResult world_save(Session& s, const CommandArgs& a) {
    if (s.world_editing() == nullptr) return CommandResult::fail("no streamed world is open");
    std::uint64_t clean = 0;
    for (OpenDocument* d : world_documents(s)) clean += d->dirty ? 0 : 1;
    std::vector<std::string> without;
    const std::string named = a.str("without");
    for (std::string_view rest = named; !rest.empty();) {
        const std::size_t comma = std::min(rest.find(','), rest.size());
        std::string_view name = rest.substr(0, comma);
        while (name.starts_with(' ')) name.remove_prefix(1);
        while (name.ends_with(' ')) name.remove_suffix(1);
        if (!name.empty()) without.emplace_back(name);
        rest.remove_prefix(std::min(comma + 1, rest.size()));
    }
    return save_command(s, {.world = true, .overwrite = a.flag("overwrite"), .without = std::move(without)}, [clean](Session&, const SaveResult& saved) {
        Array names, unsaved;
        for (const std::string& n : saved.saved) names.emplace_back(Value(n));
        for (const std::string& n : saved.unsaved) unsaved.emplace_back(Value(n));
        Object r;
        r.emplace_back("saved", Value(std::move(names)));
        r.emplace_back("open_unchanged", whole(clean));
        if (!unsaved.empty()) r.emplace_back("unsaved", Value(std::move(unsaved)));
        return Value(std::move(r));
    });
}

CommandResult world_status(Session& s, const CommandArgs&) { return CommandResult::success(status_json(s)); }

CommandResult world_overlay(Session& s, const CommandArgs& a) {
    constexpr auto kChunks = static_cast<std::size_t>(HelperKind::Chunks);
    const bool was = s.helpers.on[kChunks];
    bool show = was;
    if (std::string error; !asked_state(a, "show", was, show, error)) return CommandResult::fail(error);
    if (show != was) set_helper_kind(s, HelperKind::Chunks, show);
    return CommandResult::success(Value(Object{{"overlay", Value(helper_kind_on(s, HelperKind::Chunks))}}));
}

struct FlightKey { std::uint64_t frame; double x, y, z, yaw, pitch; };

double rank(std::vector<double> v, unsigned percent) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const std::size_t r = (static_cast<std::size_t>(percent) * v.size() + 99) / 100;
    return v[r == 0 ? 0 : r - 1];
}

// The flight of `jage streaming route` with the editor camera: a frame rendered and waited for per flight frame, as the panel renders.
CommandResult world_fly(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    StreamedWorld* w = v.streamed();
    if (w == nullptr) return CommandResult::fail("no streamed world is open: world.open first");
    if (s.client_beside()) return CommandResult::fail("world.fly takes every frame of the view and would stop the person's window: fly in a process of its own, jage edit world.fly");
    std::string error;
    std::uint64_t width = 1920, height = 1080, limit = 0;
    if (!a.whole("width", 1920, 8, 8192, width, error) || !a.whole("height", 1080, 8, 8192, height, error) || !a.whole("frames", 0, 0, kMaxWholeArg, limit, error)) return CommandResult::fail(error);
    const double bound = a.num("bound_ms", 33.3);
    std::string text, file, csv_path;
    if (const std::string given = a.str("flight"); !given.empty() && !caller_path(s, "flight", given, Reach::Read, file, error)) return CommandResult::fail(error);
    if (const std::string given = a.str("csv"); !given.empty() && !caller_path(s, "csv", given, Reach::Write, csv_path, error)) return CommandResult::fail(error);
    if (file.empty() || !platform::read_text(file, text)) return CommandResult::fail("flight names a readable flight file (jage streaming route)");
    Value flight;
    core::json::ParseError pe;
    if (!core::json::parse(text, flight, pe) || flight.type() != core::json::Type::Array) return CommandResult::fail(file + " is not a flight: a JSON array of frames");
    std::vector<FlightKey> keys;
    std::uint64_t last = 0;
    for (const Value& k : flight.as_array()) {
        const Value* f = k.find("frame");
        if (f == nullptr || !f->is_number()) continue;
        if (!(f->as_double() >= 0 && f->as_double() < 1e12)) return CommandResult::fail(file + ": a frame number is outside 0 to 10^12");
        const auto frame = static_cast<std::uint64_t>(f->as_double());
        if (const Value* q = k.find("quit"); q != nullptr) { last = frame; continue; }
        const Value* c = k.find("camera");
        if (c == nullptr || c->type() != core::json::Type::Array || c->as_array().size() < 3) continue;
        const Value* yaw = k.find("yaw");
        const Value* pitch = k.find("pitch");
        keys.push_back({frame, c->as_array()[0].as_double(), c->as_array()[1].as_double(), c->as_array()[2].as_double(), yaw != nullptr ? yaw->as_double() : 0.0, pitch != nullptr ? pitch->as_double() : 0.0});
    }
    if (keys.empty()) return CommandResult::fail(file + " holds no camera keys");
    for (const FlightKey& k : keys) if (!std::isfinite(k.x) || !std::isfinite(k.y) || !std::isfinite(k.z) || !std::isfinite(k.yaw) || !std::isfinite(k.pitch)) return CommandResult::fail(file + ": a camera key is not finite");
    std::stable_sort(keys.begin(), keys.end(), [](const FlightKey& x, const FlightKey& y) { return x.frame < y.frame; });
    if (last == 0) last = keys.back().frame + 1;
    const std::uint64_t first = keys.front().frame;
    if (last <= first) return CommandResult::fail(file + ": its quit frame comes before its first camera key");
    std::uint64_t end = last;
    if (limit != 0) end = std::min(end, first + limit);
    v.set_size(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
    constexpr double kDeg = 3.14159265358979323846 / 180.0;
    const auto pose = [&](std::uint64_t frame) {
        const auto next = std::upper_bound(keys.begin(), keys.end(), frame, [](std::uint64_t fr, const FlightKey& k) { return fr < k.frame; });
        FlightKey p = *(next == keys.begin() ? next : next - 1);
        if (next != keys.begin() && next != keys.end()) {
            const FlightKey& k0 = *(next - 1);
            const double t = static_cast<double>(frame - k0.frame) / static_cast<double>(next->frame - k0.frame);
            p.x = k0.x + (next->x - k0.x) * t; p.y = k0.y + (next->y - k0.y) * t; p.z = k0.z + (next->z - k0.z) * t;
            p.yaw = k0.yaw + (next->yaw - k0.yaw) * t; p.pitch = k0.pitch + (next->pitch - k0.pitch) * t;
        }
        s.camera.x = static_cast<float>(p.x); s.camera.y = static_cast<float>(p.y); s.camera.z = static_cast<float>(p.z);
        s.camera.yaw = static_cast<float>(-p.yaw * kDeg);
        s.camera.pitch = static_cast<float>(p.pitch * kDeg);
        s.camera_moved();
    };
    pose(first);
    const bool settled = v.hold_world(120);
    if (!v.render_now(error)) return CommandResult::fail(error);
    const streaming::ResidencyCounters before = w->residency.counters();
    std::vector<double> times;
    times.reserve(static_cast<std::size_t>(end - first));
    std::string csv = "frame,ms\n";
    const std::int64_t t0 = platform::monotonic_ns();
    for (std::uint64_t f = first; f < end; ++f) {
        pose(f);
        const std::int64_t f0 = platform::monotonic_ns();
        if (!v.render_now(error)) return CommandResult::fail("frame " + std::to_string(f) + ": " + error);
        const double ms = static_cast<double>(platform::monotonic_ns() - f0) / 1e6;
        times.push_back(ms);
        csv += std::to_string(f) + "," + std::to_string(ms) + "\n";
    }
    const double seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    const streaming::ResidencyCounters& after = w->residency.counters();
    std::uint64_t over = 0;
    double sum = 0, worst = 0;
    for (const double t : times) { over += t > bound ? 1 : 0; sum += t; worst = std::max(worst, t); }
    if (std::string written; !csv_path.empty() && !write_guarded_output(s, "Write World Bench CSV", csv_path, csv, written, error, true))
        return CommandResult::fail("cannot write " + csv_path + ": " + error);
    const renderer::StreamedAssetCounters ac = w->assets->counters();
    Object r;
    r.emplace_back("frames", whole(times.size()));
    r.emplace_back("width", whole(width));
    r.emplace_back("height", whole(height));
    r.emplace_back("start_settled", Value(settled));
    r.emplace_back("seconds", Value(seconds));
    r.emplace_back("frame_ms_p50", Value(rank(times, 50)));
    r.emplace_back("frame_ms_p99", Value(rank(times, 99)));
    r.emplace_back("frame_ms_max", Value(worst));
    r.emplace_back("frame_ms_mean", Value(times.empty() ? 0.0 : sum / static_cast<double>(times.size())));
    r.emplace_back("bound_ms", Value(bound));
    r.emplace_back("frames_over_bound", whole(over));
    r.emplace_back("loads", whole(after.loads - before.loads));
    r.emplace_back("activations", whole(after.activations - before.activations));
    r.emplace_back("unloads", whole(after.unloads - before.unloads));
    r.emplace_back("loads_per_second", Value(seconds > 0 ? static_cast<double>(after.loads - before.loads) / seconds : 0.0));
    r.emplace_back("late", whole(after.late - before.late));
    r.emplace_back("failures", whole(after.failures - before.failures));
    r.emplace_back("activated_peak_bytes", whole(after.resident_peak));
    r.emplace_back("gpu_streamed_peak_bytes", whole(ac.resident_peak));
    r.emplace_back("footprint_peak_bytes", whole(platform::peak_resident_bytes()));
    r.emplace_back("footprint_bytes", whole(platform::resident_bytes()));
    return CommandResult::success(Value(std::move(r)));
}

constexpr CommandParam kWorldOpen[] = {
    {"world", "string", "the streamed world (a world document of the project)", true},
    {"x", "number", "camera position x before the chunks around it load"}, {"y", "number", "camera height"}, {"z", "number", "camera position z"},
    {"activate", "number", "the camera source's activate radius in cells (1)"}, {"load", "number", "its load radius (2)"},
    {"commits", "number", "chunk activations per frame (1)"}, {"lead", "number", "frames between a chunk's request and its activation (6)"}, {"hold_seconds", "number", "without a window: how long the open waits for the chunks around the camera (30); a window opens at once and streams them in"},
    {"proxy_radius", "number", "the far ring in cells (the client profile's; none without baked proxies)"},
    {"kept", "number", "chunks with edits, the selection or an open document that stay loaded away from the camera (16)"},
};
constexpr CommandParam kWorldClose[] = {{"discard", "bool", "close with unsaved edits, dropping them; they are kept"}, {"overwrite", "bool", "also replace files another program changed since; they are kept"}};
constexpr CommandParam kWorldSave[] = {{"without", "string", "documents to leave unsaved, separated by commas, when their files cannot be written; one that exchanged an object with them stays unsaved too (the answer's unsaved)", false}, {"overwrite", "bool", "replace files another program changed since the world was opened; they are kept", false}};
constexpr CommandParam kWorldNone[] = {{"", "", "", false}};
constexpr CommandParam kWorldOverlay[] = {{"show", "bool", "draw the resident chunks"}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads"}};
constexpr CommandParam kWorldFly[] = {
    {"flight", "string", "a flight file of jage streaming route", true}, {"width", "number", "target width in pixels (1920)"}, {"height", "number", "target height (1080)"},
    {"frames", "number", "fly only this many frames (0: all)"}, {"bound_ms", "number", "the frame time bound counted against (33.3)"}, {"csv", "string", "each frame's time into this file"},
};
// Two empties in two cells of 64 m converted into a world, opened, one moved across the border and back by undo, saved, closed.
bool probe_world() {
    platform::ScopedTempDir root_temp("world-probe");
    const std::string& root = root_temp.path();
    std::string error;
    bool ok = scene::Project::create(root, "probe", error);
    if (ok) {
        scene::Document doc;
        std::vector<scene::Issue> issues;
        ok = doc.load(platform::join(root, "scenes/main"), issues);
        for (int i = 0; ok && i < 2; ++i) {
            scene::Entity& e = doc.create("Probe " + std::to_string(i), {});
            core::json::Value t;
            core::json::ParseError pe;
            ok = core::json::parse(i == 0 ? R"({"position": [20.0, 0.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})" : R"({"position": [90.0, 0.0, 20.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", t, pe);
            e.components["Transform"] = std::move(t);
        }
        ok = ok && doc.save(platform::join(root, "scenes/main"), issues);
    }
    if (ok) {
        scene::Project project;
        streaming::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = 64;
        o.grid_set = true;
        o.count_x = 2;
        o.count_z = 1;
        streaming::ConvertResult r;
        ok = project.open(root, error) && streaming::convert_to_world(project, o, r, error) && r.units == 2;
    }
    bool native = false;
    for (const rhi::Backend b : rhi::available_backends()) native = native || b != rhi::Backend::Null;
    if (ok && !native) {
        // without a graphics backend the view cannot stream: the commands answer and refuse
        Session s;
        ok = s.open_project(root, error) && !s.run("world.status").value.find("open")->as_bool() && !s.run("world.save").ok;
    } else if (ok) {
        Session s;
        s.autosave_enabled = false;
        ok = s.open_project(root, error) && s.run("world.open", Value(Object{{"world", Value("w")}, {"x", Value(20.0)}, {"y", Value(10.0)}, {"z", Value(20.0)}})).ok;
        OpenDocument* d = ok ? s.load_scene("w/000_000", false, error) : nullptr;
        scene::LocalId probe;
        if (d != nullptr) for (const scene::LocalId id : d->doc->all()) if (d->doc->find(id)->name == "Probe 0") probe = id;
        ok = ok && probe.valid();
        if (ok) { s.set_active("w/000_000"); s.select({probe}, probe); }
        ok = ok && s.run("transform.move", Value(Object{{"x", Value(64.0)}})).ok && s.active()->name == "w/001_000";
        const Value st = ok ? s.run("world.status").value : Value();
        ok = ok && st.find("rehomes") != nullptr && st.find("rehomes")->as_int() == 1;
        ok = ok && s.run("edit.undo").ok && s.document("w/000_000")->doc->find(probe) != nullptr;
        ok = ok && s.run("world.save").ok && s.run("world.close").ok;
    }
    return ok;
}

}  // namespace

JAGE_TEST_SCENE_PROBE("world", "editor", &probe_world);

JAGE_EDITOR_COMMAND("world.open", "Open Streamed World", "File", "", "opens a streamed world and streams its chunks around the editor camera through the client residency", kWorldOpen, &world_open, true, false, true, None);
JAGE_EDITOR_COMMAND("world.close", "Close Streamed World", "File", "", "closes the streamed world and every chunk document it opened", kWorldClose, &world_close, true, false, true, None);
JAGE_EDITOR_COMMAND("world.save", "Save Streamed World", "File", "", "saves the world's edited documents with their moves journaled and drops its stale index; refused when another program changed their files", kWorldSave, &world_save, true, false, true, None);
JAGE_EDITOR_COMMAND("world.status", "Streamed World Status", "View", "", "the streamed world's residency, open and dirty documents, history and re-homes", kWorldNone, &world_status, true, false, false, None);
JAGE_EDITOR_COMMAND("world.overlay", "Resident Chunk Overlay", "View", "", "shows or hides the outlines of the streamed world's resident chunks", kWorldOverlay, &world_overlay, true, false, false, None);
JAGE_EDITOR_COMMAND("world.fly", "Fly Streamed World", "View", "", "flies a route file with the editor camera, one rendered frame per flight frame, and reports frame times, loads and memory", kWorldFly, &world_fly, true, false, false, None);

}  // namespace jage::editor
