// source: own, manual 60 "Ballast"
#include "rail_shapes.hpp"

namespace jage::roads::rail {
namespace {
struct Scatter {
    std::uint32_t seed;
    double next() {
        seed = 1664525u*seed+1013904223u;
        return static_cast<double>(seed >> 8)/16777216;
    }
};
struct Row {
    RailPoint p;
    Colour colour;
};
using Course = std::array<Row,7>;

Course course(const RailFrame& f, double m, double head, double right, double left) {
    Scatter rng{static_cast<std::uint32_t>(m*1000)*2274511u};
    const auto toe = [&](double x, double side) {
        return Row{f.point(x+side*(0.48+0.29*rng.next()),-0.60-0.06*rng.next()),0xff343637};
    };
    const auto lip = [&](double x, double side) {
        return Row{f.point(x+side*0.069*rng.next(),-0.21+0.024*rng.next()),0xff515356};
    };
    return {toe(-right,-1),lip(-right,-1),Row{f.point(-head,-0.202),0xff202734},
            Row{f.point(0,-0.23),0xff1c2531},Row{f.point(head,-0.202),0xff202734},lip(left,1),toe(left,1)};
}

void chip(StreetBatch& batch, RailPoint centre, RailPoint across, RailPoint along, Scatter& rng, Colour tint) {
    const auto normal = unit(cross(along,across));
    const auto x = across*(0.017+0.017*rng.next()), z = along*(0.018+0.014*rng.next());
    const auto top = centre+normal*(0.011+0.022*rng.next())+x*(0.8*rng.next()-0.4);
    const auto bottom = centre-normal*0.006;
    const RailPoint rim[] = {bottom-x-z*rng.next(),bottom+z-x*rng.next(),bottom+x+z*rng.next(),bottom-z+x*rng.next()};
    const float u = static_cast<float>(rng.next()), v = static_cast<float>(rng.next());
    const auto add = [&](RailPoint p, float du, float dv) {
        batch.indices.push_back(static_cast<std::uint32_t>(batch.vertices.size()));
        batch.vertices.push_back({static_cast<float>(p.x),static_cast<float>(p.y),static_cast<float>(p.z),u+du,v+dv,{},tint});
    };
    for (unsigned i = 0; i < 4; ++i) {
        add(rim[i],0,0);
        add(rim[(i+1)%4],0.014f,0);
        add(top,0.008f,0.012f);
    }
}
}  // namespace

void Painter::bed(const RailFrame& a, const RailFrame& b, double x, double y, double head,
                  double right, double left, double right_end, double left_end, RailPoint eye, double pitch) {
    auto& batch = chunk.batches[static_cast<std::size_t>(Mat::ballast)];
    const auto from = course(a,x,head,right,left), to = course(b,y,head,right_end,left_end);
    const auto add = [&](Row row) {
        const auto p = row.p-chunk.origin;
        const float u = static_cast<float>(p.x), v = static_cast<float>(p.z);
        batch.vertices.push_back({u,static_cast<float>(p.y),v,u,v,{},row.colour});
    };
    const auto first = static_cast<std::uint32_t>(batch.vertices.size());
    const double distance = length(a.centre-eye);
    Scatter rng{static_cast<std::uint32_t>(x*1000)*747796405u+2891336453u};
    for (std::size_t i = 0; i < from.size(); ++i) {
        add(from[i]);
        add(to[i]);
    }
    for (std::uint32_t i = 0; i+1 < from.size(); ++i) {
        const auto j = first+2*i;
        batch.indices.insert(batch.indices.end(),{j,j+1,j+3,j,j+3,j+2});
        if (chunk.level != RailLevel::full || distance >= 26) continue;
        const bool flank = i == 0 || i == 5;
        const double density = (flank ? 54 : 31)*smooth((26-distance)/14);
        const auto side = from[i+1].p-from[i].p;
        const int n = static_cast<int>(density*length(side)*(y-x)+rng.next());
        for (int k = 0; k < n; ++k) {
            const double u = rng.next(), v = rng.next();
            if (!flank && std::abs(std::fmod(x+v*(y-x),pitch)-pitch*0.5) < 0.135) continue;
            const auto start = from[i].p+side*u;
            const auto end = to[i].p+(to[i+1].p-to[i].p)*u;
            chip(batch,start+(end-start)*v-chunk.origin,unit(side),unit(end-start),rng,flank ? 0xff555861 : 0xff323d49);
        }
    }
}
}  // namespace jage::roads::rail
