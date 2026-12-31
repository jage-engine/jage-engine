// Tile import and export (manual 42, "Tiles"): raw u16 tiles with their index map and hole mask, or 16-bit PNG.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "detail.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/terrain/edit.hpp"

namespace jage::terrain {
namespace {

// RFC 1952: the members' header, the raw deflate stream, then CRC-32 and the size; one member.
bool gunzip(std::span<const std::uint8_t> in, std::size_t max_size, std::vector<std::uint8_t>& out, std::string& error) {
    if (in.size() < 18 || in[2] != 8) { error = "not a gzip member with deflate"; return false; }
    const std::uint8_t flags = in[3];
    std::size_t at = 10;
    if ((flags & 4) != 0) { if (at + 2 > in.size()) { error = "a gzip extra field past the end"; return false; } at += 2 + (static_cast<std::size_t>(in[at]) | static_cast<std::size_t>(in[at + 1]) << 8); }
    for (const std::uint8_t text : {std::uint8_t{8}, std::uint8_t{16}})
        if ((flags & text) != 0) { while (at < in.size() && in[at] != 0) ++at; ++at; }
    if ((flags & 2) != 0) at += 2;
    if (at + 8 > in.size()) { error = "a gzip header past the end"; return false; }
    if (!assets::inflate(in.subspan(at, in.size() - at - 8), out, error, max_size)) return false;
    std::uint32_t crc, size;
    std::memcpy(&crc, in.data() + in.size() - 8, 4);
    std::memcpy(&size, in.data() + in.size() - 4, 4);
    if (assets::crc32(out) != crc || static_cast<std::uint32_t>(out.size()) != size) { error = "the gzip CRC-32 or size does not match"; return false; }
    return true;
}

// The samples per axis of a raw tile of n bytes: heights alone, with paint, or with paint and holes; `wanted` 0 takes the only fit.
std::uint32_t raw_samples(std::size_t n, std::uint32_t wanted, int& parts, std::string& error) {
    std::uint32_t found = 0, fits = 0;
    for (std::uint64_t s = scene::kMinHeightSamples; s <= scene::kMaxHeightSamples; ++s) {
        const std::uint64_t h = 2 * s * s, q = (s - 1) * (s - 1);
        if (h > n) break;
        for (int k = 0; k < 3; ++k)
            if (h + static_cast<std::uint64_t>(k) * q == n && (wanted == 0 || wanted == s)) { found = static_cast<std::uint32_t>(s); parts = k; ++fits; }
    }
    if (fits == 1) return found;
    error = fits == 0 ? std::to_string(n) + " bytes are no raw tile" + (wanted != 0 ? " of " + std::to_string(wanted) + " samples" : std::string()) + " (2 s^2 heights, then optionally (s - 1)^2 layer indices and (s - 1)^2 hole bytes)"
                      : std::to_string(n) + " bytes fit raw tiles of several sample counts: name it (--samples)";
    return 0;
}

struct Decoded {
    std::uint32_t samples = 0;
    std::vector<std::uint16_t> codes;
    std::vector<std::uint8_t> paint, cut;  // empty: none
    std::vector<std::uint16_t> blend;      // terrain.blend's words
};

bool decode_raw(const std::string& file, std::uint32_t wanted, Decoded& d, std::string& error) {
    std::vector<std::uint8_t> bytes, plain;
    if (!platform::read_file(file, bytes)) { error = "cannot read " + file; return false; }
    if (bytes.size() >= 2 && bytes[0] == 0x1f && bytes[1] == 0x8b) {
        const std::size_t most = 2 * std::size_t{scene::kMaxHeightSamples} * scene::kMaxHeightSamples * 2;
        if (!gunzip(bytes, most, plain, error)) { error = file + ": " + error; return false; }
        bytes.swap(plain);
    }
    int parts = 0;
    d.samples = raw_samples(bytes.size(), wanted, parts, error);
    if (d.samples == 0) { error = file + ": " + error; return false; }
    const std::size_t n = static_cast<std::size_t>(d.samples) * d.samples, q = static_cast<std::size_t>(d.samples - 1) * (d.samples - 1);
    d.codes.resize(n);
    for (std::size_t i = 0; i < n; ++i) d.codes[i] = static_cast<std::uint16_t>(bytes[2 * i] | (bytes[2 * i + 1] << 8));
    if (parts >= 1) d.paint.assign(bytes.begin() + static_cast<std::ptrdiff_t>(2 * n), bytes.begin() + static_cast<std::ptrdiff_t>(2 * n + q));
    if (parts == 2) {
        d.cut.assign(bytes.begin() + static_cast<std::ptrdiff_t>(2 * n + q), bytes.end());
        for (std::uint8_t& c : d.cut) {
            if (c > 1) { error = file + ": a hole byte is " + std::to_string(c) + ", expected 0 or 1"; return false; }
        }
        if (std::find(d.cut.begin(), d.cut.end(), std::uint8_t{1}) == d.cut.end()) d.cut.clear();
    }
    return true;
}

bool read_png(const std::string& file, bool sixteen, std::uint32_t& width, std::vector<std::uint16_t>& red, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) { error = "cannot read " + file; return false; }
    assets::Image img;
    if (!assets::decode_png(bytes, img, error)) { error = file + ": " + error; return false; }
    if ((img.format == assets::PixelFormat::RGBA16) != sixteen || img.width != img.height) { error = file + (sixteen ? ": heights are a square 16-bit PNG" : ": an index map or hole mask is a square 8-bit PNG"); return false; }
    width = img.width;
    red.resize(static_cast<std::size_t>(width) * width);
    for (std::size_t i = 0; i < red.size(); ++i) {
        if (sixteen) { std::uint16_t v; std::memcpy(&v, img.pixels.data() + i * 8, 2); red[i] = v; }
        else red[i] = img.pixels[i * 4];
    }
    return true;
}

bool decode_png16(const std::string& file, const std::string& base, Decoded& d, std::string& error) {
    if (!read_png(file, true, d.samples, d.codes, error)) return false;
    if (d.samples < scene::kMinHeightSamples || d.samples > scene::kMaxHeightSamples) { error = file + ": " + std::to_string(d.samples) + " samples per axis"; return false; }
    std::vector<std::uint16_t> v;
    std::uint32_t w = 0;
    if (const std::string paint = base + ".paint.png"; platform::exists(paint)) {
        if (!read_png(paint, false, w, v, error)) return false;
        if (w != d.samples - 1) { error = paint + ": " + std::to_string(w) + " quads per axis, the heights make " + std::to_string(d.samples - 1); return false; }
        d.paint.resize(v.size());
        for (std::size_t i = 0; i < v.size(); ++i) d.paint[i] = static_cast<std::uint8_t>(v[i]);  // an 8-bit PNG's red byte
    }
    if (const std::string holes = base + ".holes.png"; platform::exists(holes)) {
        if (!read_png(holes, false, w, v, error)) return false;
        if (w != d.samples - 1) { error = holes + ": " + std::to_string(w) + " quads per axis, the heights make " + std::to_string(d.samples - 1); return false; }
        d.cut.resize(v.size());
        for (std::size_t i = 0; i < v.size(); ++i) d.cut[i] = v[i] != 0 ? 1 : 0;
        if (std::find(d.cut.begin(), d.cut.end(), std::uint8_t{1}) == d.cut.end()) d.cut.clear();
    }
    return true;
}

// `<key>.blend.png` beside a tile of either format: red the second layer, green its share.
bool decode_blend(const std::string& file, std::uint32_t quads, std::vector<std::uint16_t>& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::exists(file)) return true;
    if (!platform::read_file(file, bytes)) { error = "cannot read " + file; return false; }
    assets::Image img;
    if (!assets::decode_png(bytes, img, error)) { error = file + ": " + error; return false; }
    if (img.format != assets::PixelFormat::RGBA8 || img.width != quads || img.height != quads) { error = file + ": second layers are an 8-bit PNG of " + std::to_string(quads) + " x " + std::to_string(quads) + " quads"; return false; }
    out.resize(static_cast<std::size_t>(quads) * quads);
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = img.pixels[i * 4 + 1] == 0 ? std::uint16_t{0} : static_cast<std::uint16_t>(img.pixels[i * 4] | (img.pixels[i * 4 + 1] << 8));
    if (std::all_of(out.begin(), out.end(), [](std::uint16_t v) { return v == 0; })) out.clear();
    return true;
}

bool load_world(const scene::Project& project, std::string_view world, scene::Document& doc, std::string& error) {
    const scene::DocumentEntry* entry = project.document(world);
    if (entry == nullptr || entry->kind != "world") { error = "no world named " + std::string(world) + " in project.json"; return false; }
    std::vector<scene::Issue> issues;
    if (!project.load_document(world, doc, issues, error) || doc.kind() != scene::DocumentKind::World) { error = std::string(world) + " is not a world document"; return false; }
    // a save would drop what did not load, a malformed terrain block among it; a component or a field no loaded code declares is data it keeps
    for (const scene::Issue& i : scene::take_unknown_fields(issues)) core::emit(core::Severity::Warning, "terrain", std::string(world) + ": " + i.text());
    for (const std::string& line : scene::take_unknown_components(issues)) core::emit(core::Severity::Warning, "terrain", std::string(world) + ": " + line);
    if (!issues.empty()) { error = std::string(world) + " does not load cleanly: " + issues.front().text(); return false; }
    return true;
}

}  // namespace

bool import_tiles(const scene::Project& project, std::string_view world, std::string_view folder, const ImportOptions& options, TileReport& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.import", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    out = TileReport{};
    scene::Document doc;
    if (!load_world(project, world, doc, error)) return false;
    scene::WorldTerrain t = doc.terrain();
    if (options.quantum != 0) {
        if (t.set && (t.base != options.base || t.quantum != options.quantum)) { error = "the world's u16 grid is set already: base " + std::to_string(t.base) + ", quantum " + std::to_string(t.quantum); return false; }
        t.base = options.base;
        t.quantum = options.quantum;
    } else if (!t.set) {
        error = "the world has no terrain block: name its u16 grid (--base and --quantum or --range)";
        return false;
    }
    if (options.samples != 0 && t.set && t.samples != options.samples) { error = "the world's tiles have " + std::to_string(t.samples) + " samples per axis"; return false; }
    while (t.layers.size() < options.layers) { char name[16]; std::snprintf(name, sizeof name, "layer-%03zu", t.layers.size()); t.layers.emplace_back(name); }
    const scene::WorldGrid& g = doc.grid();
    const std::uint32_t n = g.count_x * g.count_z;
    const std::string ext = !options.ext.empty() ? options.ext : options.format == TileFormat::Raw ? ".r16" : ".png";
    std::vector<std::string> keys(n);
    for (std::uint32_t k = 0; k < n; ++k) keys[k] = g.key_of(k % g.count_x, k / g.count_x);
    std::vector<std::uint8_t> found(n, 0);
    for (std::uint32_t k = 0; k < n; ++k) found[k] = platform::exists(platform::join(folder, keys[k] + ext)) ? 1 : 0;
    std::vector<std::uint32_t> present;
    for (std::uint32_t k = 0; k < n; ++k) if (found[k] != 0) present.push_back(k);
    out.absent = n - static_cast<std::uint32_t>(present.size());
    if (present.empty()) { error = "no tile <key>" + ext + " under " + std::string(folder); return false; }
    // the samples per axis come from the first tile when the world has no block yet
    if (!t.set) {
        Decoded d;
        const std::string file = platform::join(folder, keys[present.front()] + ext);
        if (!(options.format == TileFormat::Raw ? decode_raw(file, options.samples, d, error) : decode_png16(file, platform::join(folder, keys[present.front()]), d, error))) return false;
        t.samples = d.samples;
    }
    t.set = true;
    if (!t.valid(error)) { error = "the terrain block: " + error; return false; }
    std::mutex lock;
    std::vector<std::string> errors;
    std::atomic<std::uint32_t> paint{0}, holes{0};
    std::atomic<std::uint64_t> hole_quads{0}, bytes{0};
    out.workers = detail::parallel_for(present.size(), options.workers, [&](std::size_t i) {
        const std::uint32_t k = present[i];
        const std::string file = platform::join(folder, keys[k] + ext);
        std::string e;
        Decoded d;
        const auto fail = [&](const std::string& why) { const std::lock_guard<std::mutex> l(lock); errors.push_back(keys[k] + ": " + why); };
        if (!(options.format == TileFormat::Raw ? decode_raw(file, t.samples, d, e) : decode_png16(file, platform::join(folder, keys[k]), d, e))) { fail(e); return; }
        if (d.samples == t.samples && !decode_blend(platform::join(folder, keys[k] + ".blend.png"), t.samples - 1, d.blend, e)) { fail(e); return; }
        if (d.samples != t.samples) { fail(file + ": " + std::to_string(d.samples) + " samples per axis, the world's terrain has " + std::to_string(t.samples)); return; }
        // each file of the chunk is checked below the project at its own call
        const std::string chunk_name = std::string(world) + "/" + keys[k];
        const auto child = [&](std::string_view name, std::string& to) { return project.scene_path(chunk_name, name, to, e); };
        std::string chunk_dir, chunk_file, scene_file;
        if (!child("", chunk_dir) || !platform::create_directories(chunk_dir)) { fail(e.empty() ? "cannot create " + chunk_dir : e); return; }
        if (!child("chunk.json", chunk_file) || !child("scene.json", scene_file)) { fail(e); return; }
        if (!platform::exists(chunk_file) && !platform::exists(scene_file)) {
            scene::Document chunk;
            chunk.set_kind(scene::DocumentKind::Chunk);
            chunk.set_name(chunk_name);
            std::vector<scene::Issue> chunk_issues;
            if (!project.save_document(chunk_name, chunk, chunk_issues, e)) { fail(e); return; }
        }
        scene::HeightsHead head;
        std::vector<std::uint8_t> old;
        std::string heights_file;
        if (!child(scene::kTerrainFile, heights_file)) { fail(e); return; }
        if (platform::read_file(heights_file, old) && !scene::check_heights(old, head, e)) head = scene::HeightsHead{};
        if (head.stable == 0) {
            const std::string id = std::string(world) + "/" + keys[k] + "/terrain";
            head.stable = core::xxh64(id.data(), id.size(), 0) | (std::uint64_t{1} << 62);
        }
        head.samples = t.samples;
        head.spacing = static_cast<float>(g.cell) / static_cast<float>(t.samples - 1);
        head.corner[0] = g.origin_x + static_cast<double>(k % g.count_x) * g.cell;
        head.corner[1] = 0;
        head.corner[2] = g.origin_z + static_cast<double>(k / g.count_x) * g.cell;
        std::vector<float> heights(d.codes.size());
        for (std::size_t s = 0; s < heights.size(); ++s) heights[s] = code_height(t, d.codes[s]);
        const std::uint32_t q = t.samples - 1;
        const std::vector<std::uint8_t> h = scene::heights_bytes(head, heights);
        std::string paint_file, holes_file;
        if (!child(scene::kTerrainFile, heights_file) || !platform::write_file(heights_file, h)) { fail(e.empty() ? "cannot write its heights" : e); return; }
        std::uint64_t written = h.size();
        if (!d.paint.empty()) {
            const std::uint8_t top = *std::max_element(d.paint.begin(), d.paint.end());
            if (top >= t.layers.size()) { fail(file + ": paints layer " + std::to_string(top) + ", the world's table has " + std::to_string(t.layers.size()) + " (--layers)"); return; }
            const std::vector<std::uint8_t> p = scene::paint_bytes(q, d.paint);
            if (!child(scene::kPaintFile, paint_file) || !platform::write_file(paint_file, p)) { fail(e.empty() ? "cannot write its paint" : e); return; }
            written += p.size();
            ++paint;
        } else if (!child(scene::kPaintFile, paint_file)) { fail(e); return; }
        else if (platform::exists(paint_file) && !platform::remove_file(paint_file)) { fail("cannot remove its old paint"); return; }
        if (!d.cut.empty()) {
            const std::vector<std::uint8_t> c = scene::holes_bytes(q, d.cut);
            if (!child(scene::kHolesFile, holes_file) || !platform::write_file(holes_file, c)) { fail(e.empty() ? "cannot write its holes" : e); return; }
            written += c.size();
            ++holes;
            hole_quads += static_cast<std::uint64_t>(std::count(d.cut.begin(), d.cut.end(), std::uint8_t{1}));
        } else if (!child(scene::kHolesFile, holes_file)) { fail(e); return; }
        else if (platform::exists(holes_file) && !platform::remove_file(holes_file)) { fail("cannot remove its old holes"); return; }
        std::string blend_file;
        if (!child(scene::kBlendFile, blend_file)) { fail(e); return; }
        if (!d.blend.empty()) {
            const std::vector<std::uint8_t> b = scene::blend_bytes(q, d.blend);
            std::vector<std::uint16_t> checked;
            if (!scene::check_blend(b, q, static_cast<std::uint32_t>(t.layers.size()), checked, e)) { fail(e); return; }
            if (!platform::write_file(blend_file, b)) { fail("cannot write its second layers"); return; }
            written += b.size();
        } else if (platform::exists(blend_file) && !platform::remove_file(blend_file)) { fail("cannot remove its old second layers"); return; }
        std::string sculpt_file;
        if (!child(kSculptFile, sculpt_file)) { fail(e); return; }
        if (platform::exists(sculpt_file) && !platform::remove_file(sculpt_file)) { fail("cannot remove its old sculpt layer"); return; }
        bytes += written;
    });
    if (!errors.empty()) {
        std::sort(errors.begin(), errors.end());
        error = std::to_string(errors.size()) + " tiles failed, the first: " + errors.front();
        return false;
    }
    if (!(doc.terrain() == t)) {
        doc.set_terrain(t);
        std::vector<scene::Issue> issues;
        if (!doc.save(issues)) { error = "cannot write the world document " + std::string(world) + (issues.empty() ? std::string() : ": " + issues.front().text()); return false; }
        if (const std::string kept = doc.kept_text(); !kept.empty()) core::emit(core::Severity::Warning, "terrain", std::string(world) + ": " + kept);
    }
    out.tiles = static_cast<std::uint32_t>(present.size());
    out.paint = paint;
    out.holes = holes;
    out.hole_quads = hole_quads;
    out.bytes = bytes;
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    return true;
}

bool export_tiles(const scene::Project& project, std::string_view world, std::string_view folder, TileFormat format, unsigned workers, TileReport& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.export", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    out = TileReport{};
    scene::Document doc;
    if (!load_world(project, world, doc, error)) return false;
    const scene::WorldTerrain& t = doc.terrain();
    if (!t.set) { error = std::string(world) + " has no terrain block"; return false; }
    if (!platform::create_directories(folder)) { error = "cannot create " + std::string(folder); return false; }
    const scene::WorldGrid& g = doc.grid();
    const std::uint32_t n = g.count_x * g.count_z, s = t.samples, q = s - 1;
    std::mutex lock;
    std::vector<std::string> errors;
    std::atomic<std::uint32_t> tiles{0}, absent{0}, paint{0}, holes{0};
    std::atomic<std::uint64_t> hole_quads{0}, bytes{0}, off_grid{0};
    out.workers = detail::parallel_for(n, workers, [&](std::size_t i) {
        const auto k = static_cast<std::uint32_t>(i);
        const std::string key = g.key_of(k % g.count_x, k / g.count_x);
        const std::string chunk_name = std::string(world) + "/" + key;
        const auto fail = [&](const std::string& why) { const std::lock_guard<std::mutex> l(lock); errors.push_back(key + ": " + why); };
        std::vector<std::uint8_t> h, p, c;
        std::string heights_file, paint_file, holes_file, refused;
        if (!project.scene_path(chunk_name, scene::kTerrainFile, heights_file, refused)) { fail(refused); return; }
        if (!platform::read_file(heights_file, h)) { ++absent; return; }
        scene::HeightsHead head;
        std::string e;
        if (!scene::check_heights(h, head, e)) { fail(e); return; }
        if (head.samples != s) { fail(std::to_string(head.samples) + " samples per axis, the world's terrain has " + std::to_string(s)); return; }
        std::vector<float> composed(static_cast<std::size_t>(s) * s);
        std::memcpy(composed.data(), h.data() + sizeof head, composed.size() * sizeof(float));
        std::string chunk_dir;
        if (!project.scene_path(chunk_name, "", chunk_dir, e) || !compose_heights(chunk_dir, s, composed, e, project.resolved_root().get())) { fail(e); return; }
        std::vector<std::uint16_t> codes(composed.size());
        std::uint64_t off = 0;
        for (std::size_t j = 0; j < codes.size(); ++j) {
            const float v = composed[j];
            codes[j] = height_code(t, v);
            if (code_height(t, codes[j]) != v) ++off;
        }
        std::span<const std::uint8_t> indices;
        std::vector<std::uint8_t> cut;
        std::uint32_t count = 0;
        if (!project.scene_path(chunk_name, scene::kPaintFile, paint_file, refused)) { fail(refused); return; }
        const bool has_paint = read_tile_file(paint_file, p);
        if (has_paint && t.layers.empty()) { fail(std::string(scene::kPaintFile) + " in a world without a layer table"); return; }
        if (has_paint && !scene::check_paint(p, q, static_cast<std::uint32_t>(t.layers.size()), indices, e)) { fail(std::string(scene::kPaintFile) + ": " + e); return; }
        if (!project.scene_path(chunk_name, scene::kHolesFile, holes_file, refused)) { fail(refused); return; }
        const bool has_holes = read_tile_file(holes_file, c);
        if (has_holes && !scene::check_holes(c, q, cut, count, e)) { fail(std::string(scene::kHolesFile) + ": " + e); return; }
        std::string blend_file;
        std::vector<std::uint8_t> b;
        std::vector<std::uint16_t> blend;
        if (!project.scene_path(chunk_name, scene::kBlendFile, blend_file, refused)) { fail(refused); return; }
        if (read_tile_file(blend_file, b) && !scene::check_blend(b, q, static_cast<std::uint32_t>(t.layers.size()), blend, e)) { fail(std::string(scene::kBlendFile) + ": " + e); return; }
        std::uint64_t written = 0;
        if (const std::string out_file = platform::join(folder, key + ".blend.png"); !blend.empty()) {
            assets::Image img;
            img.width = img.height = q;
            img.format = assets::PixelFormat::RGBA8;
            img.srgb = false;
            img.pixels.assign(blend.size() * 4, 255);
            for (std::size_t j = 0; j < blend.size(); ++j) { img.pixels[j * 4] = static_cast<std::uint8_t>(blend[j] & 0xFFu); img.pixels[j * 4 + 1] = static_cast<std::uint8_t>(blend[j] >> 8); img.pixels[j * 4 + 2] = 0; }
            const std::vector<std::uint8_t> png_bytes = assets::encode_png(img);
            if (!platform::write_file(out_file, png_bytes)) { fail("cannot write its second layers"); return; }
            written += png_bytes.size();
        } else if (platform::exists(out_file) && !platform::remove_file(out_file)) { fail("cannot remove its old second layers"); return; }
        if (format == TileFormat::Raw) {
            const std::size_t qq = static_cast<std::size_t>(q) * q;
            std::vector<std::uint8_t> raw(codes.size() * 2 + (has_paint || has_holes ? qq : 0) + (has_holes ? qq : 0), 0);
            for (std::size_t j = 0; j < codes.size(); ++j) { raw[2 * j] = static_cast<std::uint8_t>(codes[j] & 0xFF); raw[2 * j + 1] = static_cast<std::uint8_t>(codes[j] >> 8); }
            if (has_paint) std::memcpy(raw.data() + codes.size() * 2, indices.data(), qq);
            if (has_holes) std::memcpy(raw.data() + codes.size() * 2 + qq, cut.data(), qq);
            if (!platform::write_file(platform::join(folder, key + ".r16"), raw)) { fail("cannot write its tile"); return; }
            written += raw.size();
        } else {
            const auto png = [&](const std::string& file, std::uint32_t w, bool sixteen, auto value) {
                assets::Image img;
                img.width = img.height = w;
                img.format = sixteen ? assets::PixelFormat::RGBA16 : assets::PixelFormat::RGBA8;
                img.srgb = false;
                img.pixels.resize(static_cast<std::size_t>(w) * w * img.bytes_per_pixel());
                for (std::size_t j = 0; j < static_cast<std::size_t>(w) * w; ++j) {
                    const std::uint16_t v = value(j);
                    if (sixteen) { const std::uint16_t px[4] = {v, v, v, 65535}; std::memcpy(img.pixels.data() + j * 8, px, 8); }
                    else { const auto b = static_cast<std::uint8_t>(v); img.pixels[j * 4] = img.pixels[j * 4 + 1] = img.pixels[j * 4 + 2] = b; img.pixels[j * 4 + 3] = 255; }
                }
                const std::vector<std::uint8_t> bytes_out = assets::encode_png(img);
                written += bytes_out.size();
                return platform::write_file(platform::join(folder, file), bytes_out);
            };
            if (!png(key + ".png", s, true, [&](std::size_t j) { return codes[j]; })) { fail("cannot write its heights"); return; }
            if (has_paint && !png(key + ".paint.png", q, false, [&](std::size_t j) { return std::uint16_t{indices[j]}; })) { fail("cannot write its paint"); return; }
            if (has_holes && !png(key + ".holes.png", q, false, [&](std::size_t j) { return static_cast<std::uint16_t>(cut[j] != 0 ? 255 : 0); })) { fail("cannot write its holes"); return; }
        }
        ++tiles;
        if (has_paint) ++paint;
        if (has_holes) { ++holes; hole_quads += count; }
        off_grid += off;
        bytes += written;
    });
    if (!errors.empty()) {
        std::sort(errors.begin(), errors.end());
        error = std::to_string(errors.size()) + " tiles failed, the first: " + errors.front();
        return false;
    }
    out.tiles = tiles;
    out.absent = absent;
    out.paint = paint;
    out.holes = holes;
    out.hole_quads = hole_quads;
    out.bytes = bytes;
    out.off_grid = off_grid;
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    return true;
}

}  // namespace jage::terrain
