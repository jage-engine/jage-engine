#include "street_work.hpp"
#include <tuple>

JAGE_FP_STRICT_BEGIN
namespace jage::roads::street {
namespace {
struct Point3 {
    XZ p;
    double y, edge, along, bevel, stair, lip, depth, radius, gutter;
};
using Face = std::vector<Point3>;

Point3 mix(Point3 a, Point3 b, double t) {
    return {a.p+(b.p-a.p)*t,a.y+(b.y-a.y)*t,a.edge+(b.edge-a.edge)*t,
            a.along+(b.along-a.along)*t,a.bevel+(b.bevel-a.bevel)*t,a.stair+(b.stair-a.stair)*t,
            a.lip+(b.lip-a.lip)*t,a.depth+(b.depth-a.depth)*t,a.radius+(b.radius-a.radius)*t,
            a.gutter+(b.gutter-a.gutter)*t};
}

// Both children use the same intersection, including height and the coordinates of the profile.
template<class F> Face split(Face& inside, F side) {
    Face keep, rest;
    bool negative = false;
    if (inside.empty()) return rest;
    Point3 a = inside.back();
    double sa = side(a);
    for (const auto& b : inside) {
        const double sb = side(b);
        if ((sa < 0 && sb > 0) || (sa > 0 && sb < 0)) {
            const Point3 p = mix(a,b,sa/(sa-sb));
            rest.push_back(p);
            keep.push_back(p);
        }
        negative = negative || sb < 0;
        if (sb <= 0) rest.push_back(b);
        if (sb >= 0) keep.push_back(b);
        a = b;
        sa = sb;
    }
    if (!negative) return {};
    inside = std::move(keep);
    return rest;
}

bool outside(const Face& face, const Mask& mask) {
    for (std::size_t j = 0; j < mask.loop.size(); ++j) {
        const XZ a = mask.loop[j], n = left(mask.loop[(j+1)%mask.loop.size()]-a);
        if (std::none_of(face.begin(),face.end(),[&](const Point3& p) { return dot(n,p.p-a) > 0; })) return true;
    }
    for (std::size_t j = 0; j < face.size(); ++j) {
        const XZ a = face[j].p, n = left(face[(j+1)%face.size()].p-a);
        if (std::none_of(mask.loop.begin(),mask.loop.end(),[&](XZ p) { return dot(n,p-a) > 0; })) return true;
    }
    return false;
}
bool paint(Detail d) { return d >= Detail::centre && d <= Detail::bus; }
bool allowed(Detail d, StripType source) {
    if (source == StripType::passage) return false;
    if (d == Detail::grate || d == Detail::cover || d == Detail::zebra || d == Detail::plain) return true;
    if (d == Detail::bay || d == Detail::border) return source == StripType::parking;
    if (d == Detail::bus) return source == StripType::lane;
    if (d == Detail::bicycle) return source == StripType::cycle;
    return source == StripType::road || source == StripType::lane;
}
Material surface(StripType s) {
    if (s == StripType::cycle) return Material::cycle;
    if (s == StripType::parking) return Material::parking;
    if (s == StripType::passage || s == StripType::pavement || s == StripType::island) return Material::walk;
    if (s >= StripType::kerb_top) return Material::stone;
    return Material::asphalt;
}

struct Builder {
    Work& w;
    StripType source;
    StreetStyle style;
    double turn;
    std::size_t& total;
    XZ grate_axis{1,0};

    void emit(const Face& face, Detail detail, const Inlet* inlet = nullptr) {
        if (face.size() < 3 || w.full) return;
        if (w.decks.empty()) return write_face(face,detail,inlet);
        std::vector<XZ> loop;
        for (const auto& p : face) loop.push_back(p.p);
        std::vector<std::size_t> ids;
        w.cells(loop,0,[&](const Cell& c) { ids.insert(ids.end(),c.decks.begin(),c.decks.end()); });
        if (ids.empty()) return write_face(face,detail,inlet);
        std::sort(ids.begin(),ids.end());
        ids.erase(std::unique(ids.begin(),ids.end()),ids.end());
        std::vector<Face> parts{face};
        for (auto id : ids) {
            const auto& corners = w.decks[id].corners;
            const auto count = parts.size();
            for (std::size_t j = 0; j < count; ++j) {
                if (parts[j].empty()) continue;
                const auto side = [&](std::size_t k, const Point3& p) {
                    return dot(left(corners[(k+1)%4]-corners[k]),p.p-corners[k]);
                };
                bool clear = false;
                for (std::size_t k = 0; k < 4; ++k)
                    if (std::none_of(parts[j].begin(),parts[j].end(),[&](const Point3& p) { return side(k,p) > 1e-10; }))
                        clear = true;
                if (clear) continue;
                auto part = std::move(parts[j]);
                parts[j].clear();
                for (std::size_t k = 0; k < 4 && part.size() >= 3; ++k) {
                    auto rest = split(part,[&](const Point3& p) { return side(k,p); });
                    if (rest.size() >= 3) parts.push_back(std::move(rest));
                }
                if (parts.size() > 4096) { w.full = true; return; }
            }
        }
        for (auto& f : parts) {
            for (auto& p : f) {
                double distance = 4, height = p.y;
                for (auto id : w.cell(p.p).decks) {
                    const auto& d = w.decks[id];
                    for (std::size_t k : {0u,3u}) {
                        const auto a = d.corners[k], b = d.corners[k == 0 ? 1 : 2];
                        const double u = along(p.p,a,b);
                        const double gap = length(p.p-(a+(b-a)*u));
                        if (gap >= distance) continue;
                        distance = gap;
                        height = d.start+(d.end-d.start)*u;
                    }
                }
                const double t = 1-distance*0.25;
                p.y += (height-p.y)*t*t*(3-2*t);
            }
            write_face(f,detail,inlet);
        }
    }

    void write_face(const Face& face, Detail detail, const Inlet* inlet) {
        if (face.size() < 3 || w.full) return;
        Material mat = surface(source);
        if (paint(detail)) mat = Material::paint;
        if (inlet) mat = Material::iron;
        if (detail == Detail::border || detail == Detail::gutter) mat = Material::stone;
        auto& batch = w.out.batches[static_cast<std::size_t>(mat)];
        const auto first = static_cast<std::uint32_t>(batch.vertices.size());
        for (std::uint32_t j = 2; j < face.size(); ++j) {
            const XZ a = face[j-1].p-face[0].p, b = face[j].p-face[0].p;
            if (source != StripType::kerb_face && source != StripType::wall && detail != Detail::step &&
                dot(left(a),b) <= 1e-11) continue;
            batch.indices.insert(batch.indices.end(),{first,first+j-1,first+j});
            batch.details.push_back(detail);
            batch.source.push_back(source);
        }
        if (batch.indices.empty() || batch.indices.back() < first) return;
        total += face.size();
        if (total > 6000000) w.full = true;
        constexpr double colours[][3] = {{0.125,0.13,0.14},{0.40,0.38,0.33},{0.43,0.395,0.335},
                                        {0.25,0.218,0.193},{0.10,0.105,0.11},{0.9,0.88,0.76},{0.39,0.12,0.08}};
        for (const auto& p : face) {
            const XZ local = p.p-XZ{static_cast<double>(w.out.origin_x),static_cast<double>(w.out.origin_z)};
            const bool road = source <= StripType::cycle;
            Wear wear{};
            const double age = style.age;
            const double stain = noise(p.p*0.65,style.seed);
            wear.age = small(age);
            if (road && age > 0) {
                wear.turned = small(turn*age);
                if (detail == Detail::track) wear.driven = small(age);
                if (detail == Detail::stop || source == StripType::parking) wear.stood = small(age*(0.5+stain*0.5));
                wear.dirt = small(age*std::max(0.0,1-p.edge)*(0.4+stain*0.6));
            }
            double tone = 1-0.44*static_cast<double>(wear.driven)-0.2*static_cast<double>(wear.turned)
                          -0.4*static_cast<double>(wear.stood)-0.66*static_cast<double>(wear.dirt);
            if (detail == Detail::crack) tone *= 1-age*0.96;
            if (detail == Detail::patch) tone *= 1-age*0.63;
            if (detail == Detail::joint) tone *= 0.28;
            if (paint(detail)) tone = 1-age*0.28*stain;
            const auto& base = colours[static_cast<std::size_t>(mat)];
            const auto channel = [tone](double c) { return static_cast<std::uint32_t>(std::clamp(tone*c,0.0,1.0)*255+0.5); };
            const std::uint32_t tint = channel(base[0]) | (channel(base[1]) << 8) | (channel(base[2]) << 16) | 0xff000000u;
            XZ uv = local;
            if (mat == Material::walk || mat == Material::parking) uv = local*(1/(style.slab*2));
            if (inlet) {
                const auto offset = (p.p-inlet->at)*(1/inlet->width);
                uv = inlet->cover ? offset : XZ{dot(offset,grate_axis),dot(offset,left(grate_axis))};
                uv = uv+XZ{0.5,0.5};
            }
            batch.vertices.push_back({small(local.x),small(p.y-static_cast<double>(w.out.origin_y)),small(local.z),
                                      small(uv.x),small(uv.z),wear,tint});
        }
    }

    void iron(const Face& f, const Mask& mask) {
        auto& inlet = w.out.inlets[mask.inlet];
        const auto& loop = mask.loop;
        const bool grate = mask.detail == Detail::grate;
        if (grate) grate_axis = unit(loop[1]-loop[0]);
        for (std::size_t i = 0; i < loop.size(); ++i) {
            const XZ a = loop[i]-inlet.at, b = loop[(i+1)%loop.size()]-inlet.at;
            auto part = f;
            split(part,[&](const Point3& p) { return dot(left(a),p.p-inlet.at); });
            split(part,[&](const Point3& p) { return dot(left(b),inlet.at-p.p); });
            if (part.size() < 3) continue;
            const XZ n = left(b-a);
            const auto radius = [&](const Point3& p) { return dot(n,p.p-inlet.at)/dot(n,a); };
            if (grate) {
                auto centre = split(part,[&](const Point3& p) { return radius(p)-0.86; });
                const auto half = grate_axis*(inlet.width*0.5);
                const double grade = (w.kerb(inlet.at+half).y-w.kerb(inlet.at-half).y)/inlet.width;
                const double middle = w.kerb(inlet.at).y-style.depth-style.sink;
                const auto seat = [&](Point3& p) {
                    p.y = middle+grade*dot(p.p-inlet.at,grate_axis);
                    if (length(p.p-inlet.at) < 1e-6) inlet.height = p.y;
                };
                for (auto& p : centre) seat(p);
                for (auto& p : part) if (radius(p) < 0.860001) seat(p);
                emit(centre,mask.detail,&inlet);
                emit(part,Detail::gutter);
                continue;
            }
            for (auto& p : part) {
                p.y -= style.sink*std::clamp(1-radius(p),0.0,1.0);
                if (length(p.p-inlet.at) < 1e-6) inlet.height = p.y;
            }
            emit(part,mask.detail,&inlet);
        }
    }

    void cut(Face f, Detail plain, const std::vector<std::size_t>& masks) {
        if (f.size() < 3) return;
        std::vector<Face> left_over;
        left_over.push_back(std::move(f));
        for (const auto id : masks) {
            const auto& mask = w.masks[id];
            if (!allowed(mask.detail,source) || (plain == Detail::gutter && mask.detail != Detail::grate)) continue;
            const auto count = left_over.size();
            for (std::size_t k = 0; k < count; ++k) {
                if (left_over[k].empty() || outside(left_over[k],mask)) continue;
                auto part = std::move(left_over[k]);
                left_over[k].clear();
                for (std::size_t i = 0; i < mask.loop.size() && part.size() >= 3; ++i) {
                    const XZ a = mask.loop[i], n = left(mask.loop[(i+1)%mask.loop.size()]-a);
                    auto rest = split(part,[&](const Point3& p) { return dot(n,p.p-a); });
                    if (rest.size() >= 3) left_over.push_back(std::move(rest));
                }
                if (part.size() < 3) continue;
                if (mask.inlet != SIZE_MAX) iron(part,mask);
                else emit(part,mask.detail);
                if (left_over.size() > 4096) { w.full = true; return; }
            }
        }
        for (const auto& rest : left_over) emit(rest,plain);
    }
    void road(Face f) {
        XZ lo = f[0].p, hi = lo;
        for (const auto& p : f) {
            lo.x = std::min(lo.x,p.p.x);
            lo.z = std::min(lo.z,p.p.z);
            hi.x = std::max(hi.x,p.p.x);
            hi.z = std::max(hi.z,p.p.z);
        }
        std::vector<std::size_t> ids;
        w.cells(std::array{f[0].p,f[1].p,f[2].p},0,[&](const Cell& cell) {
            for (const auto i : cell.masks) {
                const auto& m = w.masks[i];
                if (lo.x <= m.high.x && hi.x >= m.low.x && lo.z <= m.high.z && hi.z >= m.low.z) ids.push_back(i);
            }
        });
        const auto priority = [&](std::size_t id) {
            const auto d = w.masks[id].detail;
            const int layer = d == Detail::grate || d == Detail::cover ? 0 : d == Detail::zebra ? 1 :
                              d == Detail::plain ? 2 : d == Detail::border ? 3 : paint(d) ? 4 : 5;
            return std::tuple{layer,d,id};
        };
        std::sort(ids.begin(),ids.end(),[&](std::size_t i,std::size_t j) { return priority(i) < priority(j); });
        ids.erase(std::unique(ids.begin(),ids.end()),ids.end());
        auto gutter = split(f,[](const Point3& p) { return p.edge-1; });
        auto front = split(gutter,[](const Point3& p) { return p.edge-0.5; });
        for (auto* part : {&front,&gutter}) {
            for (auto& p : *part) p.y -= p.depth*(1-std::abs(2*p.edge-1));
            cut(std::move(*part),Detail::gutter,ids);
        }
        cut(std::move(f),Detail::plain,ids);
    }

    // The distance to the kerb runs straight along an edge only where no vertex is missing, so the gutter needs one there.
    void measure(Point3& p) const {
        const auto q = w.kerb(p.p);
        const auto pos = w.nearest(p.p);
        const auto local = w.plans[pos.arm].at(pos.m);
        p.gutter = local.gutter;
        p.edge = std::min(q.d,4.0)/local.gutter;
        p.depth = q.h < 0.0001 ? 0 : local.depth;
    }
    [[nodiscard]] bool bent(Point3 a, Point3 b) const {
        if (std::tie(b.p.x,b.p.z) < std::tie(a.p.x,a.p.z)) std::swap(a,b);
        const double size = length(b.p-a.p);
        if (size < 0.1 || a.edge*a.gutter+b.edge*b.gutter-size >= 2*std::max(a.gutter,b.gutter)) return false;
        const auto wrong = [&](double t) {
            Point3 p = mix(a,b,t);
            const double straight = p.edge;
            measure(p);
            return std::min(straight,p.edge) < 1 && std::abs(std::min(straight,1.5)-std::min(p.edge,1.5)) > 0.03;
        };
        if ((a.edge < 1) != (b.edge < 1) && wrong((1-a.edge)/(b.edge-a.edge))) return true;
        const int parts = core::saturate_cast<int>(std::clamp(std::ceil(size*2),4.0,16.0));
        for (int k = 1; k < parts; ++k)
            if (wrong(static_cast<double>(k)/parts)) return true;
        return false;
    }
    void fine(const Point3& a, const Point3& b, const Point3& c, int depth) {
        if (w.full) return;
        const std::array corner{a,b,c};
        std::array<bool,3> cuts{};
        std::array<Point3,3> middle{};
        for (std::size_t k = 0; k < 3; ++k) {
            const auto &from = corner[k], &to = corner[(k+1)%3];
            cuts[k] = depth < 10 && bent(from,to);
            if (!cuts[k]) continue;
            middle[k] = mix(from,to,0.5);
            measure(middle[k]);
        }
        const auto count = std::ranges::count(cuts,true);
        if (count == 0) { road({a,b,c}); return; }
        if (count == 3) {
            for (std::size_t k = 0; k < 3; ++k) fine(corner[k],middle[k],middle[(k+2)%3],depth+1);
            fine(middle[0],middle[1],middle[2],depth+1);
            return;
        }
        for (std::size_t k = 0; k < 3; ++k) {
            const auto &from = corner[k], &to = corner[(k+1)%3], &far = corner[(k+2)%3];
            if (count == 1 && cuts[k]) {
                fine(from,middle[k],far,depth+1);
                fine(middle[k],to,far,depth+1);
            } else if (count == 2 && cuts[k] && cuts[(k+1)%3]) {
                fine(middle[k],to,middle[(k+1)%3],depth+1);
                fine(from,middle[k],middle[(k+1)%3],depth+1);
                fine(from,middle[(k+1)%3],far,depth+1);
            }
        }
    }

    void joints(Face f, Detail d) {
        if (f.size() < 3) return;
        const auto [low,high] = std::minmax_element(f.begin(),f.end(),[](auto a,auto b) { return a.along < b.along; });
        const double end = high->along;
        if (end-low->along < 20 && style.seam > 0) {
            for (double m = std::ceil((low->along-style.seam)/style.joint)*style.joint; m < end; m += style.joint) {
                emit(split(f,[m](auto p) { return p.along-m; }),d);
                emit(split(f,[&](auto p) { return p.along-m-style.seam; }),Detail::joint);
            }
        }
        emit(f,d);
    }
    void stone(Face f) {
        if (w.level == StreetLevel::strip) { emit(f,Detail::plain); return; }
        if (source == StripType::kerb_top) {
            for (const double x : {0.1339746,0.5,1.0}) {
                auto part = split(f,[&](const Point3& p) { return p.bevel-x; });
                for (auto& p : part) {
                    const double h = std::clamp(1-p.bevel,0.0,1.0);
                    p.y -= p.radius*(1-std::sqrt(1-h*h));
                }
                joints(std::move(part),Detail::round);
            }
        }
        joints(std::move(f),Detail::plain);
    }
    void steps(Face f) {
        if (f.size() < 3) return;
        const auto [low,high] = std::minmax_element(f.begin(),f.end(),[](auto a,auto b) { return a.stair < b.stair; });
        const double end = high->stair;
        if (end <= low->stair || end-low->stair > 200) { emit(f,Detail::plain); return; }
        for (double h = std::floor(low->stair)+1; h <= end+1; ++h) {
            auto tread = split(f,[h](auto p) { return p.stair-h; });
            for (auto& p : tread) p.y += (h-0.5-p.stair)*style.rise*std::min(1.0,p.lip);
            emit(tread,Detail::step);
            if (tread.size() < 3 || f.size() < 3) continue;
            for (std::size_t j = 0; j < tread.size(); ++j) {
                auto a = tread[j], b = tread[(j+1)%tread.size()];
                if (std::abs(a.stair-h) > 1e-7 || std::abs(b.stair-h) > 1e-7) continue;
                Face riser{b,a};
                a.y += style.rise*std::min(1.0,a.lip);
                b.y += style.rise*std::min(1.0,b.lip);
                riser.push_back(a);
                riser.push_back(b);
                emit(riser,Detail::step);
            }
        }
    }
};
}  // namespace

void Work::mesh() {
    std::size_t total = 0;
    std::vector<Spot> spots;
    std::vector<Position> positions;
    std::vector<double> bevel(base.vertices.size(),0);
    std::vector<bool> fixed(base.vertices.size(),false);
    for (const auto strip : {StripType::kerb_top,StripType::wall,StripType::kerb_face}) {
        const auto range = base.strips[static_cast<std::size_t>(strip)];
        for (auto i = range.first*3; i < (range.first+range.count)*3; ++i) fixed[base.triangles[i]] = true;
    }
    for (std::uint32_t i = 0; i < base.vertices.size(); ++i) {
        spots.push_back(kerb(base.world(i)));
        positions.push_back(nearest(base.world(i)));
    }
    if (level == StreetLevel::near_view) {
        for (const auto& line : base.kerbs) {
            for (std::size_t k = 0; k < line.high.size(); ++k) {
                const auto top = line.high[k];
                const auto& pos = positions[top];
                const auto radius = plans[pos.arm].at(pos.m).radius;
                const double step = base.height(top)-base.height(line.low[k]);
                if (step > std::max(radius,0.03)) bevel[top] = radius;
            }
        }
    }
    for (std::size_t i = 0; i < kStripCount; ++i) {
        const auto source = static_cast<StripType>(i);
        const auto range = base.strips[i];
        for (std::uint32_t j = range.first; !full && j < range.first+range.count; ++j) {
            const auto* idx = base.triangles.data()+3*j;
            const XZ centre = (base.world(idx[0])+base.world(idx[1])+base.world(idx[2]))*(1.0/3);
            const auto where = nearest(centre);
            const auto& plan = plans[where.arm];
            const auto style = plan.at(where.m);
            const auto& arm = area.arms[where.arm];
            const auto grade = arm.height(where.m).climb;
            const auto next = std::lower_bound(arm.points.begin(),arm.points.end(),where.m,
                [](const ArmPoint& p, double m) { return p.metre < m; });
            double turn = 0;
            if (next != arm.points.begin() && next != arm.points.end())
                turn = std::min(1.0,length(next->direction-(next-1)->direction)*style.gauge/(next->metre-(next-1)->metre));
            const double run = arm.points.back().metre-arm.points.front().metre;
            const double start = arm.height(arm.points.front().metre).height;
            const double rise = std::abs(arm.height(arm.points.back().metre).height-start);
            const double count = std::max(1.0,std::min(std::ceil(rise/style.rise),std::floor(run/style.tread)));
            Builder builder{*this,source,style,turn,total};
            const bool stairs = source == StripType::pavement && std::abs(grade) > plan.max_climb;
            if (stairs && rise > 0) builder.style.rise = rise/count;
            Face face;
            for (std::size_t k = 0; k < 3; ++k) {
                const auto v = idx[k];
                const auto& q = spots[v];
                const auto& pos = positions[v];
                const auto local = plans[pos.arm].at(pos.m);
                double y = base.height(v), step = 0;
                if (source == StripType::kerb_face) y -= bevel[v];
                if (source == StripType::pavement) {
                    if (!fixed[v]) y += std::max(0.0,std::min(q.d,4.0)-0.14)*local.walk_fall;
                    if (stairs) step = (arm.height(pos.m).height-start)/builder.style.rise;
                }
                const double round = bevel[v] > 0 ? 0 : local.radius > 0 ? std::max(1.0,q.d/local.radius) : 1;
                const double lip = fixed[v] ? 0 : std::max(1.0,q.d/local.border);
                const double depth = q.h < 0.0001 ? 0 : local.depth;
                face.push_back({base.world(v),y,std::min(q.d,4.0)/local.gutter,q.m,round,step,lip,depth,local.radius,local.gutter});
            }
            if (source <= StripType::cycle) builder.fine(face[0],face[1],face[2],0);
            else if (source == StripType::kerb_top || source == StripType::kerb_face) builder.stone(std::move(face));
            else if (stairs) {
                builder.steps(split(face,[](const Point3& p) { return p.lip-1; }));
                builder.steps(std::move(face));
            }
            else builder.emit(face,Detail::plain);
        }
    }
    std::erase_if(out.inlets,[](const Inlet& inlet) { return !std::isfinite(inlet.height); });
}
}  // namespace jage::roads::street
JAGE_FP_STRICT_END
