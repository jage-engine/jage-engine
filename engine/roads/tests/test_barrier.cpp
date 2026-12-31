#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <set>

#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/roads/barrier.hpp"
#include "jage/scripting/service.hpp"
#include "jage/test/test.hpp"
#include "barrier_picture.hpp"

namespace {
using namespace jage::roads;
using namespace jage::core::json;
using Text = std::string_view;

Way way(Text id, Text kind, XZ a, XZ b, double y = 0, double end = 0) {
    Way w;
    w.id = id;
    w.kind = kind;
    auto& p = w.points.emplace_back();
    p.at = a;
    p.y = y;
    p.id = "a";
    auto& q = w.points.emplace_back();
    q.at = b;
    q.y = end;
    q.id = "b";
    return w;
}

bool near(double a, double b) { return std::abs(a-b) < 1e-7; }

Barriers build(const Document& d, const Ground& ground = {}, bool meshes = true, Kinds kinds = {}) {
    Problems problems;
    Barriers built;
    JAGE_CHECK(build_barriers(d,kinds,ground,built,problems,meshes));
    for (const auto& issue : problems) std::printf("%s\n",issue.sentence.c_str());
    JAGE_CHECK(problems.empty());
    return built;
}

using Key = std::array<std::int64_t,3>;
Key key(BarrierPoint p) {
    const auto at = [](double x) { return jage::core::saturate_cast<std::int64_t>(std::round(x*1e8)); };
    return {at(p.at.x),at(p.y),at(p.at.z)};
}

// Weld across draw, material and chunk boundaries. Cutout leaves alone are open sheets.
bool sound(const Barriers& b) {
    struct Count { int forward = 0, back = 0; };
    std::map<std::array<Key,2>,Count> edges;
    std::set<std::array<Key,3>> faces;
    for (const auto& [draw,m] : b.draws) {
        if (m.indices.empty() || m.indices.size()%3 || draw.part > b.gates.size()) return false;
        for (std::size_t i = 0; i < m.indices.size(); i += 3) {
            std::array<Key,3> tri{};
            for (std::size_t j = 0; j < 3; ++j) {
                if (m.indices[i+j] >= m.vertices.size()) return false;
                tri[j] = key(m.vertices[m.indices[i+j]].position);
            }
            const auto v = [&](std::size_t k, std::size_t j) { return static_cast<double>(tri[k][j]-tri[0][j]); };
            const auto area = [&](std::size_t j, std::size_t k) { return v(1,j)*v(2,k)-v(2,j)*v(1,k); };
            if (area(0,1) == 0 && area(1,2) == 0 && area(2,0) == 0) return false;
            if (draw.material != BarrierMaterial::leaves) {
                for (std::size_t j = 0; j < 3; ++j) {
                    const Key& a = tri[j];
                    const Key& c = tri[(j+1)%3];
                    if (a < c) ++edges[{a,c}].forward;
                    else ++edges[{c,a}].back;
                }
            }
            std::sort(tri.begin(),tri.end());
            if (!faces.insert(tri).second) return false;
        }
    }
    return !edges.empty() && std::all_of(edges.begin(),edges.end(),[](const auto& pair) {
        return pair.second.forward == 1 && pair.second.back == 1;
    });
}

Document walks(double gap = 2, double low = 0.3, double high = 3) {
    Document d;
    auto w = way("low","footpath",{0,0},{80,0});
    w.extra = {{"barrier",Object{{"kind","wall"},{"side","left"},{"upper","high"}}}};
    d.ways.push_back(w);
    d.ways.push_back(way("high","footpath",{0,-1.5-gap},{80,-1.5-gap},low,high));
    return d;
}

JAGE_TEST(barriers, river_rail_is_one_metre_over_the_walk) {
    Document d;
    auto w = way("rim","footpath",{0,0},{32,0},0,3.2);
    w.extra = {{"barrier",Object{{"kind","wall"},{"side","right"},{"railing",true}}}};
    d.ways.push_back(w);
    auto built = build(d);
    JAGE_CHECK(sound(built));
    int rails = 0;
    for (const auto& post : built.posts) {
        if (post.seat < post.at.x*0.1+0.1) continue;
        ++rails;
        JAGE_CHECK(near(post.top,post.at.x*0.1+1) && near(post.seat,post.at.x*0.1+0.35));
        JAGE_CHECK(post.foot < post.seat);
    }
    JAGE_CHECK(rails == 17);
    JAGE_CHECK(built.blocks({{4,0},0.6},{{4,2},0.6},BarrierTest::shot));
    JAGE_CHECK(!built.blocks({{4,0},1.2},{{4,2},1.2},BarrierTest::shot));
    JAGE_CHECK(built.blocks({{4,0},1.2},{{4,2},1.2},BarrierTest::figure));
}

JAGE_TEST(barriers, two_walks_share_the_cap_without_a_strip_of_ground) {
    for (double gap : {1.0,1.5,2.0,2.5,3.0}) {
        const auto d = walks(gap);
        const auto b = build(d);
        JAGE_CHECK(sound(b));
        double run = 0, rail = 0;
        for (const auto& span : b.spans) {
            if (span.mask == 1) {
                rail += span.to.left.x-span.from.left.x;
                JAGE_CHECK(span.from.bottom >= 0.5-1e-7 && near(span.from.top-span.from.bottom,1));
                continue;
            }
            JAGE_CHECK(near(span.from.left.x,run) && near(span.from.left.z,-0.75-gap) && near(span.from.right.z,-0.75));
            JAGE_CHECK(near(span.from.top,0.3+2.7*run/80));
            run = span.to.left.x;
        }
        JAGE_CHECK(near(run,80) && near(rail,80*(1-0.2/2.7)));
        const auto server = build(d,{},false);
        JAGE_CHECK(server.spans.size() == b.spans.size() && server.draws.empty());
        const double z = -1.5-gap;
        JAGE_CHECK(!server.blocks({{0,0},0.01},{{80,0},0.01},BarrierTest::figure));
        JAGE_CHECK(!server.blocks({{0,z},0.31},{{80,z},3.01},BarrierTest::figure));
        for (int i = 0; i < 80; ++i)
            JAGE_CHECK(server.blocks({{i+0.5,0},0.2},{{i+0.5,z},0.2},BarrierTest::figure));
        if (gap == 2) barrier_picture::walks(b);
    }
}

JAGE_TEST(barriers, equality_steps_and_ground_end_the_wall) {
    auto d = walks(1,-1,1);
    d.ways.push_back(way("steps","stair",{60,1},{60,-4},0,0.5));
    auto b = build(d);
    JAGE_CHECK(sound(b));
    auto across = [&](double x) { return b.blocks({{x,0},0.05},{{x,-3},0.05},BarrierTest::figure); };
    JAGE_CHECK(!across(25) && across(50) && !across(60) && across(62));
    d.ways.resize(1);
    d.ways[0].extra[0].second.set("upper","ground");
    b = build(d,[](XZ p) { return p.x/40-1; });
    JAGE_CHECK(!across(20) && across(62) && sound(b));
}

JAGE_TEST(barriers, closed_gate_moves_separately_and_a_door_stays_clear) {
    Document d;
    auto w = way("border","fence",{0,0},{20,0});
    w.extra = {{"barrier",Object{{"gates",true},{"openings",Array{Object{{"at",15},{"width",2}}}}}}};
    d.ways = {w,way("path","footpath",{5,-2},{5,0})};
    auto b = build(d);
    JAGE_CHECK(sound(b) && b.gates.size() == 1);
    if (b.gates.empty()) return;
    JAGE_CHECK(near(b.gates[0].pivot.at.x,4.25) && near(b.gates[0].width,1.5));
    JAGE_CHECK(std::any_of(b.draws.begin(),b.draws.end(),[](const auto& item) { return item.first.part == 1; }));
    const std::array angles{std::numbers::pi/2};
    JAGE_CHECK(b.blocks({{5,-1},0.6},{{5,1},0.6},BarrierTest::figure));
    JAGE_CHECK(!b.blocks({{5,-1},0.6},{{5,1},0.6},BarrierTest::figure,angles));
    JAGE_CHECK(b.blocks({{4,-1},0.6},{{4.5,-1},0.6},BarrierTest::figure,angles));
    JAGE_CHECK(!b.blocks({{15,-1},0.6},{{15,1},0.6},BarrierTest::figure));
    JAGE_CHECK(b.blocks({{17,-1},0.6},{{17,1},0.6},BarrierTest::figure));
}


JAGE_TEST(barriers, six_corners_two_gates_and_a_fifth_of_rise) {
    constexpr Text kinds[] = {"wall","fence","guard-rail","hedge","railing"};
    const auto slope = [](XZ p) { return p.x*0.2; };
    for (Text name : kinds) {
        for (int i = 0; i < 48; ++i) {
            const double x = 10+i*0.03, short_run = 0.6+i*0.02;
            const bool steps = i%2 == 0;
            const Array vertices{Array{0,0},Array{x,0},Array{x+5,1},Array{x,1.3},Array{short_run,6},Array{0,6}};
            const Array gates{Object{{"at",2},{"width",1.3},{"gate",true}},Object{{"at",7},{"width",1.1},{"gate",true}}};
            const Object settings{{"kind",name},{"openings",gates},{"stepped",steps},{"piers",true}};
            Document d;
            d.fields.emplace_back(Object{{"id","plot"},{"line",vertices},{"does","green"},{"barrier",settings}});
            const auto b = build(d,slope);
            JAGE_CHECK(b.gates.size() == 2 && sound(b));
            JAGE_CHECK(!b.posts.empty());
            for (const auto& p : b.posts) {
                const double y = slope(p.at);
                JAGE_CHECK(near(p.seat,y) && near(y-p.foot,0.25) && p.top > y);
            }
            for (const auto& span : b.spans) {
                if (span.part) continue;
                if (steps) {
                    JAGE_CHECK(near(span.from.top,span.to.top));
                    JAGE_CHECK(near(span.from.top*5,std::round(span.from.top*5)));
                } else JAGE_CHECK(near(span.from.top-span.from.bottom,span.to.top-span.to.bottom));
            }
            if (i < 2) barrier_picture::plot(b,name,steps);
        }
    }
}

JAGE_TEST(barriers, crossing_and_custom_kind_have_the_same_masks_on_the_server) {
    for (Text name : {"wall","fence","hedge","guard-rail"}) {
        Document d;
        d.ways.push_back(way("w",name,{0,0},{12,0}));
        d.crossings.emplace_back(Object{{"id","x"},{"line",Array{Array{4,-2},Array{4,2}}},{"width",2}});
        const auto client = build(d);
        const auto server = build(d,{},false);
        for (const Barriers* b : {&client,&server}) {
            JAGE_CHECK(!b->blocks({{4,-2},0.3},{{4,2},0.3},BarrierTest::figure));
            JAGE_CHECK(b->blocks({{8,-2},0.3},{{8,2},0.3},BarrierTest::figure) == (name != "hedge"));
            JAGE_CHECK(b->blocks({{8,-2},0.3},{{8,2},0.3},BarrierTest::shot) == (name == "wall"));
            JAGE_CHECK(b->blocks({{8,-2},0.3},{{8,2},0.3},BarrierTest::sight) == (name == "hedge" || name == "wall"));
            JAGE_CHECK(!b->blocks({{8,-2},2},{{8,2},2},BarrierTest::sight));
        }
    }
    Kind k;
    Problems problems;
    JAGE_CHECK(read_kind(R"({"format":"jage-waykind","version":1,"name":"screen",
        "strips":[{"type":"kerb","use":"fence","height":1,"width":0.1}],
        "barrier":{"kind":"fence","wire":true,"blocksFigures":false,"blocksShots":true,"hides":true}})",k,problems));
    const std::array kinds{k};
    Document d;
    d.ways.push_back(way("w","screen",{0,0},{8,0}));
    auto server = build(d,{},false,kinds);
    JAGE_CHECK(!server.spans.empty() && server.spans.front().mask == 6);
    auto client = build(d,{},true,kinds);
    JAGE_CHECK(sound(client) && client.spans.size() == server.spans.size());
}

JAGE_TEST(barriers, a_gate_at_the_tip_has_two_supports_and_a_folded_rail_has_one_end_face) {
    Document d;
    auto w = way("w","guard-rail",{0,0},{4,0});
    w.extra = {{"barrier",Object{{"openings",Array{Object{{"at",1},{"width",2},{"gate",true}}}}}}};
    d.ways = {w};
    const auto b = build(d);
    JAGE_CHECK(b.posts.size() == 3 && b.gates.size() == 1 && sound(b));
    if (b.posts.size() != 3) return;
    JAGE_CHECK(near(b.posts[0].at.x,0) && near(b.posts[1].at.x,2) && near(b.posts[2].at.x,4));
    double area = 0;
    for (const auto& [draw,m] : b.draws) {
        if (draw.part) continue;
        for (std::size_t i = 0; i < m.indices.size(); i += 3) {
            const auto& a = m.vertices[m.indices[i]].position;
            const auto& c = m.vertices[m.indices[i+1]].position;
            const auto& e = m.vertices[m.indices[i+2]].position;
            if (near(a.at.x,2.012) && near(c.at.x,a.at.x) && near(e.at.x,a.at.x))
                area += std::abs((c.at.z-a.at.z)*(e.y-a.y)-(e.at.z-a.at.z)*(c.y-a.y))*0.5;
        }
    }
    JAGE_CHECK(near(area,0.27*0.012));
}

JAGE_TEST(barriers, deck_rim_and_short_lengths) {
    Problems problems;
    Barriers built;
    const std::array<BarrierPoint,3> rim{{{{0,0},1},{{0.4,0},1.1},{{0.8,0.4},1.2}}};
    for (Text kind : {"railing","wall","guard-rail","none"}) {
        JAGE_CHECK(build_barriers(rim,kind,built,problems));
        JAGE_CHECK(kind == "none" ? built.draws.empty() : sound(built));
    }
    for (Text kind : {"wall","fence","guard-rail","hedge","railing"}) {
        Document d;
        d.ways.push_back(way("short",kind,{0,0},{0.55,0},0.1,0.2));
        auto b = build(d);
        JAGE_CHECK(sound(b) && b.posts.size() == 2);
    }
}

JAGE_TEST(barriers, gates_on_an_arc_use_the_true_distance) {
    Document d;
    auto w = way("curve","fence",{0,0},{10,10});
    w.points[0].dir = 0;
    w.points[1].dir = 90;
    const double tip = 5*std::numbers::pi;
    for (double at : {tip-0.5,15.705,tip}) {
        w.extra = {{"barrier",Object{{"openings",Array{Object{{"at",at},{"width",1},{"gate",true}}}}}}};
        d.ways = {w};
        const auto built = build(d);
        JAGE_CHECK(built.gates.size() == 1 && sound(built));
        if (!built.gates.empty()) JAGE_CHECK(near(built.gates.front().width,tip-at+0.5));
    }
}

JAGE_TEST(barriers, a_closed_deck_has_only_one_post_at_the_seam) {
    const std::array<BarrierPoint,5> rim{{{{0,0},1},{{4,0},1},{{4,4},1},{{0,4},1},{{0,0},1}}};
    Problems problems;
    Barriers built;
    JAGE_CHECK(build_barriers(rim,"railing",built,problems));
    std::set<Key> feet;
    for (const auto& post : built.posts) feet.insert(key({post.at,post.foot}));
    JAGE_CHECK(sound(built) && feet.size() == 8 && built.posts.size() == 8);
}

JAGE_TEST(barriers, shots_follow_the_triangles_of_both_sides_of_a_mitre) {
    const std::array<BarrierPoint,3> rim{{{{0,0},0},{{4,0},0.8},{{4,4},0}}};
    for (bool meshes : {true,false}) {
        Problems problems;
        Barriers b;
        JAGE_CHECK(build_barriers(rim,"wall",b,problems,meshes));
        JAGE_CHECK(!b.blocks({{4.14,-0.17},2.02},{{4.16,-0.17},2.02},BarrierTest::shot));
        JAGE_CHECK(b.blocks({{3.77,0.17},1.98},{{3.78,0.17},1.98},BarrierTest::shot));
        JAGE_CHECK(!b.blocks({{3.77,0.17},2.01},{{3.78,0.17},2.01},BarrierTest::shot));
    }
}

JAGE_TEST(barriers, kind_gates_can_be_cleared_on_one_way) {
    Kind k;
    Problems problems;
    JAGE_CHECK(read_kind(R"({"format":"jage-waykind","version":1,"name":"screen",
        "strips":[{"type":"kerb","use":"fence","height":1,"width":0.1}],
        "barrier":{"kind":"fence","openings":[{"at":4,"width":2,"gate":true}]}})",k,problems));
    const std::array kinds{k};
    Document d;
    d.ways.push_back(way("w","screen",{0,0},{8,0}));
    const auto inherited = build(d,{},false,kinds);
    JAGE_CHECK(inherited.gates.size() == 1 && near(inherited.gates.front().pivot.at.x,3));
    d.ways[0].extra = {{"barrier",Object{{"openings",Array{}}}}};
    JAGE_CHECK(build(d,{},false,kinds).gates.empty());
}

JAGE_TEST(barriers, complete_paths_on_both_walks_across_three_tiles) {
    namespace nav = jage::navigation;
    const auto built = build(walks(),{},false);
    nav::BakeTriangles input;
    const auto quad = [&](nav::Vec3 a, nav::Vec3 b, nav::Vec3 c, nav::Vec3 d, std::uint8_t area) {
        const auto start = static_cast<std::uint32_t>(input.vertices.size());
        input.vertices.insert(input.vertices.end(),{a,b,c,d});
        input.indices.insert(input.indices.end(),{start,start+1,start+2,start,start+2,start+3});
        input.areas.insert(input.areas.end(),2,area);
    };
    quad({2,0,15.25f},{2,0,16.75f},{82,0,16.75f},{82,0,15.25f},nav::kWalkableArea);
    quad({2,0.3f,11.75f},{2,0.3f,13.25f},{82,3,13.25f},{82,3,11.75f},nav::kWalkableArea);
    const auto vertex = [](XZ p, double h) {
        return nav::Vec3{static_cast<float>(2+p.x),static_cast<float>(h),static_cast<float>(16+p.z)};
    };
    for (const auto& s : built.spans) {
        const auto& a = s.from;
        const auto& b = s.to;
        quad(vertex(a.left,a.top),vertex(a.right,a.top),vertex(b.right,b.top),vertex(b.left,b.top),nav::kNullArea);
        quad(vertex(b.right,b.bottom),vertex(b.right,b.top),vertex(a.right,a.top),vertex(a.right,a.bottom),nav::kNullArea);
    }
    nav::NavSettings settings;
    auto& profile = settings.profiles.emplace_back();
    profile.radius = 0.25f;
    const auto tiles = nav::tiles_touched(profile,input);
    std::vector<nav::BakedTile> layers;
    std::string error;
    JAGE_CHECK(nav::bake_tiles(settings,0,input,tiles,layers,error));
    auto mesh = nav::Mesh::create(settings,0,64,error);
    JAGE_CHECK(mesh);
    if (!mesh) return;
    for (const auto& layer : layers) JAGE_CHECK(mesh->add_tile_copy(layer.mesh_data,error));
    nav::NavQuery query;
    query.extents = {0.6f,0.6f,0.6f};
    std::array<nav::Vec3,64> corners;
    for (float z : {12.5f,16.0f}) {
        const auto path = mesh->find_path({3,z == 16 ? 0.0f : 0.34f,z},{81,z == 16 ? 0.0f : 2.96f,z},query,corners);
        JAGE_CHECK(path.status == nav::NavStatus::Complete && !path.partial);
    }
}

JAGE_TEST(barriers, a_hundred_metres_of_two_leaf_sizes) {
    Document d;
    d.ways.push_back(way("h","hedge",{0,2},{100,2}));
    const auto start = jage::platform::monotonic_ns();
    const auto b = build(d);
    const double ms = static_cast<double>(jage::platform::monotonic_ns()-start)/1e6;
    std::size_t triangles = 0, small = 0, large = 0;
    for (const auto& [draw,m] : b.draws) {
        triangles += m.indices.size()/3;
        if (draw.material != BarrierMaterial::leaves) continue;
        for (std::size_t i = 0; i < m.vertices.size(); i += 4) {
            if (m.vertices[i].v <= 0.5f) ++large;
            else ++small;
        }
    }
    JAGE_CHECK(large > 500 && small > 500);
    std::printf("100 m hedge: %.3f ms, %llu bytes, %zu triangles, %zu draws\n",ms,
                static_cast<unsigned long long>(b.held_bytes()),triangles,b.draws.size());
}

JAGE_TEST(barriers, courses_follow_world_height_and_a_square_joint_replaces_the_spike) {
    Document d;
    const Array points{Array{0,0},Array{10,0},Array{15,1},Array{10,1.3},Array{5,6},Array{0,6}};
    d.fields.emplace_back(Object{{"id","plot"},{"line",points},{"does","green"},
        {"barrier",Object{{"kind","wall"},{"stepped",true},{"piers",true}}}});
    const auto b = build(d,[](XZ p) { return p.x*0.2; });
    JAGE_CHECK(sound(b));
    for (const auto& [draw,m] : b.draws) {
        for (const auto& v : m.vertices) {
            JAGE_CHECK(v.position.at.x < 14);
            if (draw.material == BarrierMaterial::stone)
                JAGE_CHECK(std::abs(static_cast<double>(v.v)+v.position.y/0.2) < 1e-5);
        }
    }
    for (const auto& span : b.spans) {
        const auto& a = span.from;
        JAGE_CHECK(std::abs(a.left.x-a.right.x) <= 0.8 && std::abs(a.left.z-a.right.z) <= 0.8);
        JAGE_CHECK(std::any_of(b.posts.begin(),b.posts.end(),[&](const BarrierPost& post) {
            return near(post.at.x,(a.left.x+a.right.x)*0.5) && near(post.at.z,(a.left.z+a.right.z)*0.5) &&
                   post.foot <= a.bottom && post.top >= a.top-1e-7;
        }));
    }
}

JAGE_TEST(barriers, document_and_managed_service) {
    Document d;
    Problems problems;
    const auto text = write(walks());
    JAGE_CHECK(read(text,d,problems) && problems.empty() && write(d) == text);
    const auto* service = jage::scripting::script_service_registry.find("roads");
    JAGE_CHECK(service);
    if (!service) return;
    const auto request = write_line(Object{{"op","barriers"},{"network",text}});
    std::array<char,32768> buffer{};
    const auto size = service->request({buffer.data(),32768,nullptr},nullptr,request.data(),static_cast<std::uint32_t>(request.size()));
    JAGE_CHECK(size < buffer.size());
    if (size >= buffer.size()) return;
    Value answer;
    ParseError error;
    JAGE_CHECK(parse(Text(buffer.data(),size),answer,error));
    JAGE_CHECK(answer.find("collision") && answer.find("collision")->as_array().size() == build(d,{},false).spans.size());
    const auto low = std::find_if(d.ways.begin(),d.ways.end(),[](const Way& w) { return w.id == "low"; });
    JAGE_CHECK(low != d.ways.end() && !low->extra.empty());
    if (low == d.ways.end() || low->extra.empty()) return;
    low->extra.front().second.set("spacing",0);
    JAGE_CHECK(!check(d,problems));
    d = walks();
    d.ways.front().extra[0].second.set("upper","missing");
    problems.clear();
    JAGE_CHECK(!check(d,problems) && !problems.empty() && problems.front().field == "barrier.upper");
    Barriers kept;
    kept.gates.emplace_back();
    JAGE_CHECK(!build_barriers(d,{}, {},kept,problems) && kept.gates.size() == 1);
}

JAGE_TEST(barriers, ten_kilometres_batch_by_material) {
    Document d;
    d.ways.push_back(way("a","fence",{1,4},{5001,4}));
    d.ways.push_back(way("b","hedge",{1,8},{5001,8}));
    const auto start = jage::platform::monotonic_ns();
    const auto built = build(d);
    const double ms = static_cast<double>(jage::platform::monotonic_ns()-start)/1e6;
    std::uint64_t triangles = 0;
    for (const auto& [draw,m] : built.draws) {
        JAGE_CHECK(!draw.part && draw.z == 0 && draw.x >= 0 && draw.x < 79);
        triangles += m.indices.size()/3;
    }
    JAGE_CHECK(built.draws.size() == 79*3 && triangles > 100000);
    std::printf("10 km: %.3f ms, %llu bytes, %llu triangles, %zu draws\n",ms,
                static_cast<unsigned long long>(built.held_bytes()),static_cast<unsigned long long>(triangles),built.draws.size());
}

JAGE_TEST(barriers, common_view) {
    Document d = walks();
    const auto add = [&](Text id, Text kind, double z) { d.ways.push_back(way(id,kind,{0,z},{14,z})); };
    add("river","wall",3);
    d.ways.back().extra = {{"barrier",Object{{"railing",true},{"piers",true}}}};
    add("f","fence",6);
    add("g","guard-rail",9);
    add("h","hedge",12);
    const auto b = build(d);
    JAGE_CHECK(sound(b));
    barrier_picture::scene(b);
}
}  // namespace
