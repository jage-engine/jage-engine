#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <tuple>
#include "junction_sets.hpp"
#include "street_scene.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/scripting/service.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace street_scene;
using D = StreetDetail;
using M = StreetMaterial;
const StreetBatch& batch(const Street& street, M m) { return street.batches[static_cast<std::size_t>(m)]; }
bool has(const Street& s, D d) {
    for (const auto& b : s.batches)
        if (std::find(b.details.begin(),b.details.end(),d) != b.details.end()) return true;
    return false;
}
bool named(const Problems& p, std::string_view item, std::string_view field) {
    return std::any_of(p.begin(),p.end(),[&](const auto& e) { return e.item == item && e.field == field; });
}
Street make(const Document& d, Problems& p) { return build_street(d,{},[](XZ) { return 0.; },p); }

bool follows_corner(const Street& s, double side, double radius) {
    const auto& stone = batch(s,M::stone);
    const double centre = 3.25+radius;
    bool middle = false;
    for (std::size_t i = 0; i < stone.source.size(); ++i) {
        if (stone.source[i] != SurfaceStrip::kerb_face) continue;
        for (std::size_t j = 0; j < 3; ++j) {
            const auto& v = stone.vertices[stone.indices[3*i+j]];
            const double x = side*(static_cast<double>(s.origin_x)+static_cast<double>(v.x));
            const double z = static_cast<double>(s.origin_z)+static_cast<double>(v.z);
            if (x < 3.24 || z < 3.24 || x > centre || z > centre) continue;
            const double dx = centre-x, dz = centre-z;
            if (std::abs(std::sqrt(dx*dx+dz*dz)-radius) > 0.05) return false;
            if (std::abs(dx-dz) < 0.1*radius) middle = true;
        }
    }
    return middle;
}

JAGE_TEST(street, corner_radius_uses_the_smaller_kind_then_the_survey_then_the_written_radius) {
    Problems p;
    Document d;
    for (const auto& arm : {way("a","town-street",0,0,0,40),way("b","town-street",0,0,40,0),
                            way("c","village-street",0,0,-40,0)})
        JAGE_CHECK(edit(d,Object{{"op","add"},{"list","ways"},{"value",arm}},p));
    d.areas.emplace_back(Object{{"id","j"},{"holds",Array{"a.from","b.from","c.from"}}});
    const auto kinds = make(d,p);
    JAGE_CHECK(!has_errors(p) && follows_corner(kinds,1,6) && follows_corner(kinds,-1,4));

    const Array arc{Array{3.25,12.25},Array{5.05,6.85},Array{6.85,5.05},Array{12.25,3.25}};
    d.areas.front().set("surveyCorners",Array{
        Object{{"pair","a|b"},{"state","measured"},{"line",arc}},
        Object{{"pair","c|a"},{"state","filled"},{"line",arc}}});
    const auto survey = make(d,p);
    JAGE_CHECK(!has_errors(p) && follows_corner(survey,1,9) && follows_corner(survey,-1,4));

    d.areas.front().set("corners",Object{{"b|a",4}});
    auto& other = d.areas.front().find("surveyCorners")->as_array().back();
    other.set("state","measured");
    other.set("line",Array{Array{-12,0},Array{-8,0.05},Array{-4,0}});
    const auto changed = make(d,p);
    JAGE_CHECK(!has_errors(p) && follows_corner(changed,1,4) && follows_corner(changed,-1,4));
}

JAGE_TEST(street, kind_corner_defaults_and_bounds_are_in_metres) {
    Problems p;
    Kind kind;
    const std::string fields = R"({"format":"jage-waykind","version":1,"name":"pair","strips":[{"type":"lane","use":"drive","direction":"both","width":5}])";
    JAGE_CHECK(read_kind(fields+"}",kind,p) && kind.corner == 6);
    for (double r : {0.4,8.25,60.0}) {
        kind.corner = r;
        Kind copy;
        JAGE_CHECK(read_kind(write_kind(kind),copy,p) && copy.corner == r && p.empty());
    }
    for (const auto* r : {"0.39","60.01"}) {
        p.clear();
        JAGE_CHECK(!read_kind(fields+R"(,"corner":)"+r+"}",kind,p) && named(p,"pair","corner"));
    }
    JAGE_CHECK(find_kind("lane")->corner == 3 && find_kind("mountain-road")->corner == 10);
}

bool covers(const Street& s, D detail, XZ at) {
    const double x = at.x-static_cast<double>(s.origin_x), z = at.z-static_cast<double>(s.origin_z);
    for (const auto& b : s.batches) {
        for (std::size_t i = 0; i < b.details.size(); ++i) {
            if (b.details[i] != detail) continue;
            bool inside = true;
            for (std::size_t j = 0; j < 3; ++j) {
                const auto& a = b.vertices[b.indices[3*i+j]];
                const auto& v = b.vertices[b.indices[3*i+(j+1)%3]];
                if (static_cast<double>(v.z-a.z)*(x-static_cast<double>(a.x)) <
                    static_cast<double>(v.x-a.x)*(z-static_cast<double>(a.z))-1e-8) inside = false;
            }
            if (inside) return true;
        }
    }
    return false;
}

JAGE_TEST(street, edge_paint_and_tracks_close_the_last_chord_of_a_ring) {
    Junction area;
    Arm& ring = area.arms.emplace_back(ring_arm("r",{0,0},20,6.5));
    ring.walk_left = ring.walk_right = 2;
    ring.height = [](double) { return WantedHeight{}; };
    Problems p;
    const auto street = build_street(area,build_junction(area),p);
    const auto a = ring.points.back().at, b = ring.points.front().at;
    const auto halfway = [&](double offset) {
        const double scale = (20+offset)/40;
        return XZ{(a.x+b.x)*scale,(a.z+b.z)*scale};
    };
    for (const double sign : {-1.0,1.0}) {
        JAGE_CHECK(covers(street,D::edge,halfway(sign*2.73)));
        JAGE_CHECK(covers(street,D::track,halfway(sign*0.85)));
    }
}

JAGE_TEST(street, a_point_inside_a_stripe_does_not_restart_the_crossing) {
    Problems p;
    auto d = straight(40,p);
    d.crossings.push_back(cross("x",20));
    for (const bool split : {false,true}) {
        if (split) d.crossings.front().set("line",Array{Array{-7,20},Array{0.25,20},Array{7,20}});
        const auto street = make(d,p);
        JAGE_CHECK(covers(street,D::zebra,{0.15,20}));
        JAGE_CHECK(!covers(street,D::zebra,{0.65,20}));
    }
}

JAGE_TEST(street, overlap_uses_the_crossing_width_and_each_places_own_low_step) {
    Problems p;
    auto d = straight(80,p);
    Kind kind = *find_kind("town-street");
    kind.extra.emplace_back("street",Object{{"crossing",8}});
    d.crossings.push_back(Object{{"id","x"},{"line",Array{Array{-7,20},Array{7,20}}},{"kerb",0.030}});
    auto drive = stretch("drive",23,24);
    drive.set("to","a+23.5");
    drive.set("kerb",Object{{"side","left"}});
    d.stretches.push_back(drive);
    JAGE_CHECK(check(d,p,{&kind,1}) && named(p,"drive","kerb"));
    d.stretches.front().set("from","a+20");
    d.stretches.front().set("to","a+21");
    auto change = stretch("low",0,80);
    change.set("set",Object{{"street",Object{{"low",0.028}}}});
    d.stretches.push_back(change);
    p.clear();
    JAGE_CHECK(check(d,p,{&kind,1}) && p.size() == 1 && p.front().sentence ==
               "drive.kerb overlaps crossing x, using the lower height of 0.028 m.");
    d.crossings.front().erase("kerb");
    d.stretches.front().set("from","a+23");
    d.stretches.front().set("to","a+24");
    d.stretches.back().set("from","a+22");
    p.clear();
    JAGE_CHECK(check(d,p,{&kind,1}) && p.size() == 1 && p.front().sentence ==
               "drive.kerb overlaps crossing x, using the lower height of 0.025 m.");
}

JAGE_TEST(street, a_pair_keeps_its_own_height_and_way_relative_offset_after_a_turn) {
    Problems p;
    Document d;
    const auto text = R"({"format":"jage-network","version":1,"ways":[
        {"id":"w","kind":"town-street","from":null,"to":null,"points":[{"id":"a","at":[0,-30]},{"id":"b","at":[0,80]}]},
        {"id":"r","kind":"railway","from":null,"to":null,"points":[{"id":"a","at":[0,0]},{"id":"b","at":[0,60]}]}],
        "things":[{"id":"t","row":{"on":"r","from":"a+10","every":20,"pair":2},"shape":{"round":0.4}},
        {"id":"e","part":"t/2","offset":[0.5,2],"lift":1.5,"needs":{"answer":"split"}},
        {"id":"f","part":"t/3","lift":-2},{"id":"g","part":"t/4","omit":true}]})";
    if (!read(text,d,p)) { JAGE_CHECK(false); return; }
    const auto build = [&] {
        p.clear();
        StreetReview report;
        const auto street = build_street(d,{},[](XZ){ return 0.; },p,StreetLevel::strip,report);
        JAGE_CHECK(street.triangles() > 0);
        return report;
    };
    const auto first = build();
    if (first.feet.size() != 5) { JAGE_CHECK(false); return; }
    const auto ring = first.feet[2].outline(first.feet[2].clear);
    JAGE_CHECK(!ring.empty() && std::abs(std::hypot(ring.front().x,ring.front().z)-0.65) < 0.001);
    const auto* service = jage::scripting::script_service_registry.find("roads");
    if (!service) { JAGE_CHECK(false); return; }
    const auto request = write_line(Object{{"op","street"},{"network",write(d)}});
    char buffer[32768]{};
    const auto size = service->request({buffer,sizeof buffer,nullptr},nullptr,request.data(),static_cast<std::uint32_t>(request.size()));
    if (size >= sizeof buffer) { JAGE_CHECK(false); return; }
    const std::string_view reply(buffer,size);
    JAGE_CHECK(reply.contains("\"contacts\"") && reply.contains("\"inLane\":true") &&
               reply.contains("\"id\":\"t/2\"") && reply.contains("\"asked\":\"split\""));
    JAGE_CHECK(first.feet[2].id == "t/2" && first.feet[2].answer == RoadAnswer::Split && first.feet[2].lift == 1.5);
    JAGE_CHECK(first.feet[3].id == "t/3" && first.feet[3].lift == -2 && first.feet[4].id == "t/5");
    JAGE_CHECK(std::abs(first.feet[2].at.x-1.5) < 0.001 && std::abs(first.feet[2].at.z-32) < 0.001);
    p.clear();
    JAGE_CHECK(edit(d,Object{{"op","move"},{"on","r.b"},{"at",Array{60,0}}},p));
    const auto second = build();
    if (second.feet.size() != 5) { JAGE_CHECK(false); return; }
    JAGE_CHECK(std::abs(second.feet[2].at.x-32) < 0.001 && std::abs(second.feet[2].at.z+1.5) < 0.001);
    JAGE_CHECK(second.feet[2].answer == RoadAnswer::Split && second.feet[2].lift == 1.5 && second.feet[3].lift == -2);
    JAGE_CHECK(second.contacts.empty() && first.contacts.size() == 5);
    const auto before = write(d);
    JAGE_CHECK(before.find("\"offset\":[0.500,2.000]") != std::string::npos);
    JAGE_CHECK(!edit(d,Object{{"op","set"},{"on","t"},{"set",Object{{"offset",Array{0,1}}}}},p));
    JAGE_CHECK(write(d) == before);
}

JAGE_TEST(street, a_foot_must_fit_wholly_in_a_parking_bay_to_leave_the_lane_free) {
    Problems p;
    auto d = straight(60,p);
    auto bay = stretch("bay",10,50);
    bay.set("strip",Object{{"strip","parking"},{"right",2},{"left",3.25}});
    d.stretches.push_back(bay);
    const auto foot = [&](const char* id, double x, double z) {
        d.things.emplace_back(Object{{"id",id},{"at",Array{x,z}},{"shape",Object{{"round",0.5}}}});
    };
    foot("side",1.75,30);
    foot("inside",2.625,40);
    foot("end",2.625,49.75);
    StreetReview report;
    const auto street = build_street(d,{},[](XZ){ return 0.; },p,StreetLevel::strip,report);
    JAGE_CHECK(street.triangles() > 0 && report.contacts.size() == 3);
    std::map<std::string,bool> lanes;
    for (const auto& c : report.contacts) lanes.emplace(report.feet[c.thing].id,c.in_lane);
    const std::map<std::string,bool> expected{{"inside",false},{"side",true},{"end",true}};
    JAGE_CHECK(lanes == expected);
}

JAGE_TEST(street, twelve_changes_build_a_two_hundred_metre_street) {
    Problems p;
    const auto d = town(p);
    const auto s = make(d,p);
    JAGE_CHECK(!has_errors(p) && d.ways.size() == 2 && d.crossings.size() == 2 && d.stretches.size() == 7);
    for (const auto detail : {D::gutter,D::grate,D::cover,D::joint,D::round,D::centre,D::edge,D::wait,D::arrow,
                              D::zebra,D::bus,D::track,D::stop,D::patch,D::crack}) JAGE_CHECK(has(s,detail));
    const auto& paint = batch(s,M::paint);
    for (std::size_t i = 0; i < paint.details.size(); ++i) {
        if (paint.details[i] != D::centre) continue;
        for (std::size_t j = 0; j < 3; ++j) {
            const auto v = paint.vertices[paint.indices[3*i+j]];
            JAGE_CHECK(std::abs(static_cast<double>(v.z)+static_cast<double>(s.origin_z)-100) > 3 || static_cast<double>(v.x)+static_cast<double>(s.origin_x) > 3);
        }
    }
    const auto* service = jage::scripting::script_service_registry.find("roads");
    JAGE_CHECK(service != nullptr);
    if (!service) return;
    const auto request = write_line(Object{{"op","street"},{"network",write(d)}});
    char buffer[32768]{};
    const auto size = service->request({buffer,sizeof buffer,nullptr},nullptr,request.data(),static_cast<std::uint32_t>(request.size()));
    JAGE_CHECK(size < sizeof buffer && std::string_view(buffer,size).find("\"meshBytes\":"+std::to_string(s.mesh_bytes())) != std::string_view::npos);
}

JAGE_TEST(street, low_edges_are_measured_and_refuges_are_named) {
    Problems p;
    auto d = places(p);
    const auto s = make(d,p);
    JAGE_CHECK(!has_errors(p) && has(s,D::bay) && has(s,D::border) && has(s,D::zebra));
    const auto& paint = batch(s,M::paint);
    for (std::size_t j = 0; j < paint.details.size(); ++j) {
        const auto v = paint.vertices[paint.indices[3*j]];
        const double z = static_cast<double>(v.z)+static_cast<double>(s.origin_z);
        if (paint.details[j] == D::bay) JAGE_CHECK(z < 40 || z > 44);
        if (paint.details[j] == D::zebra) JAGE_CHECK(std::abs(static_cast<double>(v.x)+static_cast<double>(s.origin_x)) >= 1.19);
    }
    if (d.crossings.empty() || d.fields.empty()) return;
    d.fields[0].set("line",Array{Array{-0.8,12},Array{0.8,12},Array{0.8,28},Array{-0.8,28}});
    d.crossings[0].set("kerb",0.08);
    for (auto& v : d.stretches)
        if (v.find("id")->as_string() == "drive") v.find("kerb")->set("height",0.05);
    const auto bad = make(d,p);
    JAGE_CHECK(bad.triangles() && named(p,"x","kerb") && named(p,"x","refuge") && named(p,"drive","kerb"));
}

JAGE_TEST(street, crown_gutter_and_access_share_one_height_at_the_kerb) {
    Problems p;
    auto d = straight(80,p);
    d.crossings.push_back(cross("x",20));
    auto drive = stretch("door",28,34);
    drive.set("kerb",Object{{"side","left"}});
    d.stretches.push_back(drive);
    const auto s = make(d,p);
    JAGE_CHECK(!has_errors(p) && !s.inlets.empty());
    for (const auto& inlet : s.inlets) {
        if (inlet.cover) continue;
        JAGE_CHECK(std::abs(inlet.at.z-20) > 3 && (inlet.at.x < 0 || inlet.at.z < 27 || inlet.at.z > 35));
        JAGE_CHECK(inlet.height < 0 && std::abs(inlet.at.x) <= 3.06);
    }
    const auto& iron = batch(s,M::iron);
    std::size_t plates = 0;
    for (std::size_t i = 0; i < iron.details.size(); ++i) {
        if (iron.details[i] != D::grate) continue;
        const auto& a = iron.vertices[iron.indices[i*3]];
        const auto& b = iron.vertices[iron.indices[i*3+1]];
        const auto& c = iron.vertices[iron.indices[i*3+2]];
        JAGE_CHECK(std::abs((b.y-a.y)*(c.u-a.u)-(c.y-a.y)*(b.u-a.u)) < 0.00001f);
        const double z = static_cast<double>(a.z)+static_cast<double>(s.origin_z);
        if (z < 4 || z > 76) continue;
        ++plates;
        JAGE_CHECK(std::abs(std::abs(a.z-b.z)-0.32f*std::abs(a.u-b.u)) < 0.0001f);
    }
    JAGE_CHECK(plates > 0);
    const auto& kerb = batch(s,M::stone);
    std::map<float,std::pair<float,float>> heights;
    for (const auto& v : kerb.vertices) {
        if (std::abs(v.x-3.25f) > 0.0001f) continue;
        const double z = static_cast<double>(v.z)+static_cast<double>(s.origin_z);
        if (z < 8 || z > 40) continue;
        auto& h = heights.try_emplace(v.z,v.y,v.y).first->second;
        h.first = std::min(h.first,v.y);
        h.second = std::max(h.second,v.y);
    }
    int checked = 0;
    for (const auto& [z,h] : heights) {
        const double m = static_cast<double>(z)+static_cast<double>(s.origin_z);
        if (std::abs(m-20) > 1.99 && std::abs(m-31) > 2.99) continue;
        JAGE_CHECK(h.second-h.first >= 0.0249f && h.second-h.first <= 0.0301f);
        ++checked;
    }
    JAGE_CHECK(checked >= 4);
    Problems q;
    const auto far = build_street(d,{}, {},q,StreetLevel::strip);
    JAGE_CHECK(!has(far,D::joint) && !has(far,D::round) && far.triangles() < s.triangles());
}

JAGE_TEST(street, a_crossing_and_a_corner_keep_the_gutter_beside_the_kerb) {
    Document d;
    Problems p;
    JAGE_CHECK(read(R"({"format":"jage-network","version":1,"ways":[
        {"id":"w","kind":"town-street","from":null,"to":null,"points":[{"id":"a","at":[-40,0]},{"id":"c","at":[12,0]},{"id":"b","at":[60,0]}]},
        {"id":"v","kind":"village-street","from":null,"to":null,"points":[{"id":"a","at":[12,0]},{"id":"b","at":[12,-30]}]}],
        "areas":[{"id":"j","holds":["v.from"],"waits":["v"]}],"crossings":[{"id":"x","line":[[-8,-7],[-8,7]],"width":4}]})",d,p));
    const auto s = make(d,p);
    const auto world = [&](const StreetBatch& b, std::size_t corner) {
        const auto& v = b.vertices[b.indices[corner]];
        return std::array{static_cast<double>(s.origin_x)+static_cast<double>(v.x),static_cast<double>(s.origin_z)+static_cast<double>(v.z)};
    };
    const auto& stone = batch(s,M::stone);
    const auto kerb = [&](double x, double z) {
        double least = 1e9;
        for (std::size_t i = 0; i < stone.indices.size(); ++i) {
            if (stone.source[i/3] != SurfaceStrip::kerb_face) continue;
            const auto a = world(stone,i), b = world(stone,i%3 == 2 ? i-2 : i+1);
            const double u = b[0]-a[0], v = b[1]-a[1], size = u*u+v*v;
            const double t = size > 0 ? std::clamp(((x-a[0])*u+(z-a[1])*v)/size,0.0,1.0) : 0;
            least = std::min(least,std::hypot(x-a[0]-u*t,z-a[1]-v*t));
        }
        return least;
    };
    double far = 0, stripes = 0;
    for (const auto& b : s.batches)
        for (std::size_t i = 0; i < b.details.size(); ++i) {
            if (b.details[i] == D::gutter) {
                const auto x = world(b,3*i), y = world(b,3*i+1), z = world(b,3*i+2);
                far = std::max(far,kerb((x[0]+y[0]+z[0])/3,(x[1]+y[1]+z[1])/3));
            }
            if (b.details[i] == D::zebra) stripes += 1;
        }
    std::printf("    the gutter reaches %.3f m from the kerb, %g triangles of stripes\n",far,stripes);
    JAGE_CHECK(far > 0.1 && far < 0.45 && stripes > 0);
}

JAGE_TEST(street, wear_is_local_seeded_and_zero_at_birth) {
    Problems p;
    auto d = straight(120,p);
    auto part = stretch("new",0,120);
    part.set("set",Object{{"street",Object{{"age",0},{"seed",20}}}});
    d.stretches.push_back(part);
    const auto clean = make(d,p);
    JAGE_CHECK(clean.triangles() && !has(clean,D::track) && !has(clean,D::patch) && !has(clean,D::crack));
    for (const auto& b : clean.batches)
        for (const auto& v : b.vertices) JAGE_CHECK(v.wear.age+v.wear.driven+v.wear.stood+v.wear.turned+v.wear.dirt == 0);
    d.stretches[0].set("to","a+30");
    const auto worn = make(d,p);
    d.stretches.clear();
    const auto all = make(d,p);
    const auto end = [](const Street& s) {
        std::vector<std::uint32_t> tint;
        for (const auto& v : batch(s,M::asphalt).vertices) if (v.z > 30) tint.push_back(v.tint);
        return tint;
    };
    JAGE_CHECK(has(worn,D::track) && !end(worn).empty() && end(worn) == end(all));
    part.set("set",Object{{"street",Object{{"seed",32}}}});
    d.stretches.push_back(part);
    JAGE_CHECK(end(make(d,p)) != end(all));
}

JAGE_TEST(street, a_stripe_through_a_corner_takes_only_its_share_and_keeps_the_grade) {
    Junction area;
    Arm arm;
    arm.id = "w";
    arm.points = {{0,{0,0},{0,1},2,2},{1,{0,1},{0,1},2,2}};
    arm.height = [](double m) { return WantedHeight{m,1,false}; };
    area.arms.push_back(arm);
    area.crossings.push_back({"x",{{0,0.5},{2,0.5}},4});
    JunctionSurface surface;
    surface.vertices = {{0,0,0},{-2048,1024,-1},{2048,1024,3}};
    surface.triangles = {0,1,2};
    surface.strips[0].count = 1;
    Problems p;
    const auto s = build_street(area,surface,p);
    const auto& paint = batch(s,M::paint);
    double area_painted = 0;
    for (std::size_t k = 0; k < paint.indices.size(); k += 3) {
        const auto a = paint.vertices[paint.indices[k]];
        const auto b = paint.vertices[paint.indices[k+1]];
        const auto c = paint.vertices[paint.indices[k+2]];
        area_painted += static_cast<double>((b.z-a.z)*(c.x-a.x)-(b.x-a.x)*(c.z-a.z))*0.5;
    }
    for (const auto& v : paint.vertices) JAGE_CHECK(std::abs(v.y-v.x-v.z) < 0.00001f);
    JAGE_CHECK(std::abs(area_painted-0.625) < 0.000001);
}

JAGE_TEST(street, a_kind_controls_the_low_edge_steps_and_passage_check) {
    Problems p;
    Kind kind = *find_kind("town-street");
    kind.extra.emplace_back("street",Object{{"joint",1.25},{"low",0.06},{"passage",1.5}});
    Kind loaded;
    JAGE_CHECK(read_kind(write_kind(kind),loaded,p));
    auto d = straight(36,p);
    d.crossings.push_back(cross("x",14));
    d.things.push_back(Object{{"id","post"},{"at",Array{4.2,21}},{"shape",Object{{"round",0.35}}},
                              {"needs",Object{{"answer","stand"}}}});
    const auto s = build_street(d,{&loaded,1},{},p);
    JAGE_CHECK(s.triangles() && named(p,"x","kerb") && named(p,"post","passage"));
    for (const auto& issue : p) if (issue.field == "passage" && issue.item == "post") {
        const auto& m = issue.measure;
        JAGE_CHECK(!d.ways.empty() && m.way == d.ways.front().id && std::abs(m.metre-21) < 0.01);
        JAGE_CHECK(m.actual >= 0 && m.actual < m.required && m.required == 1.5);
    }
    p.clear();
    auto hill = straight(20,p);
    if (hill.ways.empty()) return;
    hill.ways[0].points.back().y = 3.2;
    const auto steps = make(hill,p);
    JAGE_CHECK(has(steps,D::step));
    for (const auto& b : steps.batches)
        for (std::size_t i = 0; i < b.details.size(); ++i)
            if (b.details[i] == D::step) JAGE_CHECK(b.source[i] == SurfaceStrip::pavement);
    auto cycle = stretch("cycle",3,16);
    cycle.set("strip",Object{{"strip","cycle"},{"right",-3.25},{"left",-2}});
    hill.stretches.push_back(cycle);
    JAGE_CHECK(has(make(hill,p),D::bicycle));
    auto bad = stretch("invalid",0,10);
    bad.set("set",Object{{"street",Object{{"every",0}}}});
    hill.stretches.push_back(bad);
    JAGE_CHECK(!make(hill,p).triangles() && named(p,"invalid","street.every"));
}

JAGE_TEST(street, wheelchair_crosses_from_each_walk_with_three_centimetres_of_climb) {
    namespace nav = jage::navigation;
    Problems p;
    auto d = straight(30,p);
    d.crossings.push_back(cross("x",15));
    const auto s = make(d,p);
    nav::NavSettings settings;
    nav::NavProfile profile;
    profile.cell = 0.0625f;
    profile.cell_height = 0.01f;
    profile.tile = 8;
    profile.climb = 0.03f;
    profile.radius = 0.4f;
    settings.profiles.push_back(profile);
    nav::BakeTriangles soup;
    for (const auto& b : s.batches) {
        const auto first = static_cast<std::uint32_t>(soup.vertices.size());
        for (const auto& v : b.vertices) soup.vertices.push_back({v.x,v.y,v.z});
        for (auto index : b.indices) soup.indices.push_back(index+first);
    }
    const auto keys = nav::tiles_touched(profile,soup);
    std::vector<nav::BakedTile> tiles;
    std::string error;
    JAGE_CHECK(nav::bake_tiles(settings,0,soup,keys,tiles,error));
    auto mesh = nav::Mesh::create(settings,0,64,error);
    JAGE_CHECK(mesh && !tiles.empty());
    if (!mesh) return;
    for (auto& tile : tiles) JAGE_CHECK(mesh->add_tile(tile.mesh_data,error));
    for (float side : {-1.0f,1.0f}) {
        std::array<nav::Vec3,64> path{};
        const auto result = mesh->find_path({4.2f*side,0,-6},{-4.2f*side,0,6},{},path);
        JAGE_CHECK(result.status == nav::NavStatus::Complete && !result.partial);
    }
}

JAGE_TEST(street, one_kilometre_has_one_batch_per_material) {
    Problems p;
    const auto d = straight(1000,p);
    const auto s = make(d,p);
    JAGE_CHECK(!has_errors(p) && s.triangles() > 0 && s.draws() <= 7 && s.mesh_bytes() > 0);
    std::printf("street 1 km: %zu triangles, %zu draws, %llu mesh bytes\n",s.triangles(),s.draws(),
                static_cast<unsigned long long>(s.mesh_bytes()));
}

bool joined(const JunctionSurface& base, const Street& s) {
    using Anchor = std::tuple<float,float,float>;
    std::set<Anchor> stone, walk;
    std::vector<unsigned> shared(base.vertices.size(),0);
    for (const auto& k : base.kerbs) for (auto v : k.high) shared[v] = 4;
    for (const auto strip : {SurfaceStrip::kerb_top,SurfaceStrip::pavement}) {
        const auto range = base.strips[static_cast<std::size_t>(strip)];
        for (auto i = 3*range.first; i < 3*(range.first+range.count); ++i)
            shared[base.triangles[i]] |= strip == SurfaceStrip::kerb_top ? 1u : 2u;
        auto& found = strip == SurfaceStrip::kerb_top ? stone : walk;
        const auto& b = batch(s,strip == SurfaceStrip::kerb_top ? M::stone : M::walk);
        for (std::size_t i = 0; i < b.indices.size(); ++i) {
            if (b.source[i/3] != strip) continue;
            const auto v = b.vertices[b.indices[i]];
            found.emplace(v.x,v.y,v.z);
        }
    }
    for (std::size_t i = 0; i < shared.size(); ++i) {
        if (shared[i] != 3) continue;
        const auto v = base.vertices[i];
        const Anchor a{static_cast<float>(v.x)/kRasterPerMetre,v.y,static_cast<float>(v.z)/kRasterPerMetre};
        if (!stone.contains(a) || !walk.contains(a)) return false;
    }
    return true;
}

JAGE_TEST(street_sets, paint_and_iron_partition_the_original_carriageway) {
    std::size_t painted = 0;
    for (std::uint64_t seed = 1; seed <= 300; ++seed) {
        auto area = random_set(seed,Climbs::town);
        const auto base = build_junction(area);
        Problems p;
        const auto s = build_street(area,base,p);
        bool valid = check_surface(base).sound() && s.triangles() && joined(base,s);
        painted += !batch(s,M::paint).indices.empty();
        std::array<double,kStripCount> before{}, after{};
        for (std::size_t i = 0; i <= static_cast<std::size_t>(SurfaceStrip::cycle); ++i) {
            const auto range = base.strips[i];
            for (std::uint32_t j = range.first; j < range.first+range.count; ++j) {
                const auto a = base.world(base.triangles[3*j]), b = base.world(base.triangles[3*j+1]), c = base.world(base.triangles[3*j+2]);
                before[i] += (b.z-a.z)*(c.x-a.x)-(b.x-a.x)*(c.z-a.z);
            }
        }
        for (const auto& b : s.batches) {
            valid = valid && b.source.size()*3 == b.indices.size();
            for (std::size_t j = 0; j < b.source.size(); ++j) {
                if (&b == &batch(s,M::paint) || &b == &batch(s,M::iron))
                    valid = valid && b.source[j] <= SurfaceStrip::cycle && b.source[j] != SurfaceStrip::passage;
                if (b.source[j] > SurfaceStrip::cycle) continue;
                const auto& a = b.vertices[b.indices[3*j]];
                const auto& u = b.vertices[b.indices[3*j+1]];
                const auto& v = b.vertices[b.indices[3*j+2]];
                const double twice = static_cast<double>((u.z-a.z)*(v.x-a.x)-(u.x-a.x)*(v.z-a.z));
                valid = valid && twice > -0.0001;
                after[static_cast<std::size_t>(b.source[j])] += twice;
            }
        }
        for (std::size_t i = 0; i < kStripCount; ++i) valid = valid && std::abs(before[i]-after[i]) < 0.00001*before[i]+0.001;
        if (!valid) std::printf("street set %llu\n",static_cast<unsigned long long>(seed));
        JAGE_CHECK(valid);
    }
    JAGE_CHECK(painted > 0);
}
}  // namespace
