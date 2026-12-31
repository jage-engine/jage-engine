#include "road_window.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include "jage/assets/mesh.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/scene/commands.hpp"
#include "jage/ui/drag.hpp"

namespace jage::editor::road_window {
namespace sc = jage::scene;
namespace {
constexpr std::array<std::string_view,7> choices{"Auto","Round","Island","Split","Narrow","StepBack","Stand"};

std::string object_id(const sc::Entity& e) { return "object"+sc::stable_ref_text(e.stable); }
float scalar(const Value& v, std::size_t i, float fallback = 0) {
    return i < v.as_array().size() ? static_cast<float>(v.as_array()[i].as_double()) : fallback;
}
schema::Vec3 vector3(const Value& v, float fallback = 0) {
    return {scalar(v,0,fallback),scalar(v,1,fallback),scalar(v,2,fallback)};
}

CommandResult object(Session& s, const CommandArgs& args) {
    auto* active = s.active();
    const auto id = sc::LocalId::parse(args.str("id"));
    const auto* entity = active ? active->doc->find(id) : nullptr;
    if (!entity) return CommandResult::fail("Choose an object of the active scene");
    const auto scene_id = object_id(*entity);
    const auto components = prefab_effective_root_components(s,*entity);
    const auto key = args.str("field");
    std::vector<sc::Command> steps;
    if (const auto* at = args.get("at")) {
        const auto& a = at->as_array();
        if (a.size() != 2 || !a[0].is_number() || !a[1].is_number() || std::abs(a[0].as_double()) > 1e9 || std::abs(a[1].as_double()) > 1e9)
            return CommandResult::fail("Supply world x and z in metres");
        const auto world = prefab_world_matrix(s,*active->doc,id);
        const auto parent = entity->parent.valid() ? prefab_world_matrix(s,*active->doc,entity->parent) : sc::Mat4{};
        const auto p = parent.inverse().transform_point({scalar(*at,0),world.at(1,3),scalar(*at,1)});
        auto transform = components.contains("Transform") ? components.at("Transform") : Value(Object{});
        transform.set("position",Array{static_cast<double>(p.x),static_cast<double>(p.y),static_cast<double>(p.z)});
        append_transform(steps,*entity,std::move(transform));
    }
    const auto* value = args.get("value");
    if (key.empty() != (value == nullptr) || (!key.empty() && key != "tag" && key != "clear" && key != "lane" && key != "answer"))
        return CommandResult::fail("Choose a road setting for the object and supply its value");
    if (!components.contains("RoadNeeds")) {
        Value needs = Object{};
        if (value) needs.set(key,*value);
        steps.push_back(sc::cmd_set_component(id,"RoadNeeds",std::move(needs)));
    } else if (value) {
        std::string error;
        if (!prefab_property_commands(s,*entity,"RoadNeeds",key,*value,steps,error))
            steps.push_back(sc::cmd_set_property(id,"RoadNeeds",key,*value));
        if (!error.empty()) return CommandResult::fail(error);
    }
    if (!steps.empty()) {
        const auto result = s.apply(sc::cmd_batch(std::move(steps)));
        if (!result.ok) return CommandResult::fail(result.reason);
    }
    auto& st = state(s);
    st.selected = {scene_id,{},position(field(args.params,"at"))};
    st.refresh = st.drawing != nullptr;
    s.touch("roads");
    return CommandResult::success(Object{{"id",id.str()}});
}
constexpr CommandParam params[] = {{"id","string","Object in the active scene",true},{"at","array","World x and z in metres"},
    {"field","string","RoadNeeds tag, clear, lane or answer"},{"value","any","Value for the field"}};
JAGE_EDITOR_COMMAND("roads.object","Road Object","Tools","","Place an object or change its RoadNeeds",params,&object,true,true,true,None);

// Project only the bottom two metres, including edges that cross the top of the band.
struct Bounds {
    double sn, cs, bottom = 1e30, low = 1e30, high = -1e30, first = 1e30, last = -1e30;
    void add(schema::Vec3 p) {
        if (static_cast<double>(p.y) > bottom+2.00001) return;
        const double x = static_cast<double>(p.x)*cs-static_cast<double>(p.z)*sn, z = static_cast<double>(p.x)*sn+static_cast<double>(p.z)*cs;
        low = std::min(low,x);
        high = std::max(high,x);
        first = std::min(first,z);
        last = std::max(last,z);
    }
    void edge(schema::Vec3 a, schema::Vec3 b) {
        if (a.y > b.y) std::swap(a,b);
        if (static_cast<double>(a.y) > bottom+2 || static_cast<double>(b.y) <= bottom+2) return;
        const auto f = static_cast<float>((bottom+2-static_cast<double>(a.y))/static_cast<double>(b.y-a.y));
        add({std::lerp(a.x,b.x,f),a.y,std::lerp(a.z,b.z,f)});
    }
    void box(const sc::Mat4& world) {
        std::array<schema::Vec3,8> points;
        for (std::size_t i = 0; i < points.size(); ++i) {
            points[i] = world.transform_point({i&1 ? .5f : -.5f,i&2 ? .5f : -.5f,i&4 ? .5f : -.5f});
            bottom = std::min(bottom,static_cast<double>(points[i].y));
        }
        for (std::size_t i = 0; i < points.size(); ++i) {
            add(points[i]);
            for (std::size_t j = 1; j <= 4; j *= 2) if (!(i&j)) edge(points[i],points[i|j]);
        }
    }
    void mesh(const sc::Mat4& world, const std::vector<assets::MeshPrimitive>& parts) {
        for (const auto& part : parts) for (const auto& p : part.positions)
            bottom = std::min(bottom,static_cast<double>(world.transform_point({p.x,p.y,p.z}).y));
        for (const auto& part : parts) {
            const auto at = [&](std::size_t i) {
                const auto& p = part.positions[i];
                return world.transform_point({p.x,p.y,p.z});
            };
            for (std::size_t i = 0; i < part.positions.size(); ++i) add(at(i));
            for (std::size_t i = 0; i+2 < part.indices.size(); i += 3) for (std::size_t j = 0; j < 3; ++j) {
                const auto a = part.indices[i+j], b = part.indices[i+(j+1)%3];
                if (a < part.positions.size() && b < part.positions.size()) edge(at(a),at(b));
            }
        }
    }
};
}  // namespace

bool current_object(Session& s, const Drawing& drawing, const SceneFoot& object) {
    auto& st = state(s);
    const auto* active = s.active();
    if (st.drawing.get() == &drawing && active && active->name == drawing.scene_name && active->revision == drawing.revision) {
        const auto* entity = active->doc->find(sc::LocalId::parse(object.entity));
        if (entity && object_id(*entity) == object.id) return true;
    }
    st.refresh = st.drawing != nullptr;
    return false;
}

void snapshot_objects(Session& s, Drawing& drawing) {
    JAGE_PROFILE_ZONE("editor.roads.snapshot","editor");
    drawing.prefabs = s.prefab_revision();
    drawing.assets = s.assets_revision();
    auto* active = s.active();
    if (!active) return;
    drawing.scene_name = active->name;
    drawing.revision = active->revision;
    for (const auto id : active->doc->all()) {
        const auto* e = active->doc->find(id);
        if (!e || (!e->prefab && !e->components.contains("RoadNeeds"))) continue;
        std::map<std::string,Value> base;
        const auto components = prefab_effective_root_components(s,*e,&base);
        if (!components.contains("RoadNeeds")) continue;
        auto& obj = drawing.objects[object_id(*e)];
        obj.id = object_id(*e);
        obj.name = e->name;
        obj.entity = id.str();
        obj.world = prefab_world_matrix(s,*active->doc,id);
        obj.pivot = {static_cast<double>(obj.world.at(0,3)),static_cast<double>(obj.world.at(2,3))};
        obj.needs = components.at("RoadNeeds");
        obj.tag = str(obj.needs,"tag");
        if (obj.tag.empty()) obj.tag = obj.id;
        if (base.contains("RoadNeeds")) obj.baseline = base.at("RoadNeeds");
        if (components.contains("Collider")) obj.collider = components.at("Collider");
        else if (components.contains("MeshRenderer")) obj.mesh = str(components.at("MeshRenderer"),"mesh");
    }
}

void footprints(Drawing& drawing, const std::string& root) {
    std::unique_ptr<assets::Database> db;
    bool opened = false;
    std::map<std::string,std::vector<assets::MeshPrimitive>> cache;
    for (auto& [id,obj] : drawing.objects) {
        const Value* tag = nullptr;
        for (const auto& t : drawing.network.things) if (str(t,"tag") == obj.tag) { tag = &t; break; }
        auto matrix = obj.world;
        const auto& kind = str(obj.collider,"shape");
        const bool circle = kind == "Cylinder" || kind == "Capsule" || kind == "Sphere";
        if (!obj.collider.is_null()) {
            auto size = vector3(field(obj.collider,"size"),1);
            if (circle) size.z = size.x;
            if (kind == "Sphere") size.y = size.x;
            const auto& q = field(obj.collider,"rotation");
            matrix = matrix*sc::Mat4::trs(vector3(field(obj.collider,"center")),
                {scalar(q,0),scalar(q,1),scalar(q,2),scalar(q,3,1)},size);
            if (kind == "Mesh" || kind == "Convex") obj.mesh = str(obj.collider,"mesh");
        }
        const double angle = std::atan2(static_cast<double>(matrix.at(0,2)),static_cast<double>(matrix.at(2,2)));
        Bounds b{std::sin(angle),std::cos(angle)};
        if (!obj.mesh.empty()) {
            auto [it,first] = cache.try_emplace(obj.mesh);
            if (first) {
                if (!db) { db = std::make_unique<assets::Database>(root); opened = db->open(); }
                core::Sha256 hash;
                std::string error;
                if (!opened || !assets::load_model_primitives(*db,assets::AssetId::parse(obj.mesh),it->second,hash,error))
                    it->second.clear();
            }
            b.mesh(matrix,it->second);
        } else if (!obj.collider.is_null() && kind != "Convex" && kind != "Mesh") b.box(matrix);
        const bool bounded = b.high > b.low && b.last > b.first;
        XZ at = obj.pivot;
        const double width = b.high-b.low, depth = b.last-b.first;
        if (bounded) at = {((b.high+b.low)*b.cs+(b.first+b.last)*b.sn)*0.5,
                           ((b.first+b.last)*b.cs-(b.high+b.low)*b.sn)*0.5};
        Value shape;
        if (tag && tag->find("shape")) shape = field(*tag,"shape");
        else if (bounded) shape = circle ? Object{{"round",0.5*std::max(width,depth)}} : Object{{"box",Array{width,depth}}};
        else {
            drawing.problems.push_back({id,"shape",obj.name+" needs a collider, a readable mesh or a tagged outline.",roads::Level::warning});
            continue;
        }
        bool building = std::max(width,depth) > 4;
        if (tag && tag->find("building")) building = field(*tag,"building").as_bool();
        const double turn = tag && tag->find("turn") ? field(*tag,"turn").as_double() : angle*180/std::numbers::pi;
        auto answer = roads::RoadAnswer::Auto;
        for (std::size_t i = 0; i < choices.size(); ++i)
            if (str(obj.needs,"answer") == choices[i]) answer = static_cast<roads::RoadAnswer>(i);
        const auto lane = obj.needs.find("lane") ? field(obj.needs,"lane").as_double() : 2.75;
        obj.placed = Object{{"id",id},{"at",pair(at)},{"turn",turn},{"building",building},{"shape",std::move(shape)},
            {"needs",Object{{"answer",roads::answer_name(answer)},{"clear",field(obj.needs,"clear")},{"lane",lane}}}};
    }
}

void drop_objects(Session& s, Element& map) {
    map.on_drag_over = [&s](Element&,ui::DragEvent& ev) {
        if (ev.data.type != "entities" || ev.data.items.size() != 1 || !s.active() || ev.data.origin != s.active()->name) return;
        ev.accepted = true;
        ev.verb = "Place on road";
    };
    map.on_drop = [&s](Element& el,ui::DragEvent& ev) {
        if (ev.data.type != "entities" || ev.data.items.size() != 1 || !s.active() || ev.data.origin != s.active()->name) return;
        const auto at = state(s).map.ground(el.box().world,static_cast<double>(ev.x),static_cast<double>(ev.y));
        (void)s.run("roads.object",Object{{"id",ev.data.items.front()},{"at",pair(at)}});
    };
}
}  // namespace jage::editor::road_window
