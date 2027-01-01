// source: own, manual 60 "Track geometry"
#include "rail_shapes.hpp"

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
        {-0.036,-0.014},{-0.032,-0.004},{-0.023,0},{0.023,0},{0.032,-0.004},{0.036,-0.014},
        {0.036,-0.043},{0.011,-0.051},{0.00825,-0.062},{0.00825,-0.132},{0.018,-0.143},
        {0.075,-0.160},{0.075,-0.172},{-0.075,-0.172},{-0.075,-0.160},{-0.018,-0.143},
        {-0.00825,-0.132},{-0.00825,-0.062},{-0.011,-0.051},{-0.036,-0.043},{-0.036,-0.014}
    };
    if (chunk.level != RailLevel::full) {
        strip(Mat::metal,bright,a,b,-0.036,0,0.036,0);
        strip(Mat::metal,rust,a,b,0.036,0,0.036,-0.19);
        strip(Mat::metal,rust,a,b,-0.036,-0.19,-0.036,0);
        return;
    }
    for (std::size_t i = 1; i < std::size(outline); ++i) {
        const auto& p = outline[i-1];
        const auto& q = outline[i];
        const auto vertex = [](const RailFrame& f, const double* coord, double head, double foot) {
            const double height = coord[1] < -0.1 ? -0.10+(coord[1]+0.10)*foot : coord[1];
            return f.point(coord[0]*(coord[1] < -0.10 ? foot : head),height);
        };
        quad(Mat::metal,i < 6 ? bright : rust,vertex(a,p,start,toe),vertex(b,p,end,heel),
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
    box(Mat::metal,steel,shifted(f,0,0.55),0.28,2.24,0.32);
    box(Mat::metal,dark,shifted(f,0,1.86),0.74,0.45,0.15);
    for (int side : {-1,1}) box(Mat::paint,signal.red ? red : rust,shifted(f,0.17*side,1.86,-0.082),0.2,0.21,0.035);
    box(Mat::metal,steel,shifted(f,0,1.08,-0.20),0.20,0.23,0.22);
    const auto arm = f.left*dm::cos(signal.angle)+f.up*dm::sin(signal.angle);
    const auto pivot = f.point(0,1.08,-0.25);
    for (int i = 0; i < 12; ++i)
        beam(Mat::paint,i%2 ? red : white,pivot+arm*(width*i/12),pivot+arm*(width*(i+1)/12),0.12,0.15);
}

}  // namespace jage::roads::rail
