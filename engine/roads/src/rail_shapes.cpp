// source: own, manual 60 "Track geometry"
#include "rail_shapes.hpp"

namespace jage::roads {

StreetBatch rail_sleeper(bool wooden) {
    using namespace rail;
    RailChunk chunk;
    Painter paint{chunk};
    const auto mat = wooden ? Mat::timber : Mat::concrete;
    const auto tint = wooden ? 0xff202c3b : 0xff525a60;
    const auto lower = wooden ? 0xff131b26 : 0xff363e43;
    struct Cut { double x, top, base, face; };
    constexpr Cut cast[] = {{0,0.175,0.11,0.079},{0.45,0.186,0.126,0.09},{0.55,0.234,0.136,0.098},
        {0.62,0.234,0.138,0.10},{0.65,0.214,0.138,0.10},{0.86,0.214,0.139,0.10},
        {0.89,0.234,0.14,0.10},{0.965,0.234,0.141,0.10},{1.25,0.202,0.15,0.108},{1.30,0.14,0.15,0.108}};
    constexpr Cut wood[] = {{0,0.214,0.13,0.128},{1.30,0.214,0.13,0.128}};
    const auto cuts = wooden ? std::span<const Cut>(wood) : std::span<const Cut>(cast);
    const auto points = [](Cut c, int sign) {
        const double x = sign*c.x/2.6;
        return std::array<RailPoint,4>{{{x,0,-c.base},{x,c.top,-c.face},{x,c.top,c.face},{x,0,c.base}}};
    };
    for (int sign : {-1,1}) {
        auto a = points(cuts.front(),sign);
        for (auto cut : cuts.subspan(1)) {
            const auto b = points(cut,sign);
            for (std::size_t j = 0; j < 3; ++j) {
                const auto colour = j == 1 ? tint : lower;
                if (sign > 0) paint.quad(mat,colour,a[j],a[j+1],b[j+1],b[j]);
                else paint.quad(mat,colour,b[j],b[j+1],a[j+1],a[j]);
            }
            a = b;
        }
        paint.quad(mat,lower,a[0],a[1],a[2],a[3]);
    }
    paint.quad(mat,lower,{-0.5,0,-0.15},{0.5,0,-0.15},{0.5,0,0.15},{-0.5,0,0.15});
    auto& batch = chunk.batches[static_cast<std::size_t>(mat)];
    for (auto& v : batch.vertices) {
        v.u = v.x*2.6f+v.y*0.07f;
        v.v = v.z+v.y*0.31f;
    }
    return std::move(batch);
}
}  // namespace jage::roads

namespace jage::roads::rail {

void Painter::quad(Mat mat, Colour colour, RailPoint a, RailPoint b, RailPoint c, RailPoint d) {
    auto& batch = chunk.batches[static_cast<std::size_t>(mat)];
    const auto first = static_cast<std::uint32_t>(batch.vertices.size());
    const auto vertex = [&](RailPoint p, double u, double v) {
        const auto q = p-chunk.origin;
        batch.vertices.push_back({static_cast<float>(q.x),static_cast<float>(q.y),static_cast<float>(q.z),
                                  static_cast<float>(u),static_cast<float>(v),{},colour});
    };
    const double w = length(b-a), h = length(d-a);
    vertex(a,0,0);
    vertex(b,w,0);
    vertex(c,w,h);
    vertex(d,0,h);
    batch.indices.insert(batch.indices.end(),{first,first+1,first+2,first,first+2,first+3});
}

void Painter::strip(Mat mat, Colour colour, RailFrame a, RailFrame b, double x, double y, double u, double v) {
    quad(mat,colour,a.point(x,y),b.point(x,y),b.point(u,v),a.point(u,v));
}

void Painter::box(Mat mat, Colour colour, RailFrame f, double width, double height, double depth) {
    const double x = width*0.5, y = height*0.5, z = depth*0.5;
    const auto a = shifted(f,0,0,-z), b = shifted(f,0,0,z);
    strip(mat,colour,a,b,-x,y,x,y);
    strip(mat,colour,a,b,x,y,x,-y);
    strip(mat,colour,a,b,x,-y,-x,-y);
    strip(mat,colour,a,b,-x,-y,-x,y);
    quad(mat,colour,b.point(-x,-y),b.point(x,-y),b.point(x,y),b.point(-x,y));
    quad(mat,colour,a.point(x,-y),a.point(-x,-y),a.point(-x,y),a.point(x,y));
}

void Painter::beam(Mat mat, Colour colour, RailPoint a, RailPoint b, double width, double height) {
    const auto axis = b-a;
    if (length(axis) < 1e-8) return;
    const RailPoint reference = std::abs(unit(axis).y) > 0.99 ? RailPoint{1,0,0} : RailPoint{0,1,0};
    box(mat,colour,frame((a+b)*0.5,axis,cross(reference,axis)),width,height,length(axis));
}

void Painter::section(RailFrame a, RailFrame b, double start, double end, double toe, double heel) {
    // Flat bottom 60E1 dimensions, in metres below the running face.
    constexpr double outline[][2] = {
        {-0.036,-0.014},{-0.032,-0.004},{-0.015,0},{0.015,0},{0.032,-0.004},{0.036,-0.014},
        {0.036,-0.043},{0.011,-0.051},{0.00825,-0.062},{0.00825,-0.132},{0.018,-0.143},
        {0.075,-0.160},{0.075,-0.172},{-0.075,-0.172},{-0.075,-0.160},{-0.018,-0.143},
        {-0.00825,-0.132},{-0.00825,-0.062},{-0.011,-0.051},{-0.036,-0.043},{-0.036,-0.014}
    };
    if (chunk.level != RailLevel::full) {
        strip(Mat::metal,bright,a,b,-0.015,0,0.015,0);
        strip(Mat::metal,rust,a,b,0.015,0,0.036,-0.19);
        strip(Mat::metal,rust,a,b,-0.036,-0.19,-0.015,0);
        return;
    }
    for (std::size_t i = 1; i < std::size(outline); ++i) {
        const auto& p = outline[i-1];
        const auto& q = outline[i];
        const auto vertex = [](const RailFrame& f, const double* coord, double head, double foot) {
            const double height = coord[1] < -0.1 ? -0.10+(coord[1]+0.10)*foot : coord[1];
            return f.point(coord[0]*(coord[1] < -0.10 ? foot : head),height);
        };
        quad(Mat::metal,i == 3 ? bright : i == 2 || i == 4 ? 0xff333336 : rust,vertex(a,p,start,toe),vertex(b,p,end,heel),
             vertex(b,q,end,heel),vertex(a,q,start,toe));
    }
}

void Painter::mast(RailFrame row, int side) {
    const double x = side*2.85;
    box(Mat::concrete,cement,shifted(row,x,-0.23),0.7,0.9,0.7);
    box(Mat::metal,steel,shifted(row,x,3.55),0.18,7.1,0.19);
    beam(Mat::metal,steel,row.point(x,5.75),row.point(-0.45*side,5.75),0.085,0.085);
    beam(Mat::metal,steel,row.point(x,6.85),row.point(0,5.75),0.06,0.06);
    for (int i = 0; i < 4; ++i) box(Mat::metal,dark,shifted(row,0,5.47+i*0.07),0.14,0.05,0.14);
}

void Painter::platform(RailFrame a, RailFrame b, double x, double height, int side, bool first, bool last, bool close) {
    const auto offset = [&](double u) { return x+side*u; };
    const auto wall = [&](double u, double top, double bottom, Colour colour) {
        strip(Mat::concrete,colour,a,b,offset(u),height+top,offset(u),height+bottom);
    };
    const auto course = [&](double l, double u, double h, Colour colour, bool seam) {
        if (side < 0) std::swap(l,u);
        const auto start = seam && close ? shifted(a,0,0,std::min(0.012,0.2*length(b.centre-a.centre))) : a;
        if (seam && close) strip(Mat::concrete,0xff141615,a,start,offset(l),height+h,offset(u),height+h);
        strip(Mat::concrete,colour,start,b,offset(l),height+h,offset(u),height+h);
    };
    const auto joint = 0xff161816;
    const auto coping = 0xff777b7a;
    const double bottom = -std::max(1.2,height+0.65);
    wall(0,0,-0.16,0xff505658);
    course(0,0.28,0,coping,true);
    course(0,0.09,-0.16,0xff191b1d,false);
    wall(0.09,-0.16,bottom,0xff26292c);
    wall(2.8,0,bottom,0xff353735);
    if (close) {
        for (int i = 0; i < 4; ++i) {
            const double l = 0.28+i*0.63;
            course(l,l+0.012,0,joint,false);
            course(l+0.012,l+0.63,0,i%2 ? 0xff474e50 : 0xff505457,true);
        }
    } else course(0.28,2.8,0,0xff4b5051,false);
    const double line = offset(0.43);
    strip(Mat::paint,yellow,a,b,line-0.05,height+0.003,line+0.05,height+0.003);
    const auto cap = [&](RailFrame end) {
        quad(Mat::concrete,0xff383838,end.point(x,height),end.point(offset(2.8),height),
             end.point(offset(2.8),height-0.16),end.point(x,height-0.16));
        quad(Mat::concrete,0xff26292c,end.point(offset(0.09),height-0.16),end.point(offset(2.8),height-0.16),
             end.point(offset(2.8),height+bottom),end.point(offset(0.09),height+bottom));
    };
    if (first) cap(a);
    if (last) cap(b);
}

void Painter::buffer(RailFrame row, bool from) {
    const double z = from ? 1 : -1;
    for (int side : {-1,1}) {
        const double x = 0.75*side;
        beam(Mat::metal,rust,row.point(x,0),row.point(x,1.05,0.7*z),0.14,0.15);
        beam(Mat::metal,rust,row.point(x,0,1.18*z),row.point(x,1.05,0.7*z),0.14,0.15);
    }
    box(Mat::paint,red,shifted(row,0,1.05,0.7*z),2.6,0.35,0.22);
    for (int i = -2; i <= 2; ++i) box(Mat::paint,white,shifted(row,0.5*i,1.05,0.82*z),0.24,0.35,0.022);
}

void Painter::barrier(const RailSignal& signal, double width) {
    const auto& f = signal.pivot;
    constexpr int sides = 16;
    constexpr double turn = 6.283185307179586;
    const auto ring = [&](int i, double r) {
        const double a = turn*(i+0.5)/sides;
        return std::pair{r*dm::cos(a),r*dm::sin(a)};
    };
    for (int i = 0; i < sides; ++i) {
        const auto [x,z] = ring(i,0.057);
        const auto [u,v] = ring(i+1,0.057);
        quad(Mat::metal,steel,f.point(x,-0.61,z),f.point(x,2.24,z),f.point(u,2.24,v),f.point(u,-0.61,v));
    }
    box(Mat::concrete,0xff343637,shifted(f,0,-0.24),0.38,0.70,0.38);
    box(Mat::metal,dark,shifted(f,0,2.06,-0.06),0.52,0.043,0.05);
    for (int side : {-1,1}) {
        const auto lens = shifted(f,side*0.17,2.06,-0.09);
        const auto at = [&](int i, double radius, double depth) {
            const auto [x,y] = ring(i,radius);
            return lens.point(x,y,depth);
        };
        for (int i = 0; i < sides; ++i) {
            quad(Mat::metal,dark,at(i,0.131,0),at(i+1,0.131,0),at(i+1,0.131,-0.089),at(i,0.131,-0.089));
            quad(Mat::metal,dark,at(i,0.131,-0.089),at(i+1,0.131,-0.089),at(i+1,0.10,-0.089),at(i,0.10,-0.089));
            if (i < sides/2)
                quad(Mat::metal,dark,at(i,0.113,-0.089),at(i+1,0.113,-0.089),at(i+1,0.113,-0.197),at(i,0.113,-0.197));
        }
        for (int i = 0; i+1 < sides/2; ++i) {
            const int j = sides-i-1;
            const auto disk = [&](Mat mat, Colour tint, double radius, double depth) {
                quad(mat,tint,at(i,radius,depth),at(i+1,radius,depth),at(j-1,radius,depth),at(j,radius,depth));
            };
            disk(Mat::metal,dark,0.131,0);
            disk(Mat::paint,signal.red ? 0xff0307a8 : 0xff06091a,0.10,-0.089);
        }
    }
    box(Mat::metal,steel,shifted(f,0,0.59,-0.15),0.23,1.08,0.19);
    box(Mat::metal,dark,shifted(f,0,1.08,-0.24),0.17,0.17,0.07);
    const auto arm = f.left*dm::cos(signal.angle)+f.up*dm::sin(signal.angle);
    const auto pivot = f.point(0,1.08,-0.293);
    for (int i = 0; i < 12; ++i)
        beam(Mat::paint,i%2 ? red : white,pivot+arm*(width*i/12),pivot+arm*(width*(i+1)/12),0.055,0.093);
}

}  // namespace jage::roads::rail
