// Single-core CPU decode benchmark for ASTC and ETC2/EAC formats (`jage texture-decode-bench`, manual 10).
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

bool is_bench_image(std::string_view path) noexcept {
    std::string ext(platform::extension(path));
    for (char& c : ext) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" || ext == ".bmp" || ext == ".tif" || ext == ".tiff";
}

void collect_files(const std::string& dir, std::vector<std::string>& out, bool jagetex_only) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (e.name.empty() || e.name[0] == '.') continue;
        const std::string full = platform::join(dir, e.name);
        if (e.directory) { collect_files(full, out, jagetex_only); continue; }
        if (jagetex_only) {
            if (platform::extension(full) == ".jagetex") out.push_back(full);
        } else if (is_bench_image(full)) {
            out.push_back(full);
        }
    }
}

Image synthetic_image(std::uint32_t side) {
    Image img;
    img.width = side;
    img.height = side;
    img.format = PixelFormat::RGBA8;
    img.channels = 4;
    img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
    std::uint32_t rng = 0x51F02155u;
    for (std::uint32_t y = 0; y < side; ++y) for (std::uint32_t x = 0; x < side; ++x) {
        rng = rng * 1664525u + 1013904223u;
        const std::uint32_t qx = x * 2 < side ? 0u : 1u, qy = y * 2 < side ? 0u : 1u;
        std::uint8_t* p = img.pixels.data() + (static_cast<std::size_t>(y) * side + x) * 4;
        if (qx == 0 && qy == 0) {
            // Smooth gradient quadrant (exercises Planar ETC2 and smooth ASTC ramps)
            p[0] = static_cast<std::uint8_t>((x * 255u) / std::max(1u, side / 2));
            p[1] = static_cast<std::uint8_t>((y * 255u) / std::max(1u, side / 2));
            p[2] = static_cast<std::uint8_t>(((x + y) * 127u) / std::max(1u, side / 2));
            p[3] = 255;
        } else if (qx == 1 && qy == 0) {
            // Sharp high-contrast pattern (exercises T/H ETC2 and 2-partition ASTC)
            const bool hi = ((x / 3 + y / 5) & 1u) != 0;
            p[0] = hi ? 235 : 28;
            p[1] = hi ? 190 : 42;
            p[2] = hi ? 64 : 185;
            p[3] = static_cast<std::uint8_t>(hi ? 250 : 90);
        } else if (qx == 0 && qy == 1) {
            // Normal-like smooth hemisphere with fine grain
            p[0] = static_cast<std::uint8_t>(64 + ((x * 128u) / std::max(1u, side / 2)) + ((rng >> 29) & 3u));
            p[1] = static_cast<std::uint8_t>(64 + (((y - side / 2) * 128u) / std::max(1u, side / 2)) + ((rng >> 27) & 3u));
            p[2] = 220;
            p[3] = static_cast<std::uint8_t>(40 + ((x * 200u) / std::max(1u, side / 2)));
        } else {
            // Fine textured noise
            p[0] = static_cast<std::uint8_t>((rng >> 24) & 0xFFu);
            p[1] = static_cast<std::uint8_t>((rng >> 16) & 0xFFu);
            p[2] = static_cast<std::uint8_t>((rng >> 8) & 0xFFu);
            p[3] = static_cast<std::uint8_t>(128 + ((rng >> 25) & 127u));
        }
    }
    return img;
}

// Non-void-extent astcenc q=1 LDR blocks per footprint for binaries built without astcenc.
const std::uint8_t (*fallback_pool_for(rhi::Format format) noexcept)[16] {
    static constexpr std::uint8_t k4x4[4][16] = {
        {0x42, 0xD8, 0x5F, 0xE5, 0x9A, 0xC3, 0x4A, 0xFF, 0xBB, 0xEA, 0x04, 0xA2, 0x3A, 0x9D, 0x31, 0xB0},
        {0x43, 0xF0, 0x59, 0x90, 0x9E, 0xF1, 0xF4, 0xCF, 0x28, 0xB8, 0x05, 0x25, 0xF1, 0xE6, 0xBB, 0x00},
        {0x52, 0x04, 0xE5, 0x4E, 0xCC, 0xB0, 0x34, 0xB3, 0x60, 0x7A, 0x24, 0x09, 0x56, 0xCC, 0x61, 0x30},
        {0x42, 0xD0, 0x1F, 0x10, 0x6B, 0xF3, 0xA1, 0x8A, 0x65, 0x6A, 0x2B, 0x1A, 0x13, 0x89, 0x3C, 0x6B},
    };
    static constexpr std::uint8_t k5x5[4][16] = {
        {0xF1, 0xD0, 0x81, 0x81, 0xD6, 0xF0, 0x53, 0x1E, 0x63, 0x8D, 0x06, 0xE6, 0x00, 0xBF, 0x65, 0x91},
        {0xF1, 0xB0, 0xAF, 0x01, 0x55, 0xBA, 0x69, 0x9E, 0xE5, 0x3A, 0x06, 0xC2, 0x5D, 0x59, 0x2F, 0x4C},
        {0xF1, 0x70, 0x22, 0xED, 0x72, 0x42, 0xB9, 0x3A, 0xD7, 0x4F, 0x09, 0x8A, 0xBD, 0x1C, 0x79, 0xC7},
        {0xF1, 0x10, 0x8D, 0x41, 0x4B, 0x65, 0x6A, 0xC7, 0xE4, 0x6E, 0x03, 0xE2, 0x7B, 0xE5, 0xC7, 0x0F},
    };
    static constexpr std::uint8_t k6x6[4][16] = {
        {0x14, 0xE9, 0x1C, 0x90, 0x67, 0xE7, 0xB6, 0xA8, 0x9E, 0x75, 0x1B, 0x49, 0xFF, 0xFF, 0x1D, 0xAC},
        {0x14, 0x71, 0x82, 0x4A, 0x3D, 0xCE, 0xC9, 0xBC, 0x23, 0x0B, 0xB4, 0x4C, 0xC3, 0xF4, 0x9D, 0x2C},
        {0x14, 0x09, 0x2C, 0x90, 0x85, 0xC5, 0xBC, 0xDE, 0x5B, 0x66, 0x49, 0x5D, 0xE1, 0x54, 0xE2, 0xDD},
        {0x14, 0x29, 0x20, 0xD0, 0xBF, 0x54, 0xC7, 0x7C, 0x8D, 0x1A, 0x09, 0x9E, 0x73, 0x8C, 0xDC, 0x30},
    };
    static constexpr std::uint8_t k8x8[4][16] = {
        {0x24, 0xED, 0x49, 0x85, 0xF4, 0xBF, 0x36, 0x0B, 0x16, 0xE8, 0x14, 0xBD, 0x7B, 0xFB, 0xAF, 0xCA},
        {0x44, 0x0D, 0x97, 0xC1, 0xFD, 0xD6, 0x69, 0x16, 0x10, 0x86, 0xC8, 0xC1, 0xB7, 0x10, 0xA6, 0x9A},
        {0x44, 0x8D, 0x64, 0xF5, 0x6B, 0x39, 0x56, 0x05, 0x0C, 0x56, 0x95, 0x60, 0xF6, 0x65, 0x08, 0x19},
        {0x44, 0x6D, 0xA5, 0x81, 0xA6, 0xF6, 0xE9, 0x16, 0x24, 0xB0, 0x00, 0xC5, 0xD3, 0xF7, 0x5A, 0x02},
    };
    switch (rhi::format_block_width(format)) {
        case 4: return k4x4;
        case 5: return k5x5;
        case 6: return k6x6;
        default: return k8x8;
    }
}

struct EncodedItem {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> bytes;
};

struct BenchRow {
    rhi::Format format = rhi::Format::Unknown;
    std::uint32_t images = 0;
    std::uint64_t texels = 0;
    std::uint64_t encoded_bytes = 0;
    double median_ms = 0.0;
    double ms_per_mp = 0.0;
    double mp_per_s = 0.0;
    bool synthetic_astc = false;
};

bool run_row(rhi::Format format, const std::vector<EncodedItem>& items, int repeats, bool synthetic_astc, BenchRow& out, std::string& error) {
    out = BenchRow{};
    out.format = format;
    out.images = static_cast<std::uint32_t>(items.size());
    out.synthetic_astc = synthetic_astc;
    for (const EncodedItem& it : items) {
        out.texels += static_cast<std::uint64_t>(it.width) * it.height;
        out.encoded_bytes += it.bytes.size();
    }
    if (out.texels == 0) { error = "texture-decode-bench: empty workload"; return false; }
    Image decoded;
    // One warm-up decode pass before timing
    for (const EncodedItem& it : items) if (!decode_texture(format, it.width, it.height, it.bytes, decoded, error)) return false;
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(repeats));
    for (int r = 0; r < repeats; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        for (const EncodedItem& it : items) if (!decode_texture(format, it.width, it.height, it.bytes, decoded, error)) return false;
        const auto t1 = std::chrono::steady_clock::now();
        samples.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::sort(samples.begin(), samples.end());
    out.median_ms = samples[samples.size() / 2];
    const double mp = static_cast<double>(out.texels) / 1000000.0;
    out.ms_per_mp = mp > 0.0 ? out.median_ms / mp : 0.0;
    out.mp_per_s = out.median_ms > 0.0 ? mp / (out.median_ms / 1000.0) : 0.0;
    return true;
}

}  // namespace

std::vector<std::uint8_t> decode_bench_fallback_astc_blocks(rhi::Format format, std::uint32_t w, std::uint32_t h) {
    const std::uint32_t bw = rhi::format_block_width(format), bh = rhi::format_block_height(format);
    const std::size_t count = static_cast<std::size_t>((w + bw - 1) / bw) * ((h + bh - 1) / bh);
    const std::uint8_t (*pool)[16] = fallback_pool_for(format);
    std::vector<std::uint8_t> out(count * 16);
    for (std::size_t i = 0; i < count; ++i) std::memcpy(out.data() + i * 16, pool[i & 3u], 16);
    return out;
}

int run_texture_decode_bench_captured(std::span<const std::string_view> args, std::string& output) {
    output.clear();
    std::string project, from_dir;
    long size = 0;
    bool has_size = false;
    int repeats = 5;
    bool json_out = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (args[i] == "--from-dir" && i + 1 < args.size()) from_dir = std::string(args[++i]);
        else if (args[i] == "--size" && i + 1 < args.size()) { size = std::atol(std::string(args[++i]).c_str()); has_size = true; }
        else if (args[i] == "--repeats" && i + 1 < args.size()) repeats = std::atoi(std::string(args[++i]).c_str());
        else if (args[i] == "--json") json_out = true;
        else { output = "usage: jage texture-decode-bench [--project <dir>] [--from-dir <dir>] [--size <N>] [--repeats <N>] [--json]\n"; return 2; }
    }
    const int sources = (!project.empty() ? 1 : 0) + (!from_dir.empty() ? 1 : 0) + (has_size ? 1 : 0);
    if (sources > 1 || repeats < 1 || repeats > 100 || (has_size && (size < 1 || size > 4096))) {
        output = "usage: jage texture-decode-bench [--project <dir>] [--from-dir <dir>] [--size <N>] [--repeats <N>] [--json]\n";
        return 2;
    }

    std::vector<BenchRow> rows;
    std::string source_desc;
    std::string error;

    if (!from_dir.empty()) {
        std::vector<std::string> files;
        collect_files(from_dir, files, true);
        if (files.empty()) { output = "texture-decode-bench: no .jagetex files under " + from_dir + "\n"; return 1; }
        std::vector<std::pair<rhi::Format, std::vector<EncodedItem>>> groups;
        for (const std::string& f : files) {
            std::vector<std::uint8_t> raw;
            TextureBlob blob;
            if (!platform::read_file(f, raw) || !deserialize_texture(raw, blob) || blob.mips.empty()) continue;
            auto it = std::find_if(groups.begin(), groups.end(), [&](const auto& g) { return g.first == blob.format; });
            if (it == groups.end()) { groups.push_back({blob.format, {}}); it = groups.end() - 1; }
            for (const TextureMip& m : blob.mips) it->second.push_back(EncodedItem{m.width, m.height, m.bytes});
        }
        if (groups.empty()) { output = "texture-decode-bench: no readable .jagetex blobs under " + from_dir + "\n"; return 1; }
        source_desc = "dir:" + from_dir;
        for (const auto& [fmt, items] : groups) {
            BenchRow r;
            if (!run_row(fmt, items, repeats, false, r, error)) { output = error + "\n"; return 1; }
            rows.push_back(r);
        }
    } else {
        std::vector<Image> inputs;
        if (!project.empty()) {
            const std::string assets_dir = platform::join(project, "assets");
            std::vector<std::string> files;
            collect_files(platform::exists(assets_dir) ? assets_dir : project, files, false);
            for (const std::string& f : files) {
                std::vector<std::uint8_t> raw;
                Image img;
                if (!platform::read_file(f, raw) || !decode_image(raw, img, error)) continue;
                Image rgba8;
                if (img.format != PixelFormat::RGBA8) { convert(img, PixelFormat::RGBA8, rgba8); inputs.push_back(std::move(rgba8)); }
                else inputs.push_back(std::move(img));
            }
            if (inputs.empty()) { output = "texture-decode-bench: no readable images under " + project + "\n"; return 1; }
            source_desc = "project:" + project;
        } else {
            const std::uint32_t side = has_size ? static_cast<std::uint32_t>(size) : 512u;
            inputs.push_back(synthetic_image(side));
            source_desc = "synthetic:" + std::to_string(side) + "x" + std::to_string(side);
        }
        constexpr rhi::Format kFormats[] = {
            rhi::Format::ASTC4x4Srgb, rhi::Format::ASTC5x5Unorm, rhi::Format::ASTC6x6Srgb, rhi::Format::ASTC8x8Srgb,
            rhi::Format::Etc2Rgb8Srgb, rhi::Format::Etc2Rgba8Srgb, rhi::Format::EacR11Unorm, rhi::Format::EacRg11Unorm,
        };
        for (const rhi::Format fmt : kFormats) {
            std::vector<EncodedItem> items;
            items.reserve(inputs.size());
            const bool synth_astc = rhi::format_is_astc(fmt) && !astc_encoder_available();
            for (const Image& img : inputs) {
                EncodedItem item{img.width, img.height, {}};
                if (synth_astc) {
                    item.bytes = decode_bench_fallback_astc_blocks(fmt, img.width, img.height);
                } else {
                    const TextureRole role = fmt == rhi::Format::EacR11Unorm ? TextureRole::Roughness :
                                             (fmt == rhi::Format::EacRg11Unorm || fmt == rhi::Format::ASTC5x5Unorm) ? TextureRole::Normal :
                                             TextureRole::Color;
                    if (!encode_texture(img, role, fmt, 1, item.bytes, error)) { output = error + "\n"; return 1; }
                }
                items.push_back(std::move(item));
            }
            BenchRow r;
            if (!run_row(fmt, items, repeats, synth_astc, r, error)) { output = error + "\n"; return 1; }
            rows.push_back(r);
        }
    }

    if (json_out) {
        core::json::Array arr;
        for (const BenchRow& r : rows) {
            core::json::Object o;
            o.emplace_back("format", core::json::Value(std::string(rhi::format_name(r.format))));
            o.emplace_back("images", core::json::Value(static_cast<std::int64_t>(r.images)));
            o.emplace_back("texels", core::json::Value(static_cast<std::int64_t>(r.texels)));
            o.emplace_back("encoded_bytes", core::json::Value(static_cast<std::int64_t>(r.encoded_bytes)));
            o.emplace_back("median_ms", core::json::Value(r.median_ms));
            o.emplace_back("ms_per_mp", core::json::Value(r.ms_per_mp));
            o.emplace_back("mp_per_s", core::json::Value(r.mp_per_s));
            o.emplace_back("synthetic_astc", core::json::Value(r.synthetic_astc));
            arr.emplace_back(std::move(o));
        }
        core::json::Object root;
        root.emplace_back("source", core::json::Value(source_desc));
        root.emplace_back("repeats", core::json::Value(static_cast<std::int64_t>(repeats)));
        root.emplace_back("formats", core::json::Value(std::move(arr)));
        output = core::json::write(core::json::Value(std::move(root)));
        if (output.empty() || output.back() != '\n') output.push_back('\n');
        return 0;
    }

    char line[256];
    std::snprintf(line, sizeof line, "texture-decode-bench (%s, single core, %d repeats)\n", source_desc.c_str(), repeats);
    output += line;
    std::snprintf(line, sizeof line, "%-18s %6s %9s %9s %9s %9s\n", "format", "images", "texels", "bytes", "ms/MP", "MP/s");
    output += line;
    for (const BenchRow& r : rows) {
        std::snprintf(line, sizeof line, "%-18s %6u %9llu %9llu %9.3f %9.2f%s\n",
                      std::string(rhi::format_name(r.format)).c_str(), r.images,
                      static_cast<unsigned long long>(r.texels), static_cast<unsigned long long>(r.encoded_bytes),
                      r.ms_per_mp, r.mp_per_s, r.synthetic_astc ? " (synthetic blocks)" : "");
        output += line;
    }
    return 0;
}

int run_texture_decode_bench(std::span<const std::string_view> args) {
    std::string out;
    const int rc = run_texture_decode_bench_captured(args, out);
    if (!out.empty()) std::fwrite(out.data(), 1, out.size(), stdout);
    return rc;
}

}  // namespace jage::assets

JAGE_COMMAND("texture-decode-bench", "assets", "measure single-core CPU decode time of ASTC and ETC2/EAC textures", "[--project <dir>] [--from-dir <dir>] [--size <N>] [--repeats <N>] [--json]", &jage::assets::run_texture_decode_bench, None,
             {.values = "size repeats", .paths = "project from-dir", .flags = "json"});
