#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>

#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/rng.hpp"
#include "jage/platform/time.hpp"
#include "jage/roads/line.hpp"
#include "jage/roads/needs.hpp"
#include "jage/scripting/service.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage::roads;
using jage::core::json::Value;
using jage::core::json::Object;
using jage::core::json::Array;
using Text = std::string_view;

std::string file(Text members) { return "{\"format\":\"jage-network\",\"version\":1," + std::string(members) + "}"; }

Point point(std::string id, double x, double z, double y = 0) {
    Point p;
    p.id = std::move(id);
    p.at = {x,z};
    p.y = y;
    return p;
}

Way straight() {
    Way w;
    w.id = "w";
    w.kind = "lane";
    w.points = {point("a",0,0),point("b",10,0),point("c",20,0)};
    return w;
}

bool near(double a, double b, double error = 1e-8) { return std::abs(a-b) < error; }

Document fixture(int variant) {
    Document d;
    for (int i = 0; i < 5; ++i) {
        auto w = straight();
        w.id += std::to_string(i);
        if ((variant == 1 && i == 0) || (variant == 2 && i == 4) || (variant == 3 && i == 0))
            w.points[1].at.z = variant;
        d.ways.push_back(std::move(w));
    }
    return d;
}

JAGE_TEST(document, canonical_bytes_across_platforms) {
    Document d;
    for (int i = 499; i >= 0; --i) {
        Way w;
        w.id = "w" + std::to_string(i);
        w.kind = "lane";
        for (int j = 0; j < 20; ++j) {
            auto p = point("p" + std::to_string(20*i+j),j,i);
            p.y.reset();
            w.points.push_back(std::move(p));
        }
        d.ways.push_back(std::move(w));
    }
    const auto text = write(d);
    const auto hash = jage::core::fnv1a64(text);
    Document copy;
    Problems problems;
    const auto start = jage::platform::monotonic_ns();
    const bool ok = read(text,copy,problems);
    const auto elapsed = jage::platform::monotonic_ns() - start;
    std::printf("roads: 10000 points, %zu bytes, %016llx, %.3f ms read, %llu bytes held\n",text.size(),
                static_cast<unsigned long long>(hash),static_cast<double>(elapsed) / 1e6,static_cast<unsigned long long>(copy.held_bytes()));
    JAGE_CHECK(ok && problems.empty());
    JAGE_CHECK(copy.ways.size() == 500 && write(copy) == text);
    JAGE_CHECK(hash == 0xfe950c09ec50e7cfULL && text.size() == 424217);
    JAGE_CHECK(copy.held_bytes() < 2000000);
}

JAGE_TEST(document, kinds_ids_and_scene_surface) {
    JAGE_CHECK(ready_kinds().size() == 14);
    for (const auto& k : ready_kinds()) {
        Problems problems;
        Kind copy;
        const auto bytes = write_kind(k);
        JAGE_CHECK(read_kind(bytes,copy,problems) && problems.empty() && write_kind(copy) == bytes);
    }
    const auto id = hand_id('w');
    JAGE_CHECK(id.size() == 11 && id[0] == 'w' && id != hand_id('w'));
    JAGE_CHECK(survey_id('q',"a",17,0) == survey_id('q',"a",17,0));
    JAGE_CHECK(survey_id('q',"a",17,0) != survey_id('q',"a",17,1));
    JAGE_CHECK(jage::schema::find_type("RoadNeeds") != nullptr);
    JAGE_CHECK(jage::core::find_command("network") != nullptr);
    const auto* service = jage::scripting::script_service_registry.find("roads");
    JAGE_CHECK(service != nullptr);
    if (!service) return;
    const auto request = jage::core::json::write_line(Object{{"op","line"},{"network",write(fixture(0))},{"way","w1"},{"metre",5}});
    char buffer[2048]{};
    const auto size = service->request({buffer,sizeof buffer,nullptr},nullptr,request.data(),static_cast<std::uint32_t>(request.size()));
    JAGE_CHECK(size < sizeof buffer && Text(buffer,size).find("\"ok\":true") != Text::npos);
}

JAGE_TEST(document, unknown_values_travel_with_their_item) {
    Problems p;
    Document d;
    const auto input = file(R"("nodes":[{"id":"n","at":[0,0],"extra":{"b":1,"a":"x"}}],"ways":[{"id":"w","kind":"lane","from":"n","to":null,"points":[{"id":"p","at":[5,2],"xtra":true}]}])");
    JAGE_CHECK(read(input,d,p) && p.size() == 2);
    const auto text = write(d);
    JAGE_CHECK(text.find("\"extra\":{\"a\":\"x\",\"b\":1}") != std::string::npos);
    JAGE_CHECK(text.find("\"xtra\":true") != std::string::npos);
    JAGE_CHECK(read(text,d,p) && write(d) == text);
}

JAGE_TEST(document, extensions_keep_values_that_look_like_road_fields) {
    Problems p;
    Document d;
    const auto input = file(R"("nodes":[{"id":"n","at":[1,2],"width":0.0004,
        "extra":{"width":0.0004,"from":"p+0.0004","rows":[{"at":"q-0.0004"}]}}])");
    JAGE_CHECK(read(input,d,p) && p.size() == 2);
    const auto text = write(d);
    JAGE_CHECK(text.find("\"at\":[1.000,2.000]") != std::string::npos);
    JAGE_CHECK(read(text,d,p) && write(d) == text);
    if (d.nodes.size() != 1) return;
    const auto& node = d.nodes.front();
    const auto* extra = node.find("extra");
    JAGE_CHECK(node.find("width") && node.find("width")->as_double() == 0.0004);
    JAGE_CHECK(extra && extra->find("width") && extra->find("width")->as_double() == 0.0004);
    JAGE_CHECK(text.find("\"from\":\"p+0.0004\"") != std::string::npos);
    JAGE_CHECK(text.find("\"at\":\"q-0.0004\"") != std::string::npos);
}

JAGE_TEST(broken, neighbouring_points_must_survive_millimetre_rounding) {
    Problems p;
    Document d;
    const auto input = file(R"("ways":[{"id":"w","kind":"lane","from":null,"to":null,
        "points":[{"id":"a","at":[0,0]},{"id":"b","at":[0.0004,0]}]}])");
    JAGE_CHECK(!read(input,d,p) && d.ways.empty() && p.size() == 1 && p.front().field == "at");
    p.clear();
    d.ways = {straight()};
    const auto before = write(d);
    JAGE_CHECK(!edit(d,Object{{"op","move"},{"on","w.b"},{"at",Array{0.0004,0}}},p));
    JAGE_CHECK(p.size() == 1 && p.front().field == "at" && write(d) == before);
    p.clear();
    JAGE_CHECK(edit(d,Object{{"op","move"},{"on","w.b"},{"at",Array{0.0006,0}}},p));
    JAGE_CHECK(read(write(d),d,p) && d.ways.size() == 1);
}

JAGE_TEST(broken, all_fields_and_only_whole_items) {
    Problems p;
    Document d;
    JAGE_CHECK(!read(file(R"("nodes":[{"id":"n","at":[0,2]},{"id":"m","at":1,"y":"x"},{"id":"n","at":[1,2]}])"),d,p));
    JAGE_CHECK(p.size() == 3 && d.nodes.size() == 1);
    p.clear();
    JAGE_CHECK(!read(R"({"format":"jage-network","version":2,"nodes":[{"id":"n","at":[0,0]}]})",d,p));
    JAGE_CHECK(d.nodes.empty() && p.size() == 1 && p[0].sentence == "file.version is 2, expected version 1.");
    JAGE_CHECK(!read(std::string(8388609,' '),d,p));
    JAGE_CHECK(!read(file("\"nodes\":[{\"id\":\"n\",\"at\":[1e999,0]}]"),d,p));
    JAGE_CHECK(!read(std::string(33,'['),d,p));
    std::string many = "0";
    for (int i = 0; i < 65536; ++i) many += ",0";
    JAGE_CHECK(!read(file("\"nodes\":[" + many + "]"),d,p));
    auto random = jage::core::Rng::stream(1,"roads");
    for (int i = 0; i < 200; ++i) {
        auto bytes = write(fixture(0));
        bytes.resize(1 + random.next_u64() % (bytes.size()-2));
        bytes += static_cast<char>(random.next_u32() & 31U);
        p.clear();
        JAGE_CHECK(!read(bytes,d,p) && has_errors(p));
    }
}

JAGE_TEST(broken, forty_sentences) {
    struct Case { Text members, sentence; };
    constexpr Case cases[] = {
        {R"("nodes":[{"id":"n","at":[1],"set":{}}])", R"(n.at is [1], expected two coordinates in metres.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{},"y":1000001}])", R"(n.y is 1000001, expected a number from -1000000 to 1000000.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{},"lift":"x"}])", R"(n.lift is "x", expected a number from -1000000 to 1000000.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{},"as":"x"}])", R"(n.as is "x", expected junction or roundabout.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":4}])", R"(n.set is 4, expected an object.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{"crossings":0}}])", R"(n.set.crossings is 0, expected true or false.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{"across":0}}])", R"(n.set.across is 0, expected a number from 0.001 to 10000.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{"apron":-1}}])", R"(n.set.apron is -1, expected a number from 0 to 10000.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{"splitters":"x"}}])", R"(n.set.splitters is "x", expected auto or on or off.)"},
        {R"("nodes":[{"id":"n","at":[0,0],"set":{"lanes":0}}])", R"(n.set.lanes is 0, expected a lane count or a list of lane uses.)"},
        {R"("stretches":[{"id":"s","on":1,"from":"a","to":"b","set":{}}])", R"(s.on is 1, expected a way id.)"},
        {R"("stretches":[{"id":"s","on":"w","from":"a+","to":"b","set":{}}])", R"(s.from is "a+", expected a point and signed metres.)"},
        {R"("stretches":[{"id":"s","on":"w","from":"a","to":"9","set":{}}])", R"(s.to is "9", expected a point and signed metres.)"},
        {R"("stretches":[{"id":"s","on":"w","from":"a","to":"b","set":{},"as":0}])", R"(s.as is 0, expected ground or bridge or tunnel or wall.)"},
        {R"("stretches":[{"id":"s","on":"w","from":"a","to":"b","set":{"thick":0}}])", R"(s.set.thick is 0, expected a number from 0.001 to 10000.)"},
        {R"("stretches":[{"id":"s","on":"w","from":"a","to":"b","set":{"speed":-1}}])", R"(s.set.speed is -1, expected a number from 0 to 1000.)"},
        {R"("stretches":[{"id":"s","on":"w","from":"a","to":"b","set":{"fall":5}}])", R"(s.set.fall is 5, expected a number from -1 to 1.)"},
        {R"("stretches":[{"id":"s","on":"w","from":"a","to":"b","set":{"maxClimb":-1}}])", R"(s.set.maxClimb is -1, expected a number from 0 to 10.)"},
        {R"("stretches":[{"id":"s","on":"missing","from":"a","to":"b","set":{}}])", R"(s.on is "missing", expected an existing way.)"},
        {R"("things":[{"id":"t","at":[],"shape":{"round":1},"needs":{}}])", R"(t.at is [], expected two coordinates in metres.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{"round":1},"needs":{},"turn":361}])", R"(t.turn is 361, expected a number from -360 to 360.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{},"needs":{}}])", R"(t.shape is {}, expected one round radius, box size or closed line.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{"round":0},"needs":{}}])", R"(t.shape.round is 0, expected a number from 0.001 to 100.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{"box":[2,0]},"needs":{}}])", R"(t.shape.box is [2,0], expected two dimensions from 0.001 to 200 m.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{"round":1},"needs":0}])", R"(t.needs is 0, expected an object.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{"round":1},"needs":{"clear":-1}}])", R"(t.needs.clear is -1, expected a number from 0 to 20.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{"round":1},"needs":{"lane":-1}}])", R"(t.needs.lane is -1, expected a number from 0 to 50.)"},
        {R"("things":[{"id":"t","at":[0,0],"shape":{"round":1},"needs":{"answer":"x"}}])", R"(t.needs.answer is "x", expected round or island or split or narrow or step-back or stand or auto.)"},
        {R"("things":[{"id":"t","row":{"on":"1","from":"a","every":1},"shape":{"round":1}}])", R"(t.row.on is "1", expected a way id.)"},
        {R"("things":[{"id":"t","row":{"on":"w","from":"-","every":1},"shape":{"round":1}}])", R"(t.row.from is "-", expected a point and signed metres.)"},
        {R"("things":[{"id":"t","row":{"on":"w","from":"a","every":0},"shape":{"round":1}}])", R"(t.row.every is 0, expected a number from 0.001 to 1000000.)"},
        {R"("things":[{"id":"t","row":{"on":"w","from":"a","every":1,"pair":-1},"shape":{"round":1}}])", R"(t.row.pair is -1, expected a number from 0.001 to 100000.)"},
        {R"("fields":[{"id":"f","does":"road","line":[]}])", R"(f.line is [], expected at least three coordinate pairs.)"},
        {R"("fields":[{"id":"f","does":"x","line":[[0,0],[1,1],[1,0]]}])", R"(f.does is "x", expected road or island or pavement or green or water or parking or deck or lane or cycle.)"},
        {R"("fields":[{"id":"f","does":"road","line":[[0,0],[1,1],[1,0]],"round":-1}])", R"(f.round is -1, expected a number from 0 to 100000.)"},
        {R"("fields":[{"id":"f","does":"road","line":[[0,0],[1,1],[1,0]],"kind":"missing"}])", R"(f.kind is "missing", expected a known way kind.)"},
        {R"("ways":[{"id":"w","kind":"missing","from":null,"to":null,"points":[{"id":"a","at":[0,0]},{"id":"b","at":[1,1]}]}])", R"(w.kind is "missing", expected a known way kind.)"},
        {R"("ways":[{"id":"w","kind":"lane","from":"n","to":null,"points":[{"id":"a","at":[0,0]},{"id":"b","at":[1,1]}]}])", R"(w.from is "n", expected an existing node.)"},
        {R"("ways":[{"id":"w","kind":"lane","from":null,"to":1,"points":[{"id":"a","at":[0,0]},{"id":"b","at":[1,1]}]}])", R"(w.to is 1, expected null, a node id or an attachment.)"},
        {R"("ways":[{"id":"w","kind":"lane","from":null,"to":null,"points":[]}])", R"(w.points is [], expected at least two positions including joined ends.)"},
    };
    static_assert(std::size(cases) == 40);
    for (const auto& c : cases) {
        Document d;
        Problems problems;
        JAGE_CHECK(!read(file(c.members),d,problems));
        JAGE_CHECK(problems.size() == 1 && problems.front().sentence == c.sentence);
    }
}

JAGE_TEST(line, east_has_north_on_the_left) {
    Problems p;
    const auto w = straight();
    const auto line = Line::build(w,Kind{}, {},p);
    const auto offset = line.parallel(3.5,p);
    JAGE_CHECK(near(line.at(-1).position.x,0) && near(line.at(100).position.x,20));
    JAGE_CHECK(near(offset.at(5).position.z,-3.5));
    const auto n = line.nearest({5,-2});
    JAGE_CHECK(near(n.metre,5) && near(n.sideways,2) && near(n.distance,2));
    JAGE_CHECK(near(line.nearest({7,2}).sideways,-2));
    JAGE_CHECK(p.empty());
}

JAGE_TEST(line, kerb_and_true_parallel_to_a_millimetre) {
    auto w = straight();
    w.points[2].at = {20,-10};
    w.points[0].dir = w.points[1].dir = 90;
    w.points[2].dir = 180;
    Document d;
    d.ways.push_back(w);
    Problems p;
    Document copy;
    JAGE_CHECK(read(write(d),copy,p));
    const auto lines = build_lines(copy,{}, {},p);
    JAGE_CHECK(lines.contains("w"));
    if (!lines.contains("w")) return;
    const auto& line = lines.at("w");
    const auto offset = line.parallel(3.5,p);
    JAGE_CHECK(near(line.length(),10 + 5 * std::numbers::pi));
    JAGE_CHECK(near(line.at(10).bend,0.1) && line.at(9).bend == 0);
    for (int i = 0; i <= 100; ++i) {
        const double angle = std::numbers::pi * i / 200;
        for (const auto* curve : {&line,&offset}) {
            const double radius = curve == &line ? 10 : 6.5;
            const auto s = curve->at(10 + radius * angle);
            JAGE_CHECK(near(s.position.x,10 + radius * jage::core::detmath::sin(angle),0.001));
            JAGE_CHECK(near(s.position.z,-10 + radius * jage::core::detmath::cos(angle),0.001));
            JAGE_CHECK(near(curve->nearest(s.position).metre,10 + radius * angle,0.001));
        }
    }
    const auto points = line.points(0.001);
    JAGE_CHECK(points.size() > 5);
    for (std::size_t i = 1; i < points.size(); ++i)
        JAGE_CHECK(line.nearest({(points[i-1].x + points[i].x)/2,(points[i-1].z + points[i].z)/2}).distance <= 0.001001);
    JAGE_CHECK(p.empty());
    JAGE_CHECK(line.parallel(11,p).length() == 0 && has_errors(p));
}

JAGE_TEST(line, implicit_circle_widths_heights_and_ground) {
    auto w = straight();
    w.points[1].at = {10,10};
    Problems p;
    JAGE_CHECK(near(Line::build(w,Kind{}, {},p).length(),10 * std::numbers::pi));
    w = straight();
    w.points[0].l = 2;
    w.points[2].l = 4;
    w.points[1].y.reset();
    JAGE_CHECK(Line::build(w,Kind{}, {},p).length() == 0 && has_errors(p));
    p.clear();
    Kind k;
    k.max_climb = 0.1;
    auto line = Line::build(w,k,[](XZ) { return 50.0; },p);
    JAGE_CHECK(near(line.at(10).left,3) && near(line.at(10).height,0.85));
    JAGE_CHECK(near(line.at(10).climb,0) && near(line.at(5).climb,0.1));
    for (int i = 0; i <= 200; ++i) JAGE_CHECK(std::abs(line.at(i * 0.1).climb) <= k.max_climb);
    w.points[1].lift = 0.75;
    line = Line::build(w,k,[](XZ) { return 1.0; },p);
    JAGE_CHECK(near(line.at(10).height,1.75));
    JAGE_CHECK(line.metres(line.place(12.5)) == 12.5);
    JAGE_CHECK(!line.metres({"missing",0}));
    JAGE_CHECK(p.empty());
}

JAGE_TEST(line, dependent_lines_rebuild_in_order_and_cycles_are_named) {
    Document d;
    Way a = straight(), b, c;
    b.kind = c.kind = "lane";
    b.id = "branch";
    b.from = Object{{"on","w"},{"at","b+1.000"},{"side","left"}};
    b.points = {point("p",11,-10)};
    c.id = "child";
    c.from = Object{{"on","branch"},{"at","p-1.000"}};
    c.to = "node";
    d.nodes.emplace_back(Object{{"id","node"},{"at",Array{30,-9}},{"y",0}});
    d.ways = {c,b,a};
    Problems p;
    auto lines = build_lines(d,{}, {},p);
    JAGE_CHECK(p.empty() && lines.size() == 3);
    if (lines.size() != 3) return;
    JAGE_CHECK(near(lines.at("branch").at(0).position.z,-1.75));
    d.ways[2].points[1].at.x = 12;
    const auto affected = rebuild(lines,"w",d,{}, {},p);
    JAGE_CHECK(affected.size() == 2 && affected.front() == "branch" && affected.back() == "child");
    JAGE_CHECK(near(lines.at("branch").at(0).position.x,13));
    d.ways[2].from = c.from;
    JAGE_CHECK(build_lines(d,{}, {},p).empty() && has_errors(p));
    d.ways[2].from = b.from;
    p.clear();
    JAGE_CHECK(!check(d,p) && p.front().sentence.find("a different way") != std::string::npos);
}

Document changes(double old, double mine) {
    Document hand;
    hand.base = {"roads/input.network.json"};
    hand.edits.emplace_back(Object{{"on","w.b"},{"set",Object{{"y",mine}}},{"was",Object{{"y",old}}}});
    return hand;
}

JAGE_TEST(line, rebuilding_prunes_removed_ways_and_joined_tails) {
    Document d;
    d.ways = {straight()};
    Problems p;
    JAGE_CHECK(edit(d,Object{{"op","split"},{"on","w"},{"at","b"},{"id","tail"}},p));
    auto lines = build_lines(d,{}, {},p);
    JAGE_CHECK(lines.size() == 2 && lines.contains("tail"));
    JAGE_CHECK(edit(d,Object{{"op","join"},{"on","w"},{"with","tail"}},p));
    JAGE_CHECK(rebuild(lines,"w",d,{}, {},p).empty());
    JAGE_CHECK(lines.size() == 1 && lines.contains("w") && near(lines.at("w").length(),20));
    if (!lines.contains("w")) return;
    JAGE_CHECK(edit(d,Object{{"op","remove"},{"on","w"}},p));
    JAGE_CHECK(rebuild(lines,lines.find("w")->first,d,{}, {},p).empty());
    JAGE_CHECK(lines.empty() && p.empty());
}

JAGE_TEST(survey, unchanged_survey_keeps_the_hand_silently) {
    auto hand = changes(0,2);
    Document survey;
    survey.ways.push_back(straight());
    Problems p;
    const auto merged = reconcile(hand,{&survey,1},p);
    JAGE_CHECK(p.empty() && hand.edits.size() == 1 && merged.ways[0].points[1].y == 2);
}

JAGE_TEST(survey, conflict_persists_until_kept_or_taken) {
    auto hand = changes(1,2);
    Document survey;
    survey.ways.push_back(straight());
    Problems p;
    for (int i = 0; i < 2; ++i) {
        p.clear();
        const auto d = reconcile(hand,{&survey,1},p);
        JAGE_CHECK(d.ways[0].points[1].y == 2 && p.size() == 1);
        JAGE_CHECK(p[0].sentence == "w.b.y changed in the survey from 1 to 0, keeping 2 by hand.");
    }
    p.clear();
    JAGE_CHECK(edit(hand,Object{{"op","keep"},{"on","w.b"},{"field","y"}},p,{}, {&survey,1}));
    JAGE_CHECK(p.empty() && hand.edits.size() == 1);
    JAGE_CHECK(edit(hand,Object{{"op","take"},{"on","w.b"},{"field","y"}},p,{}, {&survey,1}));
    JAGE_CHECK(hand.edits.empty());
    JAGE_CHECK(edit(hand,Object{{"op","move"},{"on","w.b"},{"at",Array{12,0}}},p,{}, {&survey,1}));
    JAGE_CHECK(hand.ways.empty() && hand.edits.size() == 1 && survey.ways.front().points[1].at.x == 10);
}

JAGE_TEST(survey, matching_survey_retires_the_field) {
    auto hand = changes(1,0);
    Document survey;
    survey.ways.push_back(straight());
    Problems p;
    reconcile(hand,{&survey,1},p);
    JAGE_CHECK(hand.edits.empty() && p.size() == 1 && p[0].sentence == "w.b.y now matches 0 in the survey, so the edit was removed.");
}

JAGE_TEST(survey, missing_item_leaves_an_inactive_edit) {
    auto hand = changes(1,0);
    Problems p;
    const auto merged = reconcile(hand,{},p);
    JAGE_CHECK(merged.ways.empty() && hand.edits.size() == 1 && p.size() == 1);
    JAGE_CHECK(p[0].sentence == "w.b.on is missing from the survey, so the edit stays inactive.");
}

JAGE_TEST(survey, missing_overrides_cannot_target_hand_items) {
    Document survey;
    auto hand = changes(0,2);
    hand.ways = {straight()};
    hand.edits.emplace_back(Object{{"on","w"},{"drop",true}});
    const auto before = write(hand);
    Problems p;
    const auto merged = reconcile(hand,{&survey,1},p);
    JAGE_CHECK(p.size() == 2 && p[0].level == Level::warning && p[1].level == Level::warning);
    JAGE_CHECK(write(hand) == before);
    JAGE_CHECK(merged.ways.size() == 1 && merged.ways.front().points[1].y == 0);
}

JAGE_TEST(edits, split_keeps_both_widths_and_the_attached_end) {
    Document d;
    auto way = straight();
    way.points.front().l = 2;
    way.points.back().l = 6;
    way.points.front().r = 5;
    way.points.back().r = 1;
    Way side;
    side.id = "side";
    side.kind = "lane";
    side.from = Object{{"on","w"},{"at","b"},{"side","left"}};
    side.points = {point("p",10,-10)};
    d.ways = {way,side};
    Problems p;
    const auto original = build_lines(d,{}, {},p);
    JAGE_CHECK(original.contains("side") && near(original.at("side").at(0).position.z,-4));
    JAGE_CHECK(edit(d,Object{{"op","split"},{"on","w"},{"at","b"},{"id","tail"}},p));
    JAGE_CHECK(read(write(d),d,p));
    const auto lines = build_lines(d,{}, {},p);
    JAGE_CHECK(p.empty() && lines.size() == 3);
    if (lines.size() != 3) return;
    const auto head = lines.at("w").at(10), tail = lines.at("tail").at(0);
    JAGE_CHECK(near(head.left,4) && near(tail.left,4) && near(head.right,3) && near(tail.right,3));
    const auto end = lines.at("side").at(0).position;
    JAGE_CHECK(near(end.x,10) && near(end.z,-4));
}

JAGE_TEST(edits, split_preserves_the_implicit_circle) {
    Document d;
    d.ways = {straight()};
    d.ways.front().points[1].at.z = 10;
    Problems p;
    const auto original = build_lines(d,{}, {},p);
    JAGE_CHECK(original.contains("w"));
    if (!original.contains("w")) return;
    JAGE_CHECK(edit(d,Object{{"op","split"},{"on","w"},{"at","b"},{"id","tail"}},p));
    JAGE_CHECK(read(write(d),d,p));
    const auto pieces = build_lines(d,{}, {},p);
    JAGE_CHECK(p.empty() && pieces.contains("w") && pieces.contains("tail"));
    if (pieces.size() != 2) return;
    const double half = original.at("w").length()*0.5;
    for (const auto& [id,line] : pieces) {
        JAGE_CHECK(near(line.length(),half));
        const auto a = original.at("w").at(id == "w" ? half*0.5 : half*1.5);
        const auto b = line.at(half*0.5);
        JAGE_CHECK(near(a.position.x,b.position.x) && near(a.position.z,b.position.z));
        JAGE_CHECK(near(a.direction.x,b.direction.x) && near(a.direction.z,b.direction.z));
    }
}

JAGE_TEST(edits, a_place_follows_its_point_and_survives_split_join_and_reverse) {
    Document d;
    d.ways.push_back(straight());
    d.stretches.emplace_back(Object{{"id","s"},{"on","w"},{"from","a+3.000"},{"to","c-2.000"}});
    d.things.emplace_back(Object{{"id","t"},{"row",Object{{"on","w"},{"from","a+15.000"},{"every",2}}},{"shape",Object{{"round",1}}}});
    Way side;
    side.id = "side";
    side.kind = "lane";
    side.from = Object{{"on","w"},{"at","b+2.000"}};
    side.points = {point("p",14,8)};
    d.ways.push_back(side);
    Problems p;
    JAGE_CHECK(edit(d,Object{{"op","move"},{"on","w.b"},{"at",Array{12,0}}},p));
    auto lines = build_lines(d,{}, {},p);
    JAGE_CHECK(near(lines.at("side").at(0).position.x,14));
    JAGE_CHECK(edit(d,Object{{"op","split"},{"on","w"},{"at","b"},{"id","tail"}},p));
    lines = build_lines(d,{}, {},p);
    JAGE_CHECK(near(lines.at("side").at(0).position.x,14));
    JAGE_CHECK(d.stretches.size() == 2 && write(d).find("\"from\":\"b+3.000\"") != std::string::npos);
    JAGE_CHECK(edit(d,Object{{"op","join"},{"on","w"},{"with","tail"}},p));
    JAGE_CHECK(edit(d,Object{{"op","reverse"},{"on","w"}},p));
    lines = build_lines(d,{}, {},p);
    JAGE_CHECK(near(lines.at("side").at(0).position.x,14));
    JAGE_CHECK(p.empty());
    const auto before = write(d);
    JAGE_CHECK(!edit(d,Object{{"op","remove"},{"on","w.b"}},p));
    JAGE_CHECK(has_errors(p) && write(d) == before);
}

JAGE_TEST(edits, one_transaction_per_add_remove_and_set) {
    Document d;
    Problems p;
    const auto add = [&](Text list, const Value& value) {
        return edit(d,Object{{"op","add"},{"list",list},{"on","w"},{"value",value}},p);
    };
    JAGE_CHECK(add("ways",Object{{"id","w"},{"kind","lane"},{"from",nullptr},{"to",nullptr},
        {"points",Array{Object{{"id","a"},{"at",Array{0,0}}},Object{{"id","b"},{"at",Array{2,0}}}}}}));
    JAGE_CHECK(add("points",Object{{"id","c"},{"at",Array{3,0}}}));
    JAGE_CHECK(add("fields",Object{{"id","f"},{"does","road"},{"line",Array{Array{0,0},Array{2,3},Array{4,1}}}}));
    JAGE_CHECK(add("things",Object{{"id","t"},{"tag","barrier"}}));
    JAGE_CHECK(add("stretches",Object{{"id","s"},{"on","w"},{"from","a"},{"to","c"},{"as","ground"}}));
    JAGE_CHECK(edit(d,Object{{"op","set"},{"on","s"},{"set",Object{{"as","bridge"}}}},p));
    for (Text id : {"s","w.c","t","f","w"}) JAGE_CHECK(edit(d,Object{{"op","remove"},{"on",id}},p));
    JAGE_CHECK(p.empty() && write(d) == write(Document{}));
}
}  // namespace

int write_rail_replay(std::string_view network, std::string_view output);

int main(int argc, char** argv) {
    if (argc == 4 && Text(argv[1]) == "rail-replay") return write_rail_replay(argv[2],argv[3]);
    if (argc == 3 && Text(argv[1]) == "fixture") {
        std::printf("%s",write(fixture(argv[2][0]-'0')).c_str());
        return 0;
    }
    return jage::test::run(argc,argv);
}
