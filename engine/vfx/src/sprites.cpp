// The built-in particle sprites and their materials (manual 31, "The default look").
#include "jage/vfx/sprites.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/vfx/curves.hpp"

namespace jage::vfx {
namespace {

constexpr std::string_view kNames[] = {"disc", "streak", "puff", "droplet", "ring"};
constexpr std::string_view kPrefix = "jage:particle/";

float smooth(float t) noexcept { t = std::clamp(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }
// 1 at the centre, 0 with no slope from the rim on
float bell(float r) noexcept { const float k = 1 - r * r; return r < 1 ? k * k : 0.0f; }

// x and y from -1 to 1 across the texels inside the border, y down: the top is where a stretched particle heads
float shape(ParticleSprite sprite, float x, float y) noexcept {
    const float r = std::sqrt(x * x + y * y);
    switch (sprite) {
        case ParticleSprite::Disc: return bell(r);
        case ParticleSprite::Ring: return bell(std::fabs(r - 0.68f) / 0.26f);
        case ParticleSprite::Puff: {
            const float lumps = 0.5f + 0.5f * noise3(x * 2.5f, y * 2.5f, 0.5f, 11), grain = 0.5f + 0.5f * noise3(x * 5, y * 5, 3.5f, 23);
            return bell(r * (1 + 0.3f * lumps)) * (0.7f + 0.3f * grain);
        }
        case ParticleSprite::Streak: {
            const float s = (y + 1) * 0.5f;  // 0 at the head, 1 at the tail's end
            const float fall = 1 - (s - 0.18f) / 0.82f;
            const float along = s < 0.18f ? smooth(s / 0.18f) : fall * fall;
            return along * bell(std::fabs(x) / (0.6f - 0.42f * s));
        }
        case ParticleSprite::Droplet: {
            const float head = -0.36f, radius = 0.5f, tip = 0.9f;
            const float inside = y <= head ? radius - std::sqrt(x * x + (y - head) * (y - head)) : radius * (1 - (y - head) / (tip - head)) - std::fabs(x);
            return smooth(inside / 0.22f);
        }
    }
    return 0;
}

}  // namespace

std::string_view sprite_name(ParticleSprite sprite) noexcept {
    const auto i = static_cast<std::size_t>(sprite);
    return i < std::size(kNames) ? kNames[i] : kNames[0];
}

assets::Image sprite_image(ParticleSprite sprite) {
    assets::Image img;
    img.width = img.height = kSpriteSize;
    img.srgb = false;
    img.pixels.assign(static_cast<std::size_t>(kSpriteSize) * kSpriteSize * 4, 255);
    const float inner = static_cast<float>(kSpriteSize - 2);
    for (std::uint32_t py = 0; py < kSpriteSize; ++py)
        for (std::uint32_t px = 0; px < kSpriteSize; ++px) {
            const float x = (static_cast<float>(px) - 0.5f) / inner * 2 - 1, y = (static_cast<float>(py) - 0.5f) / inner * 2 - 1;
            const bool border = px == 0 || py == 0 || px + 1 == kSpriteSize || py + 1 == kSpriteSize;
            const float a = border ? 0.0f : std::clamp(shape(sprite, x, y), 0.0f, 1.0f);
            img.pixels[(static_cast<std::size_t>(py) * kSpriteSize + px) * 4 + 3] = static_cast<std::uint8_t>(a * 255.0f + 0.5f);
        }
    return img;
}

std::uint64_t sprite_material_key(const ParticleRenderer& rd) noexcept {
    const auto sprite = std::min<std::uint64_t>(static_cast<std::uint64_t>(rd.sprite), std::size(kNames) - 1);
    // a value that is not a number counts as 0
    const auto soft = static_cast<std::uint64_t>((rd.soft_distance > 0 ? std::min(rd.soft_distance, 60.0f) : 0.0f) * 1000.0f + 0.5f);
    const auto bright = static_cast<std::uint64_t>((rd.brightness > 0 ? std::min(rd.brightness, 250.0f) : 0.0f) * 256.0f + 0.5f);
    return sprite | (rd.blend == ParticleBlend::Additive ? 1ull << 8 : 0ull) | (soft << 16) | (bright << 32);
}

renderer::MaterialAsset sprite_material(std::uint64_t key) {
    const auto sprite = static_cast<ParticleSprite>(key & 0xFFu);
    const float soft = static_cast<float>((key >> 16) & 0xFFFFu) / 1000.0f, bright = static_cast<float>(key >> 32) / 256.0f;
    renderer::MaterialAsset m;
    m.name = "sprite-" + std::string(sprite_name(sprite));
    m.shader = "ParticlesUnlit";
    m.particle.surface = renderer::SurfaceType::Transparent;
    m.particle.blend = ((key >> 8) & 1u) != 0 ? renderer::BlendMode::Additive : renderer::BlendMode::Alpha;
    m.particle.preserve_specular = false;
    m.particle.cull = renderer::RenderFace::Both;
    m.particle.base_color = {bright, bright, bright, 1};
    m.particle.soft_particles = soft > 0;
    m.particle.soft_particles_near = 0;
    m.particle.soft_particles_far = soft;
    m.textures["_BaseMap"] = std::string(kPrefix) + std::string(sprite_name(sprite));
    return m;
}

namespace {
constexpr std::string_view kDecalNames[] = {"scorch", "wet", "ripple"};
constexpr std::string_view kDecalPrefix = "jage:decal/";
}  // namespace

std::string_view decal_look_name(ParticleDecalLook look) noexcept {
    const auto i = static_cast<std::size_t>(look);
    return i < std::size(kDecalNames) ? kDecalNames[i] : kDecalNames[0];
}

assets::Image decal_image(ParticleDecalLook look) {
    assets::Image img;
    img.width = img.height = kSpriteSize;
    img.srgb = true;
    img.pixels.assign(static_cast<std::size_t>(kSpriteSize) * kSpriteSize * 4, 0);
    const float inner = static_cast<float>(kSpriteSize - 2);
    for (std::uint32_t py = 0; py < kSpriteSize; ++py)
        for (std::uint32_t px = 0; px < kSpriteSize; ++px) {
            const float x = (static_cast<float>(px) - 0.5f) / inner * 2 - 1, y = (static_cast<float>(py) - 0.5f) / inner * 2 - 1;
            const float r = std::sqrt(x * x + y * y);
            const float ragged = 0.5f + 0.5f * noise3(x * 3, y * 3, 1.5f, look == ParticleDecalLook::Scorch ? 41u : 53u);
            float rgb = 1, a = 0;
            if (look == ParticleDecalLook::Scorch) {
                // a black core in a brown rim with a torn edge
                a = bell(r * (0.85f + 0.4f * ragged));
                rgb = 0.04f + 0.3f * smooth(r * 1.4f);
            } else if (look == ParticleDecalLook::Ripple) {
                // a thin wet ring just inside the box
                const float u = (r - 0.72f - 0.04f * ragged) / 0.14f, k = std::max(0.0f, 1 - u * u);
                a = k * k * k * 0.75f;
                rgb = 0.3f;
            } else {
                a = smooth((1 - r * (0.8f + 0.35f * ragged)) / 0.25f) * 0.8f;
                rgb = 0.3f;
            }
            const bool border = px == 0 || py == 0 || px + 1 == kSpriteSize || py + 1 == kSpriteSize;
            const std::size_t at = (static_cast<std::size_t>(py) * kSpriteSize + px) * 4;
            const auto c = static_cast<std::uint8_t>(std::clamp(rgb, 0.0f, 1.0f) * 255.0f + 0.5f);
            img.pixels[at] = img.pixels[at + 1] = c;
            img.pixels[at + 2] = static_cast<std::uint8_t>(std::clamp(rgb * (look == ParticleDecalLook::Scorch ? 0.7f : 1.0f), 0.0f, 1.0f) * 255.0f + 0.5f);
            img.pixels[at + 3] = border ? std::uint8_t{0} : static_cast<std::uint8_t>(std::clamp(a, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    return img;
}

renderer::MaterialAsset decal_material(ParticleDecalLook look) {
    renderer::MaterialAsset m;
    m.name = "decal-" + std::string(decal_look_name(look));
    m.shader = "Decal";
    m.decal.affects_normal = false;
    if (look != ParticleDecalLook::Scorch) {
        m.decal.affects_maos = true;
        m.decal.metallic = 0; m.decal.ambient_occlusion = 1; m.decal.smoothness = 0.85f;
    }
    m.textures["Base_Map"] = std::string(kDecalPrefix) + std::string(decal_look_name(look));
    return m;
}

bool load_decal(const std::string& reference, assets::Image& out) {
    if (!std::string_view(reference).starts_with(kDecalPrefix)) return false;
    const std::string_view name = std::string_view(reference).substr(kDecalPrefix.size());
    for (std::size_t i = 0; i < std::size(kDecalNames); ++i)
        if (name == kDecalNames[i]) { out = decal_image(static_cast<ParticleDecalLook>(i)); return true; }
    return false;
}

namespace {
// a look's number in steps of 1 / scale within 0 to 1000, as the key and the material take it
std::uint64_t steps(float v, float scale) noexcept { return static_cast<std::uint64_t>(std::isfinite(v) ? std::clamp(v, 0.0f, 1000.0f) * scale + 0.5f : 0.0f); }
bool graph_soft(const GraphOutputDraw& look) noexcept { return look.soft && look.soft_distance > 0 && look.blend != GraphBlend::Opaque; }
// the soft distance's rung: 16 a doubling from 1 mm to 60 m, so a distance driven every frame makes at most 255 materials of one look
std::uint64_t soft_rung(float metres) noexcept {
    const float m = std::isfinite(metres) ? std::clamp(metres, 0.001f, 60.0f) : 0.001f;
    return core::saturate_cast<std::uint64_t>(std::round(16.0f * std::log2(m / 0.001f)));
}
float soft_metres(std::uint64_t rung) noexcept { return 0.001f * std::exp2(static_cast<float>(rung) / 16.0f); }
}  // namespace

std::uint64_t graph_output_material_key(const GraphOutputDraw& look, std::string_view base, std::string_view normal, std::string_view positive, std::string_view negative) noexcept {
    const bool soft = graph_soft(look);
    const bool six_way = look.six_way;
    std::uint64_t key = core::hash_combine(core::fnv1a64(base), core::fnv1a64(six_way ? std::string_view{} : normal));
    if (six_way) key = core::hash_combine(key, core::hash_combine(core::fnv1a64(positive), core::fnv1a64(negative)));
    key = core::hash_combine(key, static_cast<std::uint64_t>(look.blend) | (look.lit || six_way ? 1ull << 8 : 0ull) | (look.flipbook_blend ? 1ull << 9 : 0ull)
                                       | (look.texture != 0 && base.empty() ? 1ull << 10 : 0ull) | (look.motion_vectors ? 1ull << 11 : 0ull) | (six_way ? 1ull << 12 : 0ull) | (look.mesh_output ? 1ull << 13 : 0ull)
                                       | (soft ? (soft_rung(look.soft_distance) + 1) << 16 : 0ull));
    key = core::hash_combine(key, steps(look.brightness, 256.0f) | (steps(look.smoothness, 1000.0f) << 24) | (steps(look.metallic, 1000.0f) << 40));
    if (six_way) key = core::hash_combine(key, steps(std::clamp(look.absorption, 0.0f, 1.0f), 1000.0f) | (steps(std::clamp(look.ambient, 0.0f, 4.0f), 1000.0f) << 16));
    return key;
}

renderer::MaterialAsset graph_output_material(const GraphOutputDraw& look, std::string_view base, std::string_view normal, std::string_view positive, std::string_view negative) {
    const bool soft = graph_soft(look);
    const bool six_way = look.six_way;
    const bool lit = look.lit || six_way;
    renderer::MaterialAsset m;
    m.name = six_way ? "vfx-graph-six-way" : lit ? "vfx-graph-lit" : "vfx-graph-unlit";
    m.shader = lit ? "ParticlesLit" : "ParticlesUnlit";
    m.particle.surface = look.blend == GraphBlend::Opaque ? renderer::SurfaceType::Opaque : renderer::SurfaceType::Transparent;
    m.particle.blend = look.blend == GraphBlend::Additive ? renderer::BlendMode::Additive : look.blend == GraphBlend::Premultiplied ? renderer::BlendMode::Premultiply : renderer::BlendMode::Alpha;
    m.particle.preserve_specular = false;
    // a mesh is closed: its back faces stay hidden; a quad shows both sides
    m.particle.cull = look.mesh_output ? renderer::RenderFace::Front : renderer::RenderFace::Both;
    const float b = static_cast<float>(steps(look.brightness, 256.0f)) / 256.0f;
    m.particle.base_color = {b, b, b, 1};
    m.particle.smoothness = static_cast<float>(steps(look.smoothness, 1000.0f)) / 1000.0f;
    m.particle.metallic = static_cast<float>(steps(look.metallic, 1000.0f)) / 1000.0f;
    m.particle.six_way = six_way;
    m.particle.six_way_absorption = static_cast<float>(steps(std::clamp(look.absorption, 0.0f, 1.0f), 1000.0f)) / 1000.0f;
    m.particle.six_way_ambient = static_cast<float>(steps(std::clamp(look.ambient, 0.0f, 4.0f), 1000.0f)) / 1000.0f;
    m.particle.flipbook_blending = look.flipbook_blend;
    if (look.blend == GraphBlend::Opaque)
        m.temporal_response = look.motion_vectors ? renderer::TemporalResponse::Surface : renderer::TemporalResponse::None;
    else if (look.motion_vectors) {
        m.temporal_response = renderer::TemporalResponse::SurfaceReactive;
        m.reactive_scale = 0.5f;
    }
    m.particle.soft_particles = soft;
    m.particle.soft_particles_near = 0;
    m.particle.soft_particles_far = soft ? soft_metres(soft_rung(look.soft_distance)) : 1.0f;
    // an opaque output keeps its sprite's or texture's shape: alpha clipped at one half
    m.particle.alpha_clip = look.blend == GraphBlend::Opaque;
    m.particle.cutoff = 0.5f;
    // no texture: Disc on a quad unless six-way reads alpha from _PositiveLightmap, white on a mesh; an unbound texture draws white
    if (!base.empty()) m.textures["_BaseMap"] = std::string(base);
    else if (look.texture == 0 && !look.mesh_output && !(six_way && !positive.empty())) m.textures["_BaseMap"] = std::string(kPrefix) + std::string(sprite_name(ParticleSprite::Disc));
    if (!normal.empty() && !six_way) m.textures["_BumpMap"] = std::string(normal);
    if (six_way && !positive.empty()) m.textures["_PositiveLightmap"] = std::string(positive);
    if (six_way && !negative.empty()) m.textures["_NegativeLightmap"] = std::string(negative);
    return m;
}

bool load_sprite(const std::string& reference, assets::Image& out) {
    if (!std::string_view(reference).starts_with(kPrefix)) return false;
    const std::string_view name = std::string_view(reference).substr(kPrefix.size());
    for (std::size_t i = 0; i < std::size(kNames); ++i)
        if (name == kNames[i]) { out = sprite_image(static_cast<ParticleSprite>(i)); return true; }
    return false;
}

}  // namespace jage::vfx
