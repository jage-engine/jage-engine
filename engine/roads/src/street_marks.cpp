#include "street_work.hpp"
#include <numbers>
#include <limits>

JAGE_FP_STRICT_BEGIN
namespace jage::roads::street {

double noise(XZ p, double seed) {
    const auto cell = [](double x) { return static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(std::floor(x))); };
    std::uint32_t h = cell(p.x)*0x9e3779b9u ^ cell(p.z)*0x85ebca6bu ^ cell(seed);
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    return static_cast<double>(h ^ (h >> 16))/4294967296.0;
}
void Work::mark(Detail detail, std::vector<XZ> loop, std::size_t inlet) {
    if (masks.size() >= 250000) full = true;
    if (full || loop.size() < 3) return;
    XZ lo = loop[0], hi = lo;
    for (const XZ p : loop) {
        lo.x = std::min(lo.x,p.x);
        lo.z = std::min(lo.z,p.z);
        hi.x = std::max(hi.x,p.x);
        hi.z = std::max(hi.z,p.z);
    }
    const double sign = dot(left(loop[1]-loop[0]),loop[2]-loop[0]);
    if (std::abs(sign) < 1e-10) return;
    if (sign < 0) std::reverse(loop.begin(),loop.end());
    cells(loop,0,[&](Cell& c) { c.masks.push_back(masks.size()); });
    masks.push_back({detail,std::move(loop),lo,hi,inlet});
}
void Work::box(Detail detail, XZ centre, XZ dir, double width, double size, std::size_t inlet) {
    const XZ d = dir*(size*0.5), w = left(dir)*(width*0.5);
    mark(detail,{centre-d-w,centre+d-w,centre+d+w,centre-d+w},inlet);
}

namespace {
bool clear(const Work& w, XZ p, double r) {
    for (const auto& c : w.area.crossings) if (cross_distance(c,p) < r+c.run) return false;
    for (const auto& t : w.area.things)
        if (length(t.at-p) < r+t.clear+std::max(t.radius,length({t.box_across,t.box_along})*0.5)) return false;
    for (const auto& inlet : w.out.inlets) if (length(inlet.at-p) < r+inlet.width) return false;
    return true;
}
void grate(Work& w, const Edge& edge, double m) {
    const XZ d = unit(edge.b-edge.a), at = edge.a+d*m;
    const auto pos = w.nearest(at);
    const auto& arm = w.area.arms[pos.arm];
    const auto s = w.plans[pos.arm].at(pos.m);
    const double size = std::min(s.drain,s.gutter*0.9);
    const XZ centre = at+left(d)*(s.gutter*0.5);
    if (!clear(w,centre,size) || std::abs(w.kerb(centre).d-s.gutter*0.5) > 0.002) return;
    for (const double by : {-size*0.5,0.0,size*0.5}) {
        const auto spot = w.kerb(at+d*by);
        if (spot.h < arm.kerb-0.001 || spot.d > 0.01) return;
    }
    for (const auto& k : arm.kerbs)
        if (k.left == (pos.side > 0) && pos.m+size >= k.from-k.run && pos.m-size <= k.to+k.run) return;
    w.box(Detail::grate,centre,d,size,size,w.out.inlets.size());
    w.out.inlets.push_back({centre,std::numeric_limits<double>::quiet_NaN(),size,false});
}

// Intersect the actual carriageway with a transverse line. An open side belongs to the junction.
struct Row {
    XZ p, dir;
    double right, left, inner_right = 0, inner_left = 0;
    bool open = false;
    [[nodiscard]] XZ at(double side) const { return p+street::left(dir)*side; }
};
Row row(const Work& w, const ArmPoint& p, const StreetStyle& s) {
    Row r{p.at,unit(p.direction),-p.right,p.left};
    const double reach = std::max(p.left,p.right)+s.gutter;
    std::vector<double> hits;
    const int steps = core::saturate_cast<int>(std::ceil(reach/3));
    for (int j = -steps; j <= steps; ++j) {
        for (const auto index : w.cell(r.at(3.0*j)).edges) {
            const auto& e = w.edges[index];
            const double a = dot(e.a-p.at,r.dir), b = dot(e.b-p.at,r.dir);
            if ((a < 0) == (b < 0)) continue;
            const double x = dot(e.a+(e.b-e.a)*(a/(a-b))-p.at,left(r.dir));
            if (std::abs(x) <= reach) hits.push_back(x);
        }
    }
    std::sort(hits.begin(),hits.end());
    hits.erase(std::unique(hits.begin(),hits.end()),hits.end());
    if (hits.size() < 2) { r.open = true; return r; }
    r.right = hits.front();
    r.left = hits.back();
    if (hits.size() >= 4) r.inner_right = hits[1], r.inner_left = hits[hits.size()-2];
    else r.inner_right = r.inner_left = (r.right+r.left)*0.5;
    r.open = r.right < -p.right-0.003 || r.left > p.left+0.003 ||
             r.left-r.right <= 2*s.gutter || r.left < 0 || r.right > 0;
    return r;
}

void wait(Work& w, const Row& r, bool forward, const StreetStyle& s) {
    const XZ dir = r.dir*(forward ? 1 : -1);
    const double outer = forward ? r.right+s.gutter : r.left-s.gutter;
    const double inner = forward ? r.inner_right : r.inner_left;
    const double width = std::abs(outer-inner)-s.line;
    if (width <= s.line) return;
    const XZ at = r.at((outer+inner)*0.5);
    w.box(Detail::wait,at-dir*(s.wait*0.5),dir,width,s.wait);
    const XZ tip = at-dir*(s.wait+s.arrow*0.6);
    const XZ neck = tip-dir*(s.arrow*0.4), wing = left(dir)*std::min(width*0.3,s.arrow*0.2);
    w.mark(Detail::arrow,{tip,neck+wing,neck-wing});
    w.box(Detail::arrow,neck-dir*(s.arrow*0.3),dir,s.line*2,s.arrow*0.6);
    if (s.age > 0) w.box(Detail::stop,at-dir*(s.wait+s.arrow*0.3),dir,width*0.7,s.arrow*0.6);
}

void lane_marks(Work& w, const Arm& arm, const Plan& plan) {
    std::vector<Row> rows;
    for (const auto& p : arm.points) rows.push_back(row(w,p,plan.at(p.metre)));
    if (arm.ring && !rows.empty()) rows.push_back(rows.front());
    for (std::size_t j = 1; j < rows.size() && !w.full; ++j) {
        const auto& a = rows[j-1];
        const auto& b = rows[j];
        if (a.open || b.open) continue;
        const auto& from = arm.points[j-1];
        const double start = from.metre;
        const double end = j < arm.points.size() ? arm.points[j].metre : start+length(arm.points.front().at-from.at);
        const auto s = plan.at((start+end)*0.5);
        if (j > 1 && rows[j-2].open && plan.waits_start) wait(w,a,false,s);
        if (j+1 < rows.size() && rows[j+1].open && plan.waits_end) wait(w,b,true,s);
        const auto band = [&](Detail detail, double x, double y, double width, double lo, double hi) {
            if (hi <= lo) return;
            const double l = (lo-start)/(end-start), h = (hi-start)/(end-start);
            const auto point = [&](double by,double f) { return a.at(x+by)*(1-f)+b.at(y+by)*f; };
            w.mark(detail,{point(-width*0.5,l),point(-width*0.5,h),point(width*0.5,h),point(width*0.5,l)});
        };
        const double margin = s.gutter+s.line;
        band(Detail::edge,a.right+margin,b.right+margin,s.line,start,end);
        band(Detail::edge,a.left-margin,b.left-margin,s.line,start,end);
        const auto offset = [&](const Row& r,double x) {
            return x > 0 ? r.inner_left+(r.left-r.inner_left)*x/std::max(plan.half_width > 0 ? plan.half_width : arm.points.front().left,0.01) :
                           r.inner_right+(r.inner_right-r.right)*x/std::max(plan.half_width > 0 ? plan.half_width : arm.points.front().right,0.01);
        };
        for (std::size_t k = 0; k < plan.lanes.size(); ++k) {
            const auto& lane = plan.lanes[k];
            const double middle = (lane.left+lane.right)*0.5;
            if (k && a.inner_left == a.inner_right && b.inner_left == b.inner_right) {
                const double period = s.dash+s.space;
                for (double m = std::floor(start/period)*period; m < end; m += period)
                    band(Detail::centre,offset(a,lane.left),offset(b,lane.left),s.line,
                         std::max(start,m),std::min(end,m+s.dash));
            }
            if (s.age <= 0 || w.level == StreetLevel::strip) continue;
            for (double by : {-s.gauge*0.5,s.gauge*0.5})
                band(Detail::track,offset(a,middle)+by,offset(b,middle)+by,s.tyre,start,end);
        }
        if (s.age <= 0 || w.level == StreetLevel::strip) continue;
        const XZ centre = (a.p+b.p)*0.5;
        const double pick = noise(centre,s.seed);
        if (pick < s.age*(end-start)/s.patch_every)
            w.box(Detail::patch,centre+left(a.dir)*((noise(centre,s.seed+1)-0.5)*(a.left-a.right)*0.7),
                  unit(a.dir+left(a.dir)*(pick-0.5)),s.patch_width*(1+pick),s.patch_length*(1+pick));
        if (noise(centre,s.seed+2) < s.age*(end-start)/s.crack_every) {
            XZ p = a.at(pick < 0.5 ? a.left-margin*1.6 : a.right+margin*1.6);
            for (int i = 0; i < 4; ++i) {
                const XZ d = (a.dir+left(a.dir)*(noise(centre,s.seed+3+i)-0.5))*(s.crack_length/4);
                w.box(Detail::crack,p+d*0.5,unit(d),s.seam*2,length(d)+s.seam);
                p = p+d;
            }
        }
    }
}
ArmPoint sample(const Arm& arm, double m) {
    auto it = std::lower_bound(arm.points.begin(),arm.points.end(),m,[](const ArmPoint& a,double x) { return a.metre < x; });
    if (it == arm.points.begin()) return *it;
    if (it == arm.points.end()) return arm.points.back();
    const auto& a = *(it-1);
    const double t = (m-a.metre)/(it->metre-a.metre);
    return {m,a.at+(it->at-a.at)*t,unit(a.direction*(1-t)+it->direction*t),a.left+(it->left-a.left)*t,a.right+(it->right-a.right)*t};
}
void bay_marks(Work& w, const Bay& bay) {
    const auto& arm = w.area.arms[bay.arm];
    const auto& plan = w.plans[bay.arm];
    const auto& strip = arm.strips[bay.strip];
    const auto s = plan.at((bay.from+bay.to)*0.5);
    const bool bus = std::find(plan.bus.begin(),plan.bus.end(),bay.strip) != plan.bus.end();
    const bool parking = strip.strip == StripType::parking;
    const double edge = std::abs(strip.right) < std::abs(strip.left) ? strip.right : strip.left;
    const double sign = edge == strip.right ? 1 : -1;
    const double span = bay.to-bay.from;
    const auto offset = [](const ArmPoint& p, double side) { return p.at+left(p.direction)*side; };
    if (parking || bus || strip.strip == StripType::cycle) {
        const double width = parking ? s.border : s.line;
        for (double m = bay.from; m < bay.to; m += 1) {
            const auto a = sample(arm,m), b = sample(arm,std::min(m+1,bay.to));
            if (row(w,a,s).open || row(w,b,s).open) continue;
            const double inner = edge+width*sign;
            w.mark(parking ? Detail::border : bus ? Detail::bus : Detail::bicycle,
                   {offset(a,edge),offset(b,edge),offset(b,inner),offset(a,inner)});
        }
    }
    if ((!parking && !bus) || span < s.bay) return;
    const int count = bus ? 1 : static_cast<int>(span/s.bay);
    const double width = strip.left-strip.right-s.border*2;
    if (width <= 0) return;
    for (int i = 0; i <= count; ++i) {
        const auto p = sample(arm,bay.from+s.line*0.5+(span-s.line)*i/count);
        if (row(w,p,s).open) continue;
        w.box(bus ? Detail::bus : Detail::bay,offset(p,(strip.left+strip.right)*0.5),p.direction,width,s.line);
    }
}
}  // namespace

void Work::furnish() {
    double next = 0;
    for (std::size_t i = 0; i < edges.size(); ++i) {
        const auto& e = edges[i];
        const auto pos = nearest(e.a);
        const auto s = plans[pos.arm].at(pos.m);
        if (e.metre == 0) next = s.every*0.5;
        if (i && e.metre > 0 && e.low_a < edges[i-1].low_a && e.low_a <= e.low_b) grate(*this,e,0);
        const auto size = length(e.b-e.a);
        while (next < e.metre+size) {
            grate(*this,e,next-e.metre);
            next += s.every;
        }
    }
    for (std::size_t i = 0; i < area.arms.size(); ++i) {
        const auto& arm = area.arms[i];
        for (double m = arm.points.front().metre+plans[i].style.cover_every*0.5; m < arm.points.back().metre;) {
            const auto p = sample(arm,m);
            const auto s = plans[i].at(m);
            m += s.cover_every;
            if (row(*this,p,s).open || kerb(p.at).d < s.cover || !clear(*this,p.at,s.cover)) continue;
            std::vector<XZ> ring;
            for (int k = 0; k < 16; ++k) {
                XZ d;
                dm::sincos(k*std::numbers::pi/8,d.x,d.z);
                ring.push_back(p.at+d*(s.cover*0.5));
            }
            mark(Detail::cover,std::move(ring),out.inlets.size());
            out.inlets.push_back({p.at,std::numeric_limits<double>::quiet_NaN(),s.cover,true});
        }
    }
}
void Work::markings() {
    for (const auto& c : area.crossings) {
        if (c.line.size() < 2) continue;
        const auto pos = nearest((c.line.front()+c.line.back())*0.5);
        const auto s = plans[pos.arm].at(pos.m);
        double start = 0;
        for (std::size_t j = 1; j < c.line.size(); ++j) {
            const XZ a = c.line[j-1], d = c.line[j]-a, dir = unit(d);
            if (length(d) > 4000) { full = true; return; }
            box(Detail::plain,a+d*0.5,dir,c.width,length(d));
            const double end = start+length(d), period = 2*s.stripe;
            for (double m = std::floor(start/period)*period; m < end; m += period) {
                const double lo = std::max(start,m), hi = std::min(end,m+s.stripe);
                if (hi > lo) box(Detail::zebra,a+dir*((lo+hi)*0.5-start),dir,c.width,hi-lo);
            }
            start = end;
        }
    }
    for (const auto& bay : base.bays) bay_marks(*this,bay);
    for (std::size_t i = 0; i < area.arms.size(); ++i) lane_marks(*this,area.arms[i],plans[i]);
}
}  // namespace jage::roads::street
JAGE_FP_STRICT_END
