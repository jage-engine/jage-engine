// Per-frame terrain sample directory block and world-space compute probe (manual 42, "Sampling the surface from a mesh graph").
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/rhi/rhi.hpp"
#include "render_impl.hpp"

namespace jage::terrain {
namespace r = rhi;
namespace rn = renderer;

namespace {
constexpr std::uint32_t kSampleVersion = 1u;
constexpr std::uint32_t kSampleFlagFar = 1u;
constexpr std::uint32_t kSampleFlagLayers = 2u;
constexpr std::uint32_t kSampleFlagColourMap = 4u;
constexpr std::uint32_t kSampleHeaderWords = 112u;
constexpr std::uint32_t kSampleNearHeaderWord = 32u;
constexpr std::uint32_t kSampleFarHeaderWord = 72u;
constexpr std::uint32_t kSampleEmptyEntry = 0xFFFFFFFFu;
constexpr std::uint32_t kMaxGridSide = 65535u;
constexpr std::uint64_t kSampleRecordBytes = std::uint64_t{r::gles::kRecordWidth} * r::gles::kRecordTexelBytes * 2048u;  // one record texture
}  // namespace

void TerrainRenderer::Impl::build_sample_words(rn::Renderer& renderer, const rn::RenderSettings& settings, std::vector<std::uint32_t>& words,
                                               std::uint32_t* collisions_out) {
    words.clear();
    if (!settings.terrain || settings.terrain_sample == rn::TerrainSample::Off || orphaned) return;

    Impl* far = (far_of != nullptr && !far_of->orphaned) ? far_of : nullptr;
    const bool has_far = far != nullptr;
    const bool has_far_resident = has_far && far->stats.resident != 0;
    if (stats.resident == 0 && !has_far_resident) return;

    if (grid.count_x > kMaxGridSide || grid.count_z > kMaxGridSide || (has_far && (far->grid.count_x > kMaxGridSide || far->grid.count_z > kMaxGridSide))) {
        if (!warned_grid_overflow) {
            warned_grid_overflow = true;
            core::emit(core::Severity::Error, "terrain", "terrain sample block skipped: world grid exceeds 65535 chunks per side");
        }
        return;
    }

    const rn::GpuMaterial* rec = record().record;
    if (rec == nullptr) return;
    // a texture slots device reads the textures through each material's window and the layer records from the sample's own buffer
    const bool tables = dev.capabilities().binding != r::BindingModel::TextureSlots;
    if (tables && !aliases_ready) {
        auto alias_tex = [&](std::uint32_t idx, std::uint32_t& out_idx) -> bool {
            if (idx == 0u) { out_idx = 0u; return true; }
            const std::uint32_t a = dev.bindless_alias(idx, r::kBindlessGlobalWindow);
            if (a == r::kInvalidBindless) {
                if (!warned_tex_full) {
                    warned_tex_full = true;
                    core::emit(core::Severity::Warning, "terrain", "terrain sample block skipped: bindless texture global range has no free entry");
                }
                return false;
            }
            out_idx = a;
            return true;
        };
        if (layered) {
            if (!alias_tex(rec->splat_array, alias_splat) || !alias_tex(rec->normal_array, alias_normal) || !alias_tex(rec->base_map, alias_colour) ||
                !alias_tex((rec->flags & rn::kMaskMap) != 0u ? rec->mask_array : 0u, alias_mask))
                return;
            alias_image = 0u;
        } else {
            alias_splat = alias_normal = alias_colour = alias_mask = 0u;
            if (!alias_tex(rec->base_map, alias_image)) return;
        }
        aliases_ready = true;
        warned_tex_full = false;
    }

    const std::uint32_t mode = settings.terrain_sample == rn::TerrainSample::Colour ? 1u : 2u;
    const bool colour_map = tables ? alias_colour != 0u : layered && rec->base_map != 0u;
    const std::uint32_t block_flags = (has_far ? kSampleFlagFar : 0u) | (layered ? kSampleFlagLayers : 0u) | (colour_map ? kSampleFlagColourMap : 0u);
    std::uint32_t dir_w = 8u;
    while (dir_w < 64u && dir_w * dir_w < slots) dir_w *= 2u;

    const r::BufferHandle lbuf = layered && tables ? rnd.materials().terrain_layer_buffer() : r::BufferHandle{};
    const std::uint32_t lbuf_idx = lbuf.valid() ? dev.bindless_index(lbuf) : r::kInvalidBindless;
    if (layered && tables && lbuf_idx == r::kInvalidBindless) {
        if (!warned_buf_full) {
            warned_buf_full = true;
            core::emit(core::Severity::Warning, "terrain", "terrain sample block skipped: bindless buffer table has no entry for terrain layers");
        }
        return;
    }
    warned_buf_full = false;

    const std::size_t near_dir_words = static_cast<std::size_t>(dir_w) * dir_w * 2u;
    const std::size_t far_dir_words = has_far ? static_cast<std::size_t>(far->grid.count_x) * far->grid.count_z : 0u;
    words.assign(kSampleHeaderWords + near_dir_words + far_dir_words, 0u);

    words[0] = kSampleVersion;
    words[1] = mode;
    words[2] = block_flags;
    words[3] = dir_w;
    words[4] = grid.count_x | (grid.count_z << 16u);
    words[5] = has_far ? (far->grid.count_x | (far->grid.count_z << 16u)) : 0u;
    words[6] = (layered && lbuf_idx != r::kInvalidBindless) ? (lbuf_idx + 1u) : 0u;
    words[7] = layered ? rec->terrain_layer_first : 0u;
    words[8] = layered ? rec->terrain_layer_count : 0u;
    words[9] = tables ? alias_splat : 0u;
    words[10] = tables ? alias_normal : 0u;
    words[11] = layered ? rec->splat_sampler : 0u;
    words[12] = tables ? alias_colour : 0u;
    words[13] = rec->sampler;
    words[14] = tables ? alias_mask : 0u;
    words[15] = tables && (rec->flags & rn::kHeightBlend) != 0u ? detail::float_bits(rec->height_transition) : 0u;

    words[16] = detail::float_bits(rec->base_color[0]);
    words[17] = detail::float_bits(rec->base_color[1]);
    words[18] = detail::float_bits(rec->base_color[2]);
    words[19] = detail::float_bits(rec->base_color[3]);
    words[20] = detail::float_bits(rec->smoothness);
    words[21] = detail::float_bits(rec->metallic);
    words[22] = rec->features;
    words[23] = tables ? alias_image : 0u;
    words[24] = detail::float_bits(rec->tiling_offset[0]);
    words[25] = detail::float_bits(rec->tiling_offset[1]);
    words[26] = detail::float_bits(rec->tiling_offset[2]);
    words[27] = detail::float_bits(rec->tiling_offset[3]);
    if (tables && settings.terrain_stochastic) {
        words[28] = detail::float_bits(rec->stochastic[0]);
        words[29] = detail::float_bits(rec->stochastic[1]);
    }
    // Heights and cut quads can change without a change of slot.
    words[30] = sample_revision;
    words[31] = has_far ? far->sample_revision : 0u;

    const core::Vec3d world = rnd.world_origin_double();
    const SampleFrame nf = sample_frame_world(terrain, grid, world);
    const float dist = std::max(settings.terrain_colour_distance, 1.0f);
    const float c_start = dist * 0.75f;
    const float c_inv = 1.0f / (dist * 0.25f);
    std::uint32_t nflags = (settings.terrain_layers ? 0u : detail::kFlagNoLayers) | (settings.terrain_normal_maps ? 0u : detail::kFlagNoNormalMaps) | (settings.terrain_mask_maps && !heights_only ? 0u : detail::kFlagNoMasks) |
                           (all_specular_off ? detail::kFlagAllSpecularOff : 0u) | (mixed_specular_off ? detail::kFlagMixedSpecularOff : 0u);
    if (mode == 1u) nflags = (nflags | detail::kFlagNoLayers) & ~detail::kFlagMixedSpecularOff;
    const LodRanges zero_ranges{};
    const schema::Vec3 cam = renderer.frame_camera_position();
    const std::vector<std::uint32_t> near_hdr = build_header(nf, nflags, cam, zero_ranges, c_start, c_inv);
    std::copy(near_hdr.begin(), near_hdr.end(), words.begin() + kSampleNearHeaderWord);

    if (has_far) {
        const SampleFrame ff = sample_frame_world(far->terrain, far->grid, world);
        std::uint32_t fflags = detail::kFlagNoLayers | (settings.terrain_normal_maps ? 0u : detail::kFlagNoNormalMaps) |
                               (far->all_specular_off ? detail::kFlagAllSpecularOff : 0u) | (far->mixed_specular_off ? detail::kFlagMixedSpecularOff : 0u);
        if (mode == 1u) fflags &= ~detail::kFlagMixedSpecularOff;
        const std::vector<std::uint32_t> far_hdr = far->build_header(ff, fflags, cam, zero_ranges, c_start, c_inv);
        std::copy(far_hdr.begin(), far_hdr.end(), words.begin() + kSampleFarHeaderWord);
    }

    // Fill the camera-centred near directory with Chebyshev tie-breaking on hash collisions
    std::fill(words.begin() + kSampleHeaderWords, words.begin() + static_cast<std::ptrdiff_t>(kSampleHeaderWords + near_dir_words), kSampleEmptyEntry);
    const double cell = grid.cell > 0.0 ? grid.cell : 1.0;
    const double abs_cam_x = static_cast<double>(cam.x) + world.x;
    const double abs_cam_z = static_cast<double>(cam.z) + world.z;
    const std::int64_t cam_cx = core::saturate_cast<std::int64_t>(std::floor((abs_cam_x - grid.origin_x) / cell));
    const std::int64_t cam_cz = core::saturate_cast<std::int64_t>(std::floor((abs_cam_z - grid.origin_z) / cell));
    const auto chebyshev = [&](std::uint32_t cx, std::uint32_t cz) -> std::int64_t {
        const std::int64_t dx = std::abs(static_cast<std::int64_t>(cx) - cam_cx);
        const std::int64_t dz = std::abs(static_cast<std::int64_t>(cz) - cam_cz);
        return std::max(dx, dz);
    };
    const std::uint32_t mask = dir_w - 1u;
    for (std::uint32_t slot = 0; slot < slots; ++slot) {
        const RenderTile* tile = tiles[slot].get();
        if (tile == nullptr) continue;
        const std::uint32_t cx = tile->cx, cz = tile->cz;
        const std::uint32_t entry = (cz & mask) * dir_w + (cx & mask);
        const std::size_t off = kSampleHeaderWords + static_cast<std::size_t>(entry) * 2u;
        const std::uint32_t key = cx | (cz << 16u);
        if (words[off] == kSampleEmptyEntry) {
            words[off] = key;
            words[off + 1u] = slot;
        } else {
            if (collisions_out != nullptr) ++(*collisions_out);
            const std::uint32_t prev_cx = words[off] & 0xFFFFu;
            const std::uint32_t prev_cz = words[off] >> 16u;
            const std::int64_t d_new = chebyshev(cx, cz);
            const std::int64_t d_old = chebyshev(prev_cx, prev_cz);
            if (d_new < d_old || (d_new == d_old && (cz < prev_cz || (cz == prev_cz && cx < prev_cx)))) {
                words[off] = key;
                words[off + 1u] = slot;
            }
        }
    }

    if (has_far) {
        const std::size_t far_base = kSampleHeaderWords + near_dir_words;
        for (std::size_t i = 0; i < far_dir_words; ++i) words[far_base + i] = far->slot_by_chunk[i];
    }
}

// What the block's words 28 and 29 and the layers' own words come to: past them no graph reads through the cells
bool TerrainRenderer::Impl::terrain_cells(const rn::RenderSettings& settings) const noexcept {
    return !orphaned && layered && stochastic_cells != 0u && settings.terrain && settings.terrain_layers && settings.terrain_stochastic && settings.terrain_sample == rn::TerrainSample::Full &&
           std::any_of(source.layers.begin(), source.layers.end(), [](const rn::GpuTerrainLayer& l) { return l.stochastic != 0.0f; });
}

rn::TerrainLayerMask TerrainRenderer::Impl::terrain_layer_mask(std::uint32_t index) const noexcept {
    if (index >= 256u || index >= terrain.layers.size() || layer_present[index] == 0u || index >= remap.size() || remap[index] >= source.layers.size()) return {};
    const auto& layer = source.layers[remap[index]];
    rn::TerrainLayerMask result;
    result.valid = true;
    result.has_mask = layer.has_mask != 0;
    if (result.has_mask) { result.depth = layer.mask_remap_offset[3]; result.level = layer.stochastic_mask_mean; }
    if (result.has_mask) std::copy_n(layer.mask_remap_scale, 4, result.mean.begin());
    else result.mean = {layer.metallic, 1, 0.5f, layer.smoothness};
    if ((source.record.flags & rn::kHeightBlend) != 0u) result.height_blend = source.record.height_transition;
    return result;
}

rn::TerrainContact TerrainRenderer::Impl::terrain_contact(double x, double z) const noexcept {
    JAGE_PROFILE_ZONE("terrain.contact", "terrain");
    const double gx = (x - grid.origin_x) / grid.cell, gz = (z - grid.origin_z) / grid.cell;
    if (!(gx >= 0 && gx < grid.count_x && gz >= 0 && gz < grid.count_z)) return {};
    const auto cx = static_cast<std::uint32_t>(gx), cz = static_cast<std::uint32_t>(gz);
    const std::lock_guard lock(contact_mutex);
    const auto slot = slot_by_chunk[static_cast<std::size_t>(cz) * grid.count_x + cx];
    if (slot >= tiles.size() || !tiles[slot]) return {};
    const auto& paint = tiles[slot]->surface;
    const std::size_t stride = samples + 1u;
    if (paint.empty()) return {{0}, {1.0f}, 1};
    if (paint.size() != stride * stride) return {};

    const double u = (gx - cx) * (samples - 1u), v = (gz - cz) * (samples - 1u);
    const auto own = (static_cast<std::size_t>(v) + 1) * stride + static_cast<std::size_t>(u) + 1;
    if (paint[own] == kCutQuad) return {};

    // Quad centres have integer coordinates after accounting for the one-quad apron.
    const auto ix = static_cast<std::size_t>(u + 0.5), iz = static_cast<std::size_t>(v + 0.5);
    const float fx = static_cast<float>(u + 0.5 - static_cast<double>(ix));
    const float fz = static_cast<float>(v + 0.5 - static_cast<double>(iz));
    const auto& blend = tiles[slot]->blend;
    std::array<std::uint8_t, 8> layers{};
    std::array<float, 8> weights{};
    std::uint32_t count = 0;
    const auto add = [&](std::uint8_t layer, float w) {
        if (w <= 0) return;
        std::uint32_t j = 0;
        while (j < count && layers[j] != layer) ++j;
        if (j == count) layers[count++] = layer;
        weights[j] += w;
    };
    for (std::size_t i = 0; i < 4; ++i) {
        const std::size_t at = (iz + i / 2) * stride + ix + i % 2;
        const float w = (i % 2 == 0 ? 1 - fx : fx) * (i < 2 ? 1 - fz : fz);
        if (paint[at] == kCutQuad || w <= 0) continue;
        const float share = blend.size() == paint.size() ? static_cast<float>(blend[at] >> 8) / 510.0f : 0.0f;
        add(paint[at], w * (1 - share));
        if (share > 0) add(static_cast<std::uint8_t>(blend[at] & 0xFFu), w * share);
    }
    // the four layers that hold most
    while (count > 4) {
        const auto least = static_cast<std::uint32_t>(std::min_element(weights.begin(), weights.begin() + static_cast<std::ptrdiff_t>(count)) - weights.begin());
        --count;
        layers[least] = layers[count]; weights[least] = weights[count];
    }
    rn::TerrainContact out;
    float total = 0;
    out.count = count;
    for (std::uint32_t i = 0; i < count; ++i) { out.layers[i] = layers[i]; out.weights[i] = weights[i]; total += weights[i]; }
    for (std::uint32_t i = 0; i < out.count; ++i) out.weights[i] /= total;
    return out;
}

void TerrainRenderer::Impl::write_terrain_sample(rn::Renderer& renderer, const rn::RenderSettings& settings, std::vector<std::uint32_t>& words) {
    JAGE_PROFILE_ZONE("terrain.sample.block", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    stats.sample_bytes = 0;
    stats.sample_collisions = 0;
    stats.sample_ns = 0;
    last_sample_words.clear();
    build_sample_words(renderer, settings, words, &stats.sample_collisions);
    if (!words.empty()) {
        stats.sample_bytes = static_cast<std::uint64_t>(words.size()) * sizeof(std::uint32_t);
        last_sample_words = words;
    }
    stats.sample_ns = platform::monotonic_ns() - t0;
}

bool TerrainRenderer::Impl::sample_records_layout(std::span<const std::uint32_t> block, SampleRecordLayout& out) {
    const Impl* far = (far_of != nullptr && !far_of->orphaned) ? far_of : nullptr;
    const rn::GpuMaterial* rec = record().record;
    out.block = (static_cast<std::uint32_t>(block.size()) + 3u) & ~3u;
    out.layers = layered && rec != nullptr ? rec->terrain_layer_count * static_cast<std::uint32_t>(sizeof(rn::GpuTerrainLayer) / 4u) : 0u;
    out.near_first = out.block + out.layers;
    out.near_words = detail::sample_slot_word_count(samples);
    out.far_words = far != nullptr ? detail::sample_slot_word_count(far->samples) : 0u;
    const std::uint64_t far_first = std::uint64_t{out.near_first} + std::uint64_t{slots} * out.near_words;
    const std::uint64_t total = far_first + (far != nullptr ? std::uint64_t{far->slots} * out.far_words : 0u);
    if (total * 4u > kSampleRecordBytes) {
        stats.sample_error = TerrainSampleError::RecordLimit;
        stats.sample_needed_bytes = total * 4u;
        stats.sample_limit_bytes = kSampleRecordBytes;
        if (!warned_records_size) {
            warned_records_size = true;
            core::emit(core::Severity::Error, "terrain", "terrain sample skipped: the slots' texels take " + std::to_string(total * 4u) + " bytes, a record buffer of this device holds " + std::to_string(kSampleRecordBytes));
        }
        return false;
    }
    warned_records_size = false;
    stats.sample_error = TerrainSampleError::None;
    stats.sample_needed_bytes = stats.sample_limit_bytes = 0;
    out.far_first = static_cast<std::uint32_t>(far_first);
    out.words = static_cast<std::uint32_t>(total);
    out.id = 1u;
    for (const std::uint32_t v : {out.block, out.layers, out.near_first, out.near_words, out.far_first, out.far_words, out.words}) out.id = core::hash_combine(out.id, v);
    out.id |= 1u;
    return true;
}

void TerrainRenderer::Impl::sample_slot_words(std::uint32_t slot, std::vector<std::uint32_t>& out) const {
    const RenderTile& t = *tiles[slot];
    const std::uint32_t side = samples + 2, qside = samples + 1;
    const std::uint32_t code_words = (side * side + 1) / 2;
    out.assign(detail::sample_slot_word_count(samples), 0u);
    for (std::size_t i = 0; i < t.codes.size(); ++i) out[i / 2] |= std::uint32_t{t.codes[i]} << ((i & 1u) * 16u);
    // the surface map in array layers, as the slot's texture holds it
    const bool has_surface = t.surface.size() == static_cast<std::size_t>(qside) * qside;
    for (std::size_t i = 0; has_surface && i < t.surface.size(); ++i) {
        const std::uint8_t v = t.surface[i];
        out[code_words + i / 4] |= std::uint32_t{v == kCutQuad ? kCutQuad : remap.empty() ? v : remap[v]} << ((i & 3u) * 8u);
    }
}

void TerrainRenderer::Impl::build_sample_records(rn::Renderer& renderer, const rn::RenderSettings& settings, bool all, bool consume, rn::TerrainSampleRecords& out,
                                                 std::uint32_t* collisions_out) {
    out = rn::TerrainSampleRecords{};
    std::vector<std::uint32_t> block;
    build_sample_words(renderer, settings, block, collisions_out);
    SampleRecordLayout lay;
    if (block.empty() || !sample_records_layout(block, lay)) return;
    Impl* far = (far_of != nullptr && !far_of->orphaned) ? far_of : nullptr;
    const rn::GpuMaterial* rec = record().record;
    const bool every = all || lay.id != sample_layout;
    // the headers' texture words name the slots' texels in this buffer: their first word and the words a slot
    block[kSampleNearHeaderWord] = lay.near_first;
    block[kSampleNearHeaderWord + 32u] = lay.near_words;
    if (far != nullptr) {
        block[kSampleFarHeaderWord] = lay.far_first;
        block[kSampleFarHeaderWord + 32u] = lay.far_words;
    }
    block[6] = lay.layers != 0u ? lay.block + 1u : 0u;
    block[7] = 0u;
    block.resize(lay.block, 0u);
    out.pieces.push_back(rn::TerrainSampleRecords::Piece{0u, std::move(block)});
    if (every && lay.layers != 0u) {
        const std::span<const rn::GpuTerrainLayer> all_layers = rnd.materials().terrain_layers();
        rn::TerrainSampleRecords::Piece piece{lay.block, std::vector<std::uint32_t>(lay.layers, 0u)};
        if (std::size_t{rec->terrain_layer_first} + rec->terrain_layer_count <= all_layers.size())
            std::memcpy(piece.words.data(), all_layers.data() + rec->terrain_layer_first, std::size_t{lay.layers} * 4u);
        out.pieces.push_back(std::move(piece));
    }
    const auto slots_of = [&](Impl& of, std::uint32_t first, std::uint32_t slot_words) {
        for (std::uint32_t slot = 0; slot < of.slots; ++slot) {
            if (of.tiles[slot] == nullptr || !(every || of.sample_stale[slot] != 0)) continue;
            rn::TerrainSampleRecords::Piece piece{first + slot * slot_words, {}};
            of.sample_slot_words(slot, piece.words);
            out.pieces.push_back(std::move(piece));
            if (consume) of.sample_stale[slot] = 0;
        }
    };
    slots_of(*this, lay.near_first, lay.near_words);
    if (far != nullptr) slots_of(*far, lay.far_first, lay.far_words);
    if (consume) sample_layout = lay.id;
    out.layout = lay.id;
    out.words = lay.words;
    if (layered) out.textures = {rec->splat_array, rec->splat_sampler, rec->base_map, rec->sampler, 0u, 0u};
    else out.textures = {0u, 0u, 0u, 0u, rec->base_map, rec->sampler};
}

void TerrainRenderer::Impl::write_terrain_sample_records(rn::Renderer& renderer, const rn::RenderSettings& settings, bool all, rn::TerrainSampleRecords& out) {
    JAGE_PROFILE_ZONE("terrain.sample.block", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    stats.sample_bytes = 0;
    stats.sample_collisions = 0;
    stats.sample_record_bytes = 0;
    last_sample_words.clear();
    build_sample_records(renderer, settings, all, true, out, &stats.sample_collisions);
    if (out.words != 0u) {
        last_sample_words = out.pieces.front().words;
        stats.sample_bytes = static_cast<std::uint64_t>(last_sample_words.size()) * sizeof(std::uint32_t);
        stats.sample_record_bytes = std::uint64_t{out.words} * sizeof(std::uint32_t);
    }
    stats.sample_ns = platform::monotonic_ns() - t0;
}

std::span<const std::uint32_t> TerrainRenderer::last_sample_words() const noexcept {
    return impl_->last_sample_words;
}

bool TerrainRenderer::read_sample_at(std::span<const float> xyz, float gradient, std::vector<float>& out, std::string& error) {
    Impl& s = *impl_;
    if (s.orphaned) { error = "the terrain is orphaned"; return false; }
    const std::uint32_t count = static_cast<std::uint32_t>(xyz.size() / 3u);
    if (count == 0u) { out.clear(); return true; }
    const bool slot_device = s.dev.capabilities().binding == r::BindingModel::TextureSlots;
    if (!slot_device && !(s.dev.capabilities().compute && s.dev.capabilities().compute_buffers)) { error = "csTerrainSampleAt is a probe of devices whose compute writes buffers"; return false; }

    // Flush any pending texture uploads before the compute dispatch reads them
    const std::vector<r::TextureBarrier> fresh = s.rnd.textures().pending_barriers();
    if (!fresh.empty()) {
        r::CommandList* cl = s.dev.create_command_list(r::QueueType::Graphics, "terrain-sample-uploads");
        cl->begin();
        cl->barrier(fresh, {});
        cl->end();
        r::CommandList* lists[] = {cl};
        const std::uint64_t f = s.dev.submit(r::QueueType::Graphics, lists);
        s.dev.wait(r::QueueType::Graphics, f);
        s.dev.destroy_command_list(cl);
    }

    rn::RenderSettings settings;
    settings.terrain = true;
    settings.terrain_layers = true;
    settings.terrain_normal_maps = true;
    settings.terrain_sample = rn::TerrainSample::Full;
    const schema::Vec3 ro = s.rnd.render_origin();
    const std::uint64_t far_upload = (s.far_of != nullptr && !s.far_of->orphaned) ? s.far_of->stats.upload_value : 0u;
    const std::uint64_t wait_val = std::max(s.stats.upload_value, far_upload);
    const auto to_world = [&](bool ok) {
        for (std::uint32_t p = 0; ok && p < count; ++p)
            if (out[static_cast<std::size_t>(p) * 10u] != 0.0f) out[static_cast<std::size_t>(p) * 10u + 1u] += ro.y;
        return ok;
    };
    const auto input = [&](std::uint32_t block) {
        std::vector<std::uint32_t> in(8u + static_cast<std::size_t>(count) * 3u, 0u);
        in[0] = block;
        in[1] = detail::float_bits(gradient);
        in[2] = count;
        for (std::uint32_t p = 0; p < count; ++p) {
            in[8u + static_cast<std::size_t>(p) * 3u + 0u] = detail::float_bits(xyz[static_cast<std::size_t>(p) * 3u + 0u] - ro.x);
            in[8u + static_cast<std::size_t>(p) * 3u + 1u] = detail::float_bits(xyz[static_cast<std::size_t>(p) * 3u + 1u] - ro.y);
            in[8u + static_cast<std::size_t>(p) * 3u + 2u] = detail::float_bits(xyz[static_cast<std::size_t>(p) * 3u + 2u] - ro.z);
        }
        return in;
    };
    if (slot_device) {
        // the fragment form over a record buffer of its own, the textures through the terrain material's window
        rn::TerrainSampleRecords rec;
        s.build_sample_records(s.rnd, settings, true, false, rec, nullptr);
        std::vector<std::uint32_t> records(rec.words, 0u);
        for (const rn::TerrainSampleRecords::Piece& piece : rec.pieces) std::copy(piece.words.begin(), piece.words.end(), records.begin() + static_cast<std::ptrdiff_t>(piece.first));
        std::vector<std::uint32_t> in = input(rec.words != 0u ? 1u : 0u);
        in[3] = rec.textures[0]; in[4] = rec.textures[2]; in[5] = rec.textures[4];
        return to_world(detail::run_sample_fragment(s.dev, *s.sample_probe, std::move(in), count, records, s.rnd.materials().window(s.material), wait_val, out, error));
    }
    std::vector<std::uint32_t> block_words;
    s.build_sample_words(s.rnd, settings, block_words, nullptr);

    r::BufferHandle block_buf;
    std::uint32_t block_word = 0u;
    if (!block_words.empty()) {
        r::BufferDesc bd;
        bd.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(block_words.size()) * 4u, 256u);
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::Bindless;
        bd.memory = r::MemoryKind::Upload;
        bd.name = "terrain-sample-probe-block";
        block_words.resize(static_cast<std::size_t>(bd.size / 4u), 0u);
        block_buf = s.dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(block_words.data()), block_words.size() * 4u));
        const std::uint32_t idx = block_buf.valid() ? s.dev.bindless_index(block_buf) : r::kInvalidBindless;
        if (idx == r::kInvalidBindless) {
            if (block_buf.valid()) s.dev.destroy(block_buf);
            error = "terrain sample probe: bindless buffer table has no free entry";
            return false;
        }
        block_word = idx + 1u;
    }

    std::vector<std::uint32_t> in = input(block_word);
    const bool ok = detail::run_probe(s.dev, *s.sample_probe, "csTerrainSampleAt", std::move(in), count, 10u, {}, {}, wait_val, out, error);
    if (block_buf.valid()) s.dev.destroy(block_buf);
    return to_world(ok);
}

}  // namespace jage::terrain
