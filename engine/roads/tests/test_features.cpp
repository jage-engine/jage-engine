#include <algorithm>
#include <cmath>

#include "jage/roads/line.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage::roads;
using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;
using Text = std::string_view;

constexpr Text sample = R"({
 "format":"jage-network","version":1,
 "ways":[{"id":"w","kind":"lane","from":null,
 "to":{"model":"m","edge":"rim","run":16,"points":[
   {"at":[20,-2],"height":0.12,"strip":"kerb top"},
   {"at":[20,-1.75],"height":0.12,"strip":"kerb face"},
   {"at":[20,-1.75],"height":0,"strip":"road"},
   {"at":[20,1.75],"height":0}]},
 "points":[{"id":"a","at":[0,0],"y":0},{"id":"b","at":[10,0],"y":0},{"id":"c","at":[20,0],"y":0}]}],
 "crossings":[{"id":"x","line":[[10,-5],[10,-1.75],[10,4]],"width":4,"kerb":0.015,"run":1,"cut":false}],
 "stretches":[
   {"id":"k","on":"w","from":"a+7","to":"c-7","kerb":{"side":"left","height":0.025,"run":2}},
   {"id":"u","on":"w","from":"a","to":"a+3","kerb":{"side":"left","height":0,"run":0.5}},
   {"id":"s","on":"w","from":"a","to":"c","strip":{"strip":"parking","right":-1.6,"left":-0.8}}],
 "fields":[{"id":"f","does":"cycle","line":[[0,0],[1,1],[0,2]]}]
})";

Document load() {
    Document d;
    Problems p;
    JAGE_CHECK(read(sample,d,p) && p.empty());
    return d;
}

JAGE_TEST(features, named_edge_keeps_its_last_row_and_both_heights_of_a_face) {
    auto d = load();
    const auto bytes = write(d);
    Problems p;
    JAGE_CHECK(read(bytes,d,p) && p.empty() && write(d) == bytes);
    JAGE_CHECK(bytes.find("\"height\":0.025") != std::string::npos && bytes.find("\"cut\":false") != std::string::npos);
    JAGE_CHECK(bytes.find("\"run\":16.000") != std::string::npos);
    const auto lines = build_lines(d,{}, {},p);
    JAGE_CHECK(lines.size() == 1 && lines.begin()->second.length() == 20 && p.empty());
    JAGE_CHECK(check(d,p,{},[](Text,Text) { return false; }));
    JAGE_CHECK(p.size() == 2 && p[0].level == Level::warning &&
               p[0].sentence == "w.to model m edge rim is missing, keeping its saved row.");
    JAGE_CHECK(write(d) == bytes);
    p.clear();
    JAGE_CHECK(edit(d,Object{{"op","reverse"},{"on","w"}},p));
    JAGE_CHECK(d.ways.front().from.find("model") && d.ways.front().to.is_null());
    JAGE_CHECK(write(d).find("\"side\":\"right\"") != std::string::npos);
    JAGE_CHECK(write(d).find("\"right\":0.800") != std::string::npos);
    JAGE_CHECK(edit(d,Object{{"op","reverse"},{"on","w"}},p) && write(d) == bytes);
}

JAGE_TEST(features, two_crossing_segments_on_two_arcs_report_only_one_lower_height) {
    auto d = load();
    const auto present = [](Text model, Text edge) { return model == "m" && edge == "rim"; };
    Problems p;
    JAGE_CHECK(check(d,p,{},present));
    JAGE_CHECK(p.size() == 1 && p[0].level == Level::info &&
               p[0].sentence == "k.kerb overlaps crossing x, using the lower height of 0.015 m.");
    d.crossings.front().set("kerb",0.03);
    p.clear();
    JAGE_CHECK(check(d,p,{},present));
    JAGE_CHECK(p.size() == 1 && p[0].sentence == "k.kerb overlaps crossing x, using the lower height of 0.025 m.");
    d.crossings.front().set("line",Array{Array{10,0},Array{10,5}});
    p.clear();
    JAGE_CHECK(check(d,p,{},present) && p.empty());
    d.ways.front().points[1].at.z = 2;
    d.crossings.front().set("line",Array{Array{10,-1},Array{10,0},Array{10,1}});
    p.clear();
    JAGE_CHECK(check(d,p,{},present) && p.size() == 1 && p[0].item == "k");
}

JAGE_TEST(features, a_model_end_is_no_position_of_the_way) {
    Document d;
    Problems p;
    const auto lane = [](Text more) {
        return std::string(R"({"format":"jage-network","version":1,"ways":[{"id":"w","kind":"lane","from":null,
            "to":{"model":"m","edge":"rim"},"points":[{"id":"a","at":[0,0],"y":0})") + std::string(more) + "]}]}";
    };
    const auto one_place = read(lane(""),d,p);
    JAGE_CHECK(!one_place && !p.empty() && p.front().item == "w" && p.front().field == "points");
    p.clear();
    JAGE_CHECK(read(lane(R"(,{"id":"b","at":[9,0],"y":0})"),d,p) && p.empty());
    JAGE_CHECK(build_lines(d,{}, {},p).size() == 1);
}

JAGE_TEST(features, reports_of_overlaps_have_a_bound) {
    Document d;
    d.ways = load().ways;
    for (int i = 0; i < 300; ++i) {
        const auto n = std::to_string(i);
        d.stretches.emplace_back(Object{{"id","k"+n},{"on","w"},{"from","a"},{"to","c"},{"kerb",Object{{"side","left"},{"height",0.025}}}});
        d.crossings.emplace_back(Object{{"id","x"+n},{"line",Array{Array{10,-5},Array{10,5}}}});
    }
    Problems p;
    JAGE_CHECK(!check(d,p,{},[](Text,Text) { return true; }));
    JAGE_CHECK(p.size() == 65537 && p.back().level == Level::error && p.back().field == "kerb");
}

JAGE_TEST(features, invalid_fields_name_the_value_and_limits) {
    struct Bad { Text field, replacement, sentence; };
    const Bad cases[] = {
        {R"("model":"m")",R"("model":"")",R"(w.to.model is "", expected a model object name.)"},
        {R"("edge":"rim")",R"("edge":42)",R"(w.to.edge is 42, expected a named model edge.)"},
        {R"("run":16)",R"("run":201)",R"(w.to.run is 201, expected a number from 0.5 to 200.)"},
        {R"("height":0.12)",R"("height":100001)",R"(w.to.points[0].height is 100001, expected a number from -100000 to 100000.)"},
        {R"("width":4)",R"("width":0)",R"(x.width is 0, expected a number from 0.5 to 50.)"},
        {R"("kerb":0.015)",R"("kerb":1)",R"(x.kerb is 1, expected a number from 0 to 0.3.)"},
        {R"("run":1,"cut")",R"("run":21,"cut")",R"(x.run is 21, expected a number from 0.05 to 20.)"},
        {R"("cut":false)",R"("cut":0)",R"(x.cut is 0, expected true or false.)"},
        {R"([[10,-5],[10,-1.75],[10,4]])",R"([[0,0],[0,0]])",R"(x.line is [[0,0],[0,0]], expected 2 to 1000 positions at least 0.1 m apart.)"},
        {R"("side":"left")",R"("side":null)",R"(k.kerb.side is null, expected left or right.)"},
        {R"("height":0.025)",R"("height":-1)",R"(k.kerb.height is -1, expected a number from 0 to 0.3.)"},
        {R"("run":2)",R"("run":0)",R"(k.kerb.run is 0, expected a number from 0.05 to 100.)"},
        {R"("strip":"parking")",R"("strip":"deck")",R"(s.strip.strip is "deck", expected lane or parking or cycle or bus.)"},
        {R"("left":-0.8)",R"("left":-2)",R"(s.strip.left is -2, expected an offset greater than right.)"}
    };
    for (const auto& c : cases) {
        Document d;
        Problems p;
        std::string text(sample);
        const auto pos = text.find(c.field);
        JAGE_CHECK(pos != Text::npos);
        if (pos == Text::npos) continue;
        text.replace(pos,c.field.size(),c.replacement);
        JAGE_CHECK(!read(text,d,p));
        JAGE_CHECK(!p.empty() && p.front().sentence == c.sentence);
        if (c.sentence.starts_with("x.")) JAGE_CHECK(d.crossings.empty() && d.ways.size() == 1);
    }
    Document d;
    Problems p;
    JAGE_CHECK(!read(R"({"format":"jage-network","version":2,"crossings":[{}]})",d,p));
    JAGE_CHECK(d.crossings.empty() && p.size() == 1 && p[0].sentence == "file.version is 2, expected version 1.");
    p.clear();
    JAGE_CHECK(read(R"({"format":"jage-network","version":1,"crossings":[{"id":"x","line":[[0,0],[0,4]],"extra":7}]})",d,p));
    JAGE_CHECK(p.size() == 1 && p[0].level == Level::warning && write(d).find("\"extra\":7") != std::string::npos);
}

JAGE_TEST(features, model_crossing_and_kerb_edits_live_only_in_the_hand) {
    auto survey = load();
    const auto original = write(survey);
    Document hand;
    hand.base = {"roads/input.network.json"};
    Problems p;
    const auto set = [&](Text id, Text field, const Value& value) {
        return edit(hand,Object{{"op","set"},{"on",id},{"set",Object{{std::string(field),value}}}},p,{}, {&survey,1});
    };
    JAGE_CHECK(set("x","cut",true));
    JAGE_CHECK(set("k","kerb",Object{{"side","left"},{"height",0}}));
    JAGE_CHECK(set("w","to",Object{{"model","next"},{"edge","rim"}}));
    JAGE_CHECK(p.empty() && hand.edits.size() == 3 && hand.ways.empty() && hand.crossings.empty());
    JAGE_CHECK(write(survey) == original);
    const auto saved = write(hand);
    JAGE_CHECK(read(saved,hand,p) && p.empty() && write(hand) == saved);
    survey.crossings.front().set("cut",true);
    survey.ways.front().to.set("model","m2");
    const auto merged = reconcile(hand,{&survey,1},p);
    JAGE_CHECK(hand.edits.size() == 2 && p.size() == 2 && !has_errors(p));
    JAGE_CHECK(merged.ways.front().to.find("model")->as_string() == "next");
    JAGE_CHECK(merged.crossings.front().find("cut")->as_bool());
    JAGE_CHECK(merged.stretches.front().find("kerb")->find("height")->as_double() == 0);
    p.clear();
    const auto before = write(hand);
    JAGE_CHECK(!set("x","width",-2) && has_errors(p) && write(hand) == before);
}

Document feet() {
    Document d;
    int x = 0;
    for (int i = 0; i < 60; ++i) {
        Value shape;
        if (i%4 == 0) shape = Object{{"round",0.55}};
        if (i%4 == 1) shape = Object{{"box",Array{1,1.5}}};
        if (i%4 == 2) shape = Object{{"line",Array{Array{-1,-1},Array{2,0},Array{-1,1}}}};
        if (i%4 == 3) shape = Object{{"line",Array{Array{0,0},Array{1,0},Array{1,1},Array{0,2},Array{-1,1}}}};
        d.things.emplace_back(Object{{"id","t"+std::to_string(100+i)},{"at",Array{x,0}},{"turn",i%6 == 0 ? 13 : 0},
                                     {"shape",shape},{"group","g"},{"needs",Object{{"clear",0.25},{"answer","auto"}}}});
        x += i%7 == 0 ? 9 : 20 + i%19;
    }
    return d;
}

JAGE_TEST(features, sixty_independent_feet_move_together_and_keep_their_own_answers) {
    auto survey = feet();
    const auto original = write(survey);
    Problems p;
    JAGE_CHECK(read(original,survey,p) && p.empty() && write(survey) == original);
    Document hand;
    hand.base = {"roads/input.network.json"};
    const Value move = Object{{"op","move"},{"group","g"},{"by",Array{0.125,-1.25}}};
    const Value clear = Object{{"op","set"},{"group","g"},{"set",Object{{"needs",Object{{"clear",0.75}}}}}};
    const Value one = Object{{"op","set"},{"on","t111"},{"set",Object{{"needs",Object{{"answer","island"}}}}}};
    JAGE_CHECK(edit(hand,one,p,{}, {&survey,1}));
    JAGE_CHECK(edit(hand,move,p,{}, {&survey,1}));
    JAGE_CHECK(edit(hand,clear,p,{}, {&survey,1}));
    JAGE_CHECK(hand.edits.size() == 60 && hand.things.empty() && write(survey) == original);
    const auto saved = write(hand);
    JAGE_CHECK(read(saved,hand,p) && saved == write(hand));
    const auto merged = reconcile(hand,{&survey,1},p);
    JAGE_CHECK(p.empty() && merged.things.size() == 60);
    if (merged.things.size() != 60) return;
    for (std::size_t i = 0; i < 60; ++i) {
        const auto& foot = merged.things[i];
        const auto& at = foot.find("at")->as_array();
        const auto& needs = *foot.find("needs");
        JAGE_CHECK(at[0].as_double() == survey.things[i].find("at")->as_array()[0].as_double() + 0.125);
        JAGE_CHECK(at[1].as_double() == -1.25 && needs.find("clear")->as_double() == 0.75);
        JAGE_CHECK(needs.find("answer")->as_string() == (i == 11 ? "island" : "auto"));
        JAGE_CHECK(foot.find("turn")->as_int() == (i%6 == 0 ? 13 : 0));
    }
    for (std::size_t i = 0; i < 5; ++i) survey.things[i].set("at",Array{-1,-1});
    const auto again = reconcile(hand,{&survey,1},p);
    JAGE_CHECK(p.size() == 5 && write(again) == write(merged) && saved == write(hand));
    p.clear();
    Document local = feet();
    JAGE_CHECK(edit(local,move,p) && edit(local,clear,p) && edit(local,one,p));
    JAGE_CHECK(p.empty() && write(local) == write(merged));
    const auto unchanged = write(local);
    JAGE_CHECK(!edit(local,Object{{"op","move"},{"group","g"},{"by",Array{99999999,0}}},p));
    JAGE_CHECK(has_errors(p) && write(local) == unchanged);
}

JAGE_TEST(features, reject_invalid_foot_and_ignore_other_groups) {
    auto d = feet();
    Problems p;
    d.things.back().set("group","other");
    const auto last = jage::core::json::write_line(d.things.back());
    JAGE_CHECK(edit(d,Object{{"op","move"},{"group","g"},{"by",Array{1,2}}},p));
    JAGE_CHECK(jage::core::json::write_line(d.things.back()) == last);
    auto& foot = d.things.front();
    foot.set("group",2);
    foot.set("shape",Object{{"line",Array{Array{1,1},Array{2,2},Array{3,3}}}});
    Document copy;
    JAGE_CHECK(!read(write(d),copy,p) && copy.things.size() == 59);
    JAGE_CHECK(p.size() == 2 && p[0].field == "group" && p[1].field == "shape.line");
}

JAGE_TEST(features, track_settings_survive_edits_without_copying_a_train) {
    Problems p;
    Kind k;
    JAGE_CHECK(read_kind(R"({"format":"jage-waykind","version":1,"name":"wired","rail":{"gauge":1,"wooden":true},
        "strips":[{"type":"overhead","width":0.4},{"type":"track","width":3.6,"use":"rail"}]})",k,p));
    Kind copy;
    JAGE_CHECK(read_kind(write_kind(k),copy,p) && write_kind(copy) == write_kind(k));
    Document d;
    JAGE_CHECK(read(R"({"format":"jage-network","version":1,
        "ways":[{"id":"w","kind":"railway","from":null,"to":null,"rail":{"gauge":1.435,"wooden":false,"bufferTo":true,
        "train":{"cars":6,"speed":80,"stops":[100,200]}},
        "points":[{"id":"a","at":[0,0],"y":0},{"id":"b","at":[200,0],"y":0},{"id":"c","at":[400,0],"y":0}]}],
        "stretches":[{"id":"s","on":"w","from":"a","to":"b","platform":{"side":"left","height":0.55}}]})",d,p));
    JAGE_CHECK(p.empty());
    const auto bytes = write(d);
    const Object reverse{{"op","reverse"},{"on","w"}};
    JAGE_CHECK(edit(d,reverse,p) && write(d).contains("bufferFrom") && write(d).contains("right"));
    JAGE_CHECK(edit(d,reverse,p) && write(d) == bytes);
    JAGE_CHECK(edit(d,Object{{"op","split"},{"on","w"},{"at","b"},{"id","x"}},p));
    JAGE_CHECK(d.ways.size() == 2);
    JAGE_CHECK(write(d).find("\"train\"") == write(d).rfind("\"train\""));
    JAGE_CHECK(edit(d,Object{{"op","join"},{"on","w"},{"with","x"}},p));
    JAGE_CHECK(write(d).contains("bufferTo") && write(d).contains("\"train\""));
    const auto joined = write(d);
    for (const Object& rail : {Object{{"gauge",0}},Object{{"overhead",5}},Object{{"wooden",1}},
         Object{{"train",Object{{"cars",2},{"speed",1},{"stops",Array{4,3}}}}}}) {
        p.clear();
        JAGE_CHECK(!edit(d,Object{{"op","set"},{"on","w"},{"set",Object{{"rail",rail}}}},p));
        JAGE_CHECK(has_errors(p) && write(d) == joined);
    }
}
}  // namespace
