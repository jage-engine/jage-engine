// source: own, manual 60 "Railways in Play"
#include "rail_service.hpp"
#include "rail_display.hpp"
#include "rail_detail.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scripting/service.hpp"
#include <atomic>
#include <charconv>
#include <mutex>
#include <set>

namespace jage::roads {
namespace {
using detail::Departure;
struct Request {
    std::uint64_t id = 0;
    RailPoint eye;
    double seconds = 0;
    bool ready = false;
};
std::mutex requests_mutex;
std::map<std::uint64_t,Request> requests;

std::uint32_t show(scripting::TextOutput out, JageWorld* world, const char* text, std::uint32_t size) {
    if (!world || !text || size < 2 || size > 256 || text[0] != '[') return out.copy("false");
    detail::RailFields fields{{text+1,size-1}};
    Request request;
    if (text[size-1] == ']' && fields.text.find(',') == std::string_view::npos) {
        if (!fields.take(request.id,']') || !fields.text.empty()) return out.copy("false");
        std::lock_guard lock(requests_mutex);
        const auto it = requests.find(scripting::world_of(world).id());
        return out.copy(it != requests.end() && it->second.id == request.id && it->second.ready ? "true" : "false");
    }
    auto& eye = request.eye;
    if (!fields.take(request.id,',') || !fields.take(eye.x,',') || !fields.take(eye.y,',') || !fields.take(eye.z,',') || !fields.take(request.seconds,']') ||
        !fields.text.empty() || !(request.seconds >= 0 && request.seconds <= 1e10 && std::abs(eye.x) <= 1e9 && std::abs(eye.z) <= 1e9 &&
                      std::abs(eye.y) <= 1e9) || !detail::rail_departure(request.id)) return out.copy("false");
    detail::rail_view(scripting::world_of(world),request.id,eye,request.seconds);
    return out.copy("true");
}

using ModelKey = std::pair<double,bool>;
ModelKey model_key(const Railway& r, const RailRoute& route) {
    const auto& t = r.tracks[route.service.start];
    return {t.gauge,t.suspended};
}

struct Model {
    struct Part {
        std::uint64_t mesh, material;
    };
    std::array<std::vector<Part>,4> parts;

    bool install(renderer::Renderer& renderer, std::uint64_t first, std::array<RailUpload,4>& data) {
        for (std::size_t i = 0; i < data.size(); ++i) {
            for (auto& batch : data[i].batches) {
                const auto id = renderer.create_mesh("rail/car");
                auto* mesh = renderer.dynamic_mesh(id);
                if (!mesh) return false;
                *mesh = std::move(batch.mesh);
                parts[i].push_back({id,first+batch.material});
            }
        }
        return true;
    }

    void release(renderer::Renderer& renderer) {
        for (auto& list : parts) for (auto part : list) renderer.destroy_mesh(part.mesh);
    }
};

struct Coach {
    std::array<ecs::Entity,10> entities{};
    const Model* shape = nullptr;
    bool visible = false;

    void release(ecs::World& world) {
        for (auto e : entities) if (e.valid() && world.alive(e)) world.destroy(e);
    }

    void place(ecs::World& world, const Model& model, const RailCar& car, const RailPoint* previous) {
        using namespace rail;
        if (shape && shape != &model) { release(world); entities = {}; }
        shape = &model;
        visible = true;
        std::size_t next = 0;
        const auto place_part = [&](std::size_t index, const RailFrame& pose, double scale = 1) {
            const auto rotation = rail_rotation(pose);
            for (const auto& part : model.parts[index]) {
                auto& e = entities[next++];
                if (!e.valid() || !world.alive(e)) {
                    e = world.create<scene::Transform,renderer::MeshRenderer>();
                    auto* mr = world.get<renderer::MeshRenderer>(e);
                    mr->mesh.id = part.mesh;
                    mr->material.id = part.material;
                }
                auto* tr = world.get<scene::Transform>(e);
                tr->position = rail_position(pose.centre);
                tr->rotation = rotation;
                tr->scale = {1,1,static_cast<float>(scale)};
            }
        };
        place_part(0,car.body);
        for (const auto& bogie : car.bogies) place_part(1,bogie);
        for (const auto& axle : car.axles) {
            const auto& f = axle.frame;
            const double radius = length(axle.left-axle.right) < 0.001 ? 0.25 : 0.46;
            const double c = dm::cos(axle.rotation), s = dm::sin(axle.rotation);
            place_part(2,{f.point(0,radius),f.forward*c-f.up*s,f.left,f.up*c+f.forward*s});
        }
        if (previous) {
            const auto axis = car.front-*previous;
            const auto left = cross({0,1,0},axis);
            place_part(3,frame((car.front+*previous)*0.5,axis,left),length(axis));
        }
    }
};

struct Fleet {
    std::map<ModelKey,Model> models;
    std::map<std::pair<std::size_t,std::size_t>,Coach> cars;

    void release(renderer::Renderer& renderer, ecs::World* world) {
        if (world) for (auto& [key,car] : cars) car.release(*world);
        for (auto& [key,model] : models) model.release(renderer);
    }

    void move(ecs::World& world, const Departure& state, RailPoint eye, double seconds) {
        const auto& r = state.railway;
        for (auto& [key,car] : cars) car.visible = false;
        for (std::size_t i = 0; i < state.routes.size(); ++i) {
            const auto& route = state.routes[i];
            const auto travel = route.motion(seconds).travel;
            const auto& model = models.at(model_key(r,route));
            RailPoint previous{};
            bool adjacent = false;
            for (std::size_t n = 0; n < route.service.cars; ++n) {
                const auto p = r.at(route,travel+route.train_length()-10-20*static_cast<double>(n)).centre;
                if (std::abs(p.x-eye.x) > 5000 || std::abs(p.z-eye.z) > 5000) { adjacent = false; continue; }
                if (n && !adjacent) previous = r.car(route,n-1,travel,travel).rear;
                const auto car = r.car(route,n,travel,travel);
                cars[{i,n}].place(world,model,car,n ? &previous : nullptr);
                previous = car.rear;
                adjacent = true;
            }
        }
        for (auto it = cars.begin(); it != cars.end();) {
            if (it->second.visible) { ++it; continue; }
            it->second.release(world);
            it = cars.erase(it);
        }
    }
};

struct CellState {
    RailLevel level;
    std::vector<std::size_t> switches, gates;
};

struct Layout {
    std::map<RailCell,CellState> cells;
    std::vector<double> blades, closures;
    std::set<ModelKey> models;
    std::shared_ptr<const RailIndex> index;
    std::shared_ptr<const Departure> state;
    RailPoint eye;
    std::shared_ptr<const detail::RailControls> controls;
    double seconds = 0, moving_until = 0;
};

struct Delivery {
    std::atomic<bool> ready{false};
    std::map<RailCell,RailUpload> cells;
    RailUpload street;
    std::map<ModelKey,std::array<RailUpload,4>> models;
    Layout next;
    bool replace_street = false;
    bool started = false;
    std::optional<RailSurfaces> tiles;
    Problems problems;
    bool ok = false;
};

struct Display {
    const ecs::World* owner = nullptr;
    std::uint64_t id = 0;
    std::shared_ptr<Delivery> pending;
    std::shared_ptr<const Layout> layout;
    std::map<RailCell,RailDraws> cells;
    RailDraws street;
    Fleet fleet;
    bool failed = false;
    double shown = -1;
    std::size_t builds = 0, car_builds = 0;

    void release(renderer::Renderer& renderer, ecs::World* world) {
        const auto drop = [&](RailDraws& draws) {
            if (world) draws.release(renderer,*world);
            else for (auto mesh : draws.meshes) renderer.destroy_mesh(mesh);
        };
        for (auto& [key,draws] : cells) drop(draws);
        drop(street);
        fleet.release(renderer,world);
    }

    void start(std::shared_ptr<const Departure> state, RailPoint position, double seconds) {
        if (!jobs::started()) return;
        pending = std::make_shared<Delivery>();
        pending->next.eye = position;
        pending->next.state = state;
        pending->next.seconds = seconds;
        jobs::JobDesc job;
        job.name = "railway cells";
        job.subsystem = "roads";
        job.background = job.top_level = true;
        job.fn = [work = pending,state = std::move(state),previous = layout] {
            if (!previous) work->tiles.emplace();
            auto& next = work->next;
            RailView view;
            view.eye = next.eye;
            const auto& r = state->railway;
            next.controls = state->controls();
            for (const auto& blade : next.controls->blades) {
                const double setting = blade.at(next.seconds);
                view.blades.push_back(setting);
                if (setting != static_cast<double>(blade.target))
                    next.moving_until = std::max(next.moving_until,blade.start+0.8);
            }
            view.closures = next.controls->closures;
            const bool same = previous && (previous->state == state ||
                (previous->state->ground == state->ground && previous->state->layout == state->layout));
            work->replace_street = !same;
            next.index = same ? previous->index : std::make_shared<RailIndex>(r);
            view.index = next.index.get();
            std::set<RailCell> retained;
            if (same) for (const auto& [key,cell] : previous->cells) {
                if (cell.level == RailLevel::full && previous->eye != view.eye) continue;
                if (std::ranges::any_of(cell.switches,[&](auto i) { return previous->blades[i] != view.blades[i]; })) continue;
                if (std::ranges::any_of(cell.gates,[&](auto i) { return previous->closures[i] != view.closures[i]; })) continue;
                retained.insert(key);
            }
            view.retain = [&](RailCell key, RailLevel level) {
                if (!retained.contains(key)) return false;
                const auto& old = previous->cells.at(key);
                if (old.level != level) return false;
                next.cells.try_emplace(key,old);
                return true;
            };
            RailMeshes chunks;
            work->ok = rail_meshes(r,view,chunks,work->problems);
            next.blades = std::move(view.blades);
            next.closures = std::move(view.closures);
            for (auto& [key,chunk] : chunks) {
                next.cells[key] = {chunk.level,std::move(chunk.switches),std::move(chunk.gates)};
                if (!work->cells[key].prepare(chunk)) work->ok = false;
            }
            for (const auto& route : state->routes) {
                const auto key = model_key(r,route);
                if (!next.models.insert(key).second || (previous && previous->models.contains(key))) continue;
                auto it = work->models.try_emplace(key).first;
                const auto parts = rail_car_parts(r.tracks[route.service.start]);
                for (std::size_t i = 0; i < parts.size(); ++i)
                    if (!it->second[i].prepare(parts[i])) work->ok = false;
            }
            if (!same && std::any_of(r.crossings.begin(),r.crossings.end(),[](const auto& c) { return !c.diamond; })) {
                auto surface = build_street(state->network,state->kinds,[&](XZ) { return state->ground; },work->problems);
                if (!work->street.prepare(rail_street(surface))) work->ok = false;
            }
            work->ready.store(true,std::memory_order_release);
        };
        jobs::run(std::move(job));
    }

    void update(renderer::Renderer& renderer, ecs::World& world, RailMaterials& materials,
                const std::shared_ptr<const Departure>& state, const Request& request) {
        if (failed) return;
        if (pending && pending->ready.load(std::memory_order_acquire)) {
            auto& result = *pending;
            if (!result.started) {
                result.started = true;
                for (const auto& issue : result.problems) core::emit(core::Severity::Warning,"roads",issue.sentence);
                if (!result.ok || (!materials.sleeper && !materials.bind(renderer,0x71a10fbc93132c00ull,std::move(*result.tiles)))) {
                    failed = true;
                    pending.reset();
                    return;
                }
            }
            for (auto& [key,data] : result.models) {
                if (!fleet.models[key].install(renderer,materials.first,data)) { failed = true; pending.reset(); return; }
                ++car_builds;
            }
            result.models.clear();
            for (int budget = 2; budget && !result.cells.empty(); --budget) {
                auto it = result.cells.begin();
                if (!materials.upload(renderer,world,std::move(it->second),cells[it->first])) return;
                ++builds;
                result.cells.erase(it);
            }
            if (result.cells.empty()) {
                if (result.replace_street && !materials.upload(renderer,world,std::move(result.street),street)) return;
                for (auto it = cells.begin(); it != cells.end();) {
                    if (result.next.cells.contains(it->first)) { ++it; continue; }
                    it->second.release(renderer,world);
                    it = cells.erase(it);
                }
                layout = std::make_shared<Layout>(std::move(result.next));
                shown = -1;
                pending.reset();
            }
        }
        if (!pending) {
            const bool moved = !layout || std::abs(layout->eye.x-request.eye.x) >= 8 || std::abs(layout->eye.z-request.eye.z) >= 8;
            if (moved || layout->state != state || layout->controls != state->controls() ||
                (layout->moving_until > layout->seconds && request.seconds != layout->seconds))
                start(state,moved ? request.eye : layout->eye,request.seconds);
        }
        if (!layout || layout->state != state || shown == request.seconds) return;
        fleet.move(world,*state,request.eye,request.seconds);
        for (auto it = fleet.models.begin(); it != fleet.models.end();) {
            if (layout->models.contains(it->first)) { ++it; continue; }
            it->second.release(renderer);
            it = fleet.models.erase(it);
        }
        shown = request.seconds;
    }
};

class RailSource final : public renderer::ProceduralSource {
    renderer::Renderer& renderer_;
    RailMaterials materials_;
    std::map<std::uint64_t,Display> displays_;
public:
    detail::RailDisplayStats stats(std::uint64_t id) const {
        const auto it = displays_.find(id);
        if (it == displays_.end()) return {};
        const auto& d = it->second;
        detail::RailDisplayStats stats{d.cells.size(),d.builds,d.car_builds,d.pending != nullptr};
        if (!d.cells.empty() && !d.cells.begin()->second.entities.empty()) stats.distant = d.cells.begin()->second.entities.front();
        if (!d.fleet.models.empty() && !d.fleet.models.begin()->second.parts[0].empty()) {
            stats.mesh = d.fleet.models.begin()->second.parts[0].front().mesh;
            stats.version = renderer_.dynamic_mesh(stats.mesh)->vertex_version();
        }
        return stats;
    }
    explicit RailSource(renderer::Renderer& renderer) : renderer_(renderer) {}
    ~RailSource() override {
        for (auto& [key,display] : displays_) display.release(renderer_,nullptr);
        if (materials_.sleeper) renderer_.destroy_mesh(materials_.sleeper);
        if (materials_.timber) renderer_.destroy_mesh(materials_.timber);
    }
    void collect(renderer::Renderer&, const renderer::ProceduralView&, std::vector<renderer::ProceduralDraw>&) override {}
    void record(renderer::Renderer&, const renderer::ProceduralView&, std::vector<rendergraph::ResourceUse>&) override {}
    bool unsettled() const noexcept override {
        for (const auto& [id,display] : displays_) if (display.pending) return true;
        return false;
    }
    bool draws_nothing(ecs::World& world) const override {
        std::lock_guard lock(requests_mutex);
        return !requests.contains(world.id()) && !displays_.contains(world.id());
    }
    void begin_frame(renderer::Renderer& renderer, ecs::World& world, const renderer::RenderSettings&) override {
        const auto id = world.id();
        Request request;
        {
            std::lock_guard lock(requests_mutex);
            const auto found = requests.find(id);
            if (found != requests.end()) request = found->second;
        }
        if (!request.id && displays_.empty()) return;
        const auto state = detail::rail_departure(request.id);
        for (auto it = displays_.begin(); it != displays_.end();) {
            const bool mine = it->first == id;
            std::uint64_t live = 0;
            if (mine ? state != nullptr : ecs::world_live_slot(it->second.owner,&live) && live == it->first) {
                ++it;
                continue;
            }
            it->second.release(renderer,mine ? &world : nullptr);
            if (!mine) {
                std::lock_guard lock(requests_mutex);
                requests.erase(it->first);
            }
            it = displays_.erase(it);
        }
        if (!state) {
            std::lock_guard lock(requests_mutex);
            const auto it = requests.find(id);
            if (it != requests.end() && it->second.id == request.id) requests.erase(it);
            return;
        }
        auto& display = displays_[id];
        display.owner = &world;
        if (display.id != request.id) display.failed = false;
        display.id = request.id;
        display.update(renderer,world,materials_,state,request);
        std::lock_guard lock(requests_mutex);
        const auto current = requests.find(id);
        if (current != requests.end() && current->second.id == request.id && current->second.eye == request.eye)
            current->second.ready = !display.pending && !display.failed && display.layout && display.layout->state == state;
    }
};

std::mutex sources_mutex;
std::map<renderer::Renderer*,std::unique_ptr<RailSource>> sources;

void extension(renderer::Renderer& renderer, bool attach) {
    std::lock_guard lock(sources_mutex);
    if (attach) {
        auto& entry = sources[&renderer];
        if (entry) return;
        entry = std::make_unique<RailSource>(renderer);
        renderer.add_procedural_source(entry.get());
    } else if (const auto it = sources.find(&renderer); it != sources.end()) {
        renderer.remove_procedural_source(it->second.get());
        sources.erase(it);
    }
}

[[maybe_unused]] const bool installed = (renderer::register_renderer_extension(&extension),true);
}  // namespace

void detail::rail_view(ecs::World& world, std::uint64_t id, RailPoint eye, double seconds) {
    std::lock_guard lock(requests_mutex);
    auto& request = requests[world.id()];
    request = {id,eye,seconds,request.ready && request.id == id && request.eye == eye};
}

renderer::ProceduralSource& detail::rail_source(renderer::Renderer& renderer) {
    std::lock_guard lock(sources_mutex);
    return *sources.at(&renderer);
}

detail::RailDisplayStats detail::rail_stats(renderer::Renderer& renderer, std::uint64_t world) {
    std::lock_guard lock(sources_mutex);
    return sources.at(&renderer)->stats(world);
}
}  // namespace jage::roads

JAGE_SCRIPT_SERVICE("rail-view","Display a prepared railway at the simulation time (manual 60)",&jage::roads::show);
