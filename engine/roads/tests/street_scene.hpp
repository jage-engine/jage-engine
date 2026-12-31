#pragma once
#include "jage/roads/street.hpp"

JAGE_FP_STRICT_BEGIN
namespace street_scene {
using namespace jage::roads;
using namespace jage::core::json;

inline Value way(std::string id, std::string kind, double x, double z, double u, double v) {
    return Object{{"id",id},{"kind",kind},{"from",Value{}},{"to",Value{}},
        {"points",Array{Object{{"id","a"},{"at",Array{x,z}},{"y",0}},Object{{"id","b"},{"at",Array{u,v}},{"y",0}}}}};
}
inline Value cross(std::string id, int z) {
    return Object{{"id",id},{"line",Array{Array{-7,z},Array{7,z}}},{"width",4}};
}
inline Value stretch(std::string id, int start, int end) {
    return Object{{"id",id},{"on","w"},{"from","a+"+std::to_string(start)},{"to","a+"+std::to_string(end)}};
}

inline Document town(Problems& problems) {
    Document d;
    const auto add = [&](std::string list, Value v) {
        return edit(d,Object{{"op","add"},{"list",list},{"value",std::move(v)}},problems);
    };
    if (!add("ways",way("w","town-street",0,0,0,200)) ||
        !add("ways",way("v","village-street",0,100,35,100)) ||
        !add("areas",Object{{"id","j"},{"holds",Array{"v.from"}},{"waits",Array{"v"}}}) ||
        !add("crossings",cross("x",48)) || !add("crossings",cross("y",150))) return {};
    Value bus = stretch("bus",60,78);
    bus.set("strip",Object{{"strip","bus"},{"right",-3.25},{"left",-1.5}});
    if (!add("stretches",bus)) return {};
    for (int i = 0; i < 6; ++i) {
        const int from = 8+i*5;
        Value low = stretch("d"+std::to_string(i),from,from+3);
        low.set("kerb",Object{{"side",i%2 == 0 ? "left" : "right"},{"height",0.025}});
        if (!add("stretches",low)) return {};
    }
    return d;
}

inline Document places(Problems& problems) {
    Document d;
    const auto text = R"({"format":"jage-network","version":1,"ways":[
        {"id":"w","kind":"town-street","from":null,"to":null,"points":[
         {"id":"a","at":[0,0],"l":4.75,"r":4.75,"y":0},{"id":"b","at":[0,110],"y":0}]}],
        "crossings":[{"id":"x","line":[[-8,20],[8,20]],"width":4}],
        "fields":[{"id":"i","does":"island","line":[[-1.2,12],[1.2,12],[1.2,28],[-1.2,28]]}],
        "stretches":[{"id":"lot","on":"w","from":"a+32","to":"a+60","strip":{"strip":"parking","right":2.5,"left":4.75}},
         {"id":"yard","on":"w","from":"a+63","to":"a+79","kerb":{"side":"left","height":0}},
         {"id":"drive","on":"w","from":"a+86","to":"a+91","kerb":{"side":"left","height":0.025}}],
        "things":[{"id":"p","at":[3.5,40],"shape":{"round":0.4},"needs":{"answer":"stand"}},
                  {"id":"q","at":[3.5,44],"shape":{"round":0.4},"needs":{"answer":"stand"}}]})";
    if (!read(text,d,problems)) return {};
    return d;
}

inline Document straight(double metres, Problems& problems) {
    Document d;
    if (!edit(d,Object{{"op","add"},{"list","ways"},{"value",way("w","town-street",0,0,0,metres)}},problems)) return {};
    return d;
}
}  // namespace street_scene
JAGE_FP_STRICT_END
