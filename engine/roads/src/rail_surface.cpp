// source: own, manual 60 "Ballast"
#include "jage/roads/rail_render.hpp"
#include <algorithm>
#include <cmath>

namespace jage::roads {
namespace {
constexpr unsigned size = 256;
constexpr int count = 22;

std::uint32_t mix(std::uint32_t seed) {
    seed ^= seed >> 16;
    seed *= 0x7feb352du;
    seed ^= seed >> 15;
    seed *= 0x846ca68bu;
    return seed^(seed >> 16);
}
float part(std::uint32_t bits, unsigned shift) {
    return static_cast<float>((bits >> shift)&255u)/255;
}
std::uint8_t channel(float x) {
    return static_cast<std::uint8_t>(std::clamp(x*255+0.5f,0.f,255.f));
}
struct Grain {
    float r, g, b, height, gloss;
};

Grain stone(float u, float v, std::uint32_t seed, float dust) {
    const int x = static_cast<int>(u), y = static_cast<int>(v);
    float first = 8, second = 8, slope = 0;
    std::uint32_t rock = 0;
    for (int j = y-1; j <= y+1; ++j) for (int i = x-1; i <= x+1; ++i) {
        const auto key = static_cast<unsigned>((i+count)%count+((j+count)%count)*count);
        const auto bits = mix(seed+key);
        const float dx = u-static_cast<float>(i)-0.07f-0.86f*part(bits,0);
        const float dy = v-static_cast<float>(j)-0.07f-0.86f*part(bits,8);
        const float d = dx*dx+dy*dy;
        if (d < first) {
            second = first;
            first = d;
            rock = mix(bits);
            slope = dx*(part(bits,16)-0.5f)+dy*(part(bits,24)-0.5f);
        } else second = std::min(second,d);
    }
    const float rim = std::clamp((second-first)*3.3f,0.f,1.f);
    const float warm = part(rock,8)-0.5f;
    const float facet = slope-std::abs(slope+0.15f)*0.63f;
    const float height = (0.32f+0.37f*part(rock,16)+facet)*rim+0.09f*dust;
    const float albedo = (0.22f+0.68f*part(rock,0)+0.3f*facet)*(0.16f+0.84f*rim)*(0.73f+0.42f*dust);
    return {albedo*(1+0.32f*warm),albedo,albedo*(1-0.4f*warm),height,0.07f+0.26f*part(rock,24)};
}
float mottling(unsigned x, unsigned y, unsigned scale, std::uint32_t seed) {
    const auto sample = [&](unsigned i, unsigned j) {
        return part(mix(seed+(i%(size/scale))+size*(j%(size/scale))),8);
    };
    const unsigned i = x/scale, j = y/scale;
    const auto u = static_cast<float>(x%scale)/static_cast<float>(scale);
    const auto v = static_cast<float>(y%scale)/static_cast<float>(scale);
    return std::lerp(std::lerp(sample(i,j),sample(i+1,j),u),std::lerp(sample(i,j+1),sample(i+1,j+1),u),v);
}
}  // namespace

std::vector<assets::Image> rail_sleeper_tile(bool wooden, std::uint32_t seed) {
    assets::Image base;
    base.width = base.height = size;
    base.srgb = false;
    base.pixels.reserve(size*size*4);
    for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) {
        const float noise = part(mix(seed+x+size*y),16);
        const float stain = mottling(x,y,32,seed)*0.7f+mottling(x,y,8,seed+7)*0.3f;
        float value = 0.41f+0.38f*stain+noise*0.28f;
        if (wooden) {
            const unsigned row = y+static_cast<unsigned>(stain*8);
            const float grain = part(mix(seed+row%size),8);
            const float split = part(mix(seed+row%size),0);
            value *= 0.4f+0.68f*grain;
            if (split < 0.12f && mottling(x,row,64,seed+23) < 0.48f) value *= 0.18f;
        } else if (noise < 0.055f) value *= 0.32f;
        const auto shade = channel(value);
        base.pixels.insert(base.pixels.end(),{shade,shade,channel(value*(0.78f+stain*0.27f)),255});
    }
    return assets::build_mips(base,assets::TextureRole::Color,size);
}

RailTile rail_ballast(std::uint32_t seed) {
    assets::Image base;
    base.width = base.height = size;
    base.srgb = false;
    base.pixels.resize(size*size*4);
    auto mask = base, normal = base;
    const auto offset = [](unsigned x, unsigned y) { return ((y%size)*size+x%size)*4; };
    for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) {
        const unsigned p = offset(x,y);
        const auto g = stone(static_cast<float>(x)*count/size,static_cast<float>(y)*count/size,seed,part(mix(seed+p),16));
        base.pixels[p] = channel(g.r);
        base.pixels[p+1] = channel(g.g);
        base.pixels[p+2] = channel(g.b);
        base.pixels[p+3] = channel(g.gloss);
        mask.pixels[p+1] = channel(g.height);
        mask.pixels[p+3] = channel(g.gloss);
    }
    const auto height = [&](unsigned x, unsigned y) { return static_cast<float>(mask.pixels[offset(x,y)+1]); };
    for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) {
        const unsigned p = offset(x,y);
        const float u = (height(x-1,y)-height(x+1,y))*0.013f;
        const float v = (height(x,y+1)-height(x,y-1))*0.013f;
        const float inv = 0.5f/std::sqrt(1+u*u+v*v);
        normal.pixels[p] = channel(0.5f+inv*u);
        normal.pixels[p+1] = channel(0.5f+inv*v);
        normal.pixels[p+2] = channel(0.5f+inv);
        normal.pixels[p+3] = 255;
    }
    return {assets::build_mips(base,assets::TextureRole::Color,size),
            assets::build_mips(normal,assets::TextureRole::Normal,size),
            assets::build_mips(mask,assets::TextureRole::Data,size)};
}
}  // namespace jage::roads
