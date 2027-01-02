#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>

#include "jage/platform/file.hpp"
#include "jage/roads/rail_mesh.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage::roads;
double distance(RailPoint a, RailPoint b) {
    const double x = a.x-b.x, y = a.y-b.y, z = a.z-b.z;
    return std::sqrt(x*x+y*y+z*z);
}
Railway example() {
    std::ifstream file(JAGE_RAIL_EXAMPLE);
    const std::string text(std::istreambuf_iterator<char>{file},{});
    Problems p;
    Document d;
    Railway r;
    JAGE_CHECK(read(text,d,p));
    JAGE_CHECK(build_railway(d,{}, {},r,p));
    JAGE_CHECK(p.empty());
    return r;
}

JAGE_TEST(railway, ambiguous_node_keeps_the_independent_alignments) {
    Document d;
    Problems p;
    Railway r;
    if (!read(R"({"format":"jage-network","version":1,"nodes":[{"id":"hub","at":[0,0],"y":0}],"ways":[
        {"id":"a","kind":"railway","from":"hub","to":null,"points":[{"id":"p","at":[50,0],"y":0}]},
        {"id":"b","kind":"railway","from":"hub","to":null,"points":[{"id":"p","at":[-50,0],"y":0}]},
        {"id":"c","kind":"railway","from":"hub","to":null,"points":[{"id":"p","at":[0,50],"y":0}]}]})",d,p)) {
        JAGE_CHECK(false);
        return;
    }
    JAGE_CHECK(build_railway(d,{}, {},r,p) && has_errors(p) && r.tracks.size() == 3 && r.switches.empty());
    JAGE_CHECK(p.size() == 3 && p.front().sentence.find("hub") != std::string::npos);
}

JAGE_TEST(railway, short_branch_is_reported_before_any_mesh_request) {
    Document d;
    Problems p;
    Railway r;
    if (!read(R"({"format":"jage-network","version":1,"ways":[
        {"id":"main","kind":"railway","from":null,"to":null,
         "points":[{"id":"a","at":[0,0],"y":0},{"id":"b","at":[100,0],"y":0}]},
        {"id":"stub","kind":"railway","from":{"on":"main","at":"a+40"},"to":null,
         "points":[{"id":"p","at":[60,-1],"y":0}]}]})",d,p)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(build_railway(d,{}, {},r,p) && has_errors(p) && r.tracks.size() == 1 && r.switches.empty());
    JAGE_CHECK(p.size() == 1 && p[0].sentence == "Move stub farther from main to make room for a switch.");
}

JAGE_TEST(railway, join_preserves_the_starting_train_without_requiring_settings_on_the_tail) {
    Document d;
    Problems p;
    Railway r;
    if (!read(R"({"format":"jage-network","version":1,"ways":[
        {"id":"one","kind":"railway","from":null,"to":null,"rail":{"bufferFrom":true,"train":{"cars":1,"speed":30}},
         "points":[{"id":"a","at":[0,0],"y":0},{"id":"b","at":[50,0],"y":0}]},
        {"id":"two","kind":"railway","from":null,"to":null,
         "points":[{"id":"c","at":[50,0],"y":0},{"id":"d","at":[100,0],"y":0}]}]})",d,p)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(edit(d,jage::core::json::Object{{"op","join"},{"on","one"},{"with","two"}},p));
    JAGE_CHECK(build_railway(d,{}, {},r,p) && p.empty() && r.tracks.size() == 1 && r.services.size() == 1 &&
               r.tracks[0].buffer_from && r.tracks[0].line.length() == 100);
}

JAGE_TEST(railway, one_bad_attachment_keeps_the_street_crossing_and_other_departures) {
    Document d;
    Problems p;
    Railway r;
    if (!read(R"({"format":"jage-network","version":1,"ways":[
        {"id":"road","kind":"town-street","from":null,"to":null,
         "points":[{"id":"a","at":[0,-50],"y":0},{"id":"b","at":[0,50],"y":0}]},
        {"id":"bad","kind":"railway","from":{"on":"road","at":"a+20"},"to":null,
         "points":[{"id":"p","at":[60,-30],"y":0}],"rail":{"train":{"cars":1,"speed":30}}},
        {"id":"good","kind":"railway","from":null,"to":null,
         "points":[{"id":"a","at":[-50,0],"y":0},{"id":"b","at":[50,0],"y":0}],
         "rail":{"train":{"cars":2,"speed":50}}}]})",d,p)) { JAGE_CHECK(false); return; }
    const auto original = write(d);
    const auto street = build_street(d,{}, {},p);
    JAGE_CHECK(street.triangles() > 0 && p.size() == 1 && p[0].level == Level::warning && p[0].item == "bad");
    Problems errors;
    JAGE_CHECK(build_railway(d,{}, {},r,errors) && has_errors(errors));
    JAGE_CHECK(errors.size() == 1 && !p.empty() && errors[0].sentence == p[0].sentence && p[0].sentence.find("bad") != std::string::npos);
    JAGE_CHECK(r.tracks.size() == 1 && r.find("good") == 0 && r.crossings.size() == 1 && r.crossings.front().track == 0);
    JAGE_CHECK(r.services.size() == 1 && r.services.front().start == 0 && r.services.front().cars == 2);
    JAGE_CHECK(write(d) == original);
}

JAGE_TEST(railway, sloping_road_meets_both_boards_and_leaves_flange_space) {
    Document d;
    Problems p;
    Railway r;
    RailMeshes meshes;
    if (!read(R"({"format":"jage-network","version":1,"ways":[
        {"id":"track","kind":"railway","from":null,"to":null,
         "points":[{"id":"a","at":[-20,0],"y":-0.4},{"id":"b","at":[20,0],"y":0.4}]},
        {"id":"road","kind":"lane","from":null,"to":null,
         "points":[{"id":"a","at":[0,-30],"y":-0.5},{"id":"b","at":[0,30],"y":0.7}]}]})",d,p)
        || !build_railway(d,{}, {},r,p) || !rail_meshes(r,{},meshes,p) || r.crossings.size() != 1) {
        JAGE_CHECK(false);
        return;
    }
    const auto street = build_street(d,{}, {},p);
    JAGE_CHECK(!has_errors(p) && street.triangles() > 0);
    const auto& t = r.tracks.front();
    int sides = 0, grooves = 0, foundations = 0;
    for (const auto& batch : street.batches) for (auto index : batch.indices) {
        const auto& v = batch.vertices[index];
        const double x = static_cast<double>(street.origin_x)+static_cast<double>(v.x);
        const double y = static_cast<double>(street.origin_y)+static_cast<double>(v.y);
        const double z = static_cast<double>(street.origin_z)+static_cast<double>(v.z);
        JAGE_CHECK(std::abs(z) >= t.board_edge()-0.0001);
        if (std::abs(std::abs(z)-t.board_edge()) < 0.0001) {
            JAGE_CHECK(std::abs(y-0.02*x) < 0.0001);
            sides |= z > 0 ? 1 : 2;
        }
    }
    for (const auto& [key,chunk] : meshes) {
        const auto& concrete = chunk.batches[static_cast<std::size_t>(RailMaterial::concrete)];
        for (const auto& v : concrete.vertices) {
            const double z = chunk.origin.z+static_cast<double>(v.z);
            if (std::abs(std::abs(z)-t.board_edge()) < 0.0001 && v.y < -0.51f) foundations |= z > 0 ? 1 : 2;
        }
        const auto& batch = chunk.batches[static_cast<std::size_t>(RailMaterial::metal)];
        for (const auto& v : batch.vertices) {
            const double x = chunk.origin.x+static_cast<double>(v.x), z = chunk.origin.z+static_cast<double>(v.z);
            if (std::abs(x) > 1 || std::abs(std::abs(z)-(t.head()-0.1)) > 0.0001) continue;
            JAGE_CHECK(std::abs(static_cast<double>(v.y)-0.02*x+0.04) < 0.0001);
            grooves |= z > 0 ? 1 : 2;
        }
    }
    JAGE_CHECK(sides == 3 && grooves == 3 && foundations == 3);
}

JAGE_TEST(railway, loose_ballast_is_local_and_the_crib_reaches_the_sleeper) {
    auto r = example();
    RailMeshes meshes;
    RailView view;
    view.eye = {50,2,0};
    Problems p;
    if (!rail_meshes(r,view,meshes,p)) { JAGE_CHECK(false); return; }
    std::size_t loose = 0, slope = 0;
    for (const auto& [key,chunk] : meshes) {
        const auto& bed = chunk.batches[static_cast<std::size_t>(RailMaterial::ballast)];
        for (const auto& v : bed.vertices) {
            const double x = chunk.origin.x+static_cast<double>(v.x), z = chunk.origin.z+static_cast<double>(v.z);
            if (v.tint == 0xff323d49 || v.tint == 0xff555861) {
                JAGE_CHECK(chunk.level == RailLevel::full && std::abs(x-50) < 22);
                if (std::abs(z) > 1.6) ++slope;
                if (std::abs(z) < 0.7 && v.y > -0.22f) ++loose;
            }
        }
    }
    JAGE_CHECK(loose > 100 && slope > 100);
}

JAGE_TEST(railway, bank_gauge_and_alignment) {
    const auto r = example();
    if (r.tracks.size() != 3 || r.switches.size() != 1 || r.crossings.size() != 1) { JAGE_CHECK(false); return; }
    JAGE_CHECK(r.crossings[0].other == "road" && std::abs(r.crossings[0].metre-155) < 1e-8);
    const auto& line = r.tracks[r.find("branch")];
    const auto& main = r.tracks[r.find("main")];
    JAGE_CHECK(main.platforms.size() == 1 && main.masts == 1 && main.closed);
    JAGE_CHECK(distance(main.at(200).centre,line.at(0).centre) < 1e-8);
    JAGE_CHECK(distance(main.at(200).forward,line.at(0).forward) < 1e-8);
    JAGE_CHECK(std::abs(line.at(0).left.y) < 1e-12 && std::abs(line.at(100).left.y) > 0.09);
    const auto& sw = r.switches.front();
    JAGE_CHECK(sw.fork.end > 32 && sw.fork.frog > 21 && sw.fork.frog < 22);
    const auto level_heads = [&](double m) {
        const auto a = main.at(m+200);
        const auto nearest = line.line.nearest({a.centre.x,a.centre.z});
        const auto b = line.at(nearest.metre);
        for (int side : {-1,1})
            JAGE_CHECK(std::abs(a.point(side*main.head()).y-b.point(-side*line.head()).y) < 0.001);
    };
    level_heads(sw.through.frog);
    for (double m = 0.1; m < sw.through.end; m += main.sleeper) level_heads(m);
    JAGE_CHECK(std::abs(line.at(sw.fork.end).left.y) < 1e-10 && std::abs(line.at(sw.fork.end+10).left.y) > 0.01);
    for (const auto& t : r.tracks) for (double m = 0; m < t.line.length(); m += 0.25) {
        const auto row = t.at(m);
        JAGE_CHECK(std::abs(distance(row.point(0.7175),row.point(-0.7175))-1.435) < 1e-9);
    }
}

void check_steps(const char* network, std::size_t legs) {
    std::ifstream file(network);
    const std::string text(std::istreambuf_iterator<char>{file},{});
    Problems p;
    Document d;
    Railway r;
    if (!read(text,d,p) || !build_railway(d,{}, {},r,p) || r.services.empty()) {
        JAGE_CHECK(false);
        return;
    }
    auto service = r.services.back();
    service.speed = 80;
    service.stops.clear();
    RailRoute route;
    if (!r.route(service,route,p) || route.legs.size() != legs) { JAGE_CHECK(false); return; }
    constexpr double step = 80/3.6/60, probe = 0.0001;
    const auto contact = [&](double m, int sign) { return r.at(route,m).point(sign*0.7535); };
    const auto error = [&](RailPoint a, RailPoint b, RailPoint before, RailPoint after) {
        const auto residual = [](double x, double y, double l, double h) {
            return y-x-step*((x-l)+(h-y))/(2*probe);
        };
        return distance({residual(a.x,b.x,before.x,after.x),residual(a.y,b.y,before.y,after.y),
                         residual(a.z,b.z,before.z,after.z)},{});
    };
    for (std::size_t leg = 1; leg < legs; ++leg) {
        const double join = route.legs[leg].begin;
        double worst = 0;
        std::size_t crossings = 0;
        for (int tick = 1; tick*step+route.train_length() < route.length; ++tick) {
            const double m = route.motion(tick/60.).travel;
            const double last = route.motion((tick-1)/60.).travel;
            for (std::size_t n = 0; n < service.cars; ++n) {
                const auto a = r.car(route,n,last,last), b = r.car(route,n,m,last);
                constexpr double offsets[] = {17.75,15.25,4.75,2.25};
                for (std::size_t i = 0; i < 4; ++i) {
                    const double x = m+20*static_cast<double>(service.cars-1-n)+offsets[i];
                    if (std::abs(x-join) > 40) continue;
                    if (a.axles[i].track != b.axles[i].track) ++crossings;
                    for (int sign : {-1,1}) {
                        const auto wheel = [&](const RailCar& car) { return sign > 0 ? car.axles[i].left : car.axles[i].right; };
                        // Measure speed just outside the frame so a jump inside it cannot enter either derivative.
                        const auto u = contact(x-step,sign), v = contact(x,sign);
                        const auto l = contact(x-step-probe,sign), h = contact(x+probe,sign);
                        const auto start = wheel(a), end = wheel(b);
                        JAGE_CHECK(distance(start,u) < 1e-8 && distance(end,v) < 1e-8);
                        worst = std::max(worst,error(start,end,l,h));
                    }
                }
            }
        }
        std::printf("80 km/h at %.3f m: %zu axles, peak frame residual %.6f mm\n",join,crossings,worst*1000);
        JAGE_CHECK(crossings == service.cars*4 && worst < 0.001);
    }
}

JAGE_TEST(railway, consecutive_contacts_at_eighty_through_both_turnout_ends) {
    check_steps(JAGE_RAIL_EXAMPLE,2);
    check_steps(JAGE_RAIL_STATION,3);
}

JAGE_TEST(railway, six_cars_run_the_same_route_at_any_frame_rate) {
    const auto server = example(), client = example();
    if (server.services.size() != 2 || client.services.size() != 2) { JAGE_CHECK(false); return; }
    Problems p;
    RailRoute route, replay;
    if (!server.route(server.services.back(),route,p) || !client.route(client.services.back(),replay,p)) {
        JAGE_CHECK(false);
        return;
    }
    JAGE_CHECK(route.legs.size() == 2 && route.service.cars == 6);
    JAGE_CHECK(route.motion(21).travel == 460 && route.motion(30).speed == 0 && route.motion(31).speed > 0);
    JAGE_CHECK(route.motion(100).speed == 0);
    std::uint64_t hits = 0;
    for (int tick = 0; tick < 2700; ++tick) {
        const double seconds = tick/60.;
        const auto pos = route.motion(seconds);
        const auto prev = route.motion(seconds-1./60);
        for (std::size_t n = 0; n < 6; ++n) {
            const auto car = server.car(route,n,pos.travel,prev.travel);
            const auto draw = client.car(replay,n,replay.motion(seconds).travel,replay.motion(seconds-1./30).travel);
            JAGE_CHECK(car.body.centre == draw.body.centre && car.body.up == draw.body.up);
            for (std::size_t i = 0; i < 4; ++i) {
                const auto& a = car.axles[i];
                hits += a.joints;
                JAGE_CHECK(a.left == draw.axles[i].left && a.right == draw.axles[i].right);
                const auto row = server.tracks[a.track].at(a.metre);
                JAGE_CHECK(distance(a.left,row.point(0.7535)) < 0.002 && distance(a.right,row.point(-0.7535)) < 0.002);
            }
        }
    }
    JAGE_CHECK(hits > 500);
    for (double m : {200.,200+server.tracks[0].line.metres({"d",0}).value_or(0)}) {
        const auto a = server.at(route,m-0.0001), b = server.at(route,m+0.0001);
        JAGE_CHECK(distance(a.point(0.7535),b.point(0.7535)) < 0.001);
    }
    const auto fast = server.car(route,0,500,0);
    JAGE_CHECK(fast.axles[0].joints >= 19);
}

JAGE_TEST(railway, switch_selects_the_line_and_a_hanging_car_rides_below) {
    auto r = example();
    if (r.services.size() != 2 || r.switches.empty()) { JAGE_CHECK(false); return; }
    RailRoute route;
    Problems p;
    JAGE_CHECK(r.route(r.services.back(),route,p));
    const std::array occupied{RailRun{route,190}};
    JAGE_CHECK(!r.set_switch(0,false,occupied,p) && r.switches[0].divert);
    const std::array clear{RailRun{route,260}};
    JAGE_CHECK(r.set_switch(0,false,clear,p));
    move_blades(r,0.2);
    JAGE_CHECK(!r.route(r.services.back(),route,p) && route.legs.size() == 2);
    move_blades(r,0.6);
    JAGE_CHECK(r.route(r.services.back(),route,p) && route.legs.size() == 1);
    JAGE_CHECK(std::abs(r.at(route,300).centre.z) < 1e-8);
    JAGE_CHECK(r.route(r.services.front(),route,p));
    const auto car = r.car(route,0,80,40);
    JAGE_CHECK(car.body.centre.y < 8 && car.axles[0].left.y == 10 && car.axles[0].left == car.axles[0].right);
    auto long_train = r.services.front();
    long_train.cars = 300;
    JAGE_CHECK(!r.route(long_train,route,p) && has_errors(p) && route.service.cars == 2);
}

JAGE_TEST(railway, chunks_sleepers_signals_and_car_meshes) {
    auto r = example();
    if (r.switches.size() != 1 || r.crossings.size() != 1 || r.services.size() != 2) { JAGE_CHECK(false); return; }
    Problems p;
    const auto raised = rail_signals(r,0,0), closed = rail_signals(r,0,1);
    JAGE_CHECK(raised[0].angle > 1.5 && closed[0].angle == 0 && closed[1].red);
    r.switches[0].divert = false;
    move_blades(r,0.4);
    JAGE_CHECK(r.switches[0].blade == 0.5);
    RailMeshes meshes;
    RailView view;
    view.eye = {200,2,0};
    view.full = 60;
    view.strip = 260;
    if (!rail_meshes(r,view,meshes,p)) { JAGE_CHECK(false); return; }
    std::array<std::size_t,3> levels{};
    double widest = 0;
    const RailIndex sections(r);
    view.index = &sections;
    std::size_t visits = 0;
    view.visits = &visits;
    bool mast_across = false, lamp_seated = false, nosing = false, recess = false;
    for (const auto& [key,chunk] : meshes) {
        ++levels[static_cast<std::size_t>(chunk.level)];
        for (const auto& v : chunk.batches[static_cast<std::size_t>(RailMaterial::concrete)].vertices) {
            const double z = chunk.origin.z+static_cast<double>(v.z);
            const double x = chunk.origin.x+static_cast<double>(v.x);
            if (x > 200 && x < 240 && v.tint == 0xff484e51) widest = std::max(widest,1.30-z);
            if (std::abs(z+1.70) < 0.0001 && v.y == 0.55f) nosing = true;
            if (std::abs(z+1.79) < 0.0001 && v.y < -0.5f) recess = true;
        }
        const auto& metal = chunk.batches[static_cast<std::size_t>(RailMaterial::metal)];
        for (const auto& v : metal.vertices) {
            const double x = chunk.origin.x+static_cast<double>(v.x);
            const double z = chunk.origin.z+static_cast<double>(v.z);
            if (std::abs(x-225) < 0.11 && v.y > 7) {
                JAGE_CHECK(z > 2.7);
                mast_across = true;
            }
            if (std::abs(x-closed[0].pivot.centre.x) < 0.15 && std::abs(z-closed[0].pivot.centre.z) < 0.18 &&
                v.y > 2.23f && v.y < 2.25f) lamp_seated = true;
        }
        for (const auto& sleeper : chunk.sleepers) JAGE_CHECK(sleeper.width < 2.61);
        JAGE_CHECK(chunk.draws() <= chunk.batches.size()+1);
        for (const auto& batch : chunk.batches) {
            JAGE_CHECK(batch.indices.size()%3 == 0);
            for (auto index : batch.indices) JAGE_CHECK(index < batch.vertices.size());
        }
        if (chunk.sleepers.empty()) continue;
        view.only = key;
        RailMeshes single;
        JAGE_CHECK(rail_meshes(r,view,single,p) && single.size() == 1 && single.begin()->second.triangles() == chunk.triangles());
        JAGE_CHECK(visits > 0 && visits < 30);
    }
    JAGE_CHECK(mast_across && lamp_seated && nosing && recess);
    JAGE_CHECK(levels[0] && levels[1] && levels[2] && widest > 5.5);
    const auto cast = rail_sleeper(), wood = rail_sleeper(true);
    JAGE_CHECK(cast.indices.size() > wood.indices.size() && !wood.vertices.empty());
    bool centre = false, seat = false, end = false;
    for (const auto& v : cast.vertices) {
        if (v.x == 0 && v.y == 0.175f) centre = true;
        if (v.x == 0.25f && v.y == 0.214f) seat = true;
        if (v.x == 0.5f && v.y < 0.175f && v.y > 0) end = true;
    }
    JAGE_CHECK(centre && seat && end);
    move_blades(r,0.4);
    for (const auto& service : r.services) {
        RailRoute route;
        JAGE_CHECK(r.route(service,route,p));
        RailChunk chunk;
        rail_train_mesh(r,route,0,chunk);
        JAGE_CHECK(chunk.triangles() > 200*service.cars);
        RailChunk visible;
        for (std::size_t i = 0; i < service.cars; ++i) rail_car_mesh(r,route,i,0,visible);
        JAGE_CHECK(visible.triangles() == chunk.triangles() && visible.draws() == chunk.draws());
    }
}
JAGE_TEST(railway, both_routes_ride_the_drawn_heads_across_the_switch) {
    auto r = example();
    if (r.switches.empty() || r.services.empty()) { JAGE_CHECK(false); return; }
    Problems p;
    for (bool divert : {false,true}) {
        JAGE_CHECK(r.set_switch(0,divert,{},p));
        move_blades(r,1);
        RailRoute route;
        RailMeshes meshes;
        RailView view;
        view.eye = {195,2,0};
        view.full = 160;
        view.far = 160;
        if (!r.route(r.services.back(),route,p) || !rail_meshes(r,view,meshes,p)) { JAGE_CHECK(false); return; }
        std::vector<std::pair<RailPoint,RailPoint>> heads;
        for (const auto& [key,chunk] : meshes) {
            const auto& batch = chunk.batches[static_cast<std::size_t>(RailMaterial::metal)];
            for (std::size_t i = 0; i+3 < batch.vertices.size(); i += 4) {
                const auto point = [&](std::size_t j) {
                    const auto& v = batch.vertices[i+j];
                    return RailPoint{chunk.origin.x+static_cast<double>(v.x),chunk.origin.y+static_cast<double>(v.y),
                                     chunk.origin.z+static_cast<double>(v.z)};
                };
                const auto a = point(0), b = point(1), c = point(2);
                if (a.x < 148 || a.x > 250 || std::abs(a.y) > 0.15 || batch.vertices[i].tint != 0xff97958e) continue;
                JAGE_CHECK(distance(b,c) < 0.03002);
                if (distance(b,c) > 0.03002 || std::abs(b.x-a.x) < 1e-6) continue;
                const auto middle = [](RailPoint l, RailPoint h) { return RailPoint{(l.x+h.x)/2,(l.y+h.y)/2,(l.z+h.z)/2}; };
                heads.emplace_back(middle(a,point(3)),middle(b,c));
            }
        }
        double worst = 0;
        for (double m = 150; m < 245; m += 0.035) {
            const auto car = r.car(route,0,m-117.75,m-117.76);
            for (auto wheel : {car.axles[0].left,car.axles[0].right}) {
                double best = 1;
                for (auto [a,b] : heads) {
                    if (wheel.x < std::min(a.x,b.x)-0.062 || wheel.x > std::max(a.x,b.x)+0.062) continue;
                    const double u = std::clamp((wheel.x-a.x)/(b.x-a.x),0.,1.);
                    const RailPoint at{a.x+(b.x-a.x)*u,a.y+(b.y-a.y)*u,a.z+(b.z-a.z)*u};
                    // The running face can transfer to the stock rail within the wheel tread.
                    if (distance(at,wheel) < 0.062) best = std::min(best,std::abs(at.y-wheel.y));
                }
                worst = std::max(worst,best);
            }
        }
        JAGE_CHECK(worst < 0.002);
    }
}

void throat(double spacing) {
    using jage::core::json::Object;
    Document d;
    for (int i = 0; i < 4; ++i) {
        Way w;
        w.id = "track"+std::to_string(i);
        w.kind = "railway";
        const double z = i*spacing;
        w.points = {Point{"a",{0,z},0,{},90,{}, {}, {}},Point{"b",{400,z},0,{},90,{}, {}, {}}};
        d.ways.push_back(std::move(w));
    }
    for (int i = 0; i < 3; ++i) {
        Way w;
        w.id = "branch"+std::to_string(i);
        w.kind = "railway";
        const double x = 60+100*i, z = spacing*i;
        w.from = Object{{"on","track"+std::to_string(i)},{"at",write_place({"a",x})}};
        w.to = Object{{"on","track"+std::to_string(i+1)},{"at",write_place({"a",x+80})}};
        w.points = {Point{"p",{x,z},0,{},90,{}, {}, {}},Point{"q",{x+80,z+spacing},0,{},90,{}, {}, {}}};
        d.ways.push_back(std::move(w));
    }
    Railway r;
    Problems p;
    RailMeshes meshes;
    RailView view;
    view.eye = {200,2,12};
    view.full = 250;
    if (!build_railway(d,{}, {},r,p) || !rail_meshes(r,view,meshes,p)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(r.switches.size() == 6 && r.crossings.empty());
    std::size_t missing = 0;
    for (const auto& sw : r.switches) {
        const auto& fork = r.tracks[sw.branch];
        const auto& main = r.tracks[sw.main];
        const auto probe = [&](double m) {
            const auto v = fork.line.at(sw.from ? m : fork.line.length()-m);
            return main.line.nearest(v.position);
        };
        double low = 0, high = fork.line.length()*0.5;
        for (int step = 0; step < 32; ++step) {
            const double m = (low+high)*0.5;
            if (probe(m).distance < 2*fork.head()) low = m;
            else high = m;
        }
        const double frog = sw.from ? high : fork.line.length()-high;
        const double side = (probe(high).sideways > 0 ? -1 : 1)*sw.along*(sw.from ? 1 : -1)*fork.head();
        const auto row = fork.at(frog);
        const double gap = 0.06/std::abs(row.forward.z);
        const auto centre = row.point(side);
        bool crossed = false, tip = false;
        for (const auto& [key,chunk] : meshes) {
            const auto& metal = chunk.batches[static_cast<std::size_t>(RailMaterial::metal)];
            for (std::size_t i = 0; i+3 < metal.vertices.size(); i += 4) {
                const auto& a = metal.vertices[i];
                const auto& b = metal.vertices[i+1];
                if (a.tint != 0xff97958e || std::abs(a.y) > 0.001f) continue;
                const double dx = chunk.origin.x+static_cast<double>(a.x)-centre.x, dz = chunk.origin.z+static_cast<double>(a.z)-centre.z;
                const double u = dx*row.forward.x+dz*row.forward.z;
                if (std::abs(u) > 2 || std::abs(dx*row.left.x+dz*row.left.z) > 0.025) continue;
                const double v = static_cast<double>(b.x-a.x)*row.forward.x+static_cast<double>(b.z-a.z)*row.forward.z;
                if (v <= 0 || std::abs(static_cast<double>(b.x-a.x)*row.left.x+static_cast<double>(b.z-a.z)*row.left.z) > v*0.015) continue;
                if (u < gap-0.01 && u+v > -gap+0.01) crossed = true;
                if (std::abs(std::abs(u)-gap) < 0.01 || std::abs(std::abs(u+v)-gap) < 0.01) tip = true;
            }
        }
        if (crossed || !tip) ++missing;
    }
    JAGE_CHECK(missing == 0);
    struct Tie {
        XZ centre, length, depth;
        bool overlaps(const Tie& b) const {
            const auto dot = [](XZ a, XZ v) { return a.x*v.x+a.z*v.z; };
            for (auto v : {length,depth,b.length,b.depth}) {
                const double span = std::abs(dot(length,v))+std::abs(dot(depth,v))+std::abs(dot(b.length,v))+std::abs(dot(b.depth,v));
                if (std::abs(dot({centre.x-b.centre.x,centre.z-b.centre.z},v)) >= span-1e-6) return false;
            }
            return true;
        }
    };
    std::vector<Tie> ties;
    for (const auto& [key,chunk] : meshes) {
        const auto& batch = chunk.batches[static_cast<std::size_t>(RailMaterial::concrete)];
        for (std::size_t i = 0; i+3 < batch.vertices.size(); i += 4) {
            const auto& a = batch.vertices[i];
            const auto& b = batch.vertices[i+1];
            const auto& c = batch.vertices[i+2];
            if (a.tint != 0xff484e51 && a.tint != 0xff454b50) continue;
            if (std::abs(a.y+0.182f) > 0.001f || std::abs(c.y-a.y) > 0.001f || std::abs(c.z-a.z) < 1) continue;
            ties.push_back({{chunk.origin.x+static_cast<double>(a.x+c.x)*0.5,chunk.origin.z+static_cast<double>(a.z+c.z)*0.5},
                            {static_cast<double>(c.x-b.x)*0.5,static_cast<double>(c.z-b.z)*0.5},
                            {static_cast<double>(b.x-a.x)*0.5,static_cast<double>(b.z-a.z)*0.5}});
        }
        for (const auto& tie : chunk.sleepers) {
            const auto& f = tie.frame;
            ties.push_back({{f.centre.x,f.centre.z},{f.left.x*tie.width/2,f.left.z*tie.width/2},{f.forward.x*0.15,f.forward.z*0.15}});
        }
    }
    std::sort(ties.begin(),ties.end(),[](auto a, auto b) { return a.centre.x < b.centre.x; });
    std::size_t overlaps = 0;
    for (std::size_t i = 0; i < ties.size(); ++i)
        for (auto k = i+1; k < ties.size() && ties[k].centre.x-ties[i].centre.x < 8; ++k)
            if (ties[i].overlaps(ties[k])) ++overlaps;
    std::printf("rail station %.1f m: %zu missing frog gaps, %zu overlapping sleepers\n",spacing,missing,overlaps);
    JAGE_CHECK(ties.size() > 2000 && overlaps == 0);
    using Vertex = std::array<double,3>;
    using Face = std::array<Vertex,3>;
    std::vector<Face> faces;
    for (const auto& [key,chunk] : meshes) {
        for (const auto& batch : chunk.batches) {
            for (std::size_t n = 0; n < batch.indices.size(); n += 3) {
                Face face;
                for (std::size_t j = 0; j < 3; ++j) {
                    const auto& v = batch.vertices[batch.indices[n+j]];
                    face[j] = {chunk.origin.x+static_cast<double>(v.x),chunk.origin.y+static_cast<double>(v.y),chunk.origin.z+static_cast<double>(v.z)};
                }
                std::sort(face.begin(),face.end());
                faces.push_back(face);
            }
        }
    }
    std::sort(faces.begin(),faces.end());
    JAGE_CHECK(!faces.empty() && std::adjacent_find(faces.begin(),faces.end()) == faces.end());
}
JAGE_TEST(railway, station_throat_has_six_turnouts_without_repeated_faces) {
    for (double spacing : {4.,4.5,5.1,8.}) throat(spacing);
}
}  // namespace

int write_rail_replay(std::string_view network, std::string_view output) {
    using namespace jage::roads;
    std::string text;
    Document d;
    Problems p;
    Railway r;
    if (!jage::platform::read_text(network,text) || !read(text,d,p) || !build_railway(d,{}, {},r,p)) return 1;
    std::vector<std::uint8_t> data;
    const auto number = [&](double value) {
        const auto bytes = std::bit_cast<std::array<std::uint8_t,8>>(value);
        data.insert(data.end(),bytes.begin(),bytes.end());
    };
    const auto point = [&](RailPoint v) { number(v.x); number(v.y); number(v.z); };
    const auto frame = [&](const RailFrame& f) { point(f.centre); point(f.forward); point(f.left); point(f.up); };
    for (const auto& service : r.services) {
        RailRoute route;
        if (!r.route(service,route,p)) return 1;
        for (int tick = 0; tick <= 2700; ++tick) {
            const auto time = route.motion(tick/60.);
            const auto before = route.motion(std::max(0,tick-1)/60.);
            for (std::size_t n = 0; n < service.cars; ++n) {
                const auto car = r.car(route,n,time.travel,before.travel);
                number(time.travel);
                number(time.speed);
                frame(car.body);
                for (const auto& bogie : car.bogies) frame(bogie);
                point(car.front);
                point(car.rear);
                for (const auto& axle : car.axles) {
                    frame(axle.frame);
                    point(axle.left);
                    point(axle.right);
                    number(static_cast<double>(axle.track));
                    number(axle.metre);
                    number(axle.rotation);
                    number(static_cast<double>(axle.joints));
                }
            }
        }
    }
    return jage::platform::write_file(output,data) ? 0 : 1;
}
