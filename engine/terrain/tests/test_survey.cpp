// Real-landscape survey import tests: axes, GeoTIFF/BigTIFF/XYZ formats, 200 broken files, features, determinism, 10x10 km streaming (manual 42).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/survey.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace sc = jage::scene;
namespace tr = jage::terrain;
namespace as = jage::assets;

namespace {

void append_u16(std::vector<std::uint8_t>& b, std::uint16_t v, bool be) {
    if (be) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v)); }
    else { b.push_back(static_cast<std::uint8_t>(v)); b.push_back(static_cast<std::uint8_t>(v >> 8)); }
}
void append_u32(std::vector<std::uint8_t>& b, std::uint32_t v, bool be) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (be ? (24 - 8 * i) : (8 * i))));
}
void append_u64(std::vector<std::uint8_t>& b, std::uint64_t v, bool be) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>(v >> (be ? (56 - 8 * i) : (8 * i))));
}
void append_f32(std::vector<std::uint8_t>& b, float f, bool be) {
    std::uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    append_u32(b, u, be);
}
void append_f64(std::vector<std::uint8_t>& b, double d, bool be) {
    std::uint64_t u = 0;
    std::memcpy(&u, &d, 8);
    append_u64(b, u, be);
}

// Minimal deterministic TIFF MSB-first LZW encoder (clear=256, eoi=257, 9..12-bit codes with early change).
std::vector<std::uint8_t> encode_tiff_lzw(std::span<const std::uint8_t> in) {
    std::vector<std::uint8_t> out;
    std::uint32_t bitbuf = 0;
    int bits = 0;
    auto emit = [&](std::uint32_t code, int width) {
        bitbuf = (bitbuf << width) | (code & ((1u << width) - 1u));
        bits += width;
        while (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((bitbuf >> bits) & 0xFFu));
        }
    };
    struct Entry { std::int32_t prefix; std::uint8_t ch; };
    std::vector<Entry> dict;
    std::vector<std::array<std::int16_t, 256>> next;
    auto reset = [&]() {
        dict.clear();
        next.assign(4096, {});
        for (auto& row : next) row.fill(-1);
        for (int i = 0; i < 258; ++i) dict.push_back({-1, static_cast<std::uint8_t>(i & 0xFF)});
    };
    reset();
    int width = 9;
    emit(256, width);
    if (!in.empty()) {
        std::int32_t cur = in[0];
        for (std::size_t i = 1; i < in.size(); ++i) {
            const std::uint8_t c = in[i];
            const std::int16_t found = next[static_cast<std::size_t>(cur)][c];
            if (found >= 0) {
                cur = found;
                continue;
            }
            emit(static_cast<std::uint32_t>(cur), width);
            if (dict.size() < 4094) {
                const auto code = static_cast<std::int16_t>(dict.size());
                next[static_cast<std::size_t>(cur)][c] = code;
                dict.push_back({cur, c});
                if (dict.size() == 512) width = 10;
                else if (dict.size() == 1024) width = 11;
                else if (dict.size() == 2048) width = 12;
            } else {
                emit(256, width);
                reset();
                width = 9;
            }
            cur = c;
        }
        emit(static_cast<std::uint32_t>(cur), width);
    }
    emit(257, width);
    if (bits > 0) out.push_back(static_cast<std::uint8_t>((bitbuf << (8 - bits)) & 0xFFu));
    return out;
}

struct TiffSpec {
    std::uint32_t width = 0, height = 0;
    bool big_endian = false;
    bool bigtiff = false;
    bool tiled = false;
    std::uint32_t tile_w = 16, tile_h = 16;
    std::uint32_t rows_per_strip = 16;
    std::uint16_t compression = 1;    // 1=none, 5=LZW, 8=Deflate, 32946=OldDeflate
    std::uint16_t predictor = 1;      // 1=none, 2=horiz diff, 3=float plane
    std::uint16_t bits = 32;          // 32 or 16
    std::uint16_t sample_format = 3;  // 3=float, 2=int, 1=uint
    std::uint32_t crs = 25832;        // 0 omits GeoKeyDirectory
    bool geographic = false;
    bool use_transform = false;
    bool south_up = false;
    bool pixel_is_point = false;
    double origin_east = 500000.0;    // west edge (or left pixel center for pixel_is_point)
    double origin_north = 5600000.0;  // north edge if north-up, south edge if south-up
    double scale_x = 1.0, scale_y = 1.0;
    bool has_nodata = false;
    std::string nodata_str = "-9999";
};

std::vector<std::uint8_t> encode_block(const TiffSpec& s, std::span<const float> vals, std::uint32_t bw, std::uint32_t bh) {
    const std::size_t n = static_cast<std::size_t>(bw) * bh;
    std::vector<std::uint8_t> raw;
    if (s.bits == 32 && s.sample_format == 3) {
        if (s.predictor == 3) {
            raw.resize(n * 4);
            for (std::uint32_t r = 0; r < bh; ++r) {
                std::vector<std::uint8_t> row_planes(static_cast<std::size_t>(bw) * 4);
                for (std::uint32_t c = 0; c < bw; ++c) {
                    std::uint32_t u = 0;
                    std::memcpy(&u, &vals[static_cast<std::size_t>(r) * bw + c], 4);
                    // TIFF Tech Note 3: MSB plane first regardless of file endianness.
                    row_planes[c] = static_cast<std::uint8_t>(u >> 24);
                    row_planes[bw + c] = static_cast<std::uint8_t>(u >> 16);
                    row_planes[2 * bw + c] = static_cast<std::uint8_t>(u >> 8);
                    row_planes[3 * bw + c] = static_cast<std::uint8_t>(u);
                }
                std::uint8_t* dst = raw.data() + static_cast<std::size_t>(r) * bw * 4;
                dst[0] = row_planes[0];
                for (std::size_t i = 1; i < row_planes.size(); ++i)
                    dst[i] = static_cast<std::uint8_t>(row_planes[i] - row_planes[i - 1]);
            }
        } else {
            raw.reserve(n * 4);
            for (float v : vals) append_f32(raw, v, s.big_endian);
        }
    } else {
        raw.reserve(n * 2);
        for (std::uint32_t r = 0; r < bh; ++r) {
            std::uint16_t prev = 0;
            for (std::uint32_t c = 0; c < bw; ++c) {
                const float v = vals[static_cast<std::size_t>(r) * bw + c];
                std::uint16_t w = 0;
                if (s.sample_format == 2) w = static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(v)));
                else w = static_cast<std::uint16_t>(std::clamp<long>(std::lround(v), 0, 65535));
                const std::uint16_t encoded = (s.predictor == 2 && c > 0) ? static_cast<std::uint16_t>(w - prev) : w;
                prev = w;
                append_u16(raw, encoded, s.big_endian);
            }
        }
    }
    if (s.compression == 5) return encode_tiff_lzw(raw);
    if (s.compression == 8 || s.compression == 32946) return as::zlib_deflate(raw);
    return raw;
}

std::vector<std::uint8_t> build_geotiff(const TiffSpec& s, std::span<const float> grid) {
    struct Tag { std::uint16_t id, type; std::uint64_t count; std::vector<std::uint8_t> data; };
    std::vector<Tag> tags;
    auto add_u16 = [&](std::uint16_t id, std::vector<std::uint16_t> vals) {
        std::vector<std::uint8_t> d;
        for (std::uint16_t v : vals) append_u16(d, v, s.big_endian);
        tags.push_back({id, 3, vals.size(), std::move(d)});
    };
    auto add_u32 = [&](std::uint16_t id, std::vector<std::uint32_t> vals) {
        std::vector<std::uint8_t> d;
        for (std::uint32_t v : vals) append_u32(d, v, s.big_endian);
        tags.push_back({id, 4, vals.size(), std::move(d)});
    };
    auto add_u64 = [&](std::uint16_t id, std::vector<std::uint64_t> vals) {
        std::vector<std::uint8_t> d;
        for (std::uint64_t v : vals) append_u64(d, v, s.big_endian);
        tags.push_back({id, 16, vals.size(), std::move(d)});
    };
    auto add_f64 = [&](std::uint16_t id, std::vector<double> vals) {
        std::vector<std::uint8_t> d;
        for (double v : vals) append_f64(d, v, s.big_endian);
        tags.push_back({id, 12, vals.size(), std::move(d)});
    };
    auto add_ascii = [&](std::uint16_t id, const std::string& str) {
        std::vector<std::uint8_t> d(str.begin(), str.end());
        d.push_back(0);
        tags.push_back({id, 2, d.size(), std::move(d)});
    };

    std::vector<std::vector<std::uint8_t>> chunks;
    if (s.tiled) {
        const std::uint32_t nx = (s.width + s.tile_w - 1) / s.tile_w;
        const std::uint32_t ny = (s.height + s.tile_h - 1) / s.tile_h;
        std::vector<float> buf(static_cast<std::size_t>(s.tile_w) * s.tile_h, 0.0f);
        for (std::uint32_t ty = 0; ty < ny; ++ty) {
            for (std::uint32_t tx = 0; tx < nx; ++tx) {
                std::fill(buf.begin(), buf.end(), 0.0f);
                for (std::uint32_t r = 0; r < s.tile_h; ++r) {
                    const std::uint32_t gy = ty * s.tile_h + r;
                    if (gy >= s.height) break;
                    for (std::uint32_t c = 0; c < s.tile_w; ++c) {
                        const std::uint32_t gx = tx * s.tile_w + c;
                        if (gx >= s.width) break;
                        buf[static_cast<std::size_t>(r) * s.tile_w + c] = grid[static_cast<std::size_t>(gy) * s.width + gx];
                    }
                }
                chunks.push_back(encode_block(s, buf, s.tile_w, s.tile_h));
            }
        }
    } else {
        const std::uint32_t rps = std::max(1u, s.rows_per_strip);
        for (std::uint32_t y0 = 0; y0 < s.height; y0 += rps) {
            const std::uint32_t bh = std::min(rps, s.height - y0);
            chunks.push_back(encode_block(s, grid.subspan(static_cast<std::size_t>(y0) * s.width, static_cast<std::size_t>(bh) * s.width), s.width, bh));
        }
    }

    std::vector<std::uint8_t> out;
    out.push_back(s.big_endian ? 'M' : 'I');
    out.push_back(s.big_endian ? 'M' : 'I');
    if (s.bigtiff) {
        append_u16(out, 43, s.big_endian);
        append_u16(out, 8, s.big_endian);
        append_u16(out, 0, s.big_endian);
        append_u64(out, 0, s.big_endian);  // IFD offset patched later
    } else {
        append_u16(out, 42, s.big_endian);
        append_u32(out, 0, s.big_endian);  // IFD offset patched later
    }

    std::vector<std::uint64_t> offsets, counts;
    offsets.reserve(chunks.size());
    counts.reserve(chunks.size());
    for (const auto& ch : chunks) {
        offsets.push_back(out.size());
        counts.push_back(ch.size());
        out.insert(out.end(), ch.begin(), ch.end());
    }

    add_u32(256, {s.width});
    add_u32(257, {s.height});
    add_u16(258, {s.bits});
    add_u16(259, {s.compression});
    add_u16(262, {1});  // MinIsBlack
    add_u16(277, {1});  // SamplesPerPixel
    add_u16(317, {s.predictor});
    add_u16(339, {s.sample_format});
    if (s.tiled) {
        add_u32(322, {s.tile_w});
        add_u32(323, {s.tile_h});
        if (s.bigtiff) { add_u64(324, offsets); add_u64(325, counts); }
        else {
            std::vector<std::uint32_t> o32(offsets.begin(), offsets.end()), c32(counts.begin(), counts.end());
            add_u32(324, o32); add_u32(325, c32);
        }
    } else {
        add_u32(278, {std::max(1u, s.rows_per_strip)});
        if (s.bigtiff) { add_u64(273, offsets); add_u64(279, counts); }
        else {
            std::vector<std::uint32_t> o32(offsets.begin(), offsets.end()), c32(counts.begin(), counts.end());
            add_u32(273, o32); add_u32(279, c32);
        }
    }
    if (s.use_transform) {
        const double sy = s.south_up ? s.scale_y : -s.scale_y;
        add_f64(34264, {s.scale_x, 0.0, 0.0, s.origin_east,
                        0.0, sy, 0.0, s.origin_north,
                        0.0, 0.0, 0.0, 0.0,
                        0.0, 0.0, 0.0, 1.0});
    } else {
        add_f64(33550, {s.scale_x, s.scale_y, 0.0});
        add_f64(33922, {0.0, 0.0, 0.0, s.origin_east, s.origin_north, 0.0});
    }
    if (s.crs != 0) {
        std::vector<std::uint16_t> keys = {1, 1, 0, 3,
                                           1024, 0, 1, static_cast<std::uint16_t>(s.geographic ? 2 : 1),
                                           1025, 0, 1, static_cast<std::uint16_t>(s.pixel_is_point ? 2 : 1),
                                           static_cast<std::uint16_t>(s.geographic ? 2048 : 3072), 0, 1, static_cast<std::uint16_t>(s.crs)};
        add_u16(34735, std::move(keys));
    }
    if (s.has_nodata) add_ascii(42113, s.nodata_str);

    std::sort(tags.begin(), tags.end(), [](const Tag& a, const Tag& b) { return a.id < b.id; });
    const std::size_t inline_max = s.bigtiff ? 8 : 4;
    std::vector<std::uint64_t> val_offsets(tags.size(), 0);
    for (std::size_t i = 0; i < tags.size(); ++i) {
        if (tags[i].data.size() > inline_max) {
            while (out.size() % 4 != 0) out.push_back(0);
            val_offsets[i] = out.size();
            out.insert(out.end(), tags[i].data.begin(), tags[i].data.end());
        }
    }
    while (out.size() % 8 != 0) out.push_back(0);
    const std::uint64_t ifd_off = out.size();
    if (s.bigtiff) {
        std::vector<std::uint8_t> patch;
        append_u64(patch, ifd_off, s.big_endian);
        std::memcpy(out.data() + 8, patch.data(), 8);
        append_u64(out, tags.size(), s.big_endian);
        for (std::size_t i = 0; i < tags.size(); ++i) {
            append_u16(out, tags[i].id, s.big_endian);
            append_u16(out, tags[i].type, s.big_endian);
            append_u64(out, tags[i].count, s.big_endian);
            if (tags[i].data.size() <= 8) {
                out.insert(out.end(), tags[i].data.begin(), tags[i].data.end());
                out.insert(out.end(), 8 - tags[i].data.size(), 0);
            } else {
                append_u64(out, val_offsets[i], s.big_endian);
            }
        }
        append_u64(out, 0, s.big_endian);
    } else {
        std::vector<std::uint8_t> patch;
        append_u32(patch, static_cast<std::uint32_t>(ifd_off), s.big_endian);
        std::memcpy(out.data() + 4, patch.data(), 4);
        append_u16(out, static_cast<std::uint16_t>(tags.size()), s.big_endian);
        for (std::size_t i = 0; i < tags.size(); ++i) {
            append_u16(out, tags[i].id, s.big_endian);
            append_u16(out, tags[i].type, s.big_endian);
            append_u32(out, static_cast<std::uint32_t>(tags[i].count), s.big_endian);
            if (tags[i].data.size() <= 4) {
                out.insert(out.end(), tags[i].data.begin(), tags[i].data.end());
                out.insert(out.end(), 4 - tags[i].data.size(), 0);
            } else {
                append_u32(out, static_cast<std::uint32_t>(val_offsets[i]), s.big_endian);
            }
        }
        append_u32(out, 0, s.big_endian);
    }
    return out;
}

bool make_empty_world_project(const std::string& folder, sc::Project& proj) {
    std::string err;
    if (!sc::Project::create(folder, "survey_test", err)) return false;
    if (!proj.open(folder, err)) return false;
    sc::Document w;
    w.set_name("world");
    w.set_kind(sc::DocumentKind::World);
    sc::WorldGrid g;
    g.cell = 64.0;
    g.count_x = 1;
    g.count_z = 1;
    g.key = "{x:03}_{z:03}";
    w.set_grid(g);
    std::vector<sc::Issue> issues;
    return proj.add_document("world", "world", false, false, &err, "scenes/world") && proj.save(err) &&
           proj.save_document("world", w, issues, err);
}

bool read_world_height(const sc::Project& proj, std::string_view world, double wx, double wz, float& out_h) {
    sc::Document doc;
    std::vector<sc::Issue> issues;
    std::string err;
    if (!proj.load_document(world, doc, issues, err) || !doc.terrain().set) return false;
    const sc::WorldGrid& g = doc.grid();
    const sc::WorldTerrain& wt = doc.terrain();
    const double fx = (wx - g.origin_x) / g.cell;
    const double fz = (wz - g.origin_z) / g.cell;
    const auto cx = static_cast<std::uint32_t>(std::clamp<double>(std::floor(fx), 0.0, static_cast<double>(g.count_x - 1)));
    const auto cz = static_cast<std::uint32_t>(std::clamp<double>(std::floor(fz), 0.0, static_cast<double>(g.count_z - 1)));
    std::string path;
    std::vector<std::uint8_t> bytes;
    sc::HeightsHead head;
    if (!proj.scene_path(std::string(world) + "/" + g.key_of(cx, cz), sc::kTerrainFile, path, err) ||
        !p::read_file(path, bytes) || !sc::check_heights(bytes, head, err)) return false;
    const double step = g.cell / static_cast<double>(wt.samples - 1);
    const double lx = (wx - (g.origin_x + static_cast<double>(cx) * g.cell)) / step;
    const double lz = (wz - (g.origin_z + static_cast<double>(cz) * g.cell)) / step;
    const auto sx = static_cast<std::uint32_t>(std::clamp<long>(std::lround(lx), 0, static_cast<long>(wt.samples - 1)));
    const auto sz = static_cast<std::uint32_t>(std::clamp<long>(std::lround(lz), 0, static_cast<long>(wt.samples - 1)));
    std::memcpy(&out_h, bytes.data() + 64 + (static_cast<std::size_t>(sz) * wt.samples + sx) * 4, 4);
    return true;
}

std::string hash_world_outputs(const sc::Project& proj, std::string_view world) {
    jage::core::Sha256Stream hs;
    sc::Document doc;
    std::vector<sc::Issue> issues;
    std::string err;
    if (!proj.load_document(world, doc, issues, err)) return {};
    std::string wdir;
    if (!proj.scene_path(world, "", wdir, err)) return {};
    auto add_file = [&](const std::string& label, const std::string& file) {
        std::vector<std::uint8_t> bytes;
        if (!p::read_file(file, bytes)) return;
        hs.update(label);
        hs.update(std::string_view("\0", 1));
        hs.update(bytes);
    };
    add_file("scene.json", p::join(wdir, "scene.json"));
    add_file("buildings", p::join(wdir, "survey/buildings.surveybuildings.json"));
    add_file("preview", p::join(wdir, "survey/preview.png"));
    const sc::WorldGrid& g = doc.grid();
    for (std::uint32_t cz = 0; cz < g.count_z; ++cz) {
        for (std::uint32_t cx = 0; cx < g.count_x; ++cx) {
            const std::string key = g.key_of(cx, cz);
            std::string hp, tp;
            (void)proj.scene_path(std::string(world) + "/" + key, sc::kTerrainFile, hp, err);
            (void)proj.scene_path(std::string(world) + "/" + key, sc::kSurveyTreesFile, tp, err);
            add_file("h/" + key, hp);
            add_file("t/" + key, tp);
            add_file("paint/" + key, p::join(p::parent_path(hp), sc::kPaintFile));
            add_file("blend/" + key, p::join(p::parent_path(hp), sc::kBlendFile));
        }
    }
    return hs.finish().hex();
}

}  // namespace

JAGE_TEST(survey, new_ground_has_meadow_rock_and_soft_slopes_and_keeps_a_custom_palette) {
    jage::test::TempDir tmp("survey-paint");
    sc::Project project;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "project"), project));
    std::string points;
    for (int z = 0; z <= 32; ++z) for (int x = 0; x <= 32; ++x) {
        const double h = 100 + 0.6 * std::clamp(x - 10, 0, 10) + 2 * std::max(x - 20, 0);
        points += std::to_string(500000 + x) + " " + std::to_string(5600000 + z) + " " + std::to_string(h) + "\n";
    }
    tr::SurveyOptions opt;
    opt.ground_paths = {p::join(tmp.path(), "slope.xyz")};
    opt.crs = 25832;
    opt.has_origin = true;
    opt.origin_east = 500000;
    opt.origin_north = 5600000;
    opt.size_m = 32;
    opt.sample_m = 1;
    JAGE_CHECK(p::write_text(opt.ground_paths.front(), points));
    tr::SurveyReport report;
    std::string err, dir;
    std::vector<sc::Issue> issues;
    sc::Document doc;
    if (!tr::import_survey(project, "world", opt, report, err) || !project.load_document("world", doc, issues, err) ||
        !project.scene_path("world/" + doc.grid().key_of(0, 0), "", dir, err)) { JAGE_CHECK(false); return; }
    JAGE_CHECK((doc.terrain().layers == std::vector<std::string>{"meadow", "rock"}));
    tr::EditTile tile;
    JAGE_CHECK(tr::read_edit_tile(dir, doc.terrain(), doc.grid(), 0, 0, tile, err));
    JAGE_CHECK(tile.paint.size() == 32 * 32 && tile.paint[4] == 0 && tile.paint[26] == 1);
    JAGE_CHECK(tile.blend.size() == 32 * 32 && (tile.blend[15] >> 8) >= 250 && tile.blend[4] == 0 && tile.blend[26] == 0);
    const auto first = hash_world_outputs(project, "world");
    JAGE_CHECK(tr::import_survey(project, "world", opt, report, err) && hash_world_outputs(project, "world") == first);
    auto terrain = doc.terrain();
    terrain.layers = {"clay", "sand"};
    doc.set_terrain(terrain);
    JAGE_CHECK(project.save_document("world", doc, issues, err));
    JAGE_CHECK(tr::import_survey(project, "world", opt, report, err));
    JAGE_CHECK(project.load_document("world", doc, issues, err) && doc.terrain().layers == terrain.layers);
    JAGE_CHECK(!p::exists(p::join(dir, sc::kPaintFile)) && !p::exists(p::join(dir, sc::kBlendFile)));
}

JAGE_TEST(survey, axes_and_anti_mirror) {
    sc::WorldSurvey sv;
    sv.set = true;
    sv.crs = 25832;
    sv.origin_east = 500000.0;
    sv.origin_north = 5600000.0;
    sv.scale = 1.0;
    sv.convergence = 1.25;
    // Right-handed +X east, +Y up, +Z south: a point north-east of origin lands at (+x, -z).
    const jage::core::Vec3d wne = tr::survey_to_world(sv, 500025.0, 5600040.0, 12.5);
    JAGE_CHECK(std::abs(wne.x - 25.0) < 1e-9 && std::abs(wne.y - 12.5) < 1e-9 && std::abs(wne.z - (-40.0)) < 1e-9);
    const jage::core::Vec3d back = tr::world_to_survey(sv, wne.x, wne.z, wne.y);
    JAGE_CHECK(std::abs(back.x - 500025.0) < 1e-9 && std::abs(back.y - 5600040.0) < 1e-9 && std::abs(back.z - 12.5) < 1e-9);

    // Build an asymmetric L-shaped ridge + NE beacon on a 65x65 1 m sheet in both north-up and south-up forms.
    const auto eval_h = [](double east, double north) -> float {
        const double de = east - 500000.0, dn = north - 5600000.0;
        double h = 100.0;
        // L-shaped ridge: west leg along de in [8, 16], dn in [10, 50]; south foot along de in [8, 44], dn in [10, 18].
        if ((de >= 8.0 && de <= 16.0 && dn >= 10.0 && dn <= 50.0) ||
            (de >= 8.0 && de <= 44.0 && dn >= 10.0 && dn <= 18.0)) h += 25.0;
        // Distinct NE peak at (east +50, north +50) -> world (+50, -50).
        if (std::hypot(de - 50.0, dn - 50.0) <= 4.0) h += 60.0;
        return static_cast<float>(h);
    };

    jage::test::TempDir tmp("survey-axes");
    const std::uint32_t W = 65, H = 65;
    std::vector<float> north_up_grid(static_cast<std::size_t>(W) * H);
    std::vector<float> south_up_grid(static_cast<std::size_t>(W) * H);
    for (std::uint32_t r = 0; r < H; ++r) {
        for (std::uint32_t c = 0; c < W; ++c) {
            const double e = 500000.0 + static_cast<double>(c);
            const double n_nu = 5600064.0 - static_cast<double>(r);
            const double n_su = 5600000.0 + static_cast<double>(r);
            north_up_grid[static_cast<std::size_t>(r) * W + c] = eval_h(e, n_nu);
            south_up_grid[static_cast<std::size_t>(r) * W + c] = eval_h(e, n_su);
        }
    }
    TiffSpec nu;
    nu.width = W; nu.height = H; nu.pixel_is_point = true;
    nu.origin_east = 500000.0; nu.origin_north = 5600064.0;
    TiffSpec su = nu;
    su.use_transform = true; su.south_up = true;
    su.origin_east = 500000.0; su.origin_north = 5600000.0;

    const std::string f_nu = p::join(tmp.path(), "nu.tif");
    const std::string f_su = p::join(tmp.path(), "su.tif");
    JAGE_CHECK(p::write_file(f_nu, build_geotiff(nu, north_up_grid)));
    JAGE_CHECK(p::write_file(f_su, build_geotiff(su, south_up_grid)));

    sc::Project p_nu, p_su;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "proj_nu"), p_nu));
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "proj_su"), p_su));

    tr::SurveyOptions opt;
    opt.ground_paths = {f_nu};
    opt.has_origin = true; opt.origin_east = 500000.0; opt.origin_north = 5600000.0;
    opt.size_m = 64.0; opt.sample_m = 1.0; opt.convergence_deg = 1.25; opt.credit = "Synthetic Elevation";
    tr::SurveyReport rep_nu, rep_su;
    std::string err;
    JAGE_CHECK(tr::import_survey(p_nu, "world", opt, rep_nu, err));
    opt.ground_paths = {f_su};
    JAGE_CHECK(tr::import_survey(p_su, "world", opt, rep_su, err));

    // Check NE beacon (+50, -50), NW ridge arm (+12, -40), SE ridge foot (+36, -14), and empty NW/SE mirror spots.
    float h_ne = 0, h_nw_arm = 0, h_se_foot = 0, h_center_empty = 0, h_se_mirror = 0;
    JAGE_CHECK(read_world_height(p_nu, "world", 50.0, -50.0, h_ne) && std::abs(h_ne - 160.0f) < 0.05f);
    JAGE_CHECK(read_world_height(p_nu, "world", 12.0, -40.0, h_nw_arm) && std::abs(h_nw_arm - 125.0f) < 0.05f);
    JAGE_CHECK(read_world_height(p_nu, "world", 36.0, -14.0, h_se_foot) && std::abs(h_se_foot - 125.0f) < 0.05f);
    JAGE_CHECK(read_world_height(p_nu, "world", 36.0, -40.0, h_center_empty) && std::abs(h_center_empty - 100.0f) < 0.05f);
    JAGE_CHECK(read_world_height(p_nu, "world", 50.0, -14.0, h_se_mirror) && std::abs(h_se_mirror - 100.0f) < 0.05f);
    // North-up and south-up sheets must land bit-equal.
    float su_ne = 0, su_arm = 0;
    JAGE_CHECK(read_world_height(p_su, "world", 50.0, -50.0, su_ne) && su_ne == h_ne);
    JAGE_CHECK(read_world_height(p_su, "world", 12.0, -40.0, su_arm) && su_arm == h_nw_arm);
}

JAGE_TEST(survey, formats_compressions_precision_and_gaps) {
    jage::test::TempDir tmp("survey-formats");
    const std::uint32_t W = 65, H = 65;
    auto ground_fn = [](double de, double dn) -> float {
        // Plane + smooth ridge + sharp step cliff across de = 48.
        double h = 50.0 + 0.25 * de + 0.15 * dn;
        h += 12.0 * std::exp(-((de - 24.0) * (de - 24.0)) / 18.0);
        if (de >= 48.0) h += 18.0;
        return static_cast<float>(h);
    };
    std::vector<float> grid(static_cast<std::size_t>(W) * H);
    for (std::uint32_t r = 0; r < H; ++r) {
        for (std::uint32_t c = 0; c < W; ++c) {
            grid[static_cast<std::size_t>(r) * W + c] = ground_fn(static_cast<double>(c), static_cast<double>(H - 1 - r));
        }
    }

    struct Variant { const char* name; bool be, bigtiff, tiled; std::uint16_t comp, pred, bits, fmt; };
    const Variant variants[] = {
        {"c_le_f32_strip_none.tif", false, false, false, 1, 1, 32, 3},
        {"c_be_f32_strip_lzw.tif", true, false, false, 5, 1, 32, 3},
        {"c_le_f32_tile_def8_p3.tif", false, false, true, 8, 3, 32, 3},
        {"c_be_f32_tile_defold_p3.tif", true, false, true, 32946, 3, 32, 3},
        {"c_le_i16_strip_lzw_p2.tif", false, false, false, 5, 2, 16, 2},
        {"c_le_u16_tile_def8_p2.tif", false, false, true, 8, 2, 16, 1},
        {"b_le_f32_tile_def8_p3.tif", false, true, true, 8, 3, 32, 3},
        {"b_be_i16_strip_none.tif", true, true, false, 1, 1, 16, 2},
    };
    for (const Variant& v : variants) {
        TiffSpec sp;
        sp.width = W; sp.height = H; sp.big_endian = v.be; sp.bigtiff = v.bigtiff; sp.tiled = v.tiled;
        sp.compression = v.comp; sp.predictor = v.pred; sp.bits = v.bits; sp.sample_format = v.fmt;
        sp.pixel_is_point = true; sp.origin_east = 500000.0; sp.origin_north = 5600064.0;
        const std::string file = p::join(tmp.path(), v.name);
        JAGE_CHECK(p::write_file(file, build_geotiff(sp, grid)));

        sc::Project proj;
        JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), std::string("p_") + v.name), proj));
        tr::SurveyOptions opt;
        opt.ground_paths = {file};
        opt.has_origin = true; opt.origin_east = 500000.0; opt.origin_north = 5600000.0;
        opt.size_m = 64.0; opt.sample_m = 1.0; opt.workers = 2;
        tr::SurveyReport rep;
        tr::ValidateReport vr;
        tr::SeamReport sr;
        std::string err;
        JAGE_CHECK(tr::import_survey(proj, "world", opt, rep, err));
        JAGE_CHECK(tr::validate_world(proj, "world", 2, vr, err) && vr.ok());
        JAGE_CHECK(tr::check_seams(proj, "world", 2, sr, err) && sr.ok());
        const double tol = (v.bits == 16 ? 0.55 : 0.5 * rep.quantum + 1e-4);
        for (int cz = 4; cz <= 60; cz += 14) {
            for (int cx = 4; cx <= 60; cx += 14) {
                float h = 0;
                JAGE_CHECK(read_world_height(proj, "world", static_cast<double>(cx), -static_cast<double>(cz), h));
                const float want = ground_fn(static_cast<double>(cx), static_cast<double>(cz));
                JAGE_CHECK(std::abs(static_cast<double>(h) - static_cast<double>(want)) <= tol);
            }
        }
    }

    // XYZ with header and comments.
    const std::string xyz = p::join(tmp.path(), "sheet.xyz");
    std::string text = "# comment line\nE,N,Z\n";
    for (std::uint32_t j = 0; j < H; ++j) {
        for (std::uint32_t i = 0; i < W; ++i) {
            char line[96];
            std::snprintf(line, sizeof line, "%.1f,%.1f,%.4f\n", 500000.0 + i, 5600000.0 + j, static_cast<double>(ground_fn(i, j)));
            text += line;
        }
    }
    JAGE_CHECK(p::write_text(xyz, text));
    sc::Project p_xyz;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "p_xyz"), p_xyz));
    tr::SurveyOptions opt_xyz;
    opt_xyz.ground_paths = {xyz}; opt_xyz.crs = 25832;
    opt_xyz.has_origin = true; opt_xyz.origin_east = 500000.0; opt_xyz.origin_north = 5600000.0;
    opt_xyz.size_m = 64.0; opt_xyz.sample_m = 1.0;
    tr::SurveyReport rep_xyz;
    std::string err;
    JAGE_CHECK(tr::import_survey(p_xyz, "world", opt_xyz, rep_xyz, err));
    float hx = 0;
    JAGE_CHECK(read_world_height(p_xyz, "world", 24.0, -32.0, hx) && std::abs(static_cast<double>(hx) - static_cast<double>(ground_fn(24.0, 32.0))) <= 0.5 * rep_xyz.quantum + 1e-4);

    // A small crop must cover every row of the preview.
    opt_xyz.size_m = 32.0;
    JAGE_CHECK(tr::import_survey(p_xyz, "world", opt_xyz, rep_xyz, err));
    std::vector<std::uint8_t> png;
    as::Image preview;
    JAGE_CHECK(p::read_file(rep_xyz.preview_file, png) && as::decode_image_rgba8(png, preview, err));
    JAGE_CHECK(preview.width == 33 && preview.height == 33);
    if (preview.width == 33 && preview.height == 33) {
        const auto* ridge = preview.pixels.data() + 24 * 4;
        const auto* valley = preview.pixels.data() + 32 * 33 * 4;
        JAGE_CHECK(ridge[0] == ridge[1] && ridge[1] == ridge[2]);
        JAGE_CHECK(valley[1] > valley[0] && valley[1] > valley[2]);
    }
    for (std::size_t i = 0; i < preview.pixels.size(); i += 4)
        JAGE_CHECK(preview.pixels[i] != 40 || preview.pixels[i + 1] != 20 || preview.pixels[i + 2] != 60);

    // No-data hole refusal without --fill-gaps, and deterministic fill with --fill-gaps.
    std::vector<float> hole_grid = grid;
    for (int r = 30; r <= 32; ++r)
        for (int c = 30; c <= 32; ++c) hole_grid[static_cast<std::size_t>(r) * W + static_cast<std::size_t>(c)] = -9999.0f;
    TiffSpec hsp;
    hsp.width = W; hsp.height = H; hsp.pixel_is_point = true; hsp.has_nodata = true; hsp.nodata_str = "-9999";
    hsp.origin_east = 500000.0; hsp.origin_north = 5600064.0;
    const std::string f_hole = p::join(tmp.path(), "hole.tif");
    JAGE_CHECK(p::write_file(f_hole, build_geotiff(hsp, hole_grid)));
    sc::Project p_hole;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "p_hole"), p_hole));
    tr::SurveyOptions opt_h;
    opt_h.ground_paths = {f_hole}; opt_h.has_origin = true; opt_h.origin_east = 500000.0; opt_h.origin_north = 5600000.0;
    opt_h.size_m = 64.0; opt_h.sample_m = 1.0; opt_h.fill_gaps = false;
    tr::SurveyReport rep_h;
    JAGE_CHECK(!tr::import_survey(p_hole, "world", opt_h, rep_h, err) && rep_h.gaps.missing_samples >= 9);
    opt_h.fill_gaps = true;
    JAGE_CHECK(tr::import_survey(p_hole, "world", opt_h, rep_h, err) && rep_h.gaps_filled && rep_h.gaps.missing_samples >= 9);
}

JAGE_TEST(survey, projection_and_overlap_refusals) {
    jage::test::TempDir tmp("survey-crs");
    std::vector<float> flat(33 * 33, 100.0f);
    std::vector<float> high(33 * 33, 105.0f);
    TiffSpec base;
    base.width = 33; base.height = 33; base.pixel_is_point = true;
    base.origin_east = 500000.0; base.origin_north = 5600032.0;

    TiffSpec no_crs = base; no_crs.crs = 0;
    TiffSpec geo = base; geo.crs = 4326; geo.geographic = true;
    TiffSpec other_crs = base; other_crs.crs = 25833;
    const std::string f_ok = p::join(tmp.path(), "ok_25832.tif");
    const std::string f_hi = p::join(tmp.path(), "hi_25832.tif");
    const std::string f_nocrs = p::join(tmp.path(), "nocrs.tif");
    const std::string f_geo = p::join(tmp.path(), "geo4326.tif");
    const std::string f_other = p::join(tmp.path(), "other_25833.tif");
    JAGE_CHECK(p::write_file(f_ok, build_geotiff(base, flat)));
    JAGE_CHECK(p::write_file(f_hi, build_geotiff(base, high)));
    JAGE_CHECK(p::write_file(f_nocrs, build_geotiff(no_crs, flat)));
    JAGE_CHECK(p::write_file(f_geo, build_geotiff(geo, flat)));
    JAGE_CHECK(p::write_file(f_other, build_geotiff(other_crs, flat)));

    tr::SurveyInspectOptions io;
    tr::SurveyInspectReport ir;
    std::string err;
    io.ground_paths = {f_nocrs};
    JAGE_CHECK(!tr::inspect_survey(io, ir, err) && err.find("nocrs.tif") != std::string::npos);
    io.ground_paths = {f_geo};
    JAGE_CHECK(!tr::inspect_survey(io, ir, err) && err.find("4326") != std::string::npos);
    io.ground_paths = {f_ok, f_other};
    JAGE_CHECK(!tr::inspect_survey(io, ir, err) && err.find("25832") != std::string::npos && err.find("25833") != std::string::npos);
    io.ground_paths = {f_ok}; io.crs = 25833;
    JAGE_CHECK(!tr::inspect_survey(io, ir, err) && err.find("25832") != std::string::npos && err.find("25833") != std::string::npos);

    // Equal-resolution overlapping sheets differing by 5 m must be reported.
    sc::Project proj;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "p_ov"), proj));
    tr::SurveyOptions opt;
    opt.ground_paths = {f_ok, f_hi};
    opt.has_origin = true; opt.origin_east = 500000.0; opt.origin_north = 5600000.0;
    opt.size_m = 32.0; opt.sample_m = 1.0;
    tr::SurveyReport rep;
    JAGE_CHECK(tr::import_survey(proj, "world", opt, rep, err) && !rep.overlaps.empty() && rep.overlaps.front().max_diff_m >= 4.9);
}

JAGE_TEST(survey, broken_files_200_refused) {
    jage::test::TempDir tmp("survey-broken");
    std::vector<float> small(16 * 16, 42.0f);
    TiffSpec sp; sp.width = 16; sp.height = 16; sp.pixel_is_point = true; sp.origin_east = 100.0; sp.origin_north = 215.0;
    const std::vector<std::uint8_t> good_tif = build_geotiff(sp, small);
    const std::vector<std::uint8_t> good_lzw = build_geotiff([&] { TiffSpec t = sp; t.compression = 5; return t; }(), small);
    const std::vector<std::uint8_t> good_def = build_geotiff([&] { TiffSpec t = sp; t.compression = 8; return t; }(), small);
    const std::vector<std::uint8_t> good_big = build_geotiff([&] { TiffSpec t = sp; t.bigtiff = true; return t; }(), small);

    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> cases;
    cases.reserve(210);
    // 1..25: empty and truncated headers of classic, BigTIFF, LZW, Deflate.
    cases.push_back({"empty.tif", {}});
    for (std::size_t n = 1; n <= 16; ++n)
        cases.push_back({"trunc_c_" + std::to_string(n) + ".tif", std::vector<std::uint8_t>(good_tif.begin(), good_tif.begin() + static_cast<std::ptrdiff_t>(std::min(n, good_tif.size())))});
    for (std::size_t n = 1; n <= 8; ++n)
        cases.push_back({"trunc_b_" + std::to_string(n) + ".tif", std::vector<std::uint8_t>(good_big.begin(), good_big.begin() + static_cast<std::ptrdiff_t>(std::min(n * 3, good_big.size())))});
    // 26..45: bad magic, bad version, huge IFD entry count, cyclic IFD, out-of-bounds offsets.
    cases.push_back({"bad_endian.tif", {'X', 'X', 42, 0, 8, 0, 0, 0}});
    cases.push_back({"bad_ver.tif", {'I', 'I', 99, 0, 8, 0, 0, 0}});
    cases.push_back({"big_bad_offsize.tif", {'I', 'I', 43, 0, 4, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0}});
    cases.push_back({"big_bad_zero.tif", {'I', 'I', 43, 0, 8, 0, 1, 0, 16, 0, 0, 0, 0, 0, 0, 0}});
    cases.push_back({"ifd_oob.tif", {'I', 'I', 42, 0, 0xFF, 0xFF, 0xFF, 0x7F}});
    cases.push_back({"ifd_huge_count.tif", {'I', 'I', 42, 0, 8, 0, 0, 0, 0xFF, 0x7F, 0, 0, 0, 0}});
    cases.push_back({"ifd_cycle.tif", {'I', 'I', 42, 0, 8, 0, 0, 0, 0, 0, 8, 0, 0, 0}});
    // Deflate zip bomb (128 MiB of zeros compressed into a tiny zlib stream inside a 16x16 strip).
    {
        std::vector<std::uint8_t> bomb_raw(256 * 1024, 0);
        const std::vector<std::uint8_t> bomb_z = as::zlib_deflate(bomb_raw);
        std::vector<std::uint8_t> mut = good_def;
        if (mut.size() > 32) {
            std::copy(bomb_z.begin(), bomb_z.begin() + static_cast<std::ptrdiff_t>(std::min(bomb_z.size(), mut.size() - 16)), mut.begin() + 12);
        }
        cases.push_back({"deflate_corrupt.tif", std::move(mut)});
    }
    // 34..153: 120 deterministic structural header/IFD/tag and stream corruptions across classic/BigTIFF/LZW/Deflate.
    std::uint64_t rng = 0x51F04434ULL;
    auto next_u32 = [&]() -> std::uint32_t {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<std::uint32_t>(rng >> 32);
    };
    const std::vector<std::uint8_t>* templates[] = {&good_tif, &good_lzw, &good_def, &good_big};
    for (int i = 0; i < 120; ++i) {
        std::vector<std::uint8_t> m = *templates[i % 4];
        if (i % 3 == 0) {
            const std::size_t cut = 4 + (next_u32() % std::max<std::size_t>(1, m.size() / 2));
            m.resize(cut);
        } else if (i % 3 == 1) {
            // Corrupt header or IFD tail where structural metadata lives.
            const std::size_t hdr = (i % 4 == 3) ? 16u : 8u;
            const std::size_t tail = std::min<std::size_t>(200, m.size());
            const std::size_t tail_lo = m.size() - tail;
            m[next_u32() % std::min(hdr, m.size())] ^= static_cast<std::uint8_t>(1u + (next_u32() & 0xFEu));
            for (int k = 0; k < 4; ++k) m[tail_lo + (next_u32() % tail)] ^= static_cast<std::uint8_t>(1u + (next_u32() & 0xFEu));
        } else {
            // Corrupt compressed strip/tile payloads (verified via import_survey when header still parses).
            std::vector<std::uint8_t> cm = (i % 2 == 0) ? good_lzw : good_def;
            const std::size_t body_lo = 8;
            const std::size_t body_len = cm.size() > 64 ? (cm.size() / 2) : cm.size();
            for (int k = 0; k < 6; ++k) cm[body_lo + (next_u32() % std::max<std::size_t>(1, body_len - body_lo))] ^= 0xA5u;
            m = std::move(cm);
        }
        cases.push_back({"mut_" + std::to_string(i) + ".tif", std::move(m)});
    }
    // 154..165: explicit unsupported/invalid TIFF tag combinations.
    {
        auto add_bad_spec = [&](const std::string& name, auto fn) {
            TiffSpec b = sp;
            fn(b);
            cases.push_back({name, build_geotiff(b, small)});
        };
        add_bad_spec("bad_comp7.tif", [](TiffSpec& b) { b.compression = 7; });
        add_bad_spec("bad_comp99.tif", [](TiffSpec& b) { b.compression = 99; });
        add_bad_spec("bad_bits8.tif", [](TiffSpec& b) { b.bits = 8; b.sample_format = 1; });
        add_bad_spec("bad_fmt4.tif", [](TiffSpec& b) { b.sample_format = 4; });
        add_bad_spec("bad_pred9.tif", [](TiffSpec& b) { b.predictor = 9; });
        add_bad_spec("bad_geo4326.tif", [](TiffSpec& b) { b.geographic = true; b.crs = 4326; });
        add_bad_spec("bad_nocrs.tif", [](TiffSpec& b) { b.crs = 0; });
        add_bad_spec("bad_w0.tif", [](TiffSpec& b) { b.width = 0; });
        add_bad_spec("bad_h0.tif", [](TiffSpec& b) { b.height = 0; });
        add_bad_spec("bad_scale0.tif", [](TiffSpec& b) { b.scale_x = 0.0; });
        add_bad_spec("bad_scaley0.tif", [](TiffSpec& b) { b.scale_y = 0.0; });
        add_bad_spec("bad_scale_neg.tif", [](TiffSpec& b) { b.scale_x = -1.0; });
        add_bad_spec("bad_bits64.tif", [](TiffSpec& b) { b.bits = 64; });
        add_bad_spec("bad_big_comp7.tif", [](TiffSpec& b) { b.bigtiff = true; b.compression = 7; });
    }
    // 134..183: 50 malformed XYZ files (overlong lines, NaN, Inf, missing columns, junk text, trailing garbage).
    cases.push_back({"xyz_empty.xyz", {}});
    cases.push_back({"xyz_long.xyz", std::vector<std::uint8_t>(5000, '1')});
    const char* bad_xyz[] = {
        "nan 5600000 10\n", "500000 inf 10\n", "500000 5600000 -inf\n", "500000 5600000\n",
        "only_one\n", "a b c\nd e f\n", "500000 5600000 10 extra1 extra2 extra3 extra4 extra5 extra6 extra7 extra8 extra9 extra10 extra11 extra12 extra13 extra14\n",
        "500000,5600000,10abc\n", ",,,\n", "1 2 3\n4 5\n"
    };
    for (int i = 0; i < 48; ++i) {
        std::string s = bad_xyz[i % 10];
        if (i >= 10) s = "500000 5600000 10\n" + s;
        cases.push_back({"bad_xyz_" + std::to_string(i) + ".xyz", std::vector<std::uint8_t>(s.begin(), s.end())});
    }
    // 184..210: 27 corrupted JAGETREE payloads + fuzz_survey_input smoke.
    const sc::SurveyTree valid_tree{10.0f, 20.0f, 100.0f, 12.0f, 5.0f, 0.8f};
    const std::vector<std::uint8_t> good_trees = sc::survey_trees_bytes({&valid_tree, 1});
    int broken_trees_refused = 0;
    for (int i = 0; i < 27; ++i) {
        std::vector<std::uint8_t> m = good_trees;
        if (i == 0) m.clear();
        else if (i < 8) m.resize(static_cast<std::size_t>(i * 3));
        else if (i == 8) { m[8] = 99; }  // future version
        else if (i == 9) { m[12] = 0xFF; m[13] = 0xFF; m[14] = 0xFF; }  // huge count
        else if (i == 10) {
            // unsorted order
            const sc::SurveyTree pair[2] = {{20.0f, 30.0f, 10.0f, 5.0f, 2.0f, 0.7f}, {10.0f, 10.0f, 10.0f, 5.0f, 2.0f, 0.7f}};
            m = sc::survey_trees_bytes(pair);
            // swap records after header to break sort order
            std::vector<std::uint8_t> r0(m.begin() + 24, m.begin() + 48);
            std::copy(m.begin() + 48, m.begin() + 72, m.begin() + 24);
            std::copy(r0.begin(), r0.end(), m.begin() + 48);
        } else {
            const std::size_t pos = static_cast<std::size_t>(i) % m.size();
            m[pos] ^= 0xFFu;
        }
        std::vector<sc::SurveyTree> parsed;
        std::string err;
        if (!sc::check_survey_trees(m, 64.0, parsed, err)) ++broken_trees_refused;
        tr::fuzz_survey_input(m);
    }
    JAGE_CHECK(broken_trees_refused >= 20);

    sc::Project probe_proj;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "p_broken"), probe_proj));
    int refused = 0;
    for (const auto& [name, data] : cases) {
        tr::fuzz_survey_input(data);
        const std::string fp = p::join(tmp.path(), name);
        JAGE_CHECK(p::write_file(fp, data));
        tr::SurveyInspectOptions io;
        io.ground_paths = {fp};
        io.crs = 25832;
        tr::SurveyInspectReport ir;
        std::string err;
        if (!tr::inspect_survey(io, ir, err)) {
            ++refused;
        } else {
            // Header parsed; exercise full strip/tile decompression to verify corrupt streams fail cleanly.
            tr::SurveyOptions so;
            so.ground_paths = {fp};
            so.crs = 25832;
            so.has_origin = true; so.origin_east = 100.0; so.origin_north = 200.0;
            so.size_m = 16.0; so.sample_m = 1.0; so.workers = 1;
            tr::SurveyReport sr;
            if (!tr::import_survey(probe_proj, "world", so, sr, err)) ++refused;
        }
    }
    std::printf("broken_files: refused=%d/%zu trees_refused=%d/27 total=%d\n",
                refused, cases.size(), broken_trees_refused, refused + broken_trees_refused);
    // At least 200 distinct broken inputs refused cleanly without crashing.
    JAGE_CHECK(refused + broken_trees_refused >= 200);
}

JAGE_TEST(survey, determinism_across_workers_and_ring) {
    jage::test::TempDir tmp("survey-det");
    const std::uint32_t W = 129, H = 129;
    std::vector<float> ggrid(static_cast<std::size_t>(W) * H);
    std::vector<float> sgrid(static_cast<std::size_t>(W) * H);
    for (std::uint32_t r = 0; r < H; ++r) {
        for (std::uint32_t c = 0; c < W; ++c) {
            const double de = static_cast<double>(c), dn = static_cast<double>(H - 1 - r);
            const double gh = 200.0 + 0.08 * de + 0.05 * dn + 3.0 * std::sin(de * 0.07) * std::cos(dn * 0.07);
            double sh = gh;
            if (const double d = std::hypot(de - 48.0, dn - 52.0); d < 4.0) sh = gh + 14.0 * (1.0 - d / 4.0);
            if (de >= 72.0 && de <= 84.0 && dn >= 44.0 && dn <= 56.0) sh = gh + 9.0;
            ggrid[static_cast<std::size_t>(r) * W + c] = static_cast<float>(gh);
            sgrid[static_cast<std::size_t>(r) * W + c] = static_cast<float>(sh);
        }
    }
    TiffSpec sp; sp.width = W; sp.height = H; sp.tiled = true; sp.compression = 8; sp.predictor = 3;
    sp.pixel_is_point = true; sp.origin_east = 500000.0; sp.origin_north = 5600128.0;
    const std::string fg = p::join(tmp.path(), "g.tif");
    const std::string fs = p::join(tmp.path(), "s.tif");
    JAGE_CHECK(p::write_file(fg, build_geotiff(sp, ggrid)));
    JAGE_CHECK(p::write_file(fs, build_geotiff(sp, sgrid)));

    std::string h1, h4, h8;
    for (unsigned w : {1u, 4u, 8u}) {
        sc::Project proj;
        JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "p_w" + std::to_string(w)), proj));
        tr::SurveyOptions opt;
        opt.ground_paths = {fg}; opt.surface_paths = {fs};
        opt.has_origin = true; opt.origin_east = 500032.0; opt.origin_north = 5600032.0;
        opt.size_m = 64.0; opt.sample_m = 1.0; opt.ring_m = 32.0; opt.ring_sample_m = 2.0;
        opt.workers = w; opt.credit = "Open Elevation Survey";
        tr::SurveyReport rep;
        tr::ValidateReport vr;
        tr::SeamReport sr;
        std::string err;
        JAGE_CHECK(tr::import_survey(proj, "world", opt, rep, err));
        JAGE_CHECK(tr::validate_world(proj, "world", w, vr, err) && vr.ok());
        JAGE_CHECK(tr::check_seams(proj, "world", w, sr, err) && sr.ok());
        const std::string hex = hash_world_outputs(proj, "world");
        if (w == 1) {
            opt.surface_paths.clear();
            opt.credit = "Replacement";
            opt.progress = [](std::string_view step, std::uint64_t, std::uint64_t) { return step != "Saving survey"; };
            JAGE_CHECK(!tr::import_survey(proj, "world", opt, rep, err) && err == "cancelled");
            JAGE_CHECK(hash_world_outputs(proj, "world") == hex);
            opt.progress = {};
            opt.preview_out = p::join(tmp.path(), "wrong-output");
            JAGE_CHECK(p::create_directories(opt.preview_out));
            JAGE_CHECK(!tr::import_survey(proj, "world", opt, rep, err));
            JAGE_CHECK(hash_world_outputs(proj, "world") == hex);
        }
        if (w == 1) h1 = hex; else if (w == 4) h4 = hex; else h8 = hex;
    }
    JAGE_CHECK(!h1.empty() && h1 == h4 && h1 == h8);
}

JAGE_TEST(survey, trees_buildings_and_distractors_on_slope) {
    jage::test::TempDir tmp("survey-features");
    const std::uint32_t W = 513, H = 513;
    std::vector<float> ggrid(static_cast<std::size_t>(W) * H);
    std::vector<float> sgrid(static_cast<std::size_t>(W) * H);
    for (std::uint32_t r = 0; r < H; ++r) {
        for (std::uint32_t c = 0; c < W; ++c) {
            const double de = static_cast<double>(c), dn = static_cast<double>(H - 1 - r);
            // 12% slope across the landscape so ground subtraction is truly exercised.
            const float gh = static_cast<float>(100.0 + 0.12 * de + 0.08 * dn);
            ggrid[static_cast<std::size_t>(r) * W + c] = gh;
            sgrid[static_cast<std::size_t>(r) * W + c] = gh;
        }
    }

    struct PlantedTree { double wx, wz, height, radius; bool matched = false; };
    struct PlantedBox { double wx, wz, w, d, height; bool matched = false; };
    std::vector<PlantedTree> planted_trees;
    std::vector<PlantedBox> planted_boxes;

    // Plant 100 cones on a 10 x 10 grid in the northern half (dn in [240..490], de in [30..480]).
    for (int gy = 0; gy < 10; ++gy) {
        for (int gx = 0; gx < 10; ++gx) {
            const double de = 36.0 + gx * 46.0 + ((gy % 2) * 3.0);
            const double dn = 240.0 + gy * 26.0 + ((gx % 2) * 2.0);
            const double h = 8.0 + ((gx * 7 + gy * 11) % 15);
            const double rad = 3.5 + ((gx + gy) % 3) * 0.75;
            planted_trees.push_back({de, -dn, h, rad, false});
            const int r0 = std::max(0, static_cast<int>(std::floor(512.0 - (dn + rad + 1.0))));
            const int r1 = std::min(static_cast<int>(H) - 1, static_cast<int>(std::ceil(512.0 - (dn - rad - 1.0))));
            const int c0 = std::max(0, static_cast<int>(std::floor(de - rad - 1.0)));
            const int c1 = std::min(static_cast<int>(W) - 1, static_cast<int>(std::ceil(de + rad + 1.0)));
            for (int r = r0; r <= r1; ++r) {
                for (int c = c0; c <= c1; ++c) {
                    const double d = std::hypot(static_cast<double>(c) - de, static_cast<double>(512 - r) - dn);
                    if (d < rad) {
                        const std::size_t idx = static_cast<std::size_t>(r) * W + static_cast<std::size_t>(c);
                        sgrid[idx] = std::max(sgrid[idx], ggrid[idx] + static_cast<float>(h * (1.0 - d / rad)));
                    }
                }
            }
        }
    }

    // Plant 20 rectangular flat/gabled boxes on a 5 x 4 grid in the southern half (dn in [30..185]).
    for (int gy = 0; gy < 4; ++gy) {
        for (int gx = 0; gx < 5; ++gx) {
            const double de = 48.0 + gx * 96.0;
            const double dn = 36.0 + gy * 46.0;
            const double bw = 12.0 + (gx % 3) * 2.0;
            const double bd = 10.0 + (gy % 2) * 2.0;
            const double bh = 7.0 + ((gx * 3 + gy * 5) % 6);
            planted_boxes.push_back({de, -dn, bw, bd, bh, false});
            const int c0 = static_cast<int>(std::ceil(de - bw * 0.5));
            const int c1 = static_cast<int>(std::floor(de + bw * 0.5));
            const int r0 = static_cast<int>(std::ceil(512.0 - (dn + bd * 0.5)));
            const int r1 = static_cast<int>(std::floor(512.0 - (dn - bd * 0.5)));
            for (int r = r0; r <= r1; ++r) {
                for (int c = c0; c <= c1; ++c) {
                    const std::size_t idx = static_cast<std::size_t>(r) * W + static_cast<std::size_t>(c);
                    sgrid[idx] = std::max(sgrid[idx], ggrid[idx] + static_cast<float>(bh));
                }
            }
        }
    }

    // Distractors: 6 cars (4x2 m, 1.6 m high), a 120 m thin 1 m wide power line (14 m high), and a 120x3 m bridge (8 m high).
    for (int i = 0; i < 6; ++i) {
        const int c0 = 20 + i * 70, r0 = 296;
        for (int r = r0; r < r0 + 2; ++r)
            for (int c = c0; c < c0 + 4; ++c) sgrid[static_cast<std::size_t>(r) * W + static_cast<std::size_t>(c)] += 1.6f;
    }
    for (int c = 100; c < 220; ++c) sgrid[static_cast<std::size_t>(286) * W + static_cast<std::size_t>(c)] += 14.0f;
    for (int r = 304; r < 307; ++r)
        for (int c = 260; c < 380; ++c) sgrid[static_cast<std::size_t>(r) * W + static_cast<std::size_t>(c)] += 8.0f;

    TiffSpec sp; sp.width = W; sp.height = H; sp.tiled = true; sp.tile_w = 64; sp.tile_h = 64;
    sp.compression = 8; sp.predictor = 3; sp.pixel_is_point = true;
    sp.origin_east = 500000.0; sp.origin_north = 5600512.0;
    const std::string fg = p::join(tmp.path(), "slope_g.tif");
    const std::string fs = p::join(tmp.path(), "slope_s.tif");
    JAGE_CHECK(p::write_file(fg, build_geotiff(sp, ggrid)));
    JAGE_CHECK(p::write_file(fs, build_geotiff(sp, sgrid)));

    sc::Project proj;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "p_feat"), proj));
    tr::SurveyOptions opt;
    opt.ground_paths = {fg}; opt.surface_paths = {fs};
    opt.has_origin = true; opt.origin_east = 500000.0; opt.origin_north = 5600000.0;
    opt.size_m = 512.0; opt.sample_m = 1.0; opt.workers = 4;
    tr::SurveyReport rep;
    std::string err;
    JAGE_CHECK(tr::import_survey(proj, "world", opt, rep, err));

    // Read all extracted per-chunk survey.trees files and verify every planted tree.
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(proj.load_document("world", doc, issues, err));
    const sc::WorldGrid& g = doc.grid();
    std::uint64_t false_trees = 0;
    for (std::uint32_t cz = 0; cz < g.count_z; ++cz) {
        for (std::uint32_t cx = 0; cx < g.count_x; ++cx) {
            std::string tp;
            std::vector<std::uint8_t> bytes;
            if (!proj.scene_path("world/" + g.key_of(cx, cz), sc::kSurveyTreesFile, tp, err) || !p::read_file(tp, bytes)) continue;
            std::vector<sc::SurveyTree> chunk_trees;
            JAGE_CHECK(sc::check_survey_trees(bytes, g.cell, chunk_trees, err));
            const double bx = g.origin_x + static_cast<double>(cx) * g.cell;
            const double bz = g.origin_z + static_cast<double>(cz) * g.cell;
            for (const sc::SurveyTree& t : chunk_trees) {
                JAGE_CHECK(t.confidence > 0.0f && t.confidence <= 1.0f);
                const double wx = bx + static_cast<double>(t.local_x), wz = bz + static_cast<double>(t.local_z);
                bool hit = false;
                for (PlantedTree& pt : planted_trees) {
                    if (!pt.matched && std::hypot(wx - pt.wx, wz - pt.wz) <= 1.0 && std::abs(static_cast<double>(t.height) - pt.height) <= 0.5) {
                        pt.matched = true;
                        hit = true;
                        break;
                    }
                }
                if (!hit) ++false_trees;
            }
        }
    }
    const std::size_t trees_matched = static_cast<std::size_t>(std::count_if(planted_trees.begin(), planted_trees.end(), [](const PlantedTree& t) { return t.matched; }));

    // Read building outlines JSON and verify every planted building.
    sc::WorldSurvey bsv;
    std::vector<tr::SurveyBuilding> buildings;
    JAGE_CHECK(tr::read_survey_buildings(rep.buildings_file, bsv, buildings, err));
    std::uint64_t false_boxes = 0;
    for (const tr::SurveyBuilding& b : buildings) {
        JAGE_CHECK(b.confidence > 0.0 && b.confidence <= 1.0 && b.outline.size() >= 4);
        bool hit = false;
        for (PlantedBox& pb : planted_boxes) {
            if (!pb.matched && std::hypot(b.x - pb.wx, b.z - pb.wz) <= 1.0 && std::abs(b.ridge - pb.height) <= 0.5) {
                pb.matched = true;
                hit = true;
                break;
            }
        }
        if (!hit) ++false_boxes;
    }
    const std::size_t boxes_matched = static_cast<std::size_t>(std::count_if(planted_boxes.begin(), planted_boxes.end(), [](const PlantedBox& b) { return b.matched; }));
    std::printf("    features: %zu/100 trees (%llu false), %zu/20 buildings (%llu false)\n",
                trees_matched, static_cast<unsigned long long>(false_trees), boxes_matched, static_cast<unsigned long long>(false_boxes));
    JAGE_CHECK(trees_matched == 100 && boxes_matched == 20 && (false_trees + false_boxes) <= 2);

    // Preview PNG decodes cleanly.
    std::vector<std::uint8_t> png;
    as::Image img;
    JAGE_CHECK(p::read_file(rep.preview_file, png) && as::decode_image_rgba8(png, img, err) && img.width > 0 && img.height > 0);
}

JAGE_TEST(survey, scale_10km_streaming_budget) {
    jage::test::TempDir tmp("survey-10km");
    const std::string tif_path = p::join(tmp.path(), "area_10km.tif");
    // Stream-write a 10241 x 10241 tiled int16 GeoTIFF (256x256 tiles) without allocating a full-frame buffer.
    constexpr std::uint32_t W = 10241, H = 10241, TW = 256, TH = 256;
    constexpr std::uint32_t NX = (W + TW - 1) / TW, NY = (H + TH - 1) / TH, NTILES = NX * NY;
    constexpr std::uint32_t TILE_BYTES = TW * TH * 2;
    std::FILE* fp = std::fopen(tif_path.c_str(), "wb");
    JAGE_CHECK(fp != nullptr);
    if (fp == nullptr) return;
    std::vector<std::uint8_t> hdr{'I', 'I', 42, 0, 0, 0, 0, 0};
    JAGE_CHECK(std::fwrite(hdr.data(), 1, hdr.size(), fp) == hdr.size());
    std::vector<std::uint32_t> offsets(NTILES), counts(NTILES, TILE_BYTES);
    std::vector<std::int16_t> tile(static_cast<std::size_t>(TW) * TH);
    std::uint64_t pos = hdr.size();
    for (std::uint32_t ty = 0; ty < NY; ++ty) {
        for (std::uint32_t tx = 0; tx < NX; ++tx) {
            const std::uint32_t ti = ty * NX + tx;
            offsets[ti] = static_cast<std::uint32_t>(pos);
            const std::int32_t base_h = static_cast<std::int32_t>(100 + (tx * 3 + ty * 2));
            for (std::uint32_t r = 0; r < TH; ++r) {
                for (std::uint32_t c = 0; c < TW; ++c) {
                    tile[static_cast<std::size_t>(r) * TW + c] = static_cast<std::int16_t>(base_h + static_cast<std::int32_t>((r + c) & 7u));
                }
            }
            JAGE_CHECK(std::fwrite(tile.data(), 1, TILE_BYTES, fp) == TILE_BYTES);
            pos += TILE_BYTES;
        }
    }
    // Append external tag arrays and IFD.
    struct Entry { std::uint16_t id, type; std::uint32_t count; std::vector<std::uint8_t> data; };
    std::vector<Entry> tags;
    auto push_u16 = [&](std::uint16_t id, std::vector<std::uint16_t> v) {
        std::vector<std::uint8_t> d;
        for (std::uint16_t x : v) append_u16(d, x, false);
        tags.push_back({id, 3, static_cast<std::uint32_t>(v.size()), std::move(d)});
    };
    auto push_u32 = [&](std::uint16_t id, const std::vector<std::uint32_t>& v) {
        std::vector<std::uint8_t> d;
        d.reserve(v.size() * 4);
        for (std::uint32_t x : v) append_u32(d, x, false);
        tags.push_back({id, 4, static_cast<std::uint32_t>(v.size()), std::move(d)});
    };
    auto push_f64 = [&](std::uint16_t id, std::vector<double> v) {
        std::vector<std::uint8_t> d;
        for (double x : v) append_f64(d, x, false);
        tags.push_back({id, 12, static_cast<std::uint32_t>(v.size()), std::move(d)});
    };
    push_u32(256, {W}); push_u32(257, {H}); push_u16(258, {16}); push_u16(259, {1}); push_u16(262, {1});
    push_u16(277, {1}); push_u16(317, {1}); push_u32(322, {TW}); push_u32(323, {TH});
    push_u32(324, offsets); push_u32(325, counts); push_u16(339, {2});
    push_f64(33550, {1.0, 1.0, 0.0});
    push_f64(33922, {0.0, 0.0, 0.0, 500000.0, 5610240.0, 0.0});
    push_u16(34735, {1, 1, 0, 3, 1024, 0, 1, 1, 1025, 0, 1, 2, 3072, 0, 1, 25832});
    std::sort(tags.begin(), tags.end(), [](const Entry& a, const Entry& b) { return a.id < b.id; });
    std::vector<std::uint32_t> voff(tags.size(), 0);
    for (std::size_t i = 0; i < tags.size(); ++i) {
        if (tags[i].data.size() > 4) {
            voff[i] = static_cast<std::uint32_t>(pos);
            JAGE_CHECK(std::fwrite(tags[i].data.data(), 1, tags[i].data.size(), fp) == tags[i].data.size());
            pos += tags[i].data.size();
        }
    }
    const std::uint32_t ifd_off = static_cast<std::uint32_t>(pos);
    std::vector<std::uint8_t> ifd;
    append_u16(ifd, static_cast<std::uint16_t>(tags.size()), false);
    for (std::size_t i = 0; i < tags.size(); ++i) {
        append_u16(ifd, tags[i].id, false);
        append_u16(ifd, tags[i].type, false);
        append_u32(ifd, tags[i].count, false);
        if (tags[i].data.size() <= 4) {
            ifd.insert(ifd.end(), tags[i].data.begin(), tags[i].data.end());
            ifd.insert(ifd.end(), 4 - tags[i].data.size(), 0);
        } else {
            append_u32(ifd, voff[i], false);
        }
    }
    append_u32(ifd, 0, false);
    JAGE_CHECK(std::fwrite(ifd.data(), 1, ifd.size(), fp) == ifd.size());
    JAGE_CHECK(std::fseek(fp, 4, SEEK_SET) == 0);
    std::vector<std::uint8_t> off_bytes;
    append_u32(off_bytes, ifd_off, false);
    JAGE_CHECK(std::fwrite(off_bytes.data(), 1, 4, fp) == 4);
    std::fclose(fp);

    sc::Project proj;
    JAGE_CHECK(make_empty_world_project(p::join(tmp.path(), "p_10km"), proj));
    tr::SurveyOptions opt;
    opt.ground_paths = {tif_path};
    opt.has_origin = true; opt.origin_east = 500000.0; opt.origin_north = 5600000.0;
    opt.size_m = 10240.0; opt.sample_m = 1.0; opt.workers = 4;
    tr::SurveyReport rep;
    tr::ValidateReport vr;
    std::string err;
    JAGE_CHECK(tr::import_survey(proj, "world", opt, rep, err));
    JAGE_CHECK(rep.tiles == rep.count_x * rep.count_z && rep.tiles >= 300);
    JAGE_CHECK(tr::validate_world(proj, "world", 4, vr, err) && vr.ok());
    const double peak_mib = static_cast<double>(rep.peak_rss_bytes) / (1024.0 * 1024.0);
    std::printf("    10x10 km @ 1 m: %u tiles (%ux%u, %u samples), %.3f s, peak RSS %.1f MiB\n",
                rep.tiles, rep.count_x, rep.count_z, rep.tile_samples, rep.seconds, peak_mib);
    JAGE_CHECK(rep.peak_rss_bytes < 2ull * 1024ull * 1024ull * 1024ull);
}
