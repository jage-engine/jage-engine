#include "road_window.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::editor::road_window {
namespace {
XZ offset(const roads::Sample& s, double side) {
    return {s.position.x+s.direction.z*side,s.position.z-s.direction.x*side};
}
void line(ui::DrawList& out, XZ a, XZ b, float width, ui::Color color) {
    out.line(static_cast<float>(a.x),static_cast<float>(a.z),static_cast<float>(b.x),static_cast<float>(b.z),width,color);
}
}  // namespace

void Drawing::rebuild(const roads::Ground& below) {
    JAGE_PROFILE_ZONE("editor.roads.mesh","editor");
    ground = below;
    lines = roads::build_lines(network,kinds,ground,problems);
    railway = {};
    routes.clear();
    rail_checks.clear();
    for (const auto& w : network.ways) {
        const auto* k = roads::find_kind(w.kind,kinds);
        if (!k || std::none_of(k->strips.begin(),k->strips.end(),[](const auto& strip){ return strip.use == "rail"; })) continue;
        if (roads::build_railway(network,kinds,ground,railway,rail_checks)) {
            for (const auto& service : railway.services) {
                roads::RailRoute route;
                if (railway.route(service,route,rail_checks)) routes.push_back(std::move(route));
            }
        }
        break;
    }
    const bool crossing = std::any_of(railway.crossings.begin(),railway.crossings.end(),[](const auto& c){ return !c.diamond; });
    if (crossing || !network.things.empty() || !objects.empty()) build_surface();
    for (const auto& [id,road] : lines) {
        auto& path = paths[id];
        const auto n = static_cast<std::uint32_t>(std::clamp(std::ceil(road.length()*0.5),1.,4096.));
        path.samples.reserve(n+1);
        path.ground.reserve(n+1);
        path.triangles.reserve(n*6);
        for (std::uint32_t i = 0; i <= n; ++i) {
            const auto v = road.at(road.length()*i/n);
            const auto width = std::max(v.left,v.right);
            path.samples.push_back(v);
            path.ground.push_back(ground(v.position));
            path.low.x = std::min(path.low.x,v.position.x-width);
            path.low.z = std::min(path.low.z,v.position.z-width);
            path.high.x = std::max(path.high.x,v.position.x+width);
            path.high.z = std::max(path.high.z,v.position.z+width);
            const auto j = i*2;
            if (i) path.triangles.insert(path.triangles.end(),{j-2,j-1,j,j,j-1,j+1});
        }
        const auto index = railway.find(id);
        if (index >= railway.tracks.size()) continue;
        const auto& t = railway.tracks[index];
        const auto at = [&](double m, double side) {
            const auto v = t.at(m).point(side);
            return XZ{v.x,v.z};
        };
        const auto segment = [&](XZ a, XZ b, RailInk ink) {
            if (path.rails.empty() || path.rails.back().lines.size() == 64) path.rails.emplace_back();
            auto& group = path.rails.back();
            group.lines.push_back({a,b,ink});
            for (auto v : {a,b}) {
                group.low.x = std::min(group.low.x,v.x);
                group.low.z = std::min(group.low.z,v.z);
                group.high.x = std::max(group.high.x,v.x);
                group.high.z = std::max(group.high.z,v.z);
            }
        };
        const auto stroke = [&](double start, double end, double side, RailInk ink) {
            auto a = at(start,side);
            const double step = std::max(2.,(end-start)/4096);
            for (double m = start; m < end; m += step) {
                const auto b = at(std::min(m+step,end),side);
                segment(a,b,ink);
                a = b;
            }
        };
        if (!t.suspended) {
            const double spacing = t.sleeper*std::max(1.,std::ceil(t.line.length()/(4096*t.sleeper)));
            for (double m = 0; m < t.line.length(); m += spacing)
                segment(at(m,-t.head()-0.45),at(m,t.head()+0.45),RailInk::sleeper);
        }
        stroke(0,t.line.length(),t.head(),RailInk::head);
        if (!t.suspended) stroke(0,t.line.length(),-t.head(),RailInk::head);
        for (const auto& platform : t.platforms) stroke(platform.from,platform.to,platform.side*platform.distance,RailInk::platform);
        for (const auto& sw : railway.switches) {
            if (sw.continuation) continue;
            if (sw.main == index && !sw.divert) {
                const double b = std::clamp(sw.metre+sw.along*18,0.,t.line.length());
                stroke(std::min(sw.metre,b),std::max(sw.metre,b),0,RailInk::route);
            }
            if (sw.branch == index && sw.divert)
                stroke(sw.from ? 0 : std::max(0.,t.line.length()-18),sw.from ? std::min(18.,t.line.length()) : t.line.length(),0,RailInk::route);
        }
        for (const auto& deck : t.decks) stroke(deck.from,deck.to,0,t.closed ? RailInk::closed : RailInk::open);
    }
}

void cancel(State& st) {
    st.pending.reset();
    st.finished.reset();
    st.drag = {};
    st.draft.reset();
}

void preview(Session& s, Element& map) {
    poll_snap(s,map);
    auto& st = state(s);
    if (st.corner_changed) {
        map.mark_paint_dirty();
        st.corner_changed = false;
    }
    if (st.pending) {
        if (!st.pending->ready.load(std::memory_order_acquire)) return;
        const auto completed = std::move(st.pending);
        if (completed->drawing && (!completed->drawing->surface.empty() || st.drawing->surface.empty())) {
            st.finished = std::move(completed->drawing);
            map.mark_paint_dirty();
        }
        if (completed->serial == st.serial) st.drag.operation = {};
    }
    if (!jobs::started() || !st.drawing || !st.drag.active || st.drag.operation.is_null()) return;
    auto work = std::make_shared<Preview>();
    work->serial = st.serial;
    st.pending = work;
    jobs::JobDesc job;
    job.name = "road-drag";
    job.subsystem = "editor";
    job.background = job.top_level = true;
    job.fn = [work,source = st.drawing,op = st.drag.operation] {
        auto d = std::make_shared<Drawing>();
        d->hand = source->hand;
        d->kinds = source->kinds;
        d->objects = source->objects;
        if (const auto it = d->objects.find(str(op,"on")); it != d->objects.end()) {
            it->second.placed.set("at",field(op,"at"));
            d->network = source->network;
            d->rebuild(source->worker_ground ? source->worker_ground() : source->ground);
            work->drawing = std::move(d);
        } else if (roads::edit(d->hand,op,d->problems,d->kinds,source->surveys)) {
            d->network = roads::reconcile(d->hand,source->surveys,d->problems,d->kinds);
            d->rebuild(source->worker_ground ? source->worker_ground() : source->ground);
            if (!roads::has_errors(d->problems)) work->drawing = std::move(d);
        }
        work->ready.store(true,std::memory_order_release);
    };
    jobs::run(std::move(job));
}

void paint_paths(const State& st, const Element& e, ui::DrawList& out, const Rect& r) {
    const auto& d = st.finished ? *st.finished : *st.drawing;
    const auto screen = [&](XZ p){ return st.map.screen(r,p); };
    const auto fg = token(e,"--fg-strong"), accent = token(e,"--accent"), edge = token(e,"--accent-fg");
    const auto cut = token(e,"--play"), fill = token(e,"--ok"), base = token(e,"--selection");
    if (!st.cut) paint_surface(st,e,out,r);
    std::vector<ui::MeshVertex> vertices;
    for (const auto& [id,path] : d.paths) {
        if (!st.cut && !d.surface.empty() && std::find(d.review.arms.begin(),d.review.arms.end(),id) != d.review.arms.end()) continue;
        const auto lo = screen(path.low), hi = screen(path.high);
        if (hi.x < static_cast<double>(r.x) || hi.z < static_cast<double>(r.y) ||
            lo.x > static_cast<double>(r.x+r.width) || lo.z > static_cast<double>(r.y+r.height)) continue;
        vertices.clear();
        vertices.reserve(path.samples.size()*2);
        XZ last, left, right;
        std::size_t i = 0;
        for (const auto& v : path.samples) {
            const XZ here = screen(v.position), l = screen(offset(v,v.left)), b = screen(offset(v,-v.right));
            const double delta = v.height-path.ground[i];
            auto tint = base;
            if (st.cut && std::abs(delta) > 0.01) {
                tint = delta < 0 ? cut : fill;
                tint.a = base.a;
            }
            for (const XZ p : {l,b}) vertices.push_back({static_cast<float>(p.x),static_cast<float>(p.z),0,0,tint});
            if (i++) {
                line(out,last,here,2,id == st.selected.way ? accent : fg);
                line(out,left,l,1,edge);
                line(out,right,b,1,edge);
            }
            last = here;
            left = l;
            right = b;
        }
        out.mesh(vertices,path.triangles,0);
        const auto visible = [&](XZ a, XZ b) {
            return std::max(a.x,b.x) >= static_cast<double>(r.x) && std::min(a.x,b.x) <= static_cast<double>(r.x+r.width) &&
                   std::max(a.z,b.z) >= static_cast<double>(r.y) && std::min(a.z,b.z) <= static_cast<double>(r.y+r.height);
        };
        for (const auto& group : path.rails) {
            if (!visible(screen(group.low),screen(group.high))) continue;
            for (const auto& stroke : group.lines) {
                if (stroke.ink == RailInk::sleeper && st.map.zoom < 3) continue;
                const auto a = screen(stroke.a), b = screen(stroke.b);
                if (!visible(a,b)) continue;
                switch (stroke.ink) {
                case RailInk::sleeper: line(out,a,b,1,edge); break;
                case RailInk::head: line(out,a,b,1.5f,fg); break;
                case RailInk::route: line(out,a,b,3,fill); break;
                case RailInk::platform: line(out,a,b,4,fill); break;
                case RailInk::open: line(out,a,b,4,edge); break;
                case RailInk::closed: line(out,a,b,4,cut); break;
                }
            }
        }
    }
    for (const auto& route : d.routes) {
        const auto m = route.motion(st.rail_seconds);
        for (std::size_t n = 0; n < route.service.cars; ++n) {
            const auto car = d.railway.car(route,n,m.travel,m.travel);
            line(out,screen({car.front.x,car.front.z}),screen({car.rear.x,car.rear.z}),
                 static_cast<float>(std::max(3.,st.map.zoom*2.7)),n == 0 ? accent : fg);
        }
    }
    for (const auto& node : d.network.nodes) if (str(node,"as") == "roundabout") {
        const auto centre = position(field(node,"at"));
        const double diameter = field(field(node,"set"),"across").as_double();
        XZ last;
        for (int i = 0; i <= 64; ++i) {
            const double a = i*std::numbers::pi/32;
            const double radius = diameter > 0 ? diameter*0.5 : 10;
            const auto p = screen({centre.x+std::cos(a)*radius,centre.z+std::sin(a)*radius});
            if (i) line(out,last,p,2,accent);
            last = p;
        }
    }
}

void outline(const State& st, const Element& e, ui::DrawList& out, const Rect& r) {
    const auto screen = [&](XZ p){ return st.map.screen(r,p); };
    const auto color = token(e,"--accent"), edge = token(e,"--accent-fg");
    const auto segment = [&](XZ a, XZ b, double l, double right) {
        const double len = std::hypot(b.x-a.x,b.z-a.z);
        if (len < 0.001) return;
        const auto side = [&](XZ p, double metres){
            return screen({p.x+(b.z-a.z)*metres/len,p.z-(b.x-a.x)*metres/len});
        };
        line(out,screen(a),screen(b),2,color);
        for (double width : {l,-right}) line(out,side(a,width),side(b,width),1,edge);
    };
    if (st.draft) {
        double half = 0;
        if (const auto* kind = roads::find_kind(st.kind,st.drawing->kinds))
            for (const auto& strip : kind->strips) half += 0.5*strip.width;
        segment(st.draft->at,st.cursor,half,half);
    }
    const auto& drag = st.drag;
    if (!drag.active || drag.pan || st.drawing->foot(drag.handle.id)) return;
    const auto here = st.tool == "lift" || st.tool == "widen" ? drag.handle.at : drag.now;
    for (const auto& way : st.drawing->network.ways) {
        if (way.id != drag.handle.way && !drag.handle.node) continue;
        const auto it = st.drawing->lines.find(way.id);
        if (it == st.drawing->lines.end()) continue;
        for (std::size_t i = 0; i < way.points.size(); ++i) {
            const auto& p = way.points[i];
            if (drag.handle.node ? p.at.x != drag.handle.at.x || p.at.z != drag.handle.at.z :
                drag.handle.id != way.id+"."+p.id) continue;
            const auto m = it->second.metres({p.id,0});
            if (!m) continue;
            auto sample = it->second.at(*m);
            if (st.tool == "widen") (drag.left ? sample.left : sample.right) = drag.change;
            if (i) segment(way.points[i-1].at,here,sample.left,sample.right);
            if (i+1 < way.points.size()) segment(here,way.points[i+1].at,sample.left,sample.right);
        }
    }
    if (st.tool == "lift") line(out,screen(here),screen(drag.now),3,token(e,"--ok"));
}
}  // namespace jage::editor::road_window
