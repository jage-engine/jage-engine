#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/vegetation/stage.hpp"

namespace jage::vegetation {

namespace {

std::uint32_t half_bits(float v) noexcept {
    // f32 to f16, round to nearest even, finite values of the table only
    const std::uint32_t f = std::bit_cast<std::uint32_t>(v);
    const std::uint32_t sign = (f >> 16) & 0x8000u;
    const std::int32_t e = static_cast<std::int32_t>((f >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t m = f & 0x7FFFFFu;
    if (e >= 31) return sign | 0x7BFFu;
    if (e <= 0) {
        if (e < -10) return sign;
        m |= 0x800000u;
        const std::uint32_t shift = static_cast<std::uint32_t>(14 - e);
        std::uint32_t h = m >> shift;
        const std::uint32_t rest = m & ((1u << shift) - 1u), mid = 1u << (shift - 1);
        if (rest > mid || (rest == mid && (h & 1u) != 0)) ++h;
        return sign | h;
    }
    std::uint32_t h = static_cast<std::uint32_t>(e) << 10 | m >> 13;
    const std::uint32_t rest = m & 0x1FFFu;
    if (rest > 0x1000u || (rest == 0x1000u && (h & 1u) != 0)) ++h;
    return sign | std::min(h, 0x7BFFu);
}

std::int32_t clamp_slope(std::int32_t d, std::uint32_t shift) noexcept { return std::clamp(d >> (shift + 1), -127, 127) + 128; }

}  // namespace

std::uint32_t Ground::code(std::int32_t x, std::int32_t z) const noexcept {
    const std::int64_t at = (static_cast<std::int64_t>(z) + apron) * side + x + apron;
    return at >= 0 && static_cast<std::size_t>(at) < codes.size() ? codes[static_cast<std::size_t>(at)] : 0u;
}

std::uint32_t Ground::quad(std::int32_t x, std::int32_t z) const noexcept {
    const std::int64_t at = (static_cast<std::int64_t>(z) + 1) * quad_side + x + 1;
    const std::uint32_t layer = at >= 0 && static_cast<std::size_t>(at) < quads.size() ? quads[static_cast<std::size_t>(at)] : 255u;
    return layer == 255u || remap.size() != 256 ? layer : remap[layer];
}

std::uint32_t slope_shift(double quantum, double spacing) noexcept {
    if (!(quantum > 0) || !(spacing > 0)) return 0;
    // twice the code difference of a 63 degree slope over one quad
    const double twice = 2.0 * 2.0 * spacing / quantum;
    std::uint32_t s = 0;
    while (s < 15 && twice / std::ldexp(1.0, static_cast<int>(s + 1)) > 127.0) ++s;
    return s;
}

TableBuffer table_buffer(const Table& t, std::uint32_t quads, std::uint32_t shift, std::span<const std::uint8_t> remap) {
    TableBuffer b;
    b.covers_at = kTableHeadWords;
    b.plants_at = b.covers_at + static_cast<std::uint32_t>(t.covers.size()) * kCoverWords;
    b.words.assign(b.plants_at + t.plants.size() * kPlantWords, 0);
    std::uint32_t* w = b.words.data();
    w[0] = static_cast<std::uint32_t>(t.covers.size());
    w[1] = static_cast<std::uint32_t>(t.plants.size());
    w[2] = t.max_places;
    w[3] = quads;
    w[4] = shift;
    w[5] = t.keys;
    w[6] = b.covers_at;
    w[7] = b.plants_at;
    for (std::size_t c = 0; c < t.covers.size(); ++c) {
        std::uint32_t* r = w + b.covers_at + c * kCoverWords;
        const CompiledCover& v = t.covers[c];
        r[0] = v.places | std::uint32_t{v.count} << 8;
        for (std::uint32_t i = 0; i < kCoverPlants; ++i) r[1 + i] = i < v.count ? v.plant[i] | std::uint32_t{v.cumulative[i]} << 16 : 0u;
        for (std::uint32_t l = 0; l < 255; ++l) {
            if (((v.layers[l / 32] >> (l % 32)) & 1u) == 0) continue;
            const std::uint32_t a = remap.size() == 256 ? remap[l] : l;
            if (a < 255) r[kCoverMaskAt + a / 32] |= 1u << (a % 32);
        }
    }
    for (std::size_t p = 0; p < t.plants.size(); ++p) {
        std::uint32_t* r = w + b.plants_at + p * kPlantWords;
        const CompiledPlant& c = t.plants[p];
        const VegetationPlant& v = t.source.plants[p];
        r[0] = c.first_key | std::uint32_t{c.levels} << 16;
        r[1] = c.class_row;
        r[2] = c.layer[0] | std::uint32_t{c.layer[1]} << 16;
        r[3] = c.layer[2] | std::uint32_t{c.layer[3]} << 16;
        r[4] = std::bit_cast<std::uint32_t>(v.min_height);
        r[5] = std::bit_cast<std::uint32_t>(v.max_height);
        r[6] = std::bit_cast<std::uint32_t>(v.mesh_height);
        r[7] = std::bit_cast<std::uint32_t>(v.sink);
        r[8] = std::bit_cast<std::uint32_t>(v.wind);
        r[9] = std::bit_cast<std::uint32_t>(v.variation);
        for (std::uint32_t i = 0; i < kGraphValues; i += 2) r[10 + i / 2] = half_bits(v.values[i]) | half_bits(v.values[i + 1]) << 16;
        r[14] = std::bit_cast<std::uint32_t>(v.lean);
        r[15] = std::bit_cast<std::uint32_t>(v.sway_period);
    }
    return b;
}

namespace {
// One cell's places, dead ones all zero.
void grow_cell(const TableBuffer& table, const Ground& ground, std::uint32_t word, std::uint32_t quads, GrowBlock at, std::uint32_t cell, Record* out) noexcept {
    const std::uint32_t* w = table.words.data();
    const std::uint32_t covers = w[0], max_places = w[2], shift = w[4];
    const std::uint32_t per_axis = blocks_per_axis(quads);
    const std::uint32_t bx = at.block % per_axis, bz = at.block / per_axis;
    const std::uint32_t qx = bx * kBlockSide + cell % kBlockSide, qz = bz * kBlockSide + cell / kBlockSide;
    const Cell c = cell_of(word);
    const bool inside = qx < quads && qz < quads;
    const std::uint32_t type = inside && covers != 0 ? std::min<std::uint32_t>(c.type, covers) : 0u;
    const std::uint32_t* cover = w + table.covers_at + (type == 0 ? 0u : type - 1u) * kCoverWords;
    const std::uint32_t places = type == 0 ? 0u : cover[0] & 0xFFu, count = type == 0 ? 0u : (cover[0] >> 8) & 0xFFu;
    const std::uint32_t total = count == 0 ? 0u : cover[count] >> 16;
    const std::int32_t gx = at.chunk_x * static_cast<std::int32_t>(quads) + static_cast<std::int32_t>(qx), gz = at.chunk_z * static_cast<std::int32_t>(quads) + static_cast<std::int32_t>(qz);
    const std::uint32_t layer = ground.quad(static_cast<std::int32_t>(qx), static_cast<std::int32_t>(qz));
    const std::int32_t c00 = static_cast<std::int32_t>(ground.code(static_cast<std::int32_t>(qx), static_cast<std::int32_t>(qz)));
    const std::int32_t c10 = static_cast<std::int32_t>(ground.code(static_cast<std::int32_t>(qx) + 1, static_cast<std::int32_t>(qz)));
    const std::int32_t c01 = static_cast<std::int32_t>(ground.code(static_cast<std::int32_t>(qx), static_cast<std::int32_t>(qz) + 1));
    const std::int32_t c11 = static_cast<std::int32_t>(ground.code(static_cast<std::int32_t>(qx) + 1, static_cast<std::int32_t>(qz) + 1));
    const std::uint32_t sx = static_cast<std::uint32_t>(clamp_slope((c10 - c00) + (c11 - c01), shift));
    const std::uint32_t sz = static_cast<std::uint32_t>(clamp_slope((c01 - c00) + (c11 - c10), shift));
    const bool grows = type != 0 && c.density != 0 && c.growth != 0 && layer != 255u && ((cover[kCoverMaskAt + (layer >> 5)] >> (layer & 31u)) & 1u) != 0;
    for (std::uint32_t p = 0; p < max_places && p < kMaxPlaces; ++p) {
        const std::uint32_t h1 = hash(gx, gz, p, kSaltLive);
        const bool lives = grows && p < places && (h1 & 0xFFFFu) < ((std::uint32_t{c.density} * 257u * total) >> 16);
        const std::uint32_t pick = ((h1 >> 16) * total) >> 16;
        std::uint32_t plant = 0;
        for (std::uint32_t i = 0; i < kCoverPlants; ++i) plant += i + 1 < count && pick >= (cover[1 + i] >> 16) ? 1u : 0u;
        const std::uint32_t row = cover[1 + std::min(plant, kCoverPlants - 1)] & 0x3FFu;
        const std::uint32_t h2 = hash(gx, gz, p, kSaltPose), h3 = hash(gx, gz, p, kSaltSize);
        const std::int32_t fx = static_cast<std::int32_t>(h2 & 127u), fz = static_cast<std::int32_t>((h2 >> 7) & 127u);
        const std::int32_t rise = fx >= fz ? (c10 - c00) * fx + (c11 - c10) * fz : (c11 - c01) * fx + (c01 - c00) * fz;
        const std::uint32_t height = static_cast<std::uint32_t>(std::clamp(c00 * 256 + rise * 2, 0, 0xFFFFFF));
        Record v;
        v.w[0] = (qx * 128u + static_cast<std::uint32_t>(fx)) | (qz * 128u + static_cast<std::uint32_t>(fz)) << 16;
        v.w[1] = height | ((h2 >> 14) & 0xFFu) << 24;
        v.w[2] = row | (at.slot & 0xFu) << 10 | ((h2 >> 22) & 0xFFu) << 14 | (h3 & 0xFFu) << 22 | static_cast<std::uint32_t>(c.bits & kStillBit) << 30;
        v.w[3] = c.growth | sx << 8 | sz << 16 | (layer & 0xFFu) << 24;
        out[p] = lives ? v : Record{};
    }
}
}  // namespace

void grow_block(const TableBuffer& table, const Ground& ground, std::span<const std::uint32_t> page, std::uint32_t quads, GrowBlock at, std::span<Record> out) noexcept {
    const std::uint32_t max_places = table.words[2];
    for (std::uint32_t cell = 0; cell < kBlockCells; ++cell) grow_cell(table, ground, cell < page.size() ? page[cell] : 0u, quads, at, cell, out.data() + static_cast<std::size_t>(cell) * max_places);
}

void grow_casters(const TableBuffer& table, const Ground& ground, std::span<const std::uint32_t> page, std::uint32_t quads, GrowBlock at, std::span<const std::uint8_t> cover_casts,
                  std::span<const std::uint8_t> plant_casts, std::vector<Record>& out) {
    out.clear();
    const std::uint32_t covers = table.words[0], places = std::min(table.words[2], kMaxPlaces);
    for (std::uint32_t cell = 0; cell < kBlockCells && cell < page.size(); ++cell) {
        const Cell c = cell_of(page[cell]);
        const std::uint32_t type = std::min<std::uint32_t>(c.type, covers);
        if (type == 0 || c.density == 0 || c.growth == 0 || type > cover_casts.size() || cover_casts[type - 1] == 0) continue;
        Record grown[kMaxPlaces];
        grow_cell(table, ground, page[cell], quads, at, cell, grown);
        for (std::uint32_t p = 0; p < places; ++p)
            if (record_lives(grown[p]) && record_plant(grown[p]) < plant_casts.size() && plant_casts[record_plant(grown[p])] != 0) out.push_back(grown[p]);
    }
}

float density_at(float density, float distance) noexcept {
    const float u = std::clamp((distance - 12.0f) / 12.0f, 0.0f, 1.0f);
    return 1.0f + (std::clamp(density, 0.0f, 1.0f) - 1.0f) * u * u * (3.0f - 2.0f * u);
}

GridEye grid_eye(double eye_x, double eye_z, double origin_x, double origin_z, double chunk_side) noexcept {
    const double side = chunk_side > 0 ? chunk_side : 1.0;
    const double ux = (eye_x - origin_x) / side, uz = (eye_z - origin_z) / side;
    const auto units = [](double u) { return core::saturate_cast<std::uint32_t>(std::clamp(std::floor((u - std::floor(u)) * kEyeUnits), 0.0, static_cast<double>(kEyeUnits - 1))); };
    return GridEye{core::saturate_cast<std::int32_t>(std::floor(ux)), core::saturate_cast<std::int32_t>(std::floor(uz)), units(ux), units(uz)};
}

CullFrame cull_frame(const Table& table, const Resident& resident, const FrameInputs& in) {
    CullFrame f;
    f.quads = resident.quads();
    f.keys = table.keys;
    f.max_places = table.max_places;
    const double side = in.chunk_side > 0 ? in.chunk_side : 1.0;
    const GridEye eye = grid_eye(in.eye_x, in.eye_z, in.origin_x, in.origin_z, side);
    f.eye_chunk_x = eye.chunk_x;
    f.eye_chunk_z = eye.chunk_z;
    f.eye_x = eye.x;
    f.eye_z = eye.z;
    for (std::uint32_t s = 0; s < kSlots; ++s) {
        const Slot& slot = resident.slot(s);
        f.slot_dx[s] = slot.used ? slot.x - f.eye_chunk_x : 4;
        f.slot_dz[s] = slot.used ? slot.z - f.eye_chunk_z : 4;
    }
    const double units = kEyeUnits / side;
    const float scale = std::clamp(in.reach_scale, 0.0f, 1.0f);
    const auto squared = [&](double metres) { const double q = std::min(std::floor(metres * units), static_cast<double>(kReachLimit)); return core::saturate_cast<std::uint32_t>(q * q); };
    // no clamp, a lower plant meets it nearer: the square over 2^shift, all ones past what 15 of them hold
    const auto wide = [&](double metres, std::uint8_t& shift) {
        const double q = std::floor(std::max(0.0, metres) * units), square = q * q;
        shift = 0;
        while (shift < 15 && !(std::ldexp(square, -shift) < 4294967295.0)) ++shift;
        return core::saturate_cast<std::uint32_t>(std::min(std::ldexp(square, -shift), 4294967295.0));
    };
    double greatest = 0;
    f.plants.resize(table.plants.size());
    for (std::size_t p = 0; p < table.plants.size(); ++p) {
        const VegetationPlant& v = table.source.plants[p];
        PlantFrame& o = f.plants[p];
        const double reach = static_cast<double>(v.reach) * static_cast<double>(scale);
        const double limit = in.limits.size() == table.plants.size() ? std::clamp(static_cast<double>(in.limits[p]), 0.0, reach) : reach;
        greatest = std::max(greatest, limit);
        o.reach2 = squared(limit);
        o.least = least_height(v);
        if (in.limits.size() == table.plants.size()) o.pixel_d2 = wide(static_cast<double>(in.limits[p]), o.shift[kMaxLevels - 1]);
        o.caster2 = squared(std::min(static_cast<double>(v.caster_reach) * static_cast<double>(scale), limit));
        o.step2 = std::max<std::uint32_t>(1u, (squared(reach) + kKeepSteps - 1) / kKeepSteps);
        o.first_key = table.plants[p].first_key;
        o.levels = table.plants[p].levels;
        o.own = table.plants[p].own;
        const bool given = in.switches.size() == table.plants.size(), settled = in.settled.size() == table.plants.size();
        double before = 0;  // metres to the own level's switch before
        for (std::uint32_t l = 0; l + 1 < kMaxLevels; ++l) {
            const bool has = l + 1 < o.levels, own = o.own && has;
            const float from = own ? v.own_levels[l].from : 0.0f;
            const double named = static_cast<double>(from > 0 ? from : given ? in.switches[p][l] : v.reach) * static_cast<double>(scale), at = std::max(named, before);
            o.by_height[l] = has && given && !(from > 0) && !(settled && in.settled[p][l]);
            // a switch in metres past the reach never comes, one by height comes there for a lower plant
            const bool comes = has && (!own || o.by_height[l] || at < reach);
            o.level_d2[l] = o.band_d2[l] = !comes ? 0xFFFFFFFFu : o.by_height[l] ? wide(at, o.shift[l]) : squared(at);
            if (!own) continue;
            if (o.level_d2[l] == 0xFFFFFFFFu) { before = std::numeric_limits<double>::infinity(); continue; }
            // the band ends at the switch, a quarter of its distance wide and at most the row's fade; that of a switch past the reach starts at the reach
            const double width = v.fade > 0 ? std::min(static_cast<double>(v.fade) * static_cast<double>(scale), at * 0.25) : at * 0.25;
            const double start = std::floor(std::max({before, at - width, at >= reach ? reach : 0.0}) * units);
            o.band_d2[l] = std::min(o.level_d2[l], core::saturate_cast<std::uint32_t>(std::ldexp(start * start, -o.shift[l])));
            before = at;
            const std::uint32_t one_of = v.own_levels[l].share;
            o.ranks[l] = (256u + one_of / 2u) / one_of - 1u;
        }
        // the steps span the drawn reach, which the ring's limit may cut
        const double drawn = std::min(reach, static_cast<double>(kReachLimit) / units);
        const double full = std::min(static_cast<double>(v.full) * static_cast<double>(scale), drawn), fade = std::min(static_cast<double>(v.fade) * static_cast<double>(scale), drawn);
        const double fade_start = std::max(full, drawn - fade);
        for (std::uint32_t k = 0; k < kKeepSteps; ++k) {
            // the step's far end in metres: every place to `full`, the far share at the fade's start, none at the reach
            const double d = drawn * std::sqrt(static_cast<double>(k + 1) / kKeepSteps);
            double share = 1;
            if (d > full) share = fade_start > full ? 1.0 + (static_cast<double>(v.far_share) - 1.0) * std::clamp((d - full) / (fade_start - full), 0.0, 1.0) : static_cast<double>(v.far_share);
            if (fade > 0) share *= std::clamp((drawn - d) / fade, 0.0, 1.0);
            share *= static_cast<double>(density_at(in.density, static_cast<float>(d)));
            o.keep[k] = core::saturate_cast<std::uint8_t>(std::clamp(std::round(share * 256.0) - 1.0, 0.0, 255.0));
        }
    }
    f.reach_q = core::saturate_cast<std::uint32_t>(std::sqrt(static_cast<double>(squared(greatest))));
    return f;
}

std::vector<std::uint32_t> frame_words(const CullFrame& f) {
    std::vector<std::uint32_t> w(kFrameHeadWords + f.plants.size() * kPlantFrameWords, 0);
    w[0] = f.eye_x;
    w[1] = f.eye_z;
    w[2] = f.reach_q;
    w[3] = f.quads;
    w[4] = f.keys;
    w[5] = static_cast<std::uint32_t>(f.plants.size());
    w[25] = static_cast<std::uint32_t>(f.level_dx);
    w[26] = static_cast<std::uint32_t>(f.level_dz);
    for (std::uint32_t s = 0; s < kSlots; ++s) {
        w[6 + s * 2] = static_cast<std::uint32_t>(f.slot_dx[s]);
        w[7 + s * 2] = static_cast<std::uint32_t>(f.slot_dz[s]);
    }
    for (std::size_t p = 0; p < f.plants.size(); ++p) {
        std::uint32_t* o = w.data() + kFrameHeadWords + p * kPlantFrameWords;
        const PlantFrame& v = f.plants[p];
        o[0] = v.reach2;
        o[1] = v.caster2;
        o[2] = v.step2;
        for (std::uint32_t l = 0; l + 1 < kMaxLevels; ++l) o[3 + l] = v.level_d2[l];
        o[6] = v.first_key;
        o[7] = v.levels;
        std::memcpy(o + 8, v.keep, kKeepSteps);
        o[28] = v.least;
        o[29] = std::uint32_t{v.shift[kMaxLevels - 1]} << (4 * (kMaxLevels - 1));
        o[30] = v.pixel_d2;
        for (std::uint32_t l = 0; l + 1 < kMaxLevels; ++l) {
            o[24 + l] = v.band_d2[l];
            o[27] |= v.ranks[l] << (8 * l);
            o[28] |= v.by_height[l] ? 1u << (17 + l) : 0u;
            o[29] |= std::uint32_t{v.shift[l]} << (4 * l);
        }
        o[27] |= v.own ? 1u << 24 : 0u;
    }
    return w;
}

namespace {
std::uint32_t held_distance2(const CullFrame& f, std::int32_t dx, std::int32_t dz, std::uint32_t live) noexcept {
    if (f.level_dx == 0 && f.level_dz == 0) return live;
    const auto x = static_cast<std::uint32_t>(std::clamp(dx + f.level_dx, -46340, 46340));
    const auto z = static_cast<std::uint32_t>(std::clamp(dz + f.level_dz, -46340, 46340));
    return x * x + z * z;
}
}  // namespace

std::uint32_t place_key(const CullFrame& f, const Record& r) noexcept {
    if (!record_lives(r) || f.plants.empty() || f.quads == 0) return kNoKey;
    const std::uint32_t slot = std::min(record_slot(r), kSlots - 1);
    const std::int32_t px = static_cast<std::int32_t>(record_x(r) * 256u / f.quads), pz = static_cast<std::int32_t>(record_z(r) * 256u / f.quads);
    const std::int32_t dx = f.slot_dx[slot] * static_cast<std::int32_t>(kEyeUnits) + px - static_cast<std::int32_t>(f.eye_x);
    const std::int32_t dz = f.slot_dz[slot] * static_cast<std::int32_t>(kEyeUnits) + pz - static_cast<std::int32_t>(f.eye_z);
    const std::uint32_t ax = static_cast<std::uint32_t>(dx < 0 ? -dx : dx), az = static_cast<std::uint32_t>(dz < 0 ? -dz : dz);
    if (ax > f.reach_q || az > f.reach_q) return kNoKey;
    const std::uint32_t d2 = ax * ax + az * az;
    const PlantFrame& p = f.plants[std::min<std::size_t>(record_plant(r), f.plants.size() - 1)];
    const std::uint32_t level = kept_level(p, r, d2, held_distance2(f, dx, dz, d2));
    return level == kNoLevel ? kNoKey : p.first_key + level;
}

std::uint32_t kept_level(const PlantFrame& p, const Record& r, std::uint32_t d2, std::uint64_t level_d2) noexcept {
    if (d2 > p.reach2 || past_pixels(p, height_share(p.least, r), d2)) return kNoLevel;
    const PlaceLevel at = place_level(p, r, level_d2);
    return at.rank > p.keep[std::min(kKeepSteps - 1, d2 / p.step2)] ? kNoLevel : at.level;
}

PlantFrame scaled_switches(PlantFrame p, double error) noexcept {
    if (!(error > 1)) return p;
    for (std::uint32_t l = 0; l + 1 < p.levels && l + 1 < kMaxLevels; ++l) {
        if (p.level_d2[l] == 0xFFFFFFFFu) continue;
        p.level_d2[l] = static_cast<std::uint32_t>(p.level_d2[l] / (error * error));
        p.band_d2[l] = static_cast<std::uint32_t>(p.band_d2[l] / (error * error));
    }
    return p;
}

std::uint32_t least_height(const VegetationPlant& v) noexcept {
    return v.max_height > 0 ? core::saturate_cast<std::uint32_t>(std::clamp(std::round(static_cast<double>(v.min_height) / static_cast<double>(v.max_height) * kWholeHeight), 0.0, static_cast<double>(kWholeHeight))) : kWholeHeight;
}

std::uint32_t height_share(std::uint32_t least, const Record& r) noexcept {
    const std::uint32_t size = record_size(r);
    return (least * (255u - size) + kWholeHeight * size) * record_growth(r) / 65025u;
}

namespace {
// the greatest height's squared distance d2 * 2^shift at a height share: times the share's square in 1/65536, all ones past 32 bits
std::uint32_t at_height(std::uint32_t d2, std::uint32_t shift, std::uint32_t height) noexcept {
    if (d2 == 0xFFFFFFFFu) return d2;
    const std::uint32_t share = (height * (height >> 1)) >> 15, v = (d2 >> 16) * share + (((d2 & 0xFFFFu) * share) >> 16);
    return v > (0xFFFFFFFFu >> shift) ? 0xFFFFFFFFu : v << shift;
}
std::uint32_t level_at(const PlantFrame& p, std::uint32_t l, std::uint32_t height) noexcept { return p.by_height[l] ? at_height(p.level_d2[l], p.shift[l], height) : p.level_d2[l]; }
std::uint32_t band_at(const PlantFrame& p, std::uint32_t l, std::uint32_t height) noexcept { return p.by_height[l] ? at_height(p.band_d2[l], p.shift[l], height) : p.band_d2[l]; }
// the squared distance of a place's own switch in the band of switch l
std::uint32_t own_switch(const PlantFrame& p, const Record& r, std::uint32_t l, std::uint32_t height) noexcept {
    const std::uint32_t band = band_at(p, l, height), span = level_at(p, l, height) - band, size = record_size(r);
    return band + (span >> 8) * size + (((span & 255u) * size) >> 8);
}
}  // namespace

bool past_pixels(const PlantFrame& p, std::uint32_t height, std::uint64_t d2) noexcept {
    return p.pixel_d2 != 0xFFFFFFFFu && d2 > at_height(p.pixel_d2, p.shift[kMaxLevels - 1], height);
}

std::uint32_t camera_level(const PlantFrame& p, std::uint32_t height, std::uint64_t d2) noexcept {
    std::uint32_t level = 0;
    for (std::uint32_t l = 0; l + 1 < kMaxLevels; ++l) level += d2 > level_at(p, l, height) ? 1u : 0u;
    return std::min(level, p.levels - 1);
}

PlaceLevel place_level(const PlantFrame& p, const Record& r, std::uint64_t d2) noexcept {
    const std::uint32_t height = height_share(p.least, r);
    if (!p.own) return {camera_level(p, height, d2), record_rank(r)};
    std::uint32_t level = 0, ranks = 255, at = 0;  // at: a switch by height comes no nearer than the one in metres before it
    for (std::uint32_t l = 0; l + 1 < p.levels && l + 1 < kMaxLevels; ++l) {
        at = std::max(at, own_switch(p, r, l, height));
        if (d2 > at) { ++level; ranks = p.ranks[l]; }
    }
    if (record_rank(r) > ranks) return {kNoLevel, 255};
    return {std::min(level, p.levels - 1), record_rank(r) * 256u / (ranks + 1u)};
}

float rank_fade(const PlantFrame& p, std::uint32_t rank, std::uint32_t d2) noexcept {
    const std::uint32_t k = std::min(kKeepSteps - 1, d2 / p.step2);
    const float band = std::min(kRankBand, 256.0f - static_cast<float>(rank));
    const auto height = [&](std::uint32_t step) {
        return std::clamp(static_cast<float>(p.keep[step]) + 1.0f - static_cast<float>(rank), 0.0f, band);
    };
    const float a = height(k), b = height(std::min(k + 1, kKeepSteps - 1));
    if (a == b) return a / band;
    const float t = static_cast<float>(d2 - k * p.step2) / static_cast<float>(p.step2);
    return (a + (b - a) * t) / band;
}

float level_growth(const PlantFrame& p, const Record& r, std::uint64_t d2) noexcept {
    if (!p.own) return 1;
    float share = 1;
    const float d = std::sqrt(static_cast<float>(d2));
    const std::uint32_t height = height_share(p.least, r);
    std::uint32_t at = 0;
    for (std::uint32_t l = 0; l + 1 < p.levels && l + 1 < kMaxLevels; ++l) {
        at = std::max(at, own_switch(p, r, l, height));
        const std::uint32_t band = band_at(p, l, height), end = level_at(p, l, height);
        if (band == end) continue;
        const float window = (std::sqrt(static_cast<float>(end)) - std::sqrt(static_cast<float>(band))) * kLevelFadeFraction;
        if (window <= 0) continue;
        share = std::min(share, std::fabs(d - std::sqrt(static_cast<float>(at))) / window);
    }
    return share;
}

std::uint64_t place_distance2(const GridEye& eye, std::int32_t chunk_x, std::int32_t chunk_z, std::uint32_t quads, const Record& r) noexcept {
    const std::uint32_t side = std::max(quads, 1u);
    const std::int64_t dx = (std::int64_t{chunk_x} - eye.chunk_x) * kEyeUnits + std::int64_t{record_x(r) * 256u / side} - eye.x;
    const std::int64_t dz = (std::int64_t{chunk_z} - eye.chunk_z) * kEyeUnits + std::int64_t{record_z(r) * 256u / side} - eye.z;
    return static_cast<std::uint64_t>(dx * dx) + static_cast<std::uint64_t>(dz * dz);
}

SquaredSpan block_distance2(const GridEye& eye, std::int32_t chunk_x, std::int32_t chunk_z, std::uint32_t quads, std::uint32_t block) noexcept {
    const std::uint32_t side = std::max(quads, 1u), per = blocks_per_axis(side);
    SquaredSpan s;
    const auto axis = [&](std::int32_t chunk, std::int32_t eye_chunk, std::uint32_t at, std::uint32_t first) {
        const std::int64_t base = (std::int64_t{chunk} - eye_chunk) * kEyeUnits - at;
        const std::int64_t lo = base + std::int64_t{first} * kBlockSide * kEyeUnits / side, hi = base + std::int64_t{first + 1} * kBlockSide * kEyeUnits / side;
        const std::int64_t near = lo > 0 ? lo : hi < 0 ? -hi : 0, far = std::max(lo < 0 ? -lo : lo, hi < 0 ? -hi : hi);
        s.least += static_cast<std::uint64_t>(near * near);
        s.greatest += static_cast<std::uint64_t>(far * far);
    };
    axis(chunk_x, eye.chunk_x, eye.x, block % per);
    axis(chunk_z, eye.chunk_z, eye.z, block / per);
    return s;
}

std::uint32_t caster_keep(const PlantFrame& p, std::uint64_t d2) noexcept {
    if (p.caster2 == 0 || d2 > p.caster2) return kNoKeep;
    return p.keep[std::min<std::uint64_t>(kKeepSteps - 1, d2 / p.step2)];
}

void cull(const CullFrame& f, std::span<const BlockRef> blocks, Lists& out) {
    JAGE_PROFILE_ZONE("vegetation.cull-cpu", "vegetation");
    // per block the kept places by key, then concatenated in block order: the same lists on one thread or many
    std::vector<std::vector<std::pair<std::uint32_t, Record>>> kept(blocks.size());
    const auto run = [&](std::size_t begin, std::size_t end) {
        for (std::size_t b = begin; b < end; ++b)
            for (const Record& r : blocks[b].candidates)
                if (const std::uint32_t k = place_key(f, r); k != kNoKey) kept[b].emplace_back(k, r);
    };
    if (jobs::started() && blocks.size() > 8) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = "vegetation.cull";
        d.subsystem = "vegetation";
        d.count = blocks.size();
        d.batch = 8;
        d.signal = &done;
        d.fn = run;
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
    } else {
        run(0, blocks.size());
    }
    out.counts.assign(f.keys, 0);
    for (const auto& list : kept) for (const auto& [k, r] : list) ++out.counts[std::min(k, f.keys - 1)];
    out.offsets.assign(f.keys, 0);
    for (std::uint32_t k = 1; k < f.keys; ++k) out.offsets[k] = out.offsets[k - 1] + out.counts[k - 1];
    out.instances.assign(f.keys == 0 ? 0 : out.offsets.back() + out.counts.back(), Record{});
    std::vector<std::uint32_t> at = out.offsets;
    for (const auto& list : kept) for (const auto& [k, r] : list) out.instances[at[std::min(k, f.keys - 1)]++] = r;
}

void CpuStage::reset(const Table& table, std::uint32_t quads, std::uint32_t shift, std::span<const std::uint8_t> remap) {
    table_ = table_buffer(table, quads, shift, remap);
    quads_ = quads;
    max_places_ = table.max_places;
    for (auto& s : slots_) s.clear();
    generation_.fill(0);
}

void CpuStage::grow(const Resident& resident, std::uint32_t slot, std::span<const std::uint32_t> pages, const Ground& ground) {
    JAGE_PROFILE_ZONE("vegetation.grow-cpu", "vegetation");
    const Slot& s = resident.slot(slot);
    const std::uint32_t blocks = resident.pages(), per = kBlockCells * max_places_;
    std::vector<Record>& store = slots_[slot];
    std::vector<std::uint32_t> all;
    if (!s.used || generation_[slot] != s.generation || store.size() != static_cast<std::size_t>(blocks) * per) {
        store.assign(s.used ? static_cast<std::size_t>(blocks) * per : 0u, Record{});
        generation_[slot] = s.generation;
        all.resize(s.used ? blocks : 0u);
        for (std::uint32_t b = 0; b < all.size(); ++b) all[b] = b;
        pages = all;
    }
    if (!s.used || max_places_ == 0) return;
    const auto run = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            const std::uint32_t b = pages[i];
            grow_block(table_, ground, std::span<const std::uint32_t>(s.cells).subspan(static_cast<std::size_t>(b) * kBlockCells, kBlockCells), quads_, GrowBlock{s.x, s.z, slot, b},
                       std::span<Record>(store).subspan(static_cast<std::size_t>(b) * per, per));
        }
    };
    if (jobs::started() && pages.size() > 4) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = "vegetation.grow";
        d.subsystem = "vegetation";
        d.count = pages.size();
        d.batch = 4;
        d.signal = &done;
        d.fn = run;
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
    } else {
        run(0, pages.size());
    }
    grown_ += pages.size();
}

std::span<const Record> CpuStage::block(std::uint32_t slot, std::uint32_t block) const noexcept {
    const std::size_t per = static_cast<std::size_t>(kBlockCells) * max_places_;
    const std::vector<Record>& store = slots_[slot];
    if (static_cast<std::size_t>(block + 1) * per > store.size()) return {};
    return std::span<const Record>(store).subspan(block * per, per);
}

}  // namespace jage::vegetation
