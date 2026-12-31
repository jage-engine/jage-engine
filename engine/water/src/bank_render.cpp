#include "bank_asset.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
#include <mutex>
#include <set>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/paint_pattern.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/terrain/render.hpp"
#include "jage/vegetation/render.hpp"

namespace jage::water::detail {
namespace {
namespace rn = renderer;
namespace veg = vegetation;
using Tiles = terrain::TerrainRenderer;
using Plants = veg::VegetationRenderer;
using Key = std::pair<std::uint64_t,std::uint64_t>;
using Chunk = std::shared_ptr<const BankChunk>;
using Geometry = std::map<std::string,std::array<Stone,3>>;
using scene::paint::mix;

struct Applied {
    BankPaint<std::uint8_t> gravel;
    BankPaint<std::uint32_t> plants;
};
struct Unit {
    std::shared_ptr<WaterAsset<BankChunk>> job;
    Chunk ready;
    std::uint64_t serial = 0, ground = 0;
    Applied applied;
    bool planted = false;
};
struct Body {
    std::uint64_t key = 0, tiles = 0, vegetation = 0, identity = 0;
    std::shared_ptr<BankAsset> binding;
    std::shared_ptr<WaterAsset<Layout>> job;
    std::shared_ptr<const Layout> layout;
    std::map<BankCell,Unit> units;
    bool busy = true;
};

std::map<std::string,std::uint8_t> covers(const Plants& plants) {
    std::map<std::string,std::uint8_t> names;
    const auto& table = plants.cover_table();
    for (std::size_t i = 0; i < table.covers.size(); ++i) {
        const auto& c = table.covers[i];
        if (c.shares[0] <= 0 || c.shares[1] > 0 || c.plants[0] >= table.plants.size()) continue;
        const auto name = schema::intern_text(table.plants[c.plants[0]].name);
        if (!name.empty()) names.emplace(name,static_cast<std::uint8_t>(i+1));
    }
    return names;
}
void warn_once(std::set<std::string>& warnings, std::string what, const std::map<std::string,std::uint8_t>& names) {
    if (!warnings.insert(what).second) return;
    what += " is missing. Available names:";
    for (const auto& pair : names) what += " " + pair.first;
    core::emit(core::Severity::Warning,"water",what + (names.empty() ? " none" : "") + ", choose one in the rule");
}

// Only empty cells and the unpainted base layer take a mark. A different value on removal belongs to its author.
void marks(BankCell cell, Tiles& tiles, Plants* plants, Unit& unit, const BankRule* rule, std::set<std::string>& warnings) {
    const auto x = static_cast<std::uint32_t>(cell.x), z = static_cast<std::uint32_t>(cell.z);
    const auto tile = tiles.snapshot(x,z);
    if (!tile || !unit.ready) return;
    const std::uint32_t q = tile->samples-1;
    auto& held = unit.applied;
    std::string error;
    auto surface = tile->surface;
    std::vector<std::uint32_t> words;
    const bool live = plants && plants->resident().streamed(cell.x,cell.z);
    const veg::CellRect rect{0,0,q,q};
    if (live && !plants->get_cells(cell.x,cell.z,rect,words,error)) words.clear();
    bool cells_changed = false;
    if (!rule) {
        held.gravel.clear(surface);
        cells_changed = held.plants.clear(words);
    } else {
        const auto available = plants ? covers(*plants) : std::map<std::string,std::uint8_t>{};
        std::map<std::string,std::uint8_t> layers;
        for (const auto& name : tiles.block().layers) layers.emplace(name,static_cast<std::uint8_t>(layers.size()));
        for (const auto& m : unit.ready->marks) {
            if (m.band >= rule->bands.size() || m.x >= q || m.z >= q) continue;
            const auto& b = rule->bands[m.band];
            const std::size_t i = std::size_t{m.z+1}*(q+2)+m.x+1, j = std::size_t{m.z}*q+m.x;
            if (surface[i] == terrain::kCutQuad) continue;
            if (!b.layer.empty()) {
                const auto it = layers.find(b.layer);
                if (it == layers.end()) { warn_once(warnings,"Terrain layer " + b.layer,layers); continue; }
                if (tile->blend.empty() || !tile->blend[i]) held.gravel.put(surface,i,it->second);
            } else if (!b.plant.empty()) {
                auto it = available.find(b.plant);
                if (it == available.end()) { warn_once(warnings,"Grass cover " + b.plant,available); continue; }
                cells_changed |= held.plants.put(words,j,veg::cell_word({it->second,m.density,m.growth,0}));
            }
        }
        unit.planted = live;
    }
    const auto last = static_cast<std::int32_t>(q-1);
    if (surface != tile->surface && !tiles.update_surface(x,z,{0,0,last,last},surface,error,tile->blend)) core::emit(core::Severity::Warning,"water",error);
    if (cells_changed && plants && !plants->set_cells(cell.x,cell.z,rect,words,error)) core::emit(core::Severity::Warning,"water",error);
}

class Banks final : public rn::ProceduralSource {
    rn::Renderer& r_;
    std::map<Key,Body> bodies_;
    std::map<std::string,std::array<std::uint64_t,3>> meshes_;
    std::array<std::uint64_t,8> materials_{};
    std::set<std::string> warnings_;
    std::shared_ptr<WaterAsset<Geometry>> geometry_;
    std::shared_ptr<const Geometry> library_;
    std::uint64_t stamp_ = 0, origin_ = 0, world_ = 0;
    const streaming::Residency* residency_ = nullptr;
    Tiles* terrain_ = nullptr;
    Plants* plants_ = nullptr;

    bool models() {
        if (library_) return true;
        if (geometry_) {
            library_ = geometry_->read();
            return library_ != nullptr;
        }
        geometry_ = std::make_shared<WaterAsset<Geometry>>(1);
        prepare_water_asset(false,[asset = geometry_](std::string&) {
            auto geometry = std::make_shared<Geometry>();
            for (const char* name : {"round","broken","block"}) for (unsigned i = 0; i < 4; ++i) {
                auto& levels = (*geometry)[name+std::to_string(i)];
                for (unsigned k = 0; k < levels.size(); ++k) levels[k] = bank_stone(name,i,k);
            }
            asset->publish(geometry);
            return true;
        });
        return false;
    }
    std::uint64_t material(std::uint32_t tone) {
        if (materials_[tone]) return materials_[tone];
        const bool wet = tone >= 4;
        const float grey = (0.18f + 0.036f * float(tone%4)) * (wet ? 0.71f : 1);
        rn::RuntimeMaterial m("Lit");
        (void)m.set_color("_BaseColor",{grey*1.03f,grey,grey*0.94f,1});
        (void)m.set_float("_Smoothness",wet ? 0.32f : 0.05f);
        return materials_[tone] = r_.create_material("bank-stone-"+std::to_string(tone),m);
    }
    std::uint64_t mesh(const std::string& name, unsigned level) {
        auto& handle = meshes_[name][level];
        if (!handle) {
            const auto it = library_->find(name);
            if (it == library_->end()) return 0;
            const auto& shape = it->second[level];
            handle = r_.create_mesh("bank-"+name+"-"+std::to_string(level));
            auto* dm = r_.dynamic_mesh(handle);
            if (!dm) return 0;
            (void)dm->set_index_format(rn::IndexFormat::UInt32);
            (void)dm->set_positions(shape.positions);
            (void)dm->set_normals(shape.normals);
            (void)dm->set_tangents(shape.tangents);
            (void)dm->set_uvs(0,shape.uv);
            dm->set_submesh_count(1);
            (void)dm->set_indices(shape.indices,0);
        }
        return rn::Renderer::submesh_id(handle,0);
    }
    void install(ecs::World& w, const Layout& layout, Unit& unit) {
        const auto origin = r_.scene_origin_flat();
        rn::detail::InstanceChunk data;
        data.world = w.id();
        for (const auto& p : unit.ready->pieces) {
            const auto* name = piece_model(layout,p);
            if (!name) continue;
            const auto position = Vec3{float(double(p.position.x)-origin.x),float(double(p.position.y)-origin.y),float(double(p.position.z)-origin.z)};
            const auto transform = scene::Mat4::trs(position,p.rotation,{p.scale,p.scale,p.scale});
            const auto key = mix(unit.serial,p.id);
            const auto add = [&](const scene::Mat4& matrix, std::uint64_t mesh_id, std::uint64_t material_id, std::uint32_t part) -> rn::ExtractedInstance& {
                auto& row = data.instances.emplace_back();
                row.entity = ecs::Entity::from_id(mix(key,part) | (1ull<<62));
                row.world = matrix;
                row.mesh_key = row.renderer_mesh = mesh_id;
                row.material_key = material_id;
                return row;
            };
            if (auto model = layout.models.find(*name); model != layout.models.end()) {
                std::uint32_t i = 0;
                for (const auto& part : model->second) {
                    (void)r_.await_mesh(part.mesh);
                    (void)r_.await_material(part.material);
                    add(transform*part.local,part.mesh,part.material,i++);
                }
                continue;
            }
            auto& group = data.groups.emplace_back();
            group.entity = key | (1ull<<62);
            group.world = transform;
            for (const float height : {0.064f,0.015f,0.0015f}) group.group.levels.push_back({height,0});
            const auto shape = *name+std::to_string(p.variant%4);
            const auto tone = static_cast<std::uint32_t>(p.id%4) + (p.variant >= 256 ? 4u : 0u);
            for (unsigned k = 0; k < 3; ++k) {
                auto& row = add(transform,mesh(shape,k),material(tone),k);
                row.lod_group = group.entity;
                row.lod_level = k;
            }
        }
        rn::detail::InstanceChunk::put(r_.extractor(),unit.serial,std::move(data));
    }
    void remove(BankCell cell, Unit& u, Tiles* tiles, Plants* plants) {
        if (tiles && u.ready && !u.ready->marks.empty()) marks(cell,*tiles,plants,u,nullptr,warnings_);
        rn::detail::InstanceChunk::erase(r_.extractor(),u.serial);
    }
    void update(ecs::World& w, Body& b, Tiles* tiles, Plants* plants) {
        if (!b.layout || !models()) return;
        const auto revision = tiles ? tiles->tile_revision() : residency_ ? residency_->counters().transitions : 0;
        const auto vegetation = plants ? plants->resident().generation() : 0;
        if (!b.busy && revision == b.tiles && vegetation == b.vegetation) return;
        b.busy = false;
        const auto& layout = *b.layout;
        const auto present = [&](BankCell cell) {
            if (tiles) return tiles->resident(static_cast<std::uint32_t>(cell.x),static_cast<std::uint32_t>(cell.z));
            if (!residency_) return true;
            const auto chunk = residency_->index()->chunk_at(cell.x,cell.z);
            return chunk != streaming::kNoChunk && residency_->activated(chunk);
        };
        std::set<BankCell> changed;
        for (auto it = b.units.begin(); it != b.units.end();) {
            const auto tile = layout.plan.find(it->first);
            if (tile != layout.plan.end() && present(it->first)) {
                const auto& u = it->second;
                if (tiles && tiles->snapshot(static_cast<std::uint32_t>(it->first.x),static_cast<std::uint32_t>(it->first.z))->ground_revision != u.ground)
                    changed.insert(it->first);
                else if ((u.ready && u.ready->source == tile->second.source) || (u.job && u.job->id() == tile->second.source)) { ++it; continue; }
            }
            remove(it->first,it->second,tiles,plants);
            it = b.units.erase(it);
        }
        for (const auto& [cell,tile] : layout.plan) {
            if (!present(cell)) continue;
            auto& u = b.units[cell];
            if (u.ready) {
                if (tiles && !u.planted && plants && plants->resident().streamed(cell.x,cell.z)) marks(cell,*tiles,plants,u,&layout.rule,warnings_);
                continue;
            }
            if (tiles && !u.job) u.ground = tiles->snapshot(static_cast<std::uint32_t>(cell.x),static_cast<std::uint32_t>(cell.z))->ground_revision;
            if (auto it = layout.chunks.find(cell); !u.job && !changed.contains(cell) && it != layout.chunks.end()) u.ready = it->second;
            else if (u.job) u.ready = u.job->read();
            else if (tiles) {
                const auto snapshot = tiles->snapshot(static_cast<std::uint32_t>(cell.x),static_cast<std::uint32_t>(cell.z));
                u.job = std::make_shared<WaterAsset<BankChunk>>(tile.source);
                prepare_water_asset(false,[asset=u.job,snapshot,cell,source=b.layout,block=tiles->block()](std::string&) {
                    auto chunk = from_tile(*source,cell,block,snapshot->codes,snapshot->surface);
                    asset->publish(std::make_shared<BankChunk>(std::move(chunk)));
                    return true;
                });
            } else {
                u.job = std::make_shared<WaterAsset<BankChunk>>(tile.source);
                prepare_water_asset(false,[asset=u.job,cell,source=b.layout](std::string&) {
                    auto chunk = lay_bank(source->rule,source->plan.at(cell),source->edits);
                    asset->publish(std::make_shared<BankChunk>(std::move(chunk)));
                    return true;
                });
            }
            if (!u.ready) { b.busy = true; continue; }
            u.serial = (mix(b.identity,tile.seed) & ((1ull<<62)-1)) | (1ull<<62);
            install(w,layout,u);
            if (tiles) marks(cell,*tiles,plants,u,&layout.rule,warnings_);
        }
        b.tiles = revision;
        b.vegetation = plants ? plants->resident().generation() : 0;
    }
    void sync(ecs::World& w, ecs::Entity e, Tiles* tiles, Plants* plants, const std::shared_ptr<const LakeShape>& outline) {
        const auto& water = *w.get_read<Water>(e);
        auto& state = bodies_[{w.id(),e.id()}];
        const auto binding = bank_asset(w,e);
        auto context = binding ? binding->read() : nullptr;
        if (binding && !context) return;
        auto m = scene::world_matrix(w,e);
        const auto origin = r_.scene_origin_flat();
        m.m[12] += float(origin.x); m.m[13] += float(origin.y); m.m[14] += float(origin.z);
        const auto* path = w.get_read<spline::Spline>(e);
        const auto* sweep = w.get_read<spline::SplineSweep>(e);
        auto key = mix(mix(water.bank_seed,water.bank_rule.hash),water.bank_edits.hash);
        key = core::xxh64(&m,sizeof m,key);
        if (outline) key = mix(key, outline->key);
        key = mix(key,water.kind == WaterKind::River && path && sweep ? mix(spline::spline_hash(*path),spline::sweep_hash(*sweep)) : core::xxh64(&water.size,sizeof water.size));
        if (state.key != key || state.binding != binding) {
            state.key = key; state.binding = binding;
            state.identity = e.id();
            BankBody input;
            input.water = water;
            input.outline = outline;
            input.matrix = m;
            const auto* stable = w.get_read<ecs::StableId>(e);
            input.id = stable && stable->value ? stable->value : mix(water.bank_seed,0);
            if (path) input.path = *path;
            if (sweep) input.sweep = *sweep;
            state.job = std::make_shared<WaterAsset<Layout>>(key);
            auto ctx = context ? std::make_shared<BankContext>(*context) : std::make_shared<BankContext>();
            if (tiles) { ctx->terrain = tiles->block(); ctx->grid = tiles->grid(); ctx->streamed = true; }
            else if (residency_) {
                const auto& g = residency_->index()->grid();
                ctx->grid.origin_x = g.origin_x; ctx->grid.origin_z = g.origin_z;
                ctx->grid.cell = g.cell;
                ctx->grid.count_x = static_cast<std::uint32_t>(g.nx); ctx->grid.count_z = static_cast<std::uint32_t>(g.nz);
                ctx->streamed = true;
            }
            prepare_water_asset(false,[input = std::move(input),ctx,job=state.job,old=state.layout](std::string& error) {
                auto layout = std::make_shared<Layout>();
                if (!build_bank(input,*ctx,old.get(),*layout,error)) {
                    job->publish(std::make_shared<Layout>());
                    return false;
                }
                job->publish(layout);
                return true;
            });
        }
        if (state.job) if (auto result = state.job->read()) {
            state.layout = std::move(result);
            state.job.reset(); state.busy = true;
            if (!tiles) for (const auto& band : state.layout->rule.bands) {
                if (!band.layer.empty()) warn_once(warnings_,"Terrain layer " + band.layer,{});
                if (!band.plant.empty()) warn_once(warnings_,"Grass cover " + band.plant,{});
            }
        }
        update(w,state,tiles,plants);
    }
public:
    explicit Banks(rn::Renderer& r) : r_(r) {}
    ~Banks() override {
        for (const auto& body : bodies_) for (const auto& u : body.second.units) rn::detail::InstanceChunk::erase(r_.extractor(),u.second.serial);
        for (const auto& pair : meshes_) for (auto id : pair.second) if (id) (void)r_.destroy_mesh(id);
        for (auto id : materials_) if (id) (void)r_.destroy_material(id);
    }
    void begin_frame(rn::Renderer&, ecs::World& w, const rn::RenderSettings&) override {
        const auto origin = r_.scene_origin_flat();
        const auto anchor = core::xxh64(&origin,sizeof origin);
        auto* tiles = Tiles::of(r_);
        auto* plants = Plants::of(r_);
        const auto* stream = tiles ? nullptr : streaming::residency_of(w);
        if (stream && (!stream->index() || stream->index()->kind() != streaming::IndexKind::Grid)) stream = nullptr;
        const bool reset = w.id() != world_ || tiles != terrain_ || plants != plants_ || stream != residency_;
        residency_ = stream;
        const auto stamp = mix(mix(w.id(),w.restores()),mix(anchor,water_asset_revision()));
        auto change = mix(stamp,mix(tiles ? tiles->tile_revision() : stream ? stream->counters().transitions : 0,plants ? plants->resident().generation() : 0));
        for (auto type : {ecs::type_id<Water>(),ecs::type_id<LakeOutline>(),ecs::type_id<spline::Spline>(),ecs::type_id<spline::SplineSweep>(),
                          ecs::type_id<scene::Transform>(),ecs::type_id<scene::AffineTransform>(),ecs::type_id<scene::LocalToWorld>(),
                          ecs::type_id<ecs::StableId>()}) change = mix(change,w.writes(type));
        w.arm_writes();
        if (!reset && change == stamp_) return;
        stamp_ = change;
        const bool shifted = !reset && anchor != origin_;
        origin_ = anchor;
        std::unordered_map<std::uint64_t, std::shared_ptr<const LakeShape>> outlines;
        std::vector<ecs::Entity> all;
        ecs::Query q(w,ecs::QueryDesc{{ecs::type_id<Water>()},{},{},{},false});
        for (auto& v : q.chunks()) {
            auto rows = v.get_read<Water>();
            for (std::uint32_t i = 0; i < v.count; ++i)
                if (v.enabled(i) && (!rows[i].bank_rule.empty() || !rows[i].bank_edits.empty())) {
                    const auto e = v.entities()[i];
                    all.push_back(e);
                    if (rows[i].kind == WaterKind::Lake && v.archetype->has(ecs::type_id<LakeOutline>())) {
                        const auto m = scene::world_matrix(w, e);
                        outlines[e.id()] = lake_shape_of(w, v, i, {std::hypot(m.m[0], m.m[2]), 1, std::hypot(m.m[8], m.m[10])});
                    }
                }
        }
        for (auto it = bodies_.begin(); it != bodies_.end();) {
            if (!reset && std::find(all.begin(),all.end(),ecs::Entity::from_id(it->first.second)) != all.end()) {
                if (shifted && it->second.layout)
                    for (auto& pair : it->second.units) if (pair.second.ready) install(w,*it->second.layout,pair.second);
                ++it;
                continue;
            }
            for (auto& [cell,u] : it->second.units) remove(cell,u,terrain_ == tiles ? tiles : nullptr,plants_ == plants ? plants : nullptr);
            it = bodies_.erase(it);
        }
        world_ = w.id();
        terrain_ = tiles;
        plants_ = plants;
        for (auto e : all) {
            const auto shape = outlines.find(e.id());
            sync(w, e, tiles, plants, shape == outlines.end() ? nullptr : shape->second);
        }
    }
    void collect(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::ProceduralDraw>&) override {}
    void record(rn::Renderer&,const rn::ProceduralView&,std::vector<rendergraph::ResourceUse>&) override {}
    [[nodiscard]] bool draws_nothing(ecs::World& w) const override {
        return bodies_.empty() && ecs::Query(w,ecs::QueryDesc{{ecs::type_id<Water>()},{},{},{},false}).entity_count() == 0;
    }
};

void extension(rn::Renderer& r, bool attach) {
    static std::mutex mutex;
    static std::map<rn::Renderer*,std::unique_ptr<Banks>> all;
    const std::lock_guard lock(mutex);
    if (attach) {
        auto& banks = all[&r];
        banks = std::make_unique<Banks>(r);
        r.add_procedural_source(banks.get());
    } else if (auto it = all.find(&r); it != all.end()) {
        r.remove_procedural_source(it->second.get());
        all.erase(it);
    }
}
[[maybe_unused]] const bool installed = (rn::register_renderer_extension(&extension),true);
}  // namespace
}  // namespace jage::water::detail
