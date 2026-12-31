#include "barrier_detail.hpp"

#include "jage/core/saturate.hpp"

namespace jage::roads {
std::string_view barrier_material(BarrierMaterial material) noexcept {
    switch (material) {
        case BarrierMaterial::stone: return "stone";
        case BarrierMaterial::coping: return "coping";
        case BarrierMaterial::timber: return "timber";
        case BarrierMaterial::steel: return "steel";
        case BarrierMaterial::foliage: return "foliage";
        case BarrierMaterial::leaves: return "foliage/foliage.shadergraph.json";
    }
    return {};
}

namespace barrier {
void Builder::face(Material material, BarrierPoint a, BarrierPoint b, BarrierPoint c, BarrierPoint d,
                   double u, double du, double v, std::uint32_t part, double v0) {
    if (!meshes || full) return;
    if (++faces > 1500000) { full = true; return; }
    const auto centre = (a.at+c.at)*0.5;
    const auto cell = [](double x) { return core::saturate_cast<std::int32_t>(std::floor(x/64)); };
    auto& mesh = out.draws[{cell(centre.x),cell(centre.z),material,part}];
    const auto q = b.at-a.at, r = c.at-a.at;
    const double h = b.y-a.y, k = c.y-a.y;
    const double x = h*r.z-q.z*k, y = q.z*r.x-q.x*r.z, z = q.x*k-h*r.x;
    const double n = std::sqrt(x*x+y*y+z*z);
    if (!(n > 1e-14)) { full = true; return; }
    const std::array normal{static_cast<float>(x/n),static_cast<float>(y/n),static_cast<float>(z/n)};
    const auto index = static_cast<std::uint32_t>(mesh.vertices.size());
    const auto add = [&](BarrierPoint p, double s, double t) {
        if (material == Material::stone) t = -p.y/course;
        mesh.vertices.push_back({p,normal,static_cast<float>(s),static_cast<float>(t)});
    };
    add(a,u,v);
    add(b,u,v0);
    add(c,u+du,v0);
    mesh.indices.insert(mesh.indices.end(),{index,index+1,index+2});
    if (d.at.x == c.at.x && d.at.z == c.at.z && d.y == c.y) return;
    add(d,u+du,v);
    mesh.indices.insert(mesh.indices.end(),{index,index+2,index+3});
}

namespace {
using End = BarrierEnd;

void close_end(Builder& mesh, Material material, const End& e, bool start, std::uint32_t part = 0) {
    const auto a = start ? e.right : e.left, b = start ? e.left : e.right;
    mesh.face(material,{a,e.bottom},{a,e.top},{b,e.top},{b,e.bottom},0,length(a-b),e.top-e.bottom,part);
}

void box(Builder& mesh, Material material, End f, End t, std::uint32_t part = 0) {
    const double run = length(t.left-f.left);
    mesh.face(material,{f.left,f.bottom},{f.left,f.top},{t.left,t.top},{t.left,t.bottom},0,run,f.top-f.bottom,part);
    mesh.face(material,{t.right,t.bottom},{t.right,t.top},{f.right,f.top},{f.right,f.bottom},0,run,t.top-t.bottom,part);
    mesh.face(material == Material::stone ? Material::coping : material,{f.left,f.top},{f.right,f.top},{t.right,t.top},{t.left,t.top},0,run,length(f.left-f.right),part);
    mesh.face(material,{f.right,f.bottom},{f.left,f.bottom},{t.left,t.bottom},{t.right,t.bottom},0,run,length(f.left-f.right),part);
    close_end(mesh,material,f,true,part);
    close_end(mesh,material,t,false,part);
}

End narrow(XZ p, XZ half, double bottom, double top) {
    return {p+half,p-half,bottom,top};
}

void upright(Builder& mesh, Material material, XZ c, XZ axis, double along, double across,
             double bottom, double top, std::uint32_t part = 0) {
    const auto end = left(axis)*across;
    box(mesh,material,narrow(c-axis*along,end,bottom,top),narrow(c+axis*along,end,bottom,top),part);
}

End body(const Row& r, double top, const Style& s) {
    const double inset = s.kind == "hedge" ? 0.12 : 0;
    return {mix(r.a,r.b,inset),mix(r.b,r.a,inset),r.foot-s.depth*0.8,top};
}

double joint(const End& end, const Style& s) {
    return end.top-std::min(s.cap,(end.top-end.bottom)*0.45);
}

// A step leaves only its exposed riser. Split the taller panel at the other panel's courses.
struct Levels {
    std::array<double,5> y{};
    std::size_t count = 0;

    Levels(End end, double neighbour, const Style& s) {
        y[count++] = end.bottom;
        if (s.kind == "wall") y[count++] = joint(end,s);
        y[count++] = end.top;
        if (neighbour < end.top && neighbour > end.bottom) {
            end.top = neighbour;
            if (s.kind == "wall") y[count++] = joint(end,s);
            y[count++] = neighbour;
        }
        std::sort(y.begin(),y.begin()+static_cast<std::ptrdiff_t>(count));
        count = static_cast<std::size_t>(std::unique(y.begin(),y.begin()+static_cast<std::ptrdiff_t>(count),
            [](double a, double b) { return std::abs(a-b) < 1e-8; })-y.begin());
    }
};

void crown(Builder& mesh, const Panel& p, double previous, double next, double drop) {
    constexpr std::array offsets{0.12,0.154,0.24,0.38,0.62,0.76,0.846,0.88};
    constexpr std::array rise{0.0,0.4,0.73,0.85,0.85,0.73,0.4,0.0};
    const auto at = [&](const Row& row, double h, std::size_t i) {
        return BarrierPoint{mix(row.a,row.b,offsets[i]),h-drop+drop*rise[i]};
    };
    constexpr auto m = Material::foliage;
    for (std::size_t i = 1; i < offsets.size(); ++i)
        mesh.face(m,at(p.a,p.top_a,i-1),at(p.a,p.top_a,i),at(p.b,p.top_b,i),at(p.b,p.top_b,i-1));
    const auto seal = [&](const Row& row, double top, double other, bool start, bool end) {
        const auto quad = [&](BarrierPoint a, BarrierPoint b, BarrierPoint c, BarrierPoint d) {
            if (start) mesh.face(m,a,b,c,d);
            else mesh.face(m,d,c,b,a);
        };
        if (end) {
            for (std::size_t i = 0; i < 3; ++i)
                quad(at(row,top,7-i),at(row,top,6-i),at(row,top,i+1),at(row,top,i));
        } else if (top > other+1e-8) {
            for (std::size_t i = 1; i < offsets.size(); ++i)
                quad(at(row,other,i),at(row,top,i),at(row,top,i-1),at(row,other,i-1));
        }
    };
    seal(p.a,p.top_a,previous,true,p.start);
    seal(p.b,p.top_b,next,false,p.end);
}

void skin(Builder& mesh, const Style& s, const Panel& p, double previous, double next) {
    const bool wall = s.kind == "wall";
    const Material base = wall ? Material::stone : Material::foliage;
    const Material top = wall ? Material::coping : base;
    const double drop = wall ? 0 : std::min(s.height*0.24,s.width*0.35);
    const End f = body(p.a,p.top_a-drop,s), t = body(p.b,p.top_b-drop,s);
    if (!wall) {
        crown(mesh,p,previous,next,drop);
        if (!p.start) previous -= drop;
        if (!p.end) next -= drop;
    }
    const Levels a(f,previous,s), b(t,next,s);
    const auto cap = [&](End end, const Levels& levels, double below, bool start) {
        const double seam = joint(end,s);
        for (std::size_t i = 1; i < levels.count; ++i) {
            if (levels.y[i] <= below+1e-8) continue;
            end.bottom = levels.y[i-1];
            end.top = levels.y[i];
            close_end(mesh,wall && end.bottom >= seam-1e-8 ? top : base,end,start);
        }
    };
    if (wall || p.start) cap(f,a,previous,true);
    if (wall || p.end) cap(t,b,next,false);
    const double run = p.b.m-p.a.m;
    const auto side = [&](XZ x, XZ z, const Levels& l, const Levels& r, double u, double sign) {
        std::size_t i = 0, j = 0;
        while (i+1 < l.count || j+1 < r.count) {
            const bool last_l = i+2 >= l.count, last_r = j+2 >= r.count;
            const auto m = wall && last_l && last_r ? top : base;
            if (l.count-i > r.count-j) {
                mesh.face(m,{x,l.y[i]},{x,l.y[i+1]},{z,r.y[j]},{z,r.y[j]},u,sign*run,(l.y[i+1]-l.y[i])/s.course);
                ++i;
            } else if (l.count-i < r.count-j) {
                mesh.face(m,{z,r.y[j+1]},{z,r.y[j]},{x,l.y[i]},{x,l.y[i]},u+sign*run,-sign*run,(r.y[j+1]-r.y[j])/s.course);
                ++j;
            } else {
                mesh.face(m,{x,l.y[i]},{x,l.y[i+1]},{z,r.y[j+1]},{z,r.y[j]},u,sign*run,(l.y[i+1]-l.y[i])/s.course);
                ++i;
                ++j;
            }
        }
    };
    side(f.left,t.left,a,b,p.a.m,1);
    side(t.right,f.right,b,a,p.b.m,-1);
    if (wall) mesh.face(top,{f.left,f.top},{f.right,f.top},{t.right,t.top},{t.left,t.top},p.a.m,run,length(f.left-f.right));
    mesh.face(base,{f.right,f.bottom},{f.left,f.bottom},{t.left,t.bottom},{t.right,t.bottom},p.a.m,run,length(f.left-f.right));
}

void leaves(Builder& mesh, const Panel& p) {
    // Broadleaf clusters in the tree atlas. The stem is at the bottom of the cell.
    struct Cell { double u, v, right, bottom; };
    constexpr Cell cells[] = {{0.07812,0,0.39209,0.5},{0.5708,0,0.91211,0.5},
                              {0.03418,0.50391,0.2085,0.75},{0.27393,0.51611,0.46143,0.75},
                              {0.02246,0.76172,0.22656,1},{0.26074,0.75391,0.47119,1}};
    const auto seed = [](double x) {
        return static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(std::round(x*1000)));
    };
    std::uint32_t state = seed(p.a.centre().x)*0x9e3779b9u+seed(p.a.centre().z)*0x85ebca6bu+seed(p.a.m);
    const auto next_unit = [&]() {
        state = state*1664525u+1013904223u;
        return static_cast<double>(state >> 8)/16777216;
    };
    const double run = p.b.m-p.a.m;
    const double height = std::min(3.0,std::min(p.top_a-p.a.foot,p.top_b-p.b.foot));
    const int count = core::saturate_cast<int>(std::ceil(run*(8+20*height)));
    for (int i = 0; i < count; ++i) {
        const bool crest = i%5 == 0, back = i%2 == 0;
        const bool large = next_unit() < 0.57;
        const auto& cell = cells[large ? state%2 : 2+state%4];
        const double size = (large ? 0.55 : 0.31)*(0.85+0.3*next_unit());
        const double half = std::min(run*0.26,size*0.41);
        const double centre = half+next_unit()*(run-2*half);
        const double lean = (next_unit()-0.5)*half*1.6;
        const double tilt = (next_unit()-0.5)*0.27;
        const double level = crest ? 1 : 0.14+next_unit()*0.84;
        const double tip = next_unit()*0.075, angle = 0.02+next_unit()*0.09;
        const double crown_at = 0.12+next_unit()*0.76;
        const auto point = [&](double across, bool high) {
            const double h = high ? 1 : 0;
            const double t = (centre+across*half+lean*(h-0.5))/(run+std::abs(lean))+0.5*std::abs(lean)/(run+std::abs(lean));
            const Row row = between(p.a,p.b,t);
            const double top = mix(p.top_a,p.top_b,t);
            const double distance = high ? tip+angle*(across+1)*0.24 : 0.19+angle*(1+across);
            const double offset = crest ? std::clamp(crown_at+0.18*(h-0.5)+across*tilt,0.06,0.94) :
                                          back ? 1-distance : distance;
            const double y = crest ? top+tip-0.04+across*tilt*0.36-size*(1-h)*0.62 :
                mix(row.foot,top,level)+size*(across*tilt-(1-h));
            return BarrierPoint{mix(row.a,row.b,offset),std::clamp(y,row.foot,top)};
        };
        const double sign = back ? -1 : 1;
        mesh.face(Material::leaves,point(-sign,false),point(-sign,true),point(sign,true),point(sign,false),
                  cell.u,cell.right-cell.u,cell.bottom,0,cell.v);
    }
}

XZ rail_centre(const Row& r, const Style& s) {
    if (s.upper.empty()) return r.centre();
    const double t = std::min(0.5,0.12/length(r.a-r.b));
    return s.side == 1 ? mix(r.b,r.a,t) : mix(r.a,r.b,t);
}

void rails(Builder& mesh, const Style& s, const Panel& p, XZ a, XZ b, double ta, double tb) {
    const bool fence = s.kind == "fence" || p.gate;
    const bool guard = s.kind == "guard-rail" && !p.gate;
    const auto material = fence && !s.wire ? Material::timber : Material::steel;
    const auto axis = unit(b-a), side = left(axis);
    const double len = length(b-a);
    const double trim = std::min(p.gate ? 0.045 : 0.012,len*0.15);
    const auto beam = [&](double down, double height, double radius, double offset) {
        const auto half = side*radius;
        auto start = narrow(a+axis*trim+side*offset,half,ta-down-height,ta-down);
        auto end = narrow(b-axis*trim+side*offset,half,tb-down-height,tb-down);
        box(mesh,s.wire ? Material::steel : material,start,end,p.gate);
    };
    if (guard) {
        // A folded sheet with a continuous back and a single return at each end.
        constexpr std::array offsets{0.029,0.069,0.029,0.069,0.029};
        const auto corner = [&](std::size_t row, bool far, bool front) {
            const XZ root = far ? b-axis*trim : a+axis*trim;
            const double shift = offsets[row]+(front ? 0.006 : -0.006);
            return BarrierPoint{root+side*shift,(far ? tb : ta)-0.03-0.0675*static_cast<double>(row)};
        };
        constexpr Material steel = Material::steel;
        mesh.face(steel,corner(0,false,true),corner(0,false,false),corner(0,true,false),corner(0,true,true));
        for (std::size_t i = 1; i < offsets.size(); ++i) {
            const auto f = corner(i,false,true), g = corner(i,false,false);
            const auto h = corner(i,true,true), k = corner(i,true,false);
            const auto up = i-1;
            mesh.face(steel,f,corner(up,false,true),corner(up,true,true),h);
            mesh.face(steel,k,corner(up,true,false),corner(up,false,false),g);
            mesh.face(steel,g,corner(up,false,false),corner(up,false,true),f);
            mesh.face(steel,h,corner(up,true,true),corner(up,true,false),k);
            if (i+1 == offsets.size()) mesh.face(steel,g,f,h,k);
        }
    } else if (s.wire && fence) {
        for (int i = 0; i < 4; ++i) beam(0.05+i*0.21,0.009,0.0045,0.018);
    } else {
        beam(fence ? 0.14 : 0.008,0.06,0.023,0);
        const double available = std::min(ta-p.a.foot,tb-p.b.foot);
        const double below = p.rail ? std::min(ta-p.top_a,tb-p.top_b) : available;
        beam(std::min(0.72,below*0.65),0.042,0.018,0);
    }
    const auto bar = [&](double t, double w, bool stile) {
        const double y = mix(ta,tb,t);
        const double base = mix(p.a.foot,p.b.foot,t);
        const double bottom = stile ? base+0.045 : base+0.07;
        upright(mesh,material,mix(a,b,t),axis,w,stile ? 0.031 : 0.014,bottom,y-(stile ? 0.01 : 0.035),p.gate);
    };
    if (p.gate) {
        const double t = std::min(0.26,(trim+0.018)/len);
        const double w = std::min(0.022,len*0.08);
        bar(t,w,true);
        bar(1-t,w,true);
    }
    if (fence && (p.gate || s.pickets)) {
        const int n = core::saturate_cast<int>(std::floor((len-0.09)/0.14));
        for (int i = 1; i <= n; ++i) bar(static_cast<double>(i)/(n+1),0.036,false);
    }
}
}  // namespace

void Builder::draw(const Style& s, std::span<const Panel> panels) {
    course = s.course;
    const bool wall = s.kind == "wall", hedge = s.kind == "hedge";
    const auto rail_top = [&](const Row& row) { return row.walk+s.rail_height; };
    for (std::size_t i = 0; i < panels.size() && !full; ++i) {
        const auto& p = panels[i];
        const auto& before = panels[(i+panels.size()-1)%panels.size()];
        const auto& after = panels[(i+1)%panels.size()];
        const auto axis = unit(p.b.centre()-p.a.centre());
        const double len = length(p.b.centre()-p.a.centre());
        const bool solid = (wall || hedge) && !p.gate;
        const auto end = [&](const Row& row, double top) {
            if (p.gate) return narrow(row.centre(),left(axis)*0.03,row.foot+0.045,top);
            return End{row.a,row.b,row.foot-s.depth*0.8,top};
        };
        out.spans.push_back({end(p.a,p.top_a),end(p.b,p.top_b),p.gate,p.gate ? std::uint8_t{1} : s.mask()});
        if (solid && meshes) {
            skin(*this,s,p,p.start ? p.a.foot-s.depth : before.top_b,p.end ? p.b.foot-s.depth : after.top_a);
            if (hedge) leaves(*this,p);
        }
        const auto post = [&](const Row& r, double top, bool last, bool terminal) {
            const auto& neighbour = last ? after : before;
            const bool joint = !terminal && !last;
            const double crown = joint ? std::max(top,neighbour.top_b) : top;
            const double radius = std::min({len*0.17,s.width*0.42,0.05});
            if (solid && ((wall && (terminal || r.joint || s.piers || (joint && crown != std::min(top,neighbour.top_b)))) ||
                          (hedge && terminal))) {
                const double across = wall && s.upper.empty() ? length(r.a-r.b)*0.5+0.024 : 0.07;
                const auto pier_axis = left(unit(r.b-r.a));
                const double h = crown+(wall ? 0.035 : 0.025);
                out.posts.push_back({r.centre(),r.foot-s.depth,r.foot,h});
                if (meshes) upright(*this,wall ? Material::stone : Material::timber,r.centre(),pier_axis,
                                    std::min(0.14,len*0.19),across,r.foot-s.depth,h);
            }
            if (!solid || p.rail) {
                const auto at = p.rail ? rail_centre(r,s) : r.centre();
                const double h = p.rail ? rail_top(r) : crown;
                const double seat = p.rail ? crown : r.foot;
                const double base = p.rail ? seat-std::min(s.depth,0.06) : seat-s.depth;
                out.posts.push_back({at,base,seat,h});
                if (meshes) upright(*this,s.kind == "fence" && !s.wire ? Material::timber : Material::steel,
                                    at,axis,radius,radius,base,h);
            }
        };
        if (!p.gate) {
            post(p.a,p.top_a,false,p.start);
            if (p.end || (p.rail && !after.rail)) post(p.b,p.top_b,true,p.end);
        } else {
            if (p.start && (before.gate || length(before.b.centre()-p.a.centre()) > 1e-6))
                post(p.a,p.top_a,false,true);
            if (p.end && (after.gate || length(after.a.centre()-p.b.centre()) > 1e-6))
                post(p.b,p.top_b,true,true);
        }
        if (!solid || p.rail) {
            const XZ a = p.rail ? rail_centre(p.a,s) : p.a.centre();
            const XZ b = p.rail ? rail_centre(p.b,s) : p.b.centre();
            const double ta = p.rail ? rail_top(p.a) : p.top_a, tb = p.rail ? rail_top(p.b) : p.top_b;
            if (p.rail && s.figures) {
                const auto half = left(unit(b-a))*0.05;
                out.spans.push_back({narrow(a,half,p.top_a,ta),narrow(b,half,p.top_b,tb),0,1});
            }
            if (meshes) rails(*this,s,p,a,b,ta,tb);
        }
    }
}

}  // namespace barrier
}  // namespace jage::roads
