#include "bank_asset.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/scene/paint_pattern.hpp"

namespace jage::water::detail {
namespace {
Vec3 difference(Vec3 a, Vec3 b) { return {a.x-b.x,a.y-b.y,a.z-b.z}; }
Vec3 plus(Vec3 p, Vec3 u, float t) { return {p.x+u.x*t,p.y+u.y*t,p.z+u.z*t}; }
float power(float x, float p) { return core::detmath::powf(std::abs(x),p); }

// A rounded block with planes worn into its shoulders and a broad resting face.
Vec3 shape(Vec3 v, unsigned variant, bool broken, bool block) {
    const Vec3 n = scene::normalize(v);
    const auto roll = [variant](unsigned i) { return float(scene::paint::share_of(scene::paint::mix(variant,i))); };
    const float p = block ? 12 : broken ? 3.2f + roll(0) : 2.1f + roll(0)*0.45f;
    const float radius = 1 / power(power(n.x,p)+power(n.y,p)+power(n.z,p),1/p);
    const float x = radius*n.x, y = radius*n.y, z = radius*n.z;
    const float wear = core::detmath::sinf(3*x + 2*z + roll(1)*6) * core::detmath::cosf(4*z + y + roll(2)*5);
    float r = 1 + (block ? 0.008f : 0.057f)*wear;
    if (broken) {
        for (unsigned i = 0; i < 5; ++i) {
            const float a = float(i)*1.256637f + roll(3);
            const float distance = x*core::detmath::sinf(a) + z*core::detmath::cosf(a) + (0.25f+roll(4+i)*0.58f)*y;
            const float cut = distance - (0.93f+roll(9+i)*0.25f);
            r -= (cut + std::sqrt(cut*cut+0.009f))*0.23f;
        }
    }
    const float h = block ? 0.52f : 0.44f+roll(14)*0.33f;
    const float seat = (y*r + 0.8f) / 1.8f;
    const float foot = (seat + std::sqrt(seat*seat+0.001f))*0.5f - 0.004f;
    const float skew = block ? 0 : (roll(15)-0.5f)*0.28f;
    return {0.5f*x*r + skew*y, h*foot, z*r*(block ? 0.36f : 0.31f+roll(16)*0.16f)};
}
}  // namespace

Stone bank_stone(std::string_view kind, unsigned variant, unsigned level) {
    Stone mesh;
    const unsigned steps = level == 0 ? 16 : level == 1 ? 6 : 2;
    const auto form = [&](Vec3 p) { return shape(p,variant,kind=="broken",kind=="block"); };
    for (const Vec3 axis : {Vec3{1,0,0}, Vec3{-1,0,0}, Vec3{0,1,0}, Vec3{0,-1,0}, Vec3{0,0,1}, Vec3{0,0,-1}}) {
        const Vec3 u = axis.y == 0 ? Vec3{0,1,0} : Vec3{1,0,0}, v = scene::cross(axis,u);
        for (unsigned j = 0; j <= steps; ++j) for (unsigned i = 0; i <= steps; ++i) {
            const float x = float(i)/float(steps), y = float(j)/float(steps);
            const Vec3 p = plus(plus(axis,u,2*x-1),v,2*y-1);
            const Vec3 du = difference(form(plus(p,u,0.01f)),form(plus(p,u,-0.01f)));
            const Vec3 dv = difference(form(plus(p,v,0.01f)),form(plus(p,v,-0.01f)));
            const auto t = scene::normalize(du);
            const auto k = static_cast<std::uint32_t>(mesh.positions.size());
            mesh.positions.push_back(form(p));
            mesh.normals.push_back(scene::normalize(scene::cross(du,dv)));
            mesh.tangents.push_back({t.x,t.y,t.z,1});
            mesh.uv.push_back({x,y});
            if (i && j) mesh.indices.insert(mesh.indices.end(), {k-steps-2,k-steps-1,k,k-steps-2,k,k-1});
        }
    }
    return mesh;
}
}  // namespace jage::water::detail
