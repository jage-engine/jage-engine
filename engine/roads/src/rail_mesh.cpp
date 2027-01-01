// source: own, manual 60 "Track geometry"
#include "rail_shapes.hpp"
#include "jage/core/profiler.hpp"

namespace jage::roads {
using namespace rail;
namespace {

struct Throat {
    std::size_t other;
    double start, end, frog, gap, blade;
    int along, side;
    bool branch;
    double throw_distance;
    std::size_t index;
};

void throats(const Railway& r, const RailView& view, std::vector<std::vector<Throat>>& regions) {
    for (std::size_t i = 0; i < r.switches.size(); ++i) {
        const auto& sw = r.switches[i];
        const double setting = i < view.blades.size() ? view.blades[i] : sw.blade;
        if (sw.continuation) continue;
        const auto& b = r.tracks[sw.branch];
        const int outward = sw.from ? 1 : -1;
        const double start = sw.from ? 0 : b.line.length();
        regions[sw.main].push_back({sw.branch,sw.metre,sw.through.end,sw.through.frog,sw.gap,
            sw.through.lead,sw.along,sw.side,false,setting,i});
        regions[sw.branch].push_back({sw.main,start,sw.fork.end,sw.fork.frog,sw.gap,
            sw.fork.lead,outward,-sw.side*sw.along*outward,true,1-setting,i});
    }
}

struct Build {
    const Railway& r;
    const RailView& view;
    RailMeshes cells;
    std::vector<std::vector<Throat>> regions;
    std::vector<std::vector<const RailCrossing*>> crossings;

    double distance_to(RailCell key) const {
        const double x = key.x*cell_size, z = key.z*cell_size;
        return dm::hypot(std::clamp(view.eye.x,x,x+cell_size)-view.eye.x,
                         std::clamp(view.eye.z,z,z+cell_size)-view.eye.z);
    }

    RailLevel detail_at(RailCell key) const {
        const auto distance = distance_to(key);
        return distance <= view.full ? RailLevel::full : distance <= view.strip ? RailLevel::strip : RailLevel::ribbon;
    }

    RailChunk* batch(RailPoint point) {
        const auto key = cell(point);
        if ((view.only && key != *view.only) || distance_to(key) > view.far) return nullptr;
        const auto level = detail_at(key);
        if (view.retain && view.retain(key,level)) return nullptr;
        auto& chunk = cells[key];
        chunk.origin = {key.x*cell_size,0,key.z*cell_size};
        chunk.level = level;
        return &chunk;
    }

    const Throat* region(std::size_t i, double m) const {
        for (const auto& t : regions[i]) {
            const double d = (m-t.start)*t.along;
            if (d >= 0 && d < t.end) return &t;
        }
        return nullptr;
    }

    bool deck(std::size_t i, double m) const {
        const auto& decks = r.tracks[i].decks;
        const auto it = std::lower_bound(decks.begin(),decks.end(),m,[](auto d, double v) { return d.to < v; });
        return it != decks.end() && it->from <= m;
    }

    void rails(Painter paint, std::size_t i, double x, double y, RailFrame a, RailFrame b, const Throat* t) const {
        const auto& track = r.tracks[i];
        if (track.suspended) {
            paint.section(a,b,1,1);
            paint.strip(Mat::metal,steel,a,b,-0.18,-0.172,0.18,-0.172);
            paint.strip(Mat::metal,steel,a,b,0.18,-0.172,0.18,-0.56);
            paint.strip(Mat::metal,steel,a,b,0.18,-0.56,-0.18,-0.56);
            paint.strip(Mat::metal,steel,a,b,-0.18,-0.56,-0.18,-0.172);
            return;
        }
        for (int side : {-1,1}) {
            const double h = side*track.head();
            auto p = shifted(a,h), q = shifted(b,h);
            double start = 1, end = 1, toe = 1, heel = 1;
            if (t && side == t->side) {
                const double m = ((x+y)*0.5-t->start)*t->along;
                // A movable frog carries the selected tread across the interruption.
                const bool open = t->throw_distance > 0;
                if (open && std::abs(m-t->frog) < t->gap) continue;
                if (m < t->blade) {
                    const auto tongue = [&](RailFrame& f, double distance, double& foot) {
                        const double u = std::clamp((distance-t->start)*t->along/t->blade,0.,1.);
                        const auto& line = r.tracks[t->other].line;
                        const double separation = line.nearest({f.centre.x,f.centre.z}).distance;
                        const double gap = std::abs(separation-track.head());
                        const double width = std::clamp(gap/0.072,0.008,1.);
                        const double clearance = std::max(0.,0.072*width-gap);
                        const double shift = (1-width)*0.036+clearance+(1-smooth(u))*0.115*t->throw_distance;
                        foot = std::clamp((gap+shift-0.075)/0.075,0.008,1.);
                        f = shifted(f,-side*shift);
                        return width;
                    };
                    start = tongue(p,x,toe);
                    end = tongue(q,y,heel);
                } else if (open && std::abs(m-t->frog) < 3*t->gap) {
                    const auto point = [&](double distance) {
                        return std::clamp((std::abs((distance-t->start)*t->along-t->frog)-t->gap)/(2*t->gap),0.08,1.);
                    };
                    start = point(x);
                    end = point(y);
                    toe = start;
                    heel = end;
                }
            }
            bool cut = false;
            for (const auto* c : crossings[i]) {
                if (!c->diamond) continue;
                const auto centre = (p.centre+q.centre)*0.5;
                const double other = std::abs(dot(centre-c->road.centre,c->road.left));
                if (std::abs(other-r.tracks[r.find(c->other)].head()) < 0.065) cut = true;
            }
            if (!cut) paint.section(p,q,start,end,toe,heel);
        }
    }

    void bed(Painter paint, const RailTrack& track, const RailFrame& a, const RailFrame& b, const Throat* t, double x, double y) const {
        if (track.suspended || (t && t->branch)) return;
        const double shoulder = track.head()+0.69;
        const auto edge = [&](const RailFrame& f, int side) {
            if (!t || side != t->side) return shoulder;
            return shoulder+r.tracks[t->other].line.nearest({f.centre.x,f.centre.z}).distance;
        };
        const double l = edge(a,1), left_end = edge(b,1), right = edge(a,-1), right_end = edge(b,-1);
        paint.bed(a,b,x,y,track.head(),right,l,right_end,left_end,view.eye,track.sleeper);
    }

    void sleepers(std::size_t i, std::span<const double> starts) {
        const auto& track = r.tracks[i];
        for (double start : starts) {
          const double end = std::min(start+32,track.line.length());
          for (double n = std::floor(start/track.sleeper); ; ++n) {
            const double m = (n+0.5)*track.sleeper;
            if (m >= end) break;
            if (m < start) continue;
            const auto f = track.at(m);
            auto* chunk = batch(f.centre);
            if (!chunk || chunk->level != RailLevel::full) continue;
            const auto* t = region(i,m);
            if (t && t->branch) continue;
            const bool touches = std::any_of(regions[i].begin(),regions[i].end(),[&](const Throat& end_region) {
                if (!end_region.branch) return false;
                const double past = (m-end_region.start)*end_region.along-end_region.end;
                if (past < 0 || past > 3) return false;
                const auto& sw = r.switches[end_region.index];
                const auto row = r.tracks[sw.main].at(sw.metre+sw.along*sw.through.end);
                const double skew = std::abs(dot(f.left,row.forward))*(track.gauge+1.18)*0.5;
                return dot(f.centre-row.centre,row.forward)*sw.along < 0.30+skew;
            });
            if (touches) continue;
            const double span = t ? t->side*r.tracks[t->other].line.nearest({f.centre.x,f.centre.z}).distance : 0;
            const double half = (track.gauge+1.165)*0.5;
            double left = half+std::max(0.,span), right = half+std::max(0.,-span);
            for (const auto& region : regions[i]) {
                const auto& sw = r.switches[region.index];
                const double along = (m-sw.metre)*sw.along;
                if (region.branch || sw.opposite <= 0 || along < 0 || along > sw.opposite) continue;
                auto& inner_end = sw.side > 0 ? left : right;
                const double reach = along < sw.through.end ? 2*sw.inner+0.05+sw.outer : sw.inner;
                inner_end = std::min(inner_end,reach);
            }
            const double width = left+right;
            const bool cut = width < half*2-1e-6;
            auto tie = shifted(f,(left-right)*0.5,-0.396);
            const auto variation = dm::sin(m*1829.17);
            if (variation < 0) {
                tie.forward = tie.forward*(-1);
                tie.left = tie.left*(-1);
            }
            Painter paint{*chunk};
            const double distance = length(f.centre-view.eye);
            if (deck(i,m)) {
                paint.box(Mat::concrete,cement,shifted(f,0,-0.289),2*track.board_edge()-0.12,0.214,0.27);
                continue;
            }
            if (distance > 36 && !t && !cut) {
                const auto mat = track.wooden ? Mat::timber : Mat::concrete;
                paint.strip(mat,track.wooden ? 0xff202c3b : 0xff454b50,shifted(tie,0,0,-0.10),
                            shifted(tie,0,0,0.10),-width/2,0.214,width/2,0.214);
                continue;
            }
            if (!track.wooden && (t || cut || std::abs(track.gauge-1.435) > 0.05))
                paint.box(Mat::concrete,0xff484e51,shifted(tie,0,0.107),width,0.214,0.235);
            else chunk->sleepers.push_back({tie,width+variation*0.006,track.wooden});
            if (distance > 21) continue;
            const auto fastening = [&](double x) {
                paint.box(Mat::metal,dark,shifted(f,x,-0.177),0.21,0.01,0.19);
                for (int n : {-1,1}) {
                    paint.box(Mat::metal,dark,shifted(f,x+n*0.087,-0.152),0.075,0.03,0.115);
                    if (distance < 12) {
                        paint.box(Mat::metal,rust,shifted(f,x+n*0.10,-0.13),0.037,0.024,0.037);
                        for (int end : {-1,1})
                            paint.box(Mat::metal,rust,shifted(f,x+n*0.073,-0.133,end*0.041),0.061,0.015,0.017);
                    }
                }
            };
            for (int side : {-1,1}) {
                const double x = side*track.head();
                fastening(x);
                const double branch = x+span;
                if (t && std::abs(std::abs(branch)-track.head()) > 0.26) fastening(branch);
            }
          }
        }
    }

    void fittings(std::size_t i, std::span<const double> starts);
    bool draw(std::size_t i, std::size_t& work, std::span<const double> starts);
};

void Build::fittings(std::size_t i, std::span<const double> starts) {
    const auto& track = r.tracks[i];
    for (bool from : {true,false}) {
        if (!(from ? track.buffer_from : track.buffer_to)) continue;
        const auto f = track.at(from ? 0 : track.line.length());
        if (auto* chunk = batch(f.centre)) Painter{*chunk}.buffer(f,from);
    }
    for (const auto& t : regions[i]) {
        const auto f = track.at(t.start+t.frog*t.along);
        if (auto* chunk = batch(f.centre); chunk && chunk->level != RailLevel::ribbon) {
            Painter paint{*chunk};
            const double x = -t.side*(track.head()-0.15);
            paint.section(shifted(f,x,0,-1.7),shifted(f,x,0,1.7),0.7,0.7);
            const double wing = t.side*(track.head()-0.13);
            paint.section(shifted(f,wing,0,-0.85),shifted(f,wing,0,0.85),0.6,0.6);
        }
    }
    for (const auto& edge : track.platforms) {
        const double h = edge.height-(track.suspended ? 4.1 : 0);
        const double x = edge.side*edge.distance;
        for (double start : starts) {
          const double end = std::min(start+32,edge.to);
          for (double m = edge.from+std::max(0.,std::ceil(start-edge.from)); m < end; m += 1) {
            const auto a = track.at(m), b = track.at(std::min(edge.to,m+1));
            if (auto* chunk = batch(a.centre)) {
                Painter paint{*chunk};
                paint.platform(a,b,x,h,edge.side,m == edge.from,m+1 >= edge.to,
                               length(a.centre-view.eye) < 60 && chunk->level == RailLevel::full);
            }
          }
        }
    }
    if (!track.suspended) sleepers(i,starts);
    if (track.masts) {
        for (double start : starts) {
            const double m = std::ceil(start/45)*45;
            if (m >= start+32 || m >= track.line.length()) continue;
            const auto a = track.at(m);
            if (auto* chunk = batch(a.centre); chunk && chunk->level != RailLevel::ribbon && !deck(i,m)) {
                const auto clear = [&](int side) {
                    const auto foot = a.point(2.85*side);
                    for (const auto& other : r.tracks) {
                        if (&other == &track) continue;
                        const auto near = other.line.nearest({foot.x,foot.z});
                        if (near.distance > std::max(2.1,other.head()+1.1)) continue;
                        const double h = other.line.at(near.metre).height-foot.y;
                        if (h > -5 && h < (other.suspended ? 12 : 7.5)) return false;
                    }
                    return true;
                };
                if (clear(track.masts)) Painter{*chunk}.mast(a,track.masts);
                else if (clear(-track.masts)) Painter{*chunk}.mast(a,-track.masts);
            }
        }
    }
}

bool Build::draw(std::size_t i, std::size_t& work, std::span<const double> starts) {
    const auto& t = r.tracks[i];
    for (double start : starts) {
      const double end = std::min(start+32,t.line.length());
      for (double x = start; x < end;) {
        if (++work > 2000000) return false;
        const auto a = t.at(x);
        auto* chunk = batch(a.centre);
        const auto* fork = region(i,x+0.00001);
        const bool boards = deck(i,x);
        const bool diamond = std::any_of(crossings[i].begin(),crossings[i].end(),[&](const auto* c) {
            return c->diamond && std::abs(c->metre-x) < 5;
        });
        const auto lod = detail_at(cell(a.centre));
        double step = lod == RailLevel::ribbon ? 4 : lod == RailLevel::strip ? 1 : 0.5;
        const double straight = lod == RailLevel::ribbon ? 32 : lod == RailLevel::strip ? 8 : 2;
        if (t.transitions.empty() && t.line.at(x).bend == 0 && t.line.at(x).climb == 0 &&
            length(a.point(0,0,straight)-t.at(x+straight).centre) < 1e-6) step = straight;
        const auto next = std::upper_bound(t.decks.begin(),t.decks.end(),x,[](double v, auto d) { return v < d.from; });
        if (next != t.decks.end()) step = std::min(step,next->from-x);
        if (fork || boards || diamond) step = diamond ? 0.025 : 0.1;
        double y = std::min(x+step,end);
        for (const auto& f : regions[i]) {
            for (double d : {0.,f.blade,f.frog-f.gap,f.frog+f.gap,f.end}) {
                const double cut = f.start+d*f.along;
                if (cut > x+1e-6 && cut < y) y = cut;
            }
        }
        if (end-y < 1e-6) y = end;
        if (chunk) {
            const auto b = t.at(y);
            Painter paint{*chunk};
            if (chunk->level == RailLevel::ribbon && !boards) {
                const double w = t.suspended ? 0.20 : t.head()+0.9;
                if (!fork || !fork->branch) paint.strip(Mat::ballast,gravel,a,b,-w,-0.06,w,-0.06);
            } else {
                bed(paint,t,a,b,fork,x,y);
                if (fork && (chunk->switches.empty() || chunk->switches.back() != fork->index))
                    chunk->switches.push_back(fork->index);
                rails(paint,i,x,y,a,b,fork);
                if (t.masts) paint.beam(Mat::metal,dark,a.point(0,5.45),b.point(0,5.45),0.018,0.018);
            }
        }
        x = y;
      }
    }
    if (!rail::boards(t,[&](RailFrame a, RailFrame b, bool first, bool last) {
        if (++work > 2000000) return false;
        auto* chunk = batch(a.centre);
        if (!chunk) return true;
        Painter paint{*chunk};
        const double h = t.head();
        const auto panel = [&](double l, double u, bool outer) {
            constexpr double depth = -0.182;
            const auto seam = shifted(a,0,0,std::min(0.009,length(b.centre-a.centre)*0.3));
            paint.strip(Mat::concrete,0xff161716,a,seam,l,0,u,0);
            paint.strip(Mat::concrete,0xff45494b,seam,b,l,0,u,0);
            paint.strip(Mat::concrete,0xff242625,a,b,l,depth,l,0);
            paint.strip(Mat::concrete,0xff242625,a,b,u,0,u,depth);
            paint.strip(Mat::concrete,0xff242625,a,b,u,depth,l,depth);
            const auto close = [&](const RailFrame& f) {
                paint.quad(Mat::concrete,0xff292b2e,f.point(l,0),f.point(u,0),f.point(u,depth),f.point(l,depth));
            };
            if (outer) {
                const double rim = l < 0 ? l : u;
                paint.strip(Mat::concrete,0xff1a1b1c,a,b,rim,depth,rim,-0.62);
                const auto support = [&](RailFrame f) {
                    paint.quad(Mat::concrete,0xff242526,f.point(l,depth),f.point(u,depth),f.point(u,-0.62),f.point(l,-0.62));
                };
                if (first) support(a);
                if (last) support(b);
            }
            if (first) close(a);
            if (last) close(b);
        };
        panel(-h+0.10,h-0.10,false);
        for (int sign : {-1,1}) {
            const double inner = sign*(h+0.04), outer = sign*t.board_edge();
            panel(std::min(inner,outer),std::max(inner,outer),true);
            const double lip = sign*(h-0.10), rail_edge = sign*(h-0.036);
            paint.strip(Mat::metal,dark,a,b,std::min(lip,rail_edge),-0.04,std::max(lip,rail_edge),-0.04);
            const double foot = sign*(h+0.036);
            paint.strip(Mat::metal,dark,a,b,std::min(foot,inner),-0.04,std::max(foot,inner),-0.04);
        }
        return true;
    })) return false;
    fittings(i,starts);
    return true;
}
}  // namespace

std::size_t RailChunk::draws() const noexcept {
    std::size_t n = 0;
    for (bool wood : {false,true})
        if (std::any_of(sleepers.begin(),sleepers.end(),[&](const auto& t) { return t.wooden == wood; })) ++n;
    for (const auto& batch : batches) if (!batch.indices.empty()) ++n;
    return n;
}
std::size_t RailChunk::triangles() const noexcept {
    static const auto concrete = rail_sleeper().indices.size()/3;
    static const auto wood = rail_sleeper(true).indices.size()/3;
    std::size_t n = 0;
    for (const auto& tie : sleepers) n += tie.wooden ? wood : concrete;
    for (const auto& batch : batches) n += batch.indices.size()/3;
    return n;
}

std::array<RailSignal,2> rail_signals(const Railway& r, std::size_t index, double closure) {
    std::array<RailSignal,2> signals{};
    if (index >= r.crossings.size()) return signals;
    const auto& c = r.crossings[index];
    for (std::size_t i = 0; i < 2; ++i) {
        const double sign = i == 0 ? 1 : -1;
        auto pivot = shifted(c.road,-sign*(c.half_width+0.26),0,-sign*3.4);
        pivot.forward = pivot.forward*sign;
        pivot.left = pivot.left*sign;
        signals[i] = {index,pivot,1.53*(1-smooth(closure)),closure > 0};
    }
    return signals;
}

RailIndex::RailIndex(const Railway& r) {
    for (std::size_t i = 0; i < r.tracks.size(); ++i) {
        const auto& t = r.tracks[i];
        for (double start = 0; start < t.line.length(); start += 32) {
            const auto p = t.at(start+16).centre;
            // Half a section plus room for the lateral easing at a change of curvature.
            const auto lo = cell({p.x-20,0,p.z-20}), hi = cell({p.x+20,0,p.z+20});
            for (int x = lo.x; x <= hi.x; ++x) for (int z = lo.z; z <= hi.z; ++z)
                sections[{x,z}].emplace_back(i,start);
        }
    }
}

bool rail_meshes(const Railway& r, const RailView& view, RailMeshes& out, Problems& problems) {
    JAGE_PROFILE_ZONE("roads.rail_meshes","roads");
    Build build{r,view,{}, {}, {}};
    build.regions.resize(r.tracks.size());
    build.crossings.resize(r.tracks.size());
    throats(r,view,build.regions);
    auto crossings = r.crossings;
    for (const auto& c : r.crossings) if (c.diamond) {
        const auto& t = r.tracks[c.track];
        crossings.push_back({r.find(c.other),t.id,c.other_metre,c.metre,t.head()+1,t.at(c.metre),true});
    }
    for (const auto& c : crossings) build.crossings[c.track].push_back(&c);
    std::optional<RailIndex> local;
    if (!view.index) local.emplace(r);
    const auto& sections = (view.index ? *view.index : *local).sections;
    std::map<std::size_t,std::vector<double>> active;
    const auto lo = view.only.value_or(cell({view.eye.x-view.far-cell_size,0,view.eye.z-view.far-cell_size}));
    const auto hi = view.only.value_or(cell({view.eye.x+view.far,0,view.eye.z+view.far}));
    for (auto it = sections.lower_bound(lo); it != sections.end() && it->first.x <= hi.x; ++it) {
        const auto key = it->first;
        if (key.z < lo.z || key.z > hi.z || build.distance_to(key) > view.far) continue;
        if (view.retain && view.retain(key,build.detail_at(key))) continue;
        for (const auto& [i,start] : it->second) active[i].push_back(start);
    }
    std::size_t work = 0;
    if (view.visits) *view.visits = 0;
    for (auto& [i,starts] : active) {
        std::sort(starts.begin(),starts.end());
        starts.erase(std::unique(starts.begin(),starts.end()),starts.end());
        if (view.visits) *view.visits += starts.size();
        if (!build.draw(i,work,starts)) {
            problems.push_back({r.tracks[i].id,"rail","Draw a smaller railway district."});
            return false;
        }
    }
    for (std::size_t i = 0; i < r.crossings.size(); ++i) {
        const auto& c = r.crossings[i];
        if (c.diamond) continue;
        const double closure = c.track < view.closures.size() ? view.closures[c.track] : static_cast<double>(r.tracks[c.track].closed);
        for (const auto& signal : rail_signals(r,i,closure)) {
            if (auto* chunk = build.batch(signal.pivot.centre)) {
                chunk->gates.push_back(c.track);
                Painter{*chunk}.barrier(signal,c.half_width*2+0.4);
            }
        }
    }
    out = std::move(build.cells);
    return true;
}

void move_blades(Railway& r, double seconds) noexcept {
    for (auto& sw : r.switches) {
        const double change = std::max(0.,seconds)/0.8;
        sw.blade = std::clamp(sw.blade+(sw.divert ? change : -change),0.,1.);
        if (sw.blade < 1e-12) sw.blade = 0;
        if (sw.blade > 1-1e-12) sw.blade = 1;
    }
}
}  // namespace jage::roads
