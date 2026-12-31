#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/roads/line.hpp"
#include "jage/roads/survey.hpp"
#include "jage/scripting/service.hpp"
#include "jage/test/test.hpp"

#if __has_include("jage/roads/junction.hpp")
#include "jage/roads/junction.hpp"
#endif

namespace {
using namespace jage::roads;
using namespace jage::core::json;
using Text = std::string_view;
namespace dm = jage::core::detmath;

Value source(Text path, Text name = "plan", int year = 2020) {
    return Object{{"name",name},{"year",year},{"file",path},{"licence","ODbL-1.0"},{"credit","Open line contributors"}};
}

bool run(Text text, SurveyResult& out, const Document* old = nullptr, const Document* hand = nullptr) {
    const SurveyFile files[] = {{"test.csv",text}};
    SurveyInput input;
    input.table = Object{{"sources",Array{source("test.csv")}}};
    input.files = files;
    input.previous = old;
    input.hand = hand;
    Problems problems;
    const bool ok = import_survey(input,out,problems);
    for (const auto& p : problems) std::printf("%s\n",p.sentence.c_str());
    JAGE_CHECK(ok && problems.empty());
    return ok;
}

JAGE_TEST(survey, nearer_corner_keeps_its_line_and_names_the_other_in_review) {
    const std::string roads = "role,id,x,z\nway,1,-40,0\nway,1,40,0\nway,2,0,-40\nway,2,0,40\n";
    const std::string inner = "corner,inner,9.25,-3.25\ncorner,inner,5.007,-5.007\ncorner,inner,3.25,-9.25\n";
    const std::string other = "corner,outer,9,-2\ncorner,outer,5,-4\ncorner,outer,2,-9\n";
    SurveyResult a, b;
    if (!run(roads+inner+other,a) || !run(roads+other+inner,b)) return;
    JAGE_CHECK(write(a.base) == write(b.base));
    const auto& review = a.report.find("review")->as_array();
    JAGE_CHECK(write_line(review) == write_line(*b.report.find("review")));
    JAGE_CHECK(a.base.areas.size() == 1 && review.size() == 2);
    if (a.base.areas.empty() || review.size() != 2) return;
    const auto& area = a.base.areas.front();
    const auto& corners = area.find("surveyCorners")->as_array();
    const auto measured = [](const Value& c) { return c.find("state")->as_string() == "measured"; };
    JAGE_CHECK(std::count_if(corners.begin(),corners.end(),measured) == 1);
    const auto kept = std::find_if(corners.begin(),corners.end(),measured);
    if (kept == corners.end()) return;
    const Array points{Array{9.25,-3.25},Array{5.007,-5.007},Array{3.25,-9.25}};
    JAGE_CHECK(write_line(*kept->find("line")) == write_line(points));
    const auto& row = review.back();
    JAGE_CHECK(row.find("type")->as_string() == "corner" && row.find("on")->as_string() == area.find("id")->as_string());
    JAGE_CHECK(row.find("pair") && row.find("pair")->as_string() == kept->find("pair")->as_string());
    JAGE_CHECK(row.find("line") && row.find("line")->as_string() == "plan/outer");
    JAGE_CHECK(row.find("kept") && row.find("kept")->as_string() == "plan/inner");
    Document loaded;
    Problems problems;
    JAGE_CHECK(read(write(a.base),loaded,problems) && write_line(survey_review(loaded,{})) == write_line(review));
}

JAGE_TEST(survey, distant_corner_warns_and_leaves_the_nearest_junction_filled) {
    const SurveyFile files[] = {{"test.csv","role,id,x,z\nway,1,-40,0\nway,1,220,0\nway,2,0,-40\nway,2,0,40\n"
        "way,3,180,-40\nway,3,180,40\ncorner,remote,69.25,-3.25\ncorner,remote,70.25,-3.25\n"}};
    SurveyInput input;
    input.files = files;
    input.table = Object{{"sources",Array{source("test.csv")}}};
    SurveyResult out;
    Problems problems;
    const bool ok = import_survey(input,out,problems);
    JAGE_CHECK(ok && problems.size() == 1 && out.base.areas.size() == 2);
    if (!ok || problems.size() != 1) return;
    const auto& warning = problems.front();
    JAGE_CHECK(warning.level == Level::warning && warning.item == "plan/remote" && warning.sentence.contains(warning.item));
    std::string nearest;
    for (const auto& node : out.base.nodes)
        if (node.find("at")->as_array()[0].as_double() == 0) nearest = node.find("id")->as_string();
    JAGE_CHECK(!nearest.empty() && warning.sentence.contains(nearest));
    for (const auto& area : out.base.areas) {
        if (area.find("node")->as_string() == nearest) JAGE_CHECK(warning.sentence.contains(area.find("id")->as_string()));
        for (const auto& c : area.find("surveyCorners")->as_array()) JAGE_CHECK(c.find("state")->as_string() == "filled");
    }
}

JAGE_TEST(import_lines, noisy_straights_and_quarter_circles) {
    std::string csv = "id,x,z\n";
    std::vector<std::vector<XZ>> truth;
    for (int i = 0; i < 12; ++i) {
        const double radius = 200/std::numbers::pi;
        auto& row = truth.emplace_back();
        for (int j = 0; j <= 50; ++j) {
            double sn = 0, cs = 0;
            dm::sincos(2*j/radius,sn,cs);
            const double noise = ((13*j+7*i)%3-1)*0.04;
            const double x = i%2 ? radius*sn : 2*j, z = 200*i+(i%2 ? radius*(cs-1) : 0);
            row.push_back({x,z});
            csv += std::to_string(i)+","+shortest_number(x+(i%2 ? sn*noise : 0))+","+shortest_number(z+(i%2 ? cs : 1)*noise)+"\n";
        }
    }
    SurveyResult out;
    if (!run(csv,out)) return;
    Problems problems;
    const auto lines = build_lines(out.base,{},[](XZ){ return 0.; },problems);
    JAGE_CHECK(problems.empty() && lines.size() == truth.size());
    std::size_t count = 0;
    for (const auto& way : out.base.ways) count += way.points.size()-1;
    JAGE_CHECK(5*count <= 6*truth.size());
    for (std::size_t i = 0; i < truth.size(); ++i) {
        const auto it = lines.find(survey_id('k',"plan",i,0));
        JAGE_CHECK(it != lines.end());
        if (it == lines.end()) continue;
        for (const auto p : truth[i]) JAGE_CHECK(it->second.nearest(p).distance <= 0.1);
        for (auto p : it->second.points(0.005)) {
            const double z = p.z-200*static_cast<double>(i);
            const double radius = 200/std::numbers::pi;
            JAGE_CHECK(std::abs(i%2 ? dm::hypot(p.x,z+radius)-radius : z) <= 0.1);
        }
    }
}

JAGE_TEST(import_lines, measured_edges_first) {
    std::string csv = "role,id,x,z,way,side,point,half,source,year,state\nway,1,0,0,,,,,,,\nway,1,200,0,,,,,,,\n";
    for (int i = 0; i <= 200; ++i)
        csv += "kerb,2,"+std::to_string(i)+","+(i%2 ? "-3.96" : "-4.04")+",1,left,,,,,\n";
    SurveyResult full;
    if (!run(csv,full)) return;
    const auto& pts = full.base.ways.front().points;
    JAGE_CHECK(pts.size() == 2 && pts.front().l == 4 && pts.back().r == 3.25);
    std::string partial = "role,id,x,z,way,side,point,half,source,year,state\nway,1,0,0,,,,,,,\nway,1,100,0,,,,,,,\n";
    for (int i = 0; i < 100; ++i)
        partial += "width,,,,1,left,"+std::to_string(i)+(i < 46 ? ",4,plan,2020,measured\n" : ",7,,,\n");
    SurveyResult result;
    if (!run(partial,result)) return;
    const auto& way = result.base.ways.front();
    Value fields(way.extra);
    const auto& kerbs = fields.find("kerbs")->as_array();
    JAGE_CHECK(kerbs.size() == 3);
    double measured = 0;
    for (const auto& k : kerbs) {
        JAGE_CHECK(k.find("source") && k.find("year") && k.find("state"));
        if (k.find("state")->as_string() == "measured") measured += k.find("to")->as_double()-k.find("from")->as_double();
    }
    JAGE_CHECK(measured == 46);
    Problems problems;
    const auto line = Line::build(way,*find_kind(way.kind),[](XZ){ return 0.; },problems);
    for (int i = 0; i < 46; ++i) JAGE_CHECK(std::abs(line.at(i).left-4) < 0.1);
}

JAGE_TEST(import_lines, a_straight_must_cover_the_sample_beyond_its_tip) {
    SurveyResult out;
    if (!run("id,x,z\n1,0,0\n1,10.09,0.09\n1,10,0\n",out)) return;
    const auto& way = out.base.ways.front();
    Problems problems;
    const auto line = Line::build(way,*find_kind(way.kind),[](XZ){ return 0.; },problems);
    JAGE_CHECK(problems.empty() && line.length() > 0 && line.nearest({10.09,0.09}).distance <= 0.1);
}

JAGE_TEST(import_lines, a_filled_row_ends_the_previous_credit_in_the_same_file) {
    const SurveyFile files[] = {{"road.csv","id,x,z\n1,0,0\n1,100,0\n"},
        {"width.csv","role,way,point,side,half,source,year,state\nwidth,1,0,left,4,plan,2020,measured\nwidth,1,46,left,7,,,\n"}};
    SurveyInput input;
    input.files = files;
    input.table = Object{{"sources",Array{source("road.csv","road"),source("width.csv","widths"),
        Object{{"name","plan"},{"year",2020},{"licence","CC0-1.0"},{"credit","Survey plan"}}}}};
    Problems problems;
    SurveyResult out;
    const bool ok = import_survey(input,out,problems);
    JAGE_CHECK(ok && problems.empty());
    if (!ok) return;
    const auto& way = out.base.ways.front();
    const Value fields(way.extra);
    const auto& rows = fields.find("kerbs")->as_array();
    JAGE_CHECK(rows.size() == 3 && way.points.front().l == 4 && way.points.back().l == 7);
    for (const auto& k : rows) if (k.find("side")->as_string() == "left") {
        const bool measured = k.find("from")->as_double() == 0;
        JAGE_CHECK(k.find("to")->as_double() == (measured ? 46 : 100));
        JAGE_CHECK(k.find("source")->as_string() == (measured ? "plan" : "widths"));
        JAGE_CHECK(k.find("state")->as_string() == (measured ? "measured" : "filled"));
    }
}

JAGE_TEST(import_lines, point_edits_keep_independent_checks_and_disagreements) {
    Document base, hand;
    auto& way = base.ways.emplace_back();
    way.id = "w";
    way.points.emplace_back().id = "a";
    way.extra = {{"checks",Array{Object{{"id","first"},{"point",5},{"distance",1}},
                                  Object{{"id","last"},{"point",95},{"distance",2}}}},
                 {"disagreements",Array{Object{{"side","right"},{"distance",3}}}}};
    hand.edits.emplace_back(Object{{"on","w.a"},{"set",Object{{"l",4}}},{"was",Object{{"l",3}}}});
    JAGE_CHECK(survey_review(base,hand).size() == 3);
    hand.edits.emplace_back(Object{{"on","w.missing"},{"drop",true}});
    hand.edits.emplace_back(Object{{"on","w"},{"set",Object{{"corrected",Array{"first"}}}},{"was",Object{{"corrected",nullptr}}}});
    const auto rows = survey_review(base,hand);
    JAGE_CHECK(rows.size() == 2 && rows[0].find("type")->as_string() == "disagreement" && rows[1].find("id")->as_string() == "last");
}

JAGE_TEST(import_lines, disagreements_are_intervals_and_priority_overrides_year) {
    const SurveyFile files[] = {{"road.csv","id,x,z\n1,0,0\n1,100,0\n"},
        {"old.csv","role,id,x,z,way\nkerb,5,0,-3,1\nkerb,5,20,-3,1\nkerb,5,60,-3,1\n"},
        {"new.csv","role,id,x,z,way\nkerb,6,0,-4.5,1\nkerb,6,60,-4.5,1\n"}};
    SurveyInput input;
    input.files = files;
    input.table = Object{{"sources",Array{source("road.csv"),source("old.csv","first",2014),source("new.csv","second",2019)}}};
    for (int priority : {0,1}) {
        input.table.find("sources")->as_array()[1].set("priority",priority);
        Problems problems;
        SurveyResult out;
        const bool ok = import_survey(input,out,problems);
        JAGE_CHECK(ok && problems.empty());
        if (!ok) return;
        const auto& review = out.report.find("review")->as_array();
        JAGE_CHECK(review.size() == 1);
        if (review.empty()) return;
        const auto& row = review.front();
        JAGE_CHECK(row.find("distance")->as_double() == 1.5 && row.find("length")->as_double() == 60);
        JAGE_CHECK(row.find("year")->as_int() == (priority ? 2014 : 2019));
        JAGE_CHECK(row.find("otherYear")->as_int() == (priority ? 2019 : 2014));
        JAGE_CHECK(out.base.ways.front().points.front().l == (priority ? 3 : 4.5));
    }
}

JAGE_TEST(import_lines, malformed_files_are_refused_and_service_uses_the_same_import) {
    for (int i = 0; i < 100; ++i) {
        const std::string path = i%3 == 0 ? "bad.csv" : i%3 == 1 ? "bad.geojson" : "bad.dxf";
        const std::string prefix = i%3 == 0 ? "id,x,z\n1,0,1\n1,1e999," : i%3 == 1 ? "{\"type\":\"FeatureCollection\",\"features\":[" : "0\nSECTION\n2\nENTITIES\n0\nLINE\n10\n";
        const auto body = prefix+std::to_string(i);
        const SurveyFile files[] = {{path,body}};
        SurveyInput input;
        input.table = Object{{"sources",Array{source(path)}}};
        input.files = files;
        SurveyResult out;
        Problems problems;
        JAGE_CHECK(!import_survey(input,out,problems) && has_errors(problems));
    }
    const auto* service = jage::scripting::script_service_registry.find("roads");
    JAGE_CHECK(service != nullptr);
    if (!service) return;
    const auto req = write_line(Object{{"op","import"},{"table",Object{{"sources",Array{source("test.csv")}}}},
                                        {"files",Object{{"test.csv","id,x,z\n1,0,0\n1,30,0\n"}}}});
    char buffer[8192]{};
    const auto size = service->request({buffer,sizeof buffer,nullptr},nullptr,req.data(),static_cast<std::uint32_t>(req.size()));
    JAGE_CHECK(size < sizeof buffer && Text(buffer,size).contains("Open line contributors") && Text(buffer,size).contains("\"ok\":true"));
}

JAGE_TEST(import_lines, service_moves_a_junction_and_records_the_checked_place_in_one_edit) {
    const auto* service = jage::scripting::script_service_registry.find("roads");
    SurveyResult survey;
    constexpr Text csv = "id,x,z\n1,0,0\n1,100,0\n2,50,0\n2,50,40\n";
    if (!service || !run(csv,survey) || survey.base.areas.size() != 1) { JAGE_CHECK(false); return; }
    const auto& area = survey.base.areas.front();
    if (!area.find("node") || !area.find("id")) { JAGE_CHECK(false); return; }
    Document hand;
    hand.base = {"roads/data.network.json"};
    const auto rows = survey_review(survey.base,hand);
    if (rows.size() != 1 || !rows.front().find("pairs")) { JAGE_CHECK(false); return; }
    const Array steps{Object{{"op","move-junction"},{"on",*area.find("node")},{"at",Array{53,0}}},
                      Object{{"op","done"},{"on",*area.find("id")},{"pairs",*rows.front().find("pairs")}}};
    const auto req = write_line(Object{{"op","edit"},{"network",write(hand)},{"surveys",Array{write(survey.base)}},
                                       {"edit",Object{{"op","batch"},{"steps",steps}}}});
    char buffer[32768]{};
    const auto size = service->request({buffer,sizeof buffer,nullptr},nullptr,req.data(),static_cast<std::uint32_t>(req.size()));
    Value reply;
    ParseError error;
    Problems problems;
    if (size >= sizeof buffer || !parse(Text(buffer,size),reply,error) || !reply.find("hand") ||
        !read(reply.find("hand")->as_string(),hand,problems)) { JAGE_CHECK(false); return; }
    SurveyResult again;
    if (!run(csv,again,&survey.base,&hand)) return;
    const auto merged = reconcile(hand,std::span(&again.base,1),problems);
    JAGE_CHECK(!has_errors(problems) && survey_review(again.base,hand).empty());
    const auto* at = merged.nodes.size() == 1 ? merged.nodes.front().find("at") : nullptr;
    JAGE_CHECK(at && at->as_array().size() == 2 && at->as_array()[0].as_double() == 53 &&
               at->as_array()[1].as_double() == 0);
}

JAGE_TEST(import_lines, review_service_reports_a_rejected_override) {
    const auto* service = jage::scripting::script_service_registry.find("roads");
    JAGE_CHECK(service != nullptr);
    if (!service) return;
    const Text hand = R"({"format":"jage-network","version":1,"base":["roads/data.network.json"],"edits":[{"on":"w.a","was":{"l":null},"set":{"l":-2}}]})";
    const Text base = R"({"format":"jage-network","version":1,"ways":[{"id":"w","kind":"lane","from":null,"to":null,"points":[{"id":"a","at":[0,0]},{"id":"b","at":[10,0]}]}]})";
    const auto req = write_line(Object{{"op","review"},{"network",hand},{"surveys",Array{base}}});
    char buffer[8192]{};
    const auto size = service->request({buffer,sizeof buffer,nullptr},nullptr,req.data(),static_cast<std::uint32_t>(req.size()));
    JAGE_CHECK(size < sizeof buffer && Text(buffer,size).contains("\"ok\":false") && Text(buffer,size).contains("\"field\":\"l\"") &&
               Text(buffer,size).contains("\"review\":[]"));
}

JAGE_TEST(import_lines, invalid_kerbs_report_one_field_error) {
    const Array points{Object{{"id","a"},{"at",Array{0,0}}},Object{{"id","b"},{"at",Array{10,0}}}};
    for (const Value& bad : {Value(Object{}),Value(Array(256))}) {
        const Value way(Object{{"id","w"},{"kind","lane"},{"from",Value()},{"to",Value()},{"kerbs",bad},{"points",points}});
        const auto text = write_line(Object{{"format","jage-network"},{"version",1},{"ways",Array{way}}});
        Document copy;
        Problems problems;
        JAGE_CHECK(!read(text,copy,problems) && problems.size() == 1 && problems.front().field == "kerbs");
    }
}

JAGE_TEST(import_cost, sixty_kilometres) {
    const auto start_bytes = jage::platform::resident_bytes();
    std::string csv = "id,x,z\n";
    for (int i = 0; i < 60; ++i) for (int j = 0; j <= 1000; j += 2)
        csv += std::to_string(i)+","+std::to_string(j)+","+std::to_string(i*20)+"\n";
    const auto start = jage::platform::monotonic_ns();
    SurveyResult out;
    if (!run(csv,out)) return;
    const double ms = static_cast<double>(jage::platform::monotonic_ns()-start)/1e6;
    const auto peak = jage::platform::peak_resident_bytes();
    const auto text = write(out.base);
    std::printf("60 km %.3f ms, %llu peak resident bytes, %llu over start, %llu retained, %016llx\n",ms,
                static_cast<unsigned long long>(peak),static_cast<unsigned long long>(peak > start_bytes ? peak-start_bytes : 0),
                static_cast<unsigned long long>(out.base.held_bytes()),static_cast<unsigned long long>(jage::core::fnv1a64(text)));
    JAGE_CHECK(out.base.ways.size() == 60 && out.base.held_bytes() < 50000000);
    SurveyResult again;
    if (run(csv,again,&out.base)) JAGE_CHECK(write(again.base) == text && again.report.find("moved")->as_array().empty());
}

#if __has_include("jage/roads/junction.hpp")
std::uint64_t surface(const Value& row, double original) {
    const auto& shape = *row.find("shape");
    const auto& needs = *row.find("needs");
    Junction j;
    auto& arm = j.arms.emplace_back();
    arm.id = "street";
    arm.walk_left = arm.walk_right = 2;
    arm.height = [](double) { return WantedHeight{}; };
    for (int i = 0; i <= 16; ++i) {
        ArmPoint point;
        point.metre = i;
        point.at = {i-8.,0};
        point.direction = {1,0};
        point.left = point.right = 3.25;
        arm.points.push_back(point);
    }
    auto& t = j.things.emplace_back();
    t.id = row.find("id")->as_string();
    t.at = {row.find("at")->as_array()[0].as_double()-original,row.find("at")->as_array()[1].as_double()};
    t.turn = row.find("turn")->as_double();
    t.clear = needs.find("clear")->as_double();
    t.lane = needs.find("lane")->as_double();
    t.answer = RoadAnswer::Round;
    if (const auto* box = shape.find("box")) {
        t.box_across = box->as_array()[0].as_double();
        t.box_along = box->as_array()[1].as_double();
    }
    if (const auto* circle = shape.find("round")) t.radius = circle->as_double();
    if (const auto* outline = shape.find("line"))
        for (const auto& p : outline->as_array()) t.line.push_back({p.as_array()[0].as_double(),p.as_array()[1].as_double()});
    const auto mesh = build_junction(j);
    JAGE_CHECK(!mesh.triangles.empty() && mesh.things.size() == 1 && mesh.things.front().clear >= t.clear-0.01);
    return mesh.digest();
}
#endif

JAGE_TEST(import_lines, independent_feet) {
    SurveyResult result[2];
#if __has_include("jage/roads/junction.hpp")
    std::vector<std::uint64_t> digests;
#endif
    std::vector<double> places;
    double x = 20.123;
    for (int i = 0; i < 60; ++i) {
        places.push_back(x);
        x += i%7 ? 20+i%19 : 9;
    }
    for (int step = 0; step < 2; ++step) {
        Array features;
        for (std::size_t i = 0; i < 60; ++i) {
            const char* forms[] = {"circle","block","plinth","line"};
            Value properties(Object{{"id",static_cast<int>(i)},{"group","supports"},{"role","thing"},{"shape",forms[i%4]},
                {"turn",i%6 ? 0 : 17},{"answer","round"},{"radius",0.6},{"across",1.25},{"along",1.1}});
            if (i%4 == 3) properties.set("line",Array{Array{-0.5,-0.5},Array{0.6,-0.5},Array{0.4,0.5},Array{-0.5,0.4}});
            const double moved = step && i < 5 ? 1 : 0;
            features.emplace_back(Object{{"type","Feature"},{"properties",std::move(properties)},
                {"geometry",Object{{"type","Point"},{"coordinates",Array{places[i]+moved,-3.45}}}}});
        }
        const auto text = write_line(Object{{"type","FeatureCollection"},{"features",std::move(features)}});
        const SurveyFile files[] = {{"road.csv","id,x,z\n1,0,0\n1,2000,0\n"},{"feet.geojson",text}};
        SurveyInput input;
        input.files = files;
        input.table = Object{{"sources",Array{source("road.csv"),source("feet.geojson","feet")}}};
        if (step) input.previous = &result[0].base;
        Problems problems;
        const bool ok = import_survey(input,result[step],problems);
        JAGE_CHECK(ok && problems.empty());
        if (!ok) return;
        const auto& things = result[step].base.things;
        JAGE_CHECK(things.size() == 60);
        if (step) JAGE_CHECK(result[step].report.find("moved")->as_array().size() == 5);
        for (std::size_t i = 0; i < 60; ++i) {
            const auto id = survey_id('k',"feet",i,1);
            const auto it = std::find_if(things.begin(),things.end(),[&](const Value& v){ return v.find("id")->as_string() == id; });
            JAGE_CHECK(it != things.end());
            if (it == things.end()) return;
            const auto& at = it->find("at")->as_array();
            JAGE_CHECK(std::abs(at[0].as_double()-places[i]-(step && i < 5 ? 1 : 0)) <= 0.001 && at[1].as_double() == -3.45);
            JAGE_CHECK(it->find("turn")->as_double() == (i%6 ? 0 : 17) && it->find("group")->as_string() == "supports");
            const auto& shape = *it->find("shape");
            if (i%4 >= 2) JAGE_CHECK(shape.find("line") && shape.find("line")->as_array().size() == (i%4 == 2 ? 8u : 4u));
            else JAGE_CHECK(shape.find(i%4 ? "box" : "round") != nullptr);
#if __has_include("jage/roads/junction.hpp")
            const auto digest = surface(*it,places[i]);
            if (step) JAGE_CHECK((digest != digests[i]) == (i < 5));
            else digests.push_back(digest);
#endif
        }
    }
}
}  // namespace
