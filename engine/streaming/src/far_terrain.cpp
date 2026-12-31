// The far terrain file, terrain.jagefar (manual 41, "Far terrain").
#include "jage/streaming/far_terrain.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>

#include "jage/schema/schema.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/streaming/parallel.hpp"

namespace jage::streaming {
namespace {

constexpr std::uint32_t kFarSpan = kFarSamples - 1;  // far quads per far tile axis

std::size_t pad8(std::size_t v) { return (v + 7) & ~std::size_t{7}; }
std::size_t code_bytes() { return pad8(static_cast<std::size_t>(kFarSamples + 2) * (kFarSamples + 2) * 2); }
std::size_t quad_bytes() { return pad8(static_cast<std::size_t>(kFarSamples + 1) * (kFarSamples + 1)); }

void parallel(std::size_t n, unsigned workers, const std::function<void(std::size_t)>& body) { for_each_chunk(n, workers, "jage-far-terrain", body); }

// Along one axis: per far sample (or quad) of the whole world, apron included, the grid chunk and the tile sample (or quad) it reads.
struct Axis {
    std::vector<std::uint32_t> chunk, local;
};
Axis sample_axis(std::uint32_t far_tiles, std::uint32_t chunks, std::uint32_t quads) {
    const std::int64_t last = static_cast<std::int64_t>(chunks) * quads;
    Axis a;
    for (std::int64_t m = -1; m <= static_cast<std::int64_t>(far_tiles) * kFarSpan + 1; ++m) {
        const std::int64_t g = std::clamp<std::int64_t>(m * kFarStride, 0, last);
        // a chunk boundary sample from the chunk on its + side, the grid's last from the last chunk
        const std::int64_t c = std::min<std::int64_t>(g / quads, chunks - 1);
        a.chunk.push_back(static_cast<std::uint32_t>(c));
        a.local.push_back(static_cast<std::uint32_t>(g - c * quads));
    }
    return a;
}
Axis quad_axis(std::uint32_t far_tiles, std::uint32_t chunks, std::uint32_t quads) {
    const std::int64_t last = static_cast<std::int64_t>(chunks) * quads - 1;
    Axis a;
    for (std::int64_t m = -1; m <= static_cast<std::int64_t>(far_tiles) * kFarSpan; ++m) {
        const std::int64_t g = std::clamp<std::int64_t>(m * kFarStride + kFarStride / 2, 0, last);
        a.chunk.push_back(static_cast<std::uint32_t>(g / quads));
        a.local.push_back(static_cast<std::uint32_t>(g % quads));
    }
    return a;
}

std::uint32_t far_tiles(std::uint32_t chunks, std::uint32_t quads) {
    const std::uint64_t span = static_cast<std::uint64_t>(kFarSpan) * kFarStride;
    return static_cast<std::uint32_t>(std::max<std::uint64_t>(1, (static_cast<std::uint64_t>(chunks) * quads + span - 1) / span));
}

}  // namespace

bool read_far_terrain(std::span<const std::uint8_t> bytes, FarTerrain& out, std::string& error) {
    out = FarTerrain{};
    if (reinterpret_cast<std::uintptr_t>(bytes.data()) % 8 != 0) { error = "the far terrain bytes do not start on 8 bytes"; return false; }
    if (bytes.size() < sizeof(FarTerrainHead)) { error = "shorter than its head"; return false; }
    FarTerrainHead h;
    std::memcpy(&h, bytes.data(), sizeof h);
    if (std::memcmp(h.magic, kFarMagic, 8) != 0) { error = "not a far terrain file (magic JAGEFAR)"; return false; }
    if (h.version != kFarVersion) { error = "far terrain version " + std::to_string(h.version) + ", this engine reads " + std::to_string(kFarVersion); return false; }
    if (h.samples != kFarSamples || h.stride != kFarStride || h.zero != 0) { error = "the head names another far tile layout than 513 samples every 16th tile sample"; return false; }
    if (h.count_x == 0 || h.count_z == 0 || h.count_x > 4096 || h.count_z > 4096) { error = "the head's far tile counts are out of range"; return false; }
    if (h.tile_samples < scene::kMinHeightSamples || h.tile_samples > scene::kMaxHeightSamples || h.layers > scene::kMaxTerrainLayers) { error = "the head's tile samples or layer count are out of range"; return false; }
    if (!std::isfinite(h.origin_x) || !std::isfinite(h.origin_z) || !(h.cell > 0) || !std::isfinite(h.cell) || !std::isfinite(h.base) || !(h.quantum > 0) || !std::isfinite(h.quantum)) {
        error = "the head's grid is not finite";
        return false;
    }
    const std::size_t tiles = static_cast<std::size_t>(h.count_x) * h.count_z;
    if (bytes.size() != sizeof h + tiles * (code_bytes() + quad_bytes())) { error = "the size is not the head's " + std::to_string(tiles) + " far tiles"; return false; }
    const std::size_t codes = static_cast<std::size_t>(kFarSamples + 2) * (kFarSamples + 2), quads = static_cast<std::size_t>(kFarSamples + 1) * (kFarSamples + 1);
    const std::uint32_t top = std::max(1u, h.layers);
    out.head = h;
    out.codes.reserve(tiles);
    out.quads.reserve(tiles);
    for (std::size_t t = 0; t < tiles; ++t) {
        const std::uint8_t* at = bytes.data() + sizeof h + t * (code_bytes() + quad_bytes());
        out.codes.emplace_back(reinterpret_cast<const std::uint16_t*>(at), codes);
        out.quads.emplace_back(at + code_bytes(), quads);
        for (const std::uint8_t q : out.quads.back())
            if (q >= top) { error = "far tile " + std::to_string(t) + " names layer " + std::to_string(q) + " of " + std::to_string(h.layers); out = FarTerrain{}; return false; }
    }
    return true;
}

core::Sha256 far_terrain_digest(const scene::WorldGrid& grid, const terrain::ValidateReport& terrain) {
    core::Sha256Stream s;
    s.update(std::string_view("jage-far-terrain " + std::to_string(kFarVersion) + " " + std::to_string(kFarSamples) + " " + std::to_string(kFarStride) + "\n" + grid.key + "\n"));
    const double g[5] = {grid.origin_x, grid.origin_z, grid.cell, terrain.block.base, terrain.block.quantum};
    const std::uint32_t c[4] = {grid.count_x, grid.count_z, terrain.block.samples, static_cast<std::uint32_t>(terrain.block.layers.size())};
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g), sizeof g));
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(c), sizeof c));
    for (const terrain::ValidateReport::TileFiles& f : terrain.files) {
        s.update(std::span<const std::uint8_t>(f.heights.bytes));
        s.update(std::span<const std::uint8_t>(f.paint.bytes));
        if (f.sculpt == core::Sha256{}) continue;
        s.update(std::string_view("sculpt"));
        s.update(std::span<const std::uint8_t>(f.sculpt.bytes));
    }
    return s.finish();
}

namespace {

// Per chunk what the far terrain takes from its files.
std::vector<core::Sha256> tile_digests(const terrain::ValidateReport& terrain) {
    std::vector<core::Sha256> out(terrain.files.size());
    for (std::size_t k = 0; k < out.size(); ++k) {
        core::Sha256Stream s;
        for (const core::Sha256* f : {&terrain.files[k].heights, &terrain.files[k].paint, &terrain.files[k].sculpt}) s.update(std::span<const std::uint8_t>(f->bytes));
        out[k] = s.finish();
    }
    return out;
}

bool same_layout(const FarTerrainHead& a, const FarTerrainHead& b) {
    return a.count_x == b.count_x && a.count_z == b.count_z && a.tile_samples == b.tile_samples && a.layers == b.layers && a.origin_x == b.origin_x && a.origin_z == b.origin_z && a.cell == b.cell &&
           a.base == b.base && a.quantum == b.quantum;
}

}  // namespace

bool bake_far_terrain(std::string_view chunks_dir, const scene::WorldGrid& grid, const terrain::ValidateReport& report, unsigned workers, std::vector<std::uint8_t>& out, std::string& error, const platform::ResolvedRoot* root, const FarTerrainBefore* before, std::uint32_t* read) {
    JAGE_PROFILE_ZONE("streaming.far-terrain", "streaming");
    out.clear();
    const scene::WorldTerrain& t = report.block;
    if (!report.terrain || !t.set || t.samples < scene::kMinHeightSamples) { error = "the world has no terrain block"; return false; }
    const std::uint32_t nx = grid.count_x, nz = grid.count_z, q = t.samples - 1;
    if (report.files.size() != static_cast<std::size_t>(nx) * nz) { error = "the terrain report does not cover the grid's " + std::to_string(nx * nz) + " chunks"; return false; }
    FarTerrainHead head;
    head.count_x = far_tiles(nx, q);
    head.count_z = far_tiles(nz, q);
    head.tile_samples = t.samples;
    head.layers = static_cast<std::uint32_t>(t.layers.size());
    head.origin_x = grid.origin_x;
    head.origin_z = grid.origin_z;
    head.cell = static_cast<double>(kFarSpan) * kFarStride * static_cast<double>(static_cast<float>(grid.cell) / static_cast<float>(q));
    head.base = t.base;
    head.quantum = t.quantum;
    const core::Sha256 digest = far_terrain_digest(grid, report);
    std::memcpy(head.digest, digest.bytes.data(), 32);
    const Axis sx = sample_axis(head.count_x, nx, q), sz = sample_axis(head.count_z, nz, q);
    const Axis qx = quad_axis(head.count_x, nx, q), qz = quad_axis(head.count_z, nz, q);
    // the whole world's far samples and quads, each written by the one chunk it reads
    std::vector<std::uint16_t> codes(sx.chunk.size() * sz.chunk.size(), 0);
    std::vector<std::uint8_t> layers(qx.chunk.size() * qz.chunk.size(), 0);
    std::vector<std::string> errors(static_cast<std::size_t>(nx) * nz);
    // the samples and quads of an unchanged chunk come from the file as it was
    const std::vector<core::Sha256> now = tile_digests(report);
    std::vector<std::uint8_t> kept(errors.size(), 0);
    if (before != nullptr && before->file != nullptr && same_layout(before->file->head, head) && before->tiles.size() == errors.size() && now.size() == errors.size()) {
        for (std::size_t k = 0; k < kept.size(); ++k) kept[k] = before->tiles[k] == now[k] ? 1 : 0;
        const auto far_of = [](std::size_t at, std::uint32_t tiles) { return std::min<std::size_t>(at / kFarSpan, tiles - 1); };
        for (std::size_t n = 0; n < sz.chunk.size(); ++n)
            for (std::size_t m = 0; m < sx.chunk.size(); ++m) {
                if (kept[static_cast<std::size_t>(sz.chunk[n]) * nx + sx.chunk[m]] == 0) continue;
                const std::size_t fz = far_of(n, head.count_z), fx = far_of(m, head.count_x);
                codes[n * sx.chunk.size() + m] = before->file->codes[fz * head.count_x + fx][(n - fz * kFarSpan) * (kFarSamples + 2) + m - fx * kFarSpan];
            }
        for (std::size_t n = 0; n < qz.chunk.size(); ++n)
            for (std::size_t m = 0; m < qx.chunk.size(); ++m) {
                if (kept[static_cast<std::size_t>(qz.chunk[n]) * nx + qx.chunk[m]] == 0) continue;
                const std::size_t fz = far_of(n, head.count_z), fx = far_of(m, head.count_x);
                layers[n * qx.chunk.size() + m] = before->file->quads[fz * head.count_x + fx][(n - fz * kFarSpan) * (kFarSamples + 1) + m - fx * kFarSpan];
            }
    }
    std::atomic<std::uint32_t> tiles_read{0};
    const auto stopped = [before] { return before != nullptr && before->stop != nullptr && before->stop->load(std::memory_order_acquire); };
    parallel(errors.size(), workers, [&](std::size_t k) {
        if (kept[k] != 0 || stopped()) return;
        if (report.files[k].heights == core::Sha256{}) return;
        tiles_read.fetch_add(1, std::memory_order_relaxed);
        const auto cx = static_cast<std::uint32_t>(k % nx), cz = static_cast<std::uint32_t>(k / nx);
        const std::string key = grid.key_of(cx, cz);
        std::string heights_file, paint_file, refused;
        if (!platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kTerrainFile), heights_file, refused) || !platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kPaintFile), paint_file, refused)) {
            errors[k] = key + ": " + refused;
            return;
        }
        std::vector<std::uint8_t> bytes;
        scene::HeightsHead hh;
        std::string why;
        if (!platform::read_file(heights_file, bytes) || !scene::check_heights(bytes, hh, why) || hh.samples != t.samples) {
            errors[k] = grid.key_of(cx, cz) + ": " + std::string(scene::kTerrainFile) + (why.empty() ? std::string(" does not read as the world's tile") : ": " + why);
            return;
        }
        std::vector<float> h(static_cast<std::size_t>(hh.samples) * hh.samples);
        std::memcpy(h.data(), bytes.data() + sizeof hh, h.size() * sizeof(float));
        if (!terrain::compose_heights(platform::parent_path(heights_file), hh.samples, h, why, root, &t)) { errors[k] = key + ": " + why; return; }
        for (std::size_t n = 0; n < sz.chunk.size(); ++n) {
            if (sz.chunk[n] != cz) continue;
            for (std::size_t m = 0; m < sx.chunk.size(); ++m)
                if (sx.chunk[m] == cx) codes[n * sx.chunk.size() + m] = terrain::height_code(t, h[static_cast<std::size_t>(sz.local[n]) * t.samples + sx.local[m]]);
        }
        if (report.files[k].paint == core::Sha256{}) return;
        std::span<const std::uint8_t> paint;
        if (!terrain::read_tile_file(paint_file, bytes) || !scene::check_paint(bytes, q, head.layers, paint, why)) {
            errors[k] = grid.key_of(cx, cz) + ": " + std::string(scene::kPaintFile) + (why.empty() ? std::string(" does not read") : ": " + why);
            return;
        }
        for (std::size_t n = 0; n < qz.chunk.size(); ++n) {
            if (qz.chunk[n] != cz) continue;
            for (std::size_t m = 0; m < qx.chunk.size(); ++m)
                if (qx.chunk[m] == cx) layers[n * qx.chunk.size() + m] = paint[static_cast<std::size_t>(qz.local[n]) * q + qx.local[m]];
        }
    });
    if (stopped()) { error = "stopped"; return false; }
    for (const std::string& e : errors) if (!e.empty()) { error = e; return false; }
    if (read != nullptr) *read = tiles_read.load(std::memory_order_relaxed);
    const std::size_t tiles = static_cast<std::size_t>(head.count_x) * head.count_z;
    out.assign(sizeof head + tiles * (code_bytes() + quad_bytes()), 0);
    std::memcpy(out.data(), &head, sizeof head);
    for (std::uint32_t fz = 0; fz < head.count_z; ++fz)
        for (std::uint32_t fx = 0; fx < head.count_x; ++fx) {
            std::uint8_t* at = out.data() + sizeof head + (static_cast<std::size_t>(fz) * head.count_x + fx) * (code_bytes() + quad_bytes());
            for (std::uint32_t j = 0; j < kFarSamples + 2; ++j)
                std::memcpy(at + static_cast<std::size_t>(j) * (kFarSamples + 2) * 2, codes.data() + (static_cast<std::size_t>(fz) * kFarSpan + j) * sx.chunk.size() + static_cast<std::size_t>(fx) * kFarSpan,
                            static_cast<std::size_t>(kFarSamples + 2) * 2);
            at += code_bytes();
            for (std::uint32_t j = 0; j < kFarSamples + 1; ++j)
                std::memcpy(at + static_cast<std::size_t>(j) * (kFarSamples + 1), layers.data() + (static_cast<std::size_t>(fz) * kFarSpan + j) * qx.chunk.size() + static_cast<std::size_t>(fx) * kFarSpan,
                            kFarSamples + 1);
        }
    return true;
}

bool write_far_terrain(std::string_view chunks_dir, const scene::WorldGrid& grid, const terrain::ValidateReport& report, std::string_view path, unsigned workers, FarTerrainResult& out,
                       std::string& error, const platform::ResolvedRoot* root, const std::string& tiles_path, const std::atomic<bool>* stop) {
    const std::int64_t t0 = platform::monotonic_ns();
    out = FarTerrainResult{};
    if (!report.terrain) {
        if (platform::exists(path) && !platform::remove_file(path)) { error = "cannot remove " + std::string(path); return false; }
        return true;
    }
    out.terrain = true;
    const core::Sha256 digest = far_terrain_digest(grid, report);
    static_assert(sizeof(core::Sha256) == 32);
    std::vector<std::uint8_t> bytes, was;
    FarTerrain old;
    std::string why;
    const bool there = platform::read_file(path, was) && read_far_terrain(was, old, why);
    if (there && std::memcmp(old.head.digest, digest.bytes.data(), 32) == 0) {
        out.reused = true;
        bytes = std::move(was);
    } else {
        // the record beside it: the digest of the file it belongs to, then one per chunk
        std::vector<core::Sha256> record;
        std::vector<std::uint8_t> b;
        if (there && !tiles_path.empty() && platform::read_file(tiles_path, b) && b.size() % sizeof(core::Sha256) == 0 && !b.empty()) {
            record.resize(b.size() / sizeof(core::Sha256));
            std::memcpy(record.data(), b.data(), b.size());
        }
        FarTerrainBefore before;
        before.stop = stop;
        if (!record.empty() && std::memcmp(record.front().bytes.data(), old.head.digest, 32) == 0) {
            before.file = &old;
            before.tiles = std::span(record).subspan(1);
        }
        if (!bake_far_terrain(chunks_dir, grid, report, workers, bytes, error, root, &before, &out.read)) return false;
        if (!platform::write_file(path, bytes)) { error = "cannot write " + std::string(path); return false; }
        if (!tiles_path.empty()) {
            record = tile_digests(report);
            record.insert(record.begin(), digest);
            // without it the next bake reads every tile
            (void)platform::write_file(tiles_path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(record.data()), record.size() * sizeof(core::Sha256)));
        }
        out.baked = true;
    }
    out.tiles = static_cast<std::uint32_t>((bytes.size() - sizeof(FarTerrainHead)) / (code_bytes() + quad_bytes()));
    out.bytes = bytes.size();
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    return true;
}

}  // namespace jage::streaming
