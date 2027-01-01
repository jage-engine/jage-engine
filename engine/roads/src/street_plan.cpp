#include "street_work.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::street {
namespace {
struct Setting {
    Text name;
    double StreetStyle::*member;
    double low, high;
};
constexpr Setting options[] = {
    {"gutter",&StreetStyle::gutter,0.12,2}, {"depth",&StreetStyle::depth,0,0.05},
    {"walkFall",&StreetStyle::walk_fall,0,0.1}, {"joint",&StreetStyle::joint,0.25,4},
    {"seam",&StreetStyle::seam,0,0.04}, {"radius",&StreetStyle::radius,0,0.05},
    {"crossing",&StreetStyle::crossing,0.5,50}, {"low",&StreetStyle::low,0,0.3}, {"run",&StreetStyle::run,0.05,20},
    {"passage",&StreetStyle::passage,0.3,5}, {"refuge",&StreetStyle::refuge,0.9,10},
    {"rise",&StreetStyle::rise,0.05,0.3}, {"tread",&StreetStyle::tread,0.15,1},
    {"drain",&StreetStyle::drain,0.1,1}, {"every",&StreetStyle::every,1,500},
    {"cover",&StreetStyle::cover,0.1,1}, {"coverEvery",&StreetStyle::cover_every,1,500},
    {"sink",&StreetStyle::sink,0,0.02}, {"line",&StreetStyle::line,0.04,0.4},
    {"dash",&StreetStyle::dash,0.3,30}, {"space",&StreetStyle::space,0.1,30},
    {"stripe",&StreetStyle::stripe,0.1,2}, {"wait",&StreetStyle::wait,0.1,1},
    {"arrow",&StreetStyle::arrow,0.5,8}, {"bay",&StreetStyle::bay,2,20},
    {"border",&StreetStyle::border,0.03,0.5}, {"gauge",&StreetStyle::gauge,0.5,3},
    {"tyre",&StreetStyle::tyre,0.05,0.6}, {"age",&StreetStyle::age,0,1},
    {"seed",&StreetStyle::seed,0,4294967295.0}, {"patchEvery",&StreetStyle::patch_every,1,100},
    {"patchWidth",&StreetStyle::patch_width,0.1,3}, {"patchLength",&StreetStyle::patch_length,0.1,5},
    {"crackLength",&StreetStyle::crack_length,0.1,4}, {"crackEvery",&StreetStyle::crack_every,1,100}, {"slab",&StreetStyle::slab,0.15,2}
};

double value(const Value& v, Text key, double fallback) {
    return v.find(key) ? get(v,key).as_double() : fallback;
}
XZ point(const Value& v) {
    const auto& a = v.as_array();
    return a.size() == 2 ? XZ{a[0].as_double(),a[1].as_double()} : XZ{};
}
std::vector<XZ> path(const Value& v) {
    std::vector<XZ> out;
    const auto& line = get(v,"line").as_array();
    for (const auto& p : line) out.push_back(point(p));
    return out;
}

std::optional<double> measured_radius(const Value& corner) {
    const auto& line = get(corner,"line").as_array();
    if (line.size() < 3 || !std::all_of(line.begin(),line.end(),coordinate)) return {};
    const XZ start = point(line.front()), chord = point(line.back())-start;
    const double span = dm::hypot(chord.x,chord.z);
    if (span == 0) return {};
    const XZ normal = left(chord)*(1/span);
    XZ sum{};
    double bend = 0;
    for (const auto& v : line) {
        const XZ p = point(v)-start;
        bend = std::max(bend,std::abs(dot(p,normal)));
        sum = sum+p;
    }
    if (bend <= 0.05) return {};

    // Centring eliminates the constant term from the least squares circle equations.
    const double count = static_cast<double>(line.size());
    const XZ mean = sum*(1/count);
    double xx = 0, xz = 0, zz = 0, xq = 0, zq = 0;
    for (const auto& v : line) {
        const XZ p = point(v)-start-mean;
        const double q = dot(p,p);
        xx += p.x*p.x;
        xz += p.x*p.z;
        zz += p.z*p.z;
        xq += p.x*q;
        zq += p.z*q;
    }
    const double det = xx*zz-xz*xz;
    if (det <= 0) return {};
    const XZ centre{(zz*xq-xz*zq)/(2*det),(xx*zq-xz*xq)/(2*det)};
    return std::clamp(std::sqrt(dot(centre,centre)+(xx+zz)/count),0.4,60.0);
}

double metre(const Line& line, const Value& v, Text key) {
    const auto p = parse_place(str(v,key));
    return p ? line.metres(*p).value_or(-1) : -1;
}
ModelEdge model(const Value& v) {
    ModelEdge edge;
    edge.run = value(v,"run",16);
    const auto& points = get(v,"points").as_array();
    for (const auto& p : points) {
        auto type = StripType::road;
        for (std::size_t i = 0; i < kStripCount; ++i)
            if (strip_name(static_cast<StripType>(i)) == str(p,"strip")) type = static_cast<StripType>(i);
        edge.points.push_back({point(get(p,"at")),value(p,"height",0),type});
    }
    return edge;
}

void thing(Thing& t, const Value& v) {
    const auto& shape = get(v,"shape");
    if (object(shape)) {
        t.radius = value(shape,"round",0);
        const XZ box = point(get(shape,"box"));
        t.box_across = box.x;
        t.box_along = box.z;
        t.line = path(shape);
    }
    t.turn = value(v,"turn",t.turn);
    t.lift = value(v,"lift",t.lift);
    if (const auto* offset = v.find("offset")) t.offset = point(*offset);
    if (const auto* building = v.find("building")) t.building = building->as_bool();
    const auto& needs = get(v,"needs");
    t.clear = value(needs,"clear",t.clear);
    t.lane = value(needs,"lane",t.lane);
    for (auto answer : {RoadAnswer::Auto,RoadAnswer::Island,RoadAnswer::Round,RoadAnswer::Split,
                        RoadAnswer::Stand,RoadAnswer::StepBack,RoadAnswer::Narrow})
        if (str(needs,"answer") == answer_name(answer)) t.answer = answer;
}
void obstacles(const Document& d, const Lines& lines, Junction& area, Problems& problems) {
    std::map<Text,const Value*> parts;
    for (const auto& v : d.things) if (v.find("part")) parts[str(v,"part")] = &v;
    for (const auto& v : d.things) {
        Thing t;
        t.id = str(v,"id");
        thing(t,v);
        if (v.find("at")) {
            t.at = point(get(v,"at"));
            area.things.push_back(t);
        } else if (const auto* row = v.find("row")) {
            const auto it = lines.find(str(*row,"on"));
            if (it == lines.end()) continue;
            const auto& line = it->second;
            const double every = value(*row,"every",0), pair = value(*row,"pair",0);
            std::size_t n = 0;
            for (double m = metre(line,*row,"from"); every > 0 && m >= 0 && m <= line.length(); m += every) {
                const auto s = line.at(m);
                for (int i = 0; i < (pair > 0 ? 2 : 1); ++i) {
                    if (area.things.size() >= 4096) {
                        problems.push_back({t.id,"row","A street area holds at most 4096 feet."});
                        return;
                    }
                    Thing copy = t;
                    copy.at = s.position + left(s.direction) * (pair * (i == 0 ? 0.5 : -0.5));
                    const std::string part = t.id + "/" + std::to_string(n++);
                    if (const auto found = parts.find(part); found != parts.end()) {
                        if (get(*found->second,"omit").as_bool()) continue;
                        thing(copy,*found->second);
                    }
                    copy.forward = s.direction;
                    copy.at = copy.at + left(s.direction)*copy.offset.x + s.direction*copy.offset.z;
                    copy.id = part;
                    area.things.push_back(std::move(copy));
                }
            }
        }
    }
}

void section(Arm& arm, Plan& plan, const Kind& kind, double end) {
    arm.kerb = 0;
    arm.fall = kind.fall;
    plan.max_climb = kind.max_climb;
    double side = plan.half_width;
    for (const auto& strip : kind.strips) {
        if (strip.type == "pavement") (side > 0 ? arm.walk_left : arm.walk_right) += strip.width;
        if (strip.type == "kerb") arm.kerb = strip.height;
        if (strip.type != "lane") continue;
        const double next = side - strip.width;
        if (strip.use == "parking" || strip.use == "cycle" || strip.use == "bus") {
            if (strip.use == "bus") plan.bus.push_back(arm.strips.size());
            const auto type = strip.use == "parking" ? StripType::parking : strip.use == "cycle" ? StripType::cycle : StripType::lane;
            arm.strips.push_back({arm.id,type,0,end,next,side});
        } else if (strip.use == "drive") plan.lanes.push_back({next,side,strip.direction != "backward"});
        side = next;
    }
}
void stretches(const Document& d, Arm& arm, Plan& plan, const Line& line, Problems& problems) {
    for (const auto& v : d.stretches) {
        if (str(v,"on") != arm.id) continue;
        const auto& id = str(v,"id");
        const double from = metre(line,v,"from"), to = metre(line,v,"to");
        if (from < 0 || to < from || to > line.length()) {
            problems.push_back({id,"from","A street stretch needs two ordered places on its way."});
            continue;
        }
        if (const auto* strip = v.find("strip")) {
            const auto& name = str(*strip,"strip");
            const auto type = name == "parking" ? StripType::parking : name == "cycle" ? StripType::cycle : StripType::lane;
            if (name == "bus") plan.bus.push_back(arm.strips.size());
            arm.strips.push_back({id,type,from,to,value(*strip,"right",0),value(*strip,"left",0)});
        }
    }
    for (const auto& v : d.stretches) {
        if (str(v,"on") != arm.id || !v.find("kerb")) continue;
        const auto& k = get(v,"kerb");
        const double from = metre(line,v,"from"), to = metre(line,v,"to");
        const auto style = plan.at(from);
        arm.kerbs.push_back({str(k,"side") == "left",from,to,value(k,"height",style.low),value(k,"run",style.run)});
        plan.lows.push_back(str(v,"id"));
    }
}
}  // namespace

void settings(const Value& values, StreetStyle& style, Text id, Problems* problems) {
    if (!object(values) && problems) problems->push_back({std::string(id),"street","Street settings need an object."});
    for (const auto& [key,v] : values.as_object()) {
        const auto* opt = std::find_if(std::begin(options),std::end(options),[&](const Setting& o) { return key == o.name; });
        if (opt != std::end(options) && number(v,opt->low,opt->high) && (key != "seed" || std::floor(v.as_double()) == v.as_double()))
            style.*(opt->member) = v.as_double();
        else if (problems) Fields{values,std::string(id),*problems,"street."}.bad(key,"a street setting in range (manual 60)");
    }
}
StreetStyle Plan::at(double m) const {
    StreetStyle s = style;
    for (const auto& c : changes) if (m >= c.from && m <= c.to) settings(c.values,s,{},nullptr);
    return s;
}

Profiles profiles(const Document& d, Kinds kinds, const Lines& lines, Problems& problems) {
    Profiles out;
    std::vector<std::pair<const Line*,const Plan*>> roads;
    for (const auto& w : d.ways) {
        const auto it = lines.find(w.id);
        const Kind* kind = find_kind(w.kind,kinds);
        if (it == lines.end() || !kind) continue;
        auto& plan = out.by_way[w.id];
        for (const auto& [key,v] : kind->extra) if (key == "street") settings(v,plan.style,w.id,&problems);
        if (std::none_of(kind->strips.begin(),kind->strips.end(),[](const Strip& strip) {
                return strip.type == "lane" && one(strip.use,{"drive","bus","cycle","parking"});
            })) continue;
        for (const auto& strip : kind->strips) if (strip.type == "lane") plan.half_width += strip.width*0.5;
        roads.emplace_back(&it->second,&plan);
    }
    for (const auto& v : d.stretches) {
        const auto* fields = get(v,"set").find("street");
        if (!fields) continue;
        const auto it = out.by_way.find(str(v,"on"));
        if (it == out.by_way.end()) continue;
        const auto& line = lines.find(it->first)->second;
        auto style = it->second.style;
        settings(*fields,style,str(v,"id"),&problems);
        it->second.changes.push_back({metre(line,v,"from"),metre(line,v,"to"),*fields});
    }
    for (const auto& v : d.crossings) {
        auto points = path(v);
        if (points.size() < 2) continue;
        const XZ centre = (points.front()+points.back())*0.5;
        double best = 1e30;
        StreetStyle s;
        for (const auto& [line,plan] : roads) {
            const auto q = line->nearest(centre);
            if (q.distance < best) best = q.distance, s = plan->at(q.metre);
        }
        out.crossings.push_back({str(v,"id"),std::move(points),value(v,"width",s.crossing),value(v,"kerb",s.low),
                                 value(v,"run",s.run),!v.find("cut") || get(v,"cut").as_bool()});
    }
    return out;
}

void prepare(const Document& d, Kinds kinds, const Ground& ground, Junction& area, std::vector<Plan>& plans, Problems& problems) {
    Problems line_issues;
    const auto lines = build_lines(d,kinds,ground,line_issues);
    for (auto& issue : line_issues) {
        const auto it = std::find_if(d.ways.begin(),d.ways.end(),[&](const Way& way) { return way.id == issue.item; });
        if (it == d.ways.end() || !railway_kind(find_kind(it->kind,kinds))) problems.push_back(std::move(issue));
    }
    obstacles(d,lines,area,problems);
    auto resolved = profiles(d,kinds,lines,problems);
    area.crossings = std::move(resolved.crossings);
    std::map<std::string,std::uint32_t,std::less<>> ids;
    std::vector<double> kind_corners;
    std::size_t samples = 0;
    for (const auto& w : d.ways) {
        const auto it = lines.find(w.id);
        const Kind* kind = find_kind(w.kind,kinds);
        if (it == lines.end() || !kind) continue;
        const auto found = resolved.by_way.find(w.id);
        if (found == resolved.by_way.end() || found->second.half_width <= 0) continue;
        const auto& line = it->second;
        if (line.length() < 0.01 || line.length() > 4000 || ids.size() >= 64) {
            problems.push_back({w.id,"length","Use an area of at most 64 ways, each between 0.01 and 4000 m."});
            return;
        }
        ids[w.id] = static_cast<std::uint32_t>(area.arms.size());
        kind_corners.push_back(kind->corner);
        Arm& arm = area.arms.emplace_back();
        Plan& plan = plans.emplace_back(std::move(found->second));
        arm.id = w.id;
        arm.edge_start = model(w.from);
        arm.edge_end = model(w.to);
        section(arm,plan,*kind,line.length());
        stretches(d,arm,plan,line,problems);
        const auto measured = [&](auto member) {
            return std::any_of(w.points.begin(),w.points.end(),[&](const Point& p) { return (p.*member).has_value(); });
        };
        const bool l = measured(&Point::l), r = measured(&Point::r);
        const Value extra(w.extra);
        const auto& survey = get(extra,"kerbs").as_array();
        const int count = core::saturate_cast<int>(std::ceil(line.length()));
        for (int i = 0; i <= count; ++i) {
            const double m = i == count ? line.length() : static_cast<double>(i);
            if (i != count && line.length()-m < 0.01) continue;
            const Sample s = line.at(m);
            ArmPoint p{m,s.position,s.direction,l ? s.left : plan.half_width,r ? s.right : plan.half_width};
            for (const auto& k : survey) {
                if (++samples > 10000000) {
                    problems.push_back({w.id,"kerbs","Use a smaller survey area."});
                    return;
                }
                if (str(k,"state") == "measured" && m >= value(k,"from",0) && m <= value(k,"to",0))
                    (str(k,"side") == "left" ? p.left_fixed : p.right_fixed) = true;
            }
            arm.points.push_back(p);
        }
        arm.height = [line](double m) {
            const auto s = line.at(m);
            return WantedHeight{s.height,s.climb,false};
        };
    }
    if (area.arms.empty()) {
        problems.push_back({"network","ways","A street needs a way with a carriageway."});
        return;
    }
    using Pair = std::pair<std::uint32_t,std::uint32_t>;
    const auto arms = [&](Text pair) -> std::optional<Pair> {
        const auto sep = pair.find('|');
        if (sep == Text::npos) return {};
        const auto first = ids.find(pair.substr(0,sep)), second = ids.find(pair.substr(sep+1));
        if (first == ids.end() || second == ids.end() || first == second) return {};
        return Pair(std::minmax(first->second,second->second));
    };
    std::map<Pair,double> radii;
    for (const auto& a : d.areas) {
        const auto& corners = get(a,"corners").as_object();
        for (const auto& [pair,r] : corners)
            if (const auto key = arms(pair)) radii.try_emplace(*key,r.as_double());
        const auto& waits = get(a,"waits").as_array();
        const auto& holds = get(a,"holds").as_array();
        for (const auto& v : waits) {
            const auto it = ids.find(v.as_string());
            if (it == ids.end()) continue;
            auto& plan = plans[it->second];
            for (const auto& h : holds) {
                if (h.as_string() == it->first + ".from") plan.waits_start = true;
                if (h.as_string() == it->first + ".to") plan.waits_end = true;
            }
            area.arms[it->second].rank = -1;
        }
    }
    for (const auto& a : d.areas) {
        const auto& survey = get(a,"surveyCorners").as_array();
        for (const auto& c : survey) {
            if (str(c,"state") != "measured") continue;
            const auto key = arms(str(c,"pair"));
            if (!key || radii.contains(*key)) continue;
            if (const auto r = measured_radius(c)) radii.emplace(*key,*r);
        }
    }
    for (std::uint32_t i = 0; i < kind_corners.size(); ++i) {
        for (std::uint32_t j = i+1; j < kind_corners.size(); ++j) {
            const auto it = radii.find({i,j});
            const double r = it == radii.end() ? std::min(kind_corners[i],kind_corners[j]) : it->second;
            if (r != area.corner_radius) area.corners.push_back({i,j,r});
        }
    }
    for (const auto& v : d.fields) {
        constexpr Text names[]{"road","parking","deck","island","pavement","green","water","lane","cycle"};
        for (std::size_t i = 0; i < std::size(names); ++i)
            if (names[i] == str(v,"does")) area.fields.push_back({str(v,"id"),static_cast<FieldUse>(i),path(v),value(v,"round",0)});
    }
}
}  // namespace jage::roads::street
JAGE_FP_STRICT_END
