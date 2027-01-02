// source: own, manual 60 "Railway frames"
#include "rail_detail.hpp"
#include "jage/core/profiler.hpp"

namespace jage::roads {
using namespace rail;

RailPoint RailFrame::point(double across, double above, double along) const noexcept {
    return centre+left*across+up*above+forward*along;
}

void RailTrack::prepare() {
    transitions.clear();
    const auto& pieces = line.pieces_;
    for (std::size_t i = 1; i < pieces.size(); ++i) {
        const auto& a = pieces[i-1];
        const auto& b = pieces[i];
        if (std::abs(a.bend-b.bend) < 1e-10) continue;
        const double radius = std::min({ease*0.5,a.length*0.5,b.length*0.5,0.2/std::max(std::abs(a.bend),std::abs(b.bend))});
        transitions.push_back({b.metre,a.bend,b.bend,radius});
    }
    const auto merge = [](std::vector<Level>& ranges) {
        std::sort(ranges.begin(),ranges.end(),[](auto a, auto b) { return a.from < b.from; });
        std::size_t count = 0;
        for (auto range : ranges) {
            if (count && range.from <= ranges[count-1].to) ranges[count-1].to = std::max(ranges[count-1].to,range.to);
            else ranges[count++] = range;
        }
        ranges.resize(count);
    };
    merge(level);
    merge(decks);
}

RailFrame RailTrack::at(double metre) const noexcept {
    const double m = std::clamp(metre,0.,line.length());
    const Sample s = line.at(m);
    RailFrame row = rail::level(s);
    double distance = std::min(m,line.length()-m);
    const auto next = std::lower_bound(level.begin(),level.end(),m,[](auto a, double v) { return a.to < v; });
    if (next != level.end()) distance = std::min(distance,next->from-m);
    if (next != level.begin()) distance = std::min(distance,m-(next-1)->to);
    const double fade = smooth(distance/ease);
    const auto lift = [&](double bend) {
        return std::clamp(-bend*(gauge+0.072)*(speed/3.6)*(speed/3.6)/9.80665,-cant,cant);
    };
    double rise = lift(s.bend);
    const auto it = std::lower_bound(transitions.begin(),transitions.end(),m,
        [](auto a, double v) { return a.metre+a.radius < v; });
    if (it != transitions.end() && m >= it->metre-it->radius) {
        const double x = m-it->metre, u = x/it->radius;
        rise = lift(it->before)+(lift(it->after)-lift(it->before))*smooth(0.5+0.5*u);
        // Equalise curvature at the join without moving its position or tangent.
        const double k = (it->after-it->before)*(x < 0 ? 0.25 : -0.25);
        const double w = 1-std::abs(u);
        const double offset = k*x*x*w*w*w;
        const double slope = k*x*w*w*(2-5*std::abs(u));
        const double a = smooth(distance/it->radius);
        row.centre = row.centre+row.left*(offset*a);
        row = frame(row.centre,row.forward+row.left*(slope*a),row.left-row.forward*(slope*a));
    }
    const double sn = rise*fade/(gauge+0.072), cs = std::sqrt(1-sn*sn);
    return {row.centre,row.forward,row.left*cs+row.up*sn,row.up*cs-row.left*sn};
}

std::size_t Railway::find(std::string_view way) const noexcept {
    const auto it = std::lower_bound(tracks.begin(),tracks.end(),way,[](const auto& t, Text id) { return t.id < id; });
    return it != tracks.end() && it->id == way ? static_cast<std::size_t>(it-tracks.begin()) : tracks.size();
}

namespace {
void apply_track(RailTrack& t, const Value& v) {
    t.gauge = value(v,"gauge",t.gauge);
    t.cant = value(v,"cant",t.cant);
    t.ease = value(v,"ease",t.ease);
    t.joint = value(v,"joint",t.joint);
    t.sleeper = value(v,"sleeper",t.sleeper);
    if (const auto* x = v.find("wooden")) t.wooden = x->as_bool();
    if (const auto* x = v.find("suspended")) t.suspended = x->as_bool();
    if (const auto* x = v.find("overhead")) t.masts = x->as_bool() ? (t.masts ? t.masts : 1) : 0;
    t.closed = get(v,"closed").as_bool();
    t.buffer_from = get(v,"bufferFrom").as_bool();
    t.buffer_to = get(v,"bufferTo").as_bool();
}

void measure(RailSwitch& sw, const RailTrack& a, const RailTrack& b) {
    const int outward = sw.from ? 1 : -1;
    const double start = sw.from ? 0 : b.line.length();
    const auto project = [&](double distance) {
        const auto v = level(b.line.at(start+distance*outward));
        return a.line.nearest({v.centre.x,v.centre.z});
    };
    const double limit = std::min(b.line.length(),500.);
    const auto reach = [&](double separation) {
        double hi = std::min(limit,0.5);
        while (hi < limit && std::abs(project(hi).sideways) < separation) hi = std::min(hi+0.5,limit);
        double lo = std::max(0.,hi-0.5);
        for (int i = 0; i < 20; ++i) {
            const double mid = (lo+hi)*0.5;
            if (std::abs(project(mid).sideways) < separation) lo = mid;
            else hi = mid;
        }
        return hi;
    };
    const double blade = reach(0.2), frog = reach(a.head()*2), end = reach(a.gauge+2.18);
    const auto cross_at = project(frog), last = project(end);
    const int side = cross_at.sideways > 0 ? 1 : -1;
    const auto f = level(b.line.at(start+frog*outward));
    const auto g = level(a.line.at(cross_at.metre));
    const double angle = std::max(0.02,std::abs(dot(g.left,f.forward)));
    const double gap = 0.06/angle;
    const double lead = std::max(0.4,(project(blade).metre-sw.metre)*sw.along);
    sw.fork = {blade,frog,end};
    sw.through = {lead,(cross_at.metre-sw.metre)*sw.along,(last.metre-sw.metre)*sw.along};
    sw.gap = gap;
    sw.separation = std::abs(last.sideways);
    sw.side = side;
}

void connect(Railway& r, std::size_t branch, bool from, std::size_t main, double m, bool divert, Problems& problems) {
    auto& a = r.tracks[main];
    auto& b = r.tracks[branch];
    const auto u = level(a.line.at(m)), v = level(b.line.at(from ? 0 : b.line.length()));
    const auto fail = [&](Text why) {
        problems.push_back({b.id,from ? "from" : "to",b.id+" meets "+a.id+". "+std::string(why)});
    };
    if (a.gauge != b.gauge || a.suspended != b.suspended) return fail("Match the gauge and suspension of both tracks.");
    const double facing = dot(u.forward,v.forward)*(from ? 1 : -1);
    if (length(u.centre-v.centre) > 0.001 || std::abs(facing) < 0.98)
        return fail("Snap to the centre line and align the branch with the track.");
    const int along = facing < 0 ? -1 : 1;
    const bool continuation = along > 0 ? m >= a.line.length()-1e-6 : m <= 1e-6;
    if (!continuation && (m <= 1e-6 || m >= a.line.length()-1e-6))
        return fail("Move the switch inside the through track.");
    r.switches.push_back({main,branch,m,along,from,divert,continuation,divert ? 1. : 0.});
    if (continuation) return;
    auto& sw = r.switches.back();
    measure(sw,a,b);
    if (sw.separation < a.gauge+1.15 || sw.through.end <= 0)
        problems.push_back({b.id,"on","Move "+b.id+" farther from "+a.id+" to make room for a switch."});
}

void split_bearers(Railway& r) {
    std::vector<RailSwitch*> ends(r.tracks.size());
    for (auto& sw : r.switches) {
        if (sw.continuation) continue;
        auto*& other = ends[sw.branch];
        if (!other) { other = &sw; continue; }
        const auto& fork = r.tracks[sw.branch].line;
        if (other->main == sw.main || other->fork.end+sw.fork.end <= fork.length()) continue;
        const double half = fork.length()*0.5;
        const auto centre = fork.at(half).position;
        for (auto* end : {other,&sw}) {
            const auto& through = r.tracks[end->main].line;
            const auto mid = through.nearest(centre);
            const auto far = through.nearest(fork.at(end->from ? fork.length() : 0).position);
            end->fork.end = half;
            end->through.end = (mid.metre-end->metre)*end->along;
            end->opposite = (far.metre-end->metre)*end->along;
            end->inner = mid.distance*0.5-0.025;
        }
        other->outer = sw.inner;
        sw.outer = other->inner;
    }
}

void keep_tracks(Railway& r, std::span<const Problem> issues) {
    std::vector<bool> skip(r.tracks.size()+1);
    for (const auto& issue : issues) if (issue.level == Level::error) skip[r.find(issue.item)] = true;
    std::vector<std::size_t> index(r.tracks.size());
    std::size_t count = 0;
    for (std::size_t i = 0; i < index.size(); ++i) {
        if (skip[i]) continue;
        index[i] = count++;
        if (index[i] != i) r.tracks[index[i]] = std::move(r.tracks[i]);
    }
    r.tracks.resize(count);
    std::erase_if(r.services,[&](const auto& s) { return skip[s.start]; });
    for (auto& s : r.services) s.start = index[s.start];
    std::erase_if(r.switches,[&](const auto& s) { return skip[s.main] || skip[s.branch]; });
    for (auto& sw : r.switches) {
        sw.main = index[sw.main];
        sw.branch = index[sw.branch];
    }
    split_bearers(r);
    for (auto& sw : r.switches) {
        auto& a = r.tracks[sw.main];
        auto& b = r.tracks[sw.branch];
        const double run = sw.fork.end;
        const double reach = sw.metre+sw.along*sw.through.end;
        a.level.push_back({std::min(sw.metre,reach),std::max(sw.metre,reach)});
        b.level.push_back(sw.from ? RailTrack::Level{0,run} : RailTrack::Level{b.line.length()-run,b.line.length()});
    }
}
}  // namespace

bool build_railway(const Document& d, Kinds kinds, const Ground& ground, Railway& out, Problems& problems) {
    JAGE_PROFILE_ZONE("roads.railway","roads");
    Railway r;
    const auto before = problems.size();
    std::map<Text,const Way*> ways;
    for (const auto& w : d.ways) ways.emplace(w.id,&w);
    auto lines = build_lines(d,kinds,ground,problems);
    for (auto i = before; i < problems.size(); ++i) {
        const auto it = ways.find(problems[i].item);
        if (problems[i].level == Level::error && (it == ways.end() || !railway_kind(find_kind(it->second->kind,kinds)))) return false;
    }
    for (auto& [id,line] : lines) {
        const auto& w = *ways.find(id)->second;
        const auto& k = *find_kind(w.kind,kinds);
        bool track = false;
        RailTrack t;
        for (const auto& strip : k.strips) {
            if (strip.type == "track" && strip.use == "rail") {
                if (track) problems.push_back({id,"strips",id+" has several tracks. Draw each parallel track as a separate way."});
                track = true;
            }
            if (strip.type == "overhead") t.masts = track ? -1 : 1;
        }
        if (!track) {
            if (!settings(w.extra).is_null()) problems.push_back({id,"kind",id+" needs a way kind with a rail track."});
            continue;
        }
        t.id = id;
        t.line = std::move(line);
        t.speed = k.speed;
        apply_track(t,settings(k.extra));
        const auto& config = settings(w.extra);
        apply_track(t,config);
        if (const auto* train = config.find("train")) {
            RailService s;
            s.start = r.tracks.size();
            s.cars = static_cast<std::size_t>(get(*train,"cars").as_int());
            s.speed = value(*train,"speed",0);
            s.dwell = value(*train,"dwell",15);
            const auto& stops = get(*train,"stops").as_array();
            for (const auto& stop : stops) s.stops.push_back(stop.as_double());
            r.services.push_back(std::move(s));
        }
        r.tracks.push_back(std::move(t));
    }
    std::map<Text,std::vector<std::pair<std::size_t,bool>>> nodes;
    for (std::size_t i = 0; i < r.tracks.size(); ++i) {
        const auto& w = *ways.find(r.tracks[i].id)->second;
        for (bool from : {true,false}) {
            const auto& end = from ? w.from : w.to;
            if (string(end)) nodes[end.as_string()].emplace_back(i,from);
            if (!end.find("on")) continue;
            const auto parent = r.find(str(end,"on"));
            const auto place = parse_place(str(end,"at"));
            if (parent == r.tracks.size() || !place) {
                problems.push_back({w.id,"on","Attach "+w.id+" to another track or cross the road without snapping."});
                continue;
            }
            const auto& line = r.tracks[parent].line;
            const double m = line.metres(*place).value_or(-1);
            if (m < 0 || m > line.length()) problems.push_back({w.id,"at","Place the switch for "+w.id+" on the through track."});
            else connect(r,i,from,parent,m,get(settings(w.extra),from ? "divertFrom" : "divertTo").as_bool(),problems);
        }
    }
    Problems junctions;
    for (const auto& [id,ends] : nodes) {
        if (ends.size() > 2) {
            for (auto [i,from] : ends) {
                const auto& way = r.tracks[i].id;
                junctions.push_back({way,from ? "from" : "to",way+" meets several tracks at "+std::string(id)+". Draw a through line and snap each branch to it."});
            }
        }
        if (ends.size() != 2) continue;
        const auto [a,start] = ends.front();
        const auto [b,from] = ends.back();
        connect(r,b,from,a,start ? 0 : r.tracks[a].line.length(),false,junctions);
    }
    keep_tracks(r,std::span<const Problem>{problems}.subspan(before));
    for (auto& issue : junctions) problems.push_back(std::move(issue));
    for (const auto& s : d.stretches) {
        const auto* edge = s.find("platform");
        if (!edge) continue;
        const auto i = r.find(str(s,"on"));
        const auto a = parse_place(str(s,"from")), b = parse_place(str(s,"to"));
        if (i == r.tracks.size() || !a || !b) {
            problems.push_back({str(s,"id"),"platform","Place the platform for "+str(s,"on")+" on a railway."});
            continue;
        }
        auto& t = r.tracks[i];
        const double x = t.line.metres(*a).value_or(-1), y = t.line.metres(*b).value_or(-1);
        if (x < 0 || y <= x || y > t.line.length()) {
            problems.push_back({str(s,"id"),"platform","Choose an end after the start within "+t.id+"."});
            continue;
        }
        for (int side : {1,-1}) if (str(*edge,"side") != (side == 1 ? "right" : "left"))
            t.platforms.push_back({x,y,value(*edge,"distance",1.7),value(*edge,"height",0.55),side});
        t.level.push_back({x,y});
    }
    if (!intersections(d,kinds,lines,r,problems)) return false;
    for (auto& track : r.tracks) track.prepare();
    out = std::move(r);
    return true;
}
}  // namespace jage::roads
