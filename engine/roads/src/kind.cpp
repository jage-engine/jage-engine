#include "street_work.hpp"

namespace jage::roads {
using namespace detail;
namespace {

struct Parameter {
    Text key;
    double Kind::*member;
    double low, high;
};

constexpr Parameter parameters[] = {
    {"fall",&Kind::fall,-1,1}, {"maxClimb",&Kind::max_climb,0,10}, {"rounding",&Kind::rounding,0,10000},
    {"speed",&Kind::speed,0,1000}, {"minRadius",&Kind::min_radius,0,1e6}, {"corner",&Kind::corner,0.4,60},
    {"cut",&Kind::cut,0,1000},
    {"fill",&Kind::fill,0,1000}, {"wall",&Kind::wall,0,10000}, {"bridge",&Kind::bridge,0,10000},
    {"tunnel",&Kind::tunnel,0,10000}
};

std::vector<Strip> section(const Value& v, Text id, Problems& problems, Text prefix) {
    std::vector<Strip> strips;
    const auto& list = get(v,"strips").as_array();
    if (list.empty() || list.size() > 64) {
        Fields{v,std::string(id),problems,std::string(prefix)}.bad("strips","one to 64 strips");
        return {};
    }
    for (const auto& x : list) {
        const Fields f{x,std::string(id),problems,std::string(prefix) + "strips[" + std::to_string(strips.size()) + "]."};
        Strip s;
        f.unknown({"type","width","height","use","direction"},&s.extra);
        f.choice("type",{"lane","kerb","pavement","verge","ditch","track","overhead"},true);
        s.type = str(x,"type");
        f.range("width",0.001,10000,true);
        f.range("height",-100,100,s.type == "kerb");
        f.choice("use",{"drive","parking","cycle","walk","bus","rail","water","stairs","wall","fence","guard-rail","railing","hedge"},s.type == "lane");
        f.choice("direction",{"forward","backward","both","none"},s.type == "lane");
        s.width = get(x,"width").as_double();
        s.height = get(x,"height").as_double();
        s.use = str(x,"use");
        s.direction = str(x,"direction");
        strips.push_back(std::move(s));
    }
    return strips;
}

Kind preset(Text name, double grade, double speed, double radius, std::initializer_list<Strip> strips, double corner = 6) {
    Kind kind;
    kind.name = name;
    kind.corner = corner;
    kind.max_climb = grade;
    kind.speed = speed;
    kind.min_radius = radius;
    kind.strips = strips;
    return kind;
}
}  // namespace

bool railway_kind(const Kind* kind) noexcept {
    return kind && std::any_of(kind->strips.begin(),kind->strips.end(),[](const Strip& strip) {
        return strip.type == "track" && strip.use == "rail";
    });
}

Kinds ready_kinds() {
    static const std::vector<Kind> kinds = [] {
        const Strip back{"lane","drive","backward",3.25,0,{}}, ahead{"lane","drive","forward",3.25,0,{}};
        const Strip kerb{"kerb","","",0.15,0.12,{}}, walk{"pavement","","",1.8,0.12,{}};
        const Strip edge{"verge","","",0.75,0,{}}, ditch{"ditch","","",1,-0.4,{}};
        return std::vector<Kind>{
            preset("mountain-road",0.12,60,30,{edge,back,ahead,edge},10),
            preset("town-street",0.10,50,12,{walk,kerb,back,ahead,kerb,walk},6),
            preset("village-street",0.12,40,9,{edge,back,ahead,kerb,walk},4),
            preset("lane",0.16,30,6,{{"lane","drive","both",3.5,0,{}}},3),
            preset("farm-track",0.20,20,5,{ditch,{"track","drive","both",3,0,{}},ditch},3),
            preset("footpath",0.25,5,1,{{"pavement","walk","both",1.5,0,{}}}),
            preset("stair",1,3,0,{{"pavement","stairs","both",1.5,0,{}}}),
            preset("stream",0.15,0,2,{{"ditch","water","forward",3,-0.5,{}}}),
            preset("railway",0.04,120,150,{{"track","rail","both",3.6,0,{}}}),
            preset("wall",1,0,0,{{"kerb","wall","none",0.4,1.2,{}}}),
            preset("fence",1,0,0,{{"kerb","fence","none",0.12,1.1,{}}}),
            preset("guard-rail",1,0,0,{{"kerb","guard-rail","none",0.16,0.8,{}}}),
            preset("railing",1,0,0,{{"kerb","railing","none",0.1,1,{}}}),
            preset("hedge",1,0,0,{{"verge","hedge","none",0.7,1.4,{}}})
        };
    }();
    return kinds;
}

const Kind* find_kind(Text name, Kinds kinds) {
    for (const auto& k : kinds) if (name == k.name) return &k;
    for (const auto& k : ready_kinds()) if (name == k.name) return &k;
    return nullptr;
}

void detail::rail_field(const Fields& parent, Object& extra, bool kind) {
    const auto* rail = parent.v.find("rail");
    if (!rail) return;
    if (!object(*rail)) return parent.bad("rail","an object with track settings");
    extra.emplace_back("rail",*rail);
    const Fields f{*rail,parent.id,parent.problems,"rail."};
    f.unknown({"gauge","cant","ease","joint","sleeper","wooden","suspended","overhead","closed",
               "divertFrom","divertTo","bufferFrom","bufferTo","train"});
    f.range("gauge",0.5,3);
    f.range("cant",0,0.3);
    f.range("ease",1,500);
    f.range("joint",0,1000);
    f.range("sleeper",0.3,1.5);
    for (Text key : {"wooden","suspended","overhead","closed","divertFrom","divertTo","bufferFrom","bufferTo"})
        if (const auto* flag = rail->find(key)) f.expect(key,flag->type() == Type::Bool,"true or false");
    if (kind) {
        for (Text key : {"closed","divertFrom","divertTo","bufferFrom","bufferTo","train"})
            if (rail->find(key)) f.bad(key,"a setting on the way alone");
    } else if (const auto* train = rail->find("train")) {
        if (!object(*train)) return f.bad("train","an object with cars and speed");
        const Fields t{*train,f.id,f.problems,"rail.train."};
        t.unknown({"cars","speed","dwell","stops"});
        const auto& count = get(*train,"cars");
        t.expect("cars",count.type() == Type::Int && number(count,1,65536),"a whole count from 1 to 65536");
        t.range("speed",0,1e8,true);
        t.range("dwell",0,86400);
        if (const auto* stops = train->find("stops")) {
            t.expect("stops",array(*stops),"a list of distances");
            double previous = 0;
            for (const auto& stop : stops->as_array()) {
                if (!number(stop) || stop.as_double() <= previous) {
                    t.bad("stops","increasing distances above 0 up to 100000000 m");
                    break;
                }
                previous = stop.as_double();
            }
        }
    }
}

void detail::overrides(const Value& v, Text id, Problems& problems) {
    const Fields f{v,std::string(id),problems,"set."};
    f.unknown({"strips","fall","maxClimb","rounding","speed","minRadius","corner","cut","fill","wall","bridge","tunnel",
               "street","left","right","thick","across","apron","splitters","crossings","lanes","railing"});
    f.choice("railing",{"railing","wall","guard-rail","none"});
    for (const auto& p : parameters) f.range(p.key,p.low,p.high);
    for (Text key : {"left","right","thick","across"}) f.range(key,0.001,10000);
    f.range("apron",0,10000);
    f.choice("splitters",{"auto","on","off"});
    if (v.find("crossings")) f.expect("crossings",get(v,"crossings").type() == Type::Bool,"true or false");
    if (const auto* style = v.find("street")) {
        StreetStyle defaults;
        street::settings(*style,defaults,id,&problems);
    }
    if (v.find("strips")) section(v,id,problems,"set.");
    if (const auto* lanes = v.find("lanes")) {
        const auto& list = lanes->as_array();
        const bool count = lanes->type() == Type::Int && number(*lanes,1,64);
        f.expect("lanes",count || (!list.empty() && list.size() <= 64 && std::all_of(list.begin(),list.end(),
            [](const Value& x) { return one(x.as_string(),{"drive","parking","cycle","bus","walk"}); })), "a lane count or a list of lane uses");
    }
}

bool read_kind(Text text, Kind& kind, Problems& problems) {
    const auto before = problems.size();
    Value v;
    if (!parse_file(text,"jage-waykind",v,problems)) return false;
    Kind k;
    k.name = str(v,"name");
    const Fields f{v,kind_name(k.name) ? k.name : "kind",problems};
    f.expect("name",kind_name(k.name),"a kind name");
    f.unknown({"format","version","name","strips","fall","maxClimb","rounding","speed","minRadius","corner","cut","fill","wall","bridge","tunnel",
               "barrier","street","rail"},&k.extra);
    rail_field(f,k.extra,true);
    barrier_field(f,&k.extra);
    if (const auto* style = v.find("street")) {
        StreetStyle defaults;
        street::settings(*style,defaults,k.name,&problems);
        k.extra.emplace_back("street",*style);
    }
    for (const auto& p : parameters) {
        f.range(p.key,p.low,p.high);
        if (const auto* field = v.find(p.key)) k.*p.member = field->as_double();
    }
    k.strips = section(v,f.id,problems,"");
    if (failed(problems,before)) return false;
    kind = std::move(k);
    return true;
}

std::string write_kind(const Kind& kind) {
    Value root(kind.extra);
    root.set("format","jage-waykind");
    root.set("version",1);
    root.set("name",kind.name);
    for (const auto& p : parameters) root.set(p.key,kind.*p.member);
    Array strips;
    for (const auto& s : kind.strips) {
        Value row(s.extra);
        row.set("type",s.type);
        row.set("width",s.width);
        row.set("height",s.height);
        if (!s.use.empty()) row.set("use",s.use);
        if (!s.direction.empty()) row.set("direction",s.direction);
        strips.push_back(std::move(row));
    }
    root.set("strips",std::move(strips));
    return compact(root,"kind") + "\n";
}
}  // namespace jage::roads
