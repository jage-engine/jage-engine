#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

// Skin shading diffusion profiles, Burley tap tables, lookup bands and GPU record overlay (manual 15, "Skin shading").
namespace jage::ecs { class World; }
namespace jage::renderer {

struct GpuMaterial;
class TextureStore;

struct DiffusionProfileTag { static constexpr std::string_view name = "diffusion-profile"; };

// Skin scattering tier (manual 15, "Skin shading"): pre-integrated lookup, or screen-space Burley with 8 or 16 taps.
enum class SkinScatterTier : std::uint8_t { Lookup = 0, Medium = 1, High = 2 };
[[nodiscard]] bool parse_skin_scatter_tier(std::string_view name, SkinScatterTier& out) noexcept;
[[nodiscard]] std::string_view skin_scatter_tier_name(SkinScatterTier tier) noexcept;
[[nodiscard]] std::uint32_t skin_scatter_taps(SkinScatterTier tier) noexcept;

inline constexpr std::uint32_t kMaxDiffusionProfiles = 8;
inline constexpr std::uint32_t kSkinLookupWidth = 64;
inline constexpr std::uint32_t kSkinLookupBandHeight = 32;
inline constexpr std::uint32_t kSkinLookupHeight = kMaxDiffusionProfiles * kSkinLookupBandHeight;
inline constexpr float kSkinMaxCurvature = 200.0f;
inline constexpr float kMaxScatterDistance = 0.1f;
inline constexpr float kDefaultSkinLobeSharp = 0.75f;
inline constexpr float kDefaultSkinLobeBroad = 1.25f;
inline constexpr float kDefaultSkinLobeMix = 0.15f;
inline constexpr std::uint32_t kSkinDebugView = 29;
inline constexpr std::uint32_t kSkinOverlayZeroDistanceBit = 1u << 16;

// Diffusion profile asset (`profiles/<name>.diffusion.json`, format `jage-diffusion-profile`, version 1).
struct DiffusionProfile {
    schema::Vec3 scatter_color{1.0f, 0.37f, 0.19f};
    float scatter_distance = 0.00105f;
    schema::Vec3 transmission_tint{1.0f, 1.0f, 1.0f};
    schema::Vec2 thickness_remap{0.0f, 0.025f};

    bool operator==(const DiffusionProfile& o) const noexcept {
        return scatter_color.x == o.scatter_color.x && scatter_color.y == o.scatter_color.y && scatter_color.z == o.scatter_color.z &&
               scatter_distance == o.scatter_distance &&
               transmission_tint.x == o.transmission_tint.x && transmission_tint.y == o.transmission_tint.y && transmission_tint.z == o.transmission_tint.z &&
               thickness_remap.x == o.thickness_remap.x && thickness_remap.y == o.thickness_remap.y;
    }

    [[nodiscard]] bool validate(std::string& error) const;
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
    [[nodiscard]] std::string to_canonical_json() const;
    [[nodiscard]] std::array<float, 3> effective_d() const noexcept;
    [[nodiscard]] bool is_zero_distance() const noexcept;
};

// Ensures the DiffusionProfile schema type is registered in the calling binary.
void link_skin_types() noexcept;

// Christensen and Burley (2015) normalized diffusion reflectance, CDF, exact inverse CDF and transmittance.
[[nodiscard]] double burley_profile(double r, double d) noexcept;
[[nodiscard]] double burley_cdf(double r, double d) noexcept;
[[nodiscard]] double burley_inverse_cdf(double u, double d) noexcept;
[[nodiscard]] std::array<float, 3> burley_transmittance(float thickness_m, const DiffusionProfile& profile) noexcept;

// One importance-sampled disk tap for screen-space Burley scattering.
struct SkinTap {
    float radius = 0;
    float angle = 0;
    float weight[3] = {0, 0, 0};
};

// Precomputed tap table per profile slot (8 taps at medium, 16 at high).
struct SkinTapTable {
    static constexpr std::uint32_t kMaxTaps = 16;
    std::uint32_t count = 0;
    std::uint32_t delta_mask = 0;  // bit c set when d_c <= 0 or table weights underflow
    float d[3] = {0, 0, 0};
    float d_max = 0;
    std::array<SkinTap, kMaxTaps> taps{};
};

[[nodiscard]] SkinTapTable build_skin_tap_table(const DiffusionProfile& profile, std::uint32_t tap_count) noexcept;
// Evaluates one tap weight at true 3D distance with r_3d = max(dist_3d, r_k); delta channels return 0.
[[nodiscard]] std::array<float, 3> evaluate_skin_tap_weight(const SkinTapTable& table, std::uint32_t tap_index, float dist_3d) noexcept;

// Integrates one 64 x 32 sRGB RGBA8 pre-integrated skin band from the Burley profile (runs on jage::jobs when started).
void integrate_skin_lookup_band(const DiffusionProfile& profile, std::span<std::uint8_t> rgba8_out) noexcept;

// Unpacked view of the 16 words skin overlays onto GpuMaterial (particle block plus height_transition and basemap_distance).
struct GpuSkinOverlay {
    std::uint32_t thickness_map = 0;
    std::uint32_t thickness_sampler = 0;
    std::uint32_t lookup_texture = 0;
    std::uint32_t lookup_sampler = 0;
    std::uint32_t slot = 0;
    std::uint32_t delta_mask = 0;
    bool zero_distance = false;
    float lobe_sharp = kDefaultSkinLobeSharp;
    float lobe_broad = kDefaultSkinLobeBroad;
    float lobe_mix = kDefaultSkinLobeMix;
    float d[3] = {0, 0, 0};
    float transmission_tint[3] = {1, 1, 1};
    float thickness_remap[2] = {0, 0.025f};
};

void write_skin_overlay(GpuMaterial& record, const GpuSkinOverlay& overlay) noexcept;
[[nodiscard]] GpuSkinOverlay read_skin_overlay(const GpuMaterial& record) noexcept;

struct DiffusionProfileSlot {
    bool used = false;
    std::uint32_t users = 0;
    std::string key;
    DiffusionProfile profile;
    SkinTapTable taps_medium;
    SkinTapTable taps_high;
    std::array<std::uint8_t, kSkinLookupWidth * kSkinLookupBandHeight * 4> band_rgba8{};
};

// Holds named diffusion profiles and up to 8 active slots counted by loaded materials, plus the 64 x 256 lookup image.
class DiffusionProfileStore {
public:
    DiffusionProfileStore();

    // Stores or updates a named profile; if a slot already holds `key`, rebuilds its taps and lookup band (returns true when updated).
    bool bind(std::string_view key, const DiffusionProfile& profile, std::uint32_t* updated_slot = nullptr);
    void bind_alias(std::string_view alias, std::string_view canonical);
    [[nodiscard]] std::string_view canonical_key(std::string_view key) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const DiffusionProfile* find_known(std::string_view key) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::int32_t find_slot(std::string_view key) const noexcept;

    // Acquires a refcounted slot (0..7) for a loaded material; returns false and emits a renderer Error when 8 slots are already full.
    [[nodiscard]] bool acquire_slot(std::string_view key, const DiffusionProfile& profile, std::uint32_t& out_slot, std::string_view material_key);
    void release_slot(std::uint32_t index) noexcept;

    [[nodiscard]] std::uint32_t slot_count() const noexcept;
    [[nodiscard]] const DiffusionProfileSlot* slot(std::uint32_t index) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::uint8_t> lookup_pixels() const noexcept JAGE_LIFETIMEBOUND { return lookup_pixels_; }
    [[nodiscard]] std::uint32_t lookup_texture() const noexcept { return lookup_texture_; }
    [[nodiscard]] std::uint32_t lookup_sampler() const noexcept { return lookup_sampler_; }
    [[nodiscard]] bool lookup_dirty() const noexcept { return lookup_dirty_; }
    void sync_lookup(TextureStore& textures);

private:
    void populate_slot(std::uint32_t index, std::string_view key, const DiffusionProfile& profile);

    std::map<std::string, DiffusionProfile, std::less<>> known_;
    std::map<std::string, std::string, std::less<>> aliases_;
    std::array<DiffusionProfileSlot, kMaxDiffusionProfiles> slots_{};
    std::vector<std::uint8_t> lookup_pixels_;
    std::uint32_t lookup_texture_ = 0;
    std::uint32_t lookup_sampler_ = 0;
    bool lookup_dirty_ = true;
};

}  // namespace jage::renderer

JAGE_SCHEMA_TRAITS(jage::renderer::DiffusionProfile);
