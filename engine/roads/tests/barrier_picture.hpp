#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

#include "jage/assets/image.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/roads/barrier.hpp"
#include "jage/test/test.hpp"

namespace barrier_picture {
using namespace jage::roads;
using Material = BarrierMaterial;
using Colour = std::array<int,3>;
inline const jage::assets::Image& foliage() {
    static const auto image = [] {
        jage::assets::Image atlas;
        JAGE_CHECK(jage::assets::load_image_rgba8(JAGE_ROAD_LEAVES,atlas,"roads"));
        return atlas;
    }();
    return image;
}

inline BarrierPoint pose(const Barriers& b, std::uint32_t part, BarrierPoint p) {
    if (!part) return p;
    const auto pivot = b.gates[part-1].pivot.at;
    const double x = p.at.x-pivot.x, z = p.at.z-pivot.z;
    constexpr double sn = 0.8;
    p.at = {pivot.x+0.6*x+sn*z,pivot.z+0.6*z-sn*x};
    return p;
}

struct Pixel {
    double x, y, depth, u, v;
};

struct View {
    static constexpr int width = 1920, height = 1080;
    double x, y, z, scale, slope;
    std::vector<std::uint8_t> rgb;
    std::vector<double> depth;

    View(double east, double up, double south, double pixels, double pitch)
        : x(east), y(up), z(south), scale(pixels), slope(pitch), rgb(width*height*3), depth(width*height,-1e10) {
        for (std::size_t i = 0; i < depth.size(); ++i) {
            rgb[i*3] = 192;
            rgb[i*3+1] = 211;
            rgb[i*3+2] = 218;
        }
    }

    Pixel project(BarrierPoint p, double u = 0, double v = 0) const {
        const double a = p.at.x-x, b = p.at.z-z, c = p.y-y;
        const double forward = 0.6*a+0.8*b, cosine = std::sqrt(1-slope*slope);
        return {width*0.5+scale*(0.8*a-0.6*b),height*0.5+scale*(slope*forward-cosine*c),
                cosine*forward+slope*c,u,v};
    }

    void triangle(Pixel a, Pixel b, Pixel c, Colour colour, double light = 1, Material material = Material::steel) {
        using jage::core::saturate_cast;
        const double det = (b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x);
        if (std::abs(det) < 1e-8) return;
        const int right = std::min(width-1,saturate_cast<int>(std::max({a.x,b.x,c.x})));
        const int bottom = std::min(height-1,saturate_cast<int>(std::max({a.y,b.y,c.y})));
        const int first = std::max(0,saturate_cast<int>(std::min({a.x,b.x,c.x})));
        for (int j = std::max(0,saturate_cast<int>(std::min({a.y,b.y,c.y}))); j <= bottom; ++j) {
            for (int i = first; i <= right; ++i) {
                const double r = ((i-a.x)*(c.y-a.y)-(j-a.y)*(c.x-a.x))/det;
                const double s = ((j-a.y)*(b.x-a.x)-(i-a.x)*(b.y-a.y))/det;
                if (r < -1e-8 || s < -1e-8 || r+s > 1+1e-8) continue;
                const double d = a.depth+r*(b.depth-a.depth)+s*(c.depth-a.depth);
                const auto k = static_cast<std::size_t>(j*width+i);
                if (d <= depth[k]) continue;
                const double u = a.u+r*(b.u-a.u)+s*(c.u-a.u), v = a.v+r*(b.v-a.v)+s*(c.v-a.v);
                double l = light;
                auto shade = colour;
                if (material == Material::leaves) {
                    const auto& atlas = foliage();
                    if (atlas.pixels.empty()) continue;
                    const auto tx = std::min(atlas.width-1,saturate_cast<std::uint32_t>(u*atlas.width));
                    const auto ty = std::min(atlas.height-1,saturate_cast<std::uint32_t>(v*atlas.height));
                    const auto sample = (ty*atlas.width+tx)*4;
                    if (atlas.pixels[sample+3] < 128) continue;
                    shade = {atlas.pixels[sample],atlas.pixels[sample+1],atlas.pixels[sample+2]};
                }
                if (material == Material::stone) {
                    const double course = std::floor(v);
                    const double block = u*2.5+course*0.5;
                    if (v-course < 0.035 || block-std::floor(block) < 0.02) l *= 0.6;
                    else l *= 0.91+0.04*std::abs(std::fmod(std::floor(block)*7+course,4.0));
                }
                depth[k] = d;
                for (std::size_t n = 0; n < 3; ++n) rgb[k*3+n] = saturate_cast<std::uint8_t>(shade[n]*l);
            }
        }
    }

    void strip(double start, double end, double back, double front, double h0, double h1, Colour colour) {
        const auto a = project({{start,back},h0}), b = project({{start,front},h0});
        const auto c = project({{end,back},h1}), d = project({{end,front},h1});
        triangle(a,b,c,colour);
        triangle(c,b,d,colour);
    }

    void save(const Barriers& built, const std::string& path) {
        constexpr Colour colours[] = {{191,172,140},{222,211,182},{173,111,62},{146,160,169},{45,73,28},{90,160,60}};
        for (const auto& [draw,m] : built.draws) {
            for (std::size_t i = 0; i < m.indices.size(); i += 3) {
                const auto& n = m.vertices[m.indices[i]].normal;
                const double light = 0.65+0.44*std::max(0.0,0.3*static_cast<double>(n[2])+0.8*static_cast<double>(n[1])-0.45*static_cast<double>(n[0]));
                const auto pixel = [&](std::size_t j) {
                    const auto& v = m.vertices[m.indices[i+j]];
                    return project(pose(built,draw.part,v.position),static_cast<double>(v.u),static_cast<double>(v.v));
                };
                triangle(pixel(0),pixel(1),pixel(2),colours[static_cast<std::size_t>(draw.material)],light,draw.material);
            }
        }
        constexpr std::string_view header = "P6\n1920 1080\n255\n";
        std::vector<std::uint8_t> bytes(header.begin(),header.end());
        bytes.insert(bytes.end(),rgb.begin(),rgb.end());
        JAGE_CHECK(jage::platform::write_file(path+".ppm",bytes));
    }

    void pavements() {
        strip(0,80,-0.75,0.75,0,0,{169,161,146});
        strip(0,80,-4.25,-2.75,0.3,3,{175,170,155});
    }
};

inline void walks(const Barriers& b) {
    if (const auto* folder = std::getenv("JAGE_BARRIER_PICTURES")) {
        for (double slope : {-0.12,0.58}) {
            View view(60,1.4,-1.7,175,slope);
            view.pavements();
            view.save(b,std::string(folder)+(slope < 0 ? "/below" : "/above"));
        }
    }
}

inline void plot(const Barriers& b, std::string_view name, bool stepped) {
    if (const auto* folder = std::getenv("JAGE_BARRIER_PICTURES")) {
        View view(7.5,2,2.4,100,0.55);
        for (const auto& span : b.spans) {
            if (!span.part) continue;
            const auto tip = [&](const BarrierEnd& e) {
                return view.project(pose(b,span.part,{e.left,e.top}));
            };
            JAGE_CHECK(std::abs(tip(span.to).x-tip(span.from).x) > 60);
        }
        view.strip(-25,40,-20,25,-5,8,{146,157,99});
        view.save(b,std::string(folder)+"/"+std::string(name)+(stepped ? "-steps" : "-slope"));
    }
}

inline void scene(const Barriers& b) {
    if (const auto* folder = std::getenv("JAGE_BARRIER_PICTURES")) {
        View view(7,0.5,4,82,0.54);
        view.pavements();
        view.strip(-30,90,-18,28,-0.04,-0.04,{141,154,106});
        view.save(b,std::string(folder)+"/together");
    }
}
}  // namespace barrier_picture
