// The application icon pipeline: render the SVG sources, write the PNG set, .icns, .ico and the embedded byte table.
#include "jage/assets/app_icon.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "jage/assets/vector.hpp"
#include "jage/core/command.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using Bytes = std::vector<std::uint8_t>;

void put_be32(Bytes& o, std::uint32_t v) { for (int s = 24; s >= 0; s -= 8) o.push_back(static_cast<std::uint8_t>(v >> s)); }
void put_le16(Bytes& o, std::uint32_t v) { o.push_back(static_cast<std::uint8_t>(v)); o.push_back(static_cast<std::uint8_t>(v >> 8)); }
void put_le32(Bytes& o, std::uint32_t v) { for (int s = 0; s < 32; s += 8) o.push_back(static_cast<std::uint8_t>(v >> s)); }
std::uint32_t get_be32(const std::uint8_t* p) { return static_cast<std::uint32_t>(p[0]) << 24 | static_cast<std::uint32_t>(p[1]) << 16 | static_cast<std::uint32_t>(p[2]) << 8 | p[3]; }
std::uint32_t get_le16(const std::uint8_t* p) { return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8; }
std::uint32_t get_le32(const std::uint8_t* p) { return get_le16(p) | get_le16(p + 2) << 16; }

// ---- icns channel run lengths ----

// Wikipedia "Apple Icon Image format": lead byte 0..127 copies lead+1 bytes, 128..255 repeats the next byte lead-125 times.
Bytes icns_rle_encode(const std::uint8_t* d, std::size_t n) {
    Bytes out;
    std::size_t i = 0;
    while (i < n) {
        std::size_t run = 1;
        while (i + run < n && d[i + run] == d[i] && run < 130) ++run;
        if (run >= 3) {
            out.push_back(static_cast<std::uint8_t>(0x80 + run - 3));
            out.push_back(d[i]);
            i += run;
            continue;
        }
        std::size_t lit = 0;
        while (i + lit < n && lit < 128) {
            if (i + lit + 2 < n && d[i + lit] == d[i + lit + 1] && d[i + lit] == d[i + lit + 2]) break;
            ++lit;
        }
        out.push_back(static_cast<std::uint8_t>(lit - 1));
        out.insert(out.end(), d + i, d + i + lit);
        i += lit;
    }
    return out;
}

// Decodes exactly `count` bytes starting at `pos`; advances `pos`.
bool icns_rle_decode(std::span<const std::uint8_t> in, std::size_t& pos, std::size_t count, std::uint8_t* out) {
    std::size_t produced = 0;
    while (produced < count) {
        if (pos >= in.size()) return false;
        const std::uint32_t lead = in[pos++];
        if (lead < 0x80) {
            const std::size_t n = lead + 1;
            if (pos + n > in.size() || produced + n > count) return false;
            std::memcpy(out + produced, in.data() + pos, n);
            pos += n;
            produced += n;
        } else {
            const std::size_t n = lead - 0x80 + 3;
            if (pos >= in.size() || produced + n > count) return false;
            std::memset(out + produced, in[pos++], n);
            produced += n;
        }
    }
    return true;
}

const IconPng* find_size(const std::vector<IconPng>& pngs, std::uint32_t size) {
    for (const IconPng& p : pngs) if (p.size == size) return &p;
    return nullptr;
}

struct IcnsSlot { const char* type; std::uint32_t size; bool argb; };
// Record order in the file; sizes in pixels (the @2x records reuse the 2x size).
constexpr IcnsSlot kIcnsSlots[] = {
    {"ic04", 16, true}, {"ic05", 32, true}, {"ic07", 128, false}, {"ic08", 256, false}, {"ic09", 512, false},
    {"ic10", 1024, false}, {"ic11", 32, false}, {"ic12", 64, false}, {"ic13", 256, false}, {"ic14", 512, false},
};

// 4 times the size, 4 by 4 blocks averaged weighted by alpha in whole numbers: a straight edge gets 17 levels, not 5
Image supersampled(const VectorDocument& doc, std::uint32_t width, std::uint32_t height) {
    constexpr std::uint32_t k = 4;
    const Image big = rasterize_vector(doc, width * k, height * k);
    Image out;
    out.width = width;
    out.height = height;
    out.pixels.assign(static_cast<std::size_t>(width) * height * 4, 0);
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint64_t alpha = 0, colour[3] = {0, 0, 0};
            for (std::uint32_t dy = 0; dy < k; ++dy)
                for (std::uint32_t dx = 0; dx < k; ++dx) {
                    const std::uint8_t* p = big.pixels.data() + (static_cast<std::size_t>(y * k + dy) * big.width + x * k + dx) * 4;
                    alpha += p[3];
                    for (std::size_t c = 0; c < 3; ++c) colour[c] += static_cast<std::uint64_t>(p[c]) * p[3];
                }
            std::uint8_t* o = out.pixels.data() + (static_cast<std::size_t>(y) * width + x) * 4;
            o[3] = static_cast<std::uint8_t>((alpha + k * k / 2) / (k * k));
            for (std::size_t c = 0; c < 3; ++c) o[c] = alpha == 0 ? 0 : static_cast<std::uint8_t>((colour[c] + alpha / 2) / alpha);
        }
    return out;
}

}  // namespace

bool render_app_icon(std::string_view mark_svg, std::vector<IconPng>& pngs, std::vector<Image>& images, std::string& error) {
    VectorDocument mark;
    if (!parse_svg(mark_svg, mark, error)) { error = "mark: " + error; return false; }
    pngs.clear();
    images.clear();
    for (const std::uint32_t size : kAppIconSizes) {
        Image img = supersampled(mark, size, size);
        IconPng p;
        p.size = size;
        p.png = encode_png(img);
        pngs.push_back(std::move(p));
        images.push_back(std::move(img));
    }
    return true;
}

std::string without_background(std::string_view svg) {
    std::string s(svg);
    const std::size_t at = s.find("<rect id=\"background\"");
    if (at == std::string::npos) return s;
    const std::size_t end = s.find("/>", at);
    if (end == std::string::npos) return s;
    s.erase(at, end + 2 - at);
    return s;
}

bool split_letters(std::string_view svg, std::string& rest, std::string& letters, std::string& error) {
    rest = letters = std::string(svg);
    const std::size_t word = rest.find("<g id=\"wordmark\"");
    const std::size_t end = word == std::string::npos ? word : rest.find("</g>", word);
    if (end == std::string::npos) { error = "no letters in an element \"wordmark\""; return false; }
    rest.erase(word, end + 4 - word);
    for (const std::string_view id : {"braces", "glitch-cyan", "glitch-magenta", "tagline"}) {
        const std::size_t from = letters.find("<g id=\"" + std::string(id) + "\"");
        if (from == std::string::npos) continue;  // the dark drawing has no tagline
        const std::size_t to = letters.find("</g>", from);
        if (to == std::string::npos) { error = "the element \"" + std::string(id) + "\" does not end"; return false; }
        letters.erase(from, to + 4 - from);
    }
    return true;
}

namespace {
constexpr std::string_view kSplashLogoOrigin = "viewBox=\"-871.81 -1307.5 ";  // both drawings': the letters' baseline lies 1307.5 units below the top
// source: own, manual 16 "The logo moves"
Image strip_picture(const Image& whole, const Image& rest, const Image& letters, std::uint32_t& row) {
    // the strip lies between 417 and 253 units above the baseline, on whole rows: a half covered one would let the edges' colours through
    const double pixels = whole.width / platform::kSplashLogoUnits;
    const auto first = core::saturate_cast<std::uint32_t>(std::round((1307.5 - 417) * pixels)), last = core::saturate_cast<std::uint32_t>(std::round((1307.5 - 253) * pixels));
    const std::size_t pitch = static_cast<std::size_t>(whole.width) * 4;
    row = first - 1;
    const std::uint32_t rows = last + 1 - row;
    Image out;
    out.width = whole.width;
    out.height = 2 * rows;
    out.pixels.assign(pitch * out.height, 0);
    for (std::uint32_t y = 0; y < rows; ++y) {
        // the logo's own row at each end, and the strip's first and last row still hold their letters, so no seam shows between two rows
        const Image& from = y < 2 || y + 2 >= rows ? whole : rest;
        std::memcpy(out.pixels.data() + y * pitch, from.pixels.data() + (row + y) * pitch, pitch);
        if (y > 0 && y + 1 < rows) std::memcpy(out.pixels.data() + (rows + y) * pitch, letters.pixels.data() + (row + y) * pitch, pitch);
    }
    return out;
}
}  // namespace

bool render_splash_logos(std::string_view dark_svg, std::string_view light_svg, std::vector<SplashLogoPng>& pngs, std::vector<Image>& images, std::string& error) {
    pngs.clear();
    images.clear();
    for (const bool light : {false, true}) {
        const std::string svg = without_background(light ? light_svg : dark_svg);
        std::string rest_svg, letters_svg;
        VectorDocument doc, rest_doc, letters_doc;
        if (!split_letters(svg, rest_svg, letters_svg, error) || !parse_svg(svg, doc, error) || !parse_svg(rest_svg, rest_doc, error) || !parse_svg(letters_svg, letters_doc, error)) { error = (light ? "light logo: " : "dark wordmark: ") + error; return false; }
        if (svg.find(kSplashLogoOrigin) == std::string::npos) { error = std::string(light ? "light logo" : "dark wordmark") + ": another origin than " + std::string(kSplashLogoOrigin); return false; }
        if (std::abs(static_cast<double>(doc.width) - platform::kSplashLogoUnits) > 0.01 || doc.height <= 0) { error = std::string(light ? "light logo" : "dark wordmark") + ": not " + std::to_string(platform::kSplashLogoUnits) + " units wide"; return false; }
        for (const std::uint32_t height : kSplashLogoHeights) {
            const auto width = core::saturate_cast<std::uint32_t>(std::round(static_cast<double>(height) * static_cast<double>(doc.width) / static_cast<double>(doc.height)));
            Image img = supersampled(doc, width, height);
            SplashLogoPng p;
            p.light = light;
            p.logo_height = height;
            p.width = width;
            p.height = height;
            p.png = encode_png(img);
            pngs.push_back(p);
            Image strip = strip_picture(img, supersampled(rest_doc, width, height), supersampled(letters_doc, width, height), p.strip_row);
            images.push_back(std::move(img));
            p.strip = true;
            p.height = strip.height;
            p.png = encode_png(strip);
            pngs.push_back(std::move(p));
            images.push_back(std::move(strip));
        }
    }
    return true;
}

std::vector<std::uint8_t> build_icns(const std::vector<IconPng>& pngs) {
    Bytes body;
    for (const IcnsSlot& slot : kIcnsSlots) {
        const IconPng* p = find_size(pngs, slot.size);
        if (p == nullptr) return {};
        Bytes data;
        if (slot.argb) {
            Image img;
            std::string error;
            if (!decode_png(p->png, img, error) || img.width != slot.size || img.height != slot.size || img.format != PixelFormat::RGBA8) return {};
            const std::size_t n = static_cast<std::size_t>(slot.size) * slot.size;
            data = {'A', 'R', 'G', 'B'};
            Bytes channel(n);
            for (const int c : {3, 0, 1, 2}) {  // alpha, red, green, blue, each run-length coded on its own
                for (std::size_t i = 0; i < n; ++i) channel[i] = img.pixels[i * 4 + static_cast<std::size_t>(c)];
                const Bytes enc = icns_rle_encode(channel.data(), n);
                data.insert(data.end(), enc.begin(), enc.end());
            }
            data.push_back(0);  // macOS 11 drops the last blue value without a trailing control byte (documented workaround)
        } else {
            data = p->png;
        }
        body.insert(body.end(), slot.type, slot.type + 4);
        put_be32(body, static_cast<std::uint32_t>(data.size() + 8));
        body.insert(body.end(), data.begin(), data.end());
    }
    Bytes out = {'i', 'c', 'n', 's'};
    put_be32(out, static_cast<std::uint32_t>(body.size() + 8));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::vector<std::uint8_t> build_ico(const std::vector<IconPng>& pngs) {
    std::vector<const IconPng*> list;
    for (const IconPng& p : pngs) if (p.size <= 256) list.push_back(&p);
    std::sort(list.begin(), list.end(), [](const IconPng* a, const IconPng* b) { return a->size < b->size; });
    if (list.empty()) return {};
    Bytes out;
    put_le16(out, 0);  // idReserved
    put_le16(out, 1);  // idType: icon
    put_le16(out, static_cast<std::uint32_t>(list.size()));
    std::uint32_t offset = 6 + 16 * static_cast<std::uint32_t>(list.size());
    for (const IconPng* p : list) {
        out.push_back(static_cast<std::uint8_t>(p->size == 256 ? 0 : p->size));  // bWidth, 0 means 256
        out.push_back(static_cast<std::uint8_t>(p->size == 256 ? 0 : p->size));  // bHeight
        out.push_back(0);                                                         // bColorCount
        out.push_back(0);                                                         // bReserved
        put_le16(out, 1);                                                         // wPlanes
        put_le16(out, 32);                                                        // wBitCount
        put_le32(out, static_cast<std::uint32_t>(p->png.size()));                 // dwBytesInRes
        put_le32(out, offset);                                                    // dwImageOffset
        offset += static_cast<std::uint32_t>(p->png.size());
    }
    for (const IconPng* p : list) out.insert(out.end(), p->png.begin(), p->png.end());
    return out;
}

namespace {
std::string splash_logo_name(const SplashLogoPng& p) { return std::string(p.light ? "splash-light-" : "splash-dark-") + std::to_string(p.logo_height) + (p.strip ? "-strip" : ""); }
std::string splash_logo_array(const SplashLogoPng& p) { return std::string(p.light ? "kSplashLight" : "kSplashDark") + std::to_string(p.logo_height) + (p.strip ? "Strip" : ""); }
}  // namespace

std::string build_app_icon_source(const std::vector<IconPng>& pngs, const std::vector<SplashLogoPng>& logos) {
    std::string s;
    s += "// Generated by `jage app-icon` from the brand set in brand/; do not edit.\n";
    s += "// tools/gates/app_icon_current.py fails when this file differs from a fresh render.\n";
    s += "#include \"jage/platform/app_icon.hpp\"\n\nnamespace jage::platform {\nnamespace {\n";
    for (const IconPng& p : pngs) {
        s += "constexpr std::uint8_t kPng" + std::to_string(p.size) + "[" + std::to_string(p.png.size()) + "] = {";
        for (std::size_t i = 0; i < p.png.size(); ++i) {
            if (i % 24 == 0) s += "\n   ";
            s += ' ' + std::to_string(p.png[i]) + ',';
        }
        s += "\n};\n";
    }
    for (const SplashLogoPng& p : logos) {
        s += "constexpr std::uint8_t " + splash_logo_array(p) + "[" + std::to_string(p.png.size()) + "] = {";
        for (std::size_t i = 0; i < p.png.size(); ++i) {
            if (i % 24 == 0) s += "\n   ";
            s += ' ' + std::to_string(p.png[i]) + ',';
        }
        s += "\n};\n";
    }
    s += "constexpr AppIconImage kImages[] = {\n";
    for (const IconPng& p : pngs) s += "    {" + std::to_string(p.size) + ", kPng" + std::to_string(p.size) + "},\n";
    s += "};\n";
    for (const bool light : {false, true}) {
        s += std::string("constexpr SplashLogoImage kSplash") + (light ? "Light" : "Dark") + "[] = {\n";
        for (std::size_t i = 0; i + 1 < logos.size(); i += 2) {
            const SplashLogoPng &p = logos[i], &strip = logos[i + 1];
            if (p.light == light) s += "    {" + std::to_string(p.width) + ", " + std::to_string(p.height) + ", " + splash_logo_array(p) + ", " + splash_logo_array(strip) + ", " + std::to_string(strip.strip_row) + "},\n";
        }
        s += "};\n";
    }
    s += "}  // namespace\n\nstd::span<const AppIconImage> app_icon_images() noexcept { return kImages; }\n";
    s += "std::span<const SplashLogoImage> splash_logo_images(bool light) noexcept { return light ? std::span<const SplashLogoImage>(kSplashLight) : std::span<const SplashLogoImage>(kSplashDark); }\n\n}  // namespace jage::platform\n";
    return s;
}

bool build_app_icon_files(const std::vector<IconPng>& pngs, const std::vector<SplashLogoPng>& logos, std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& files, std::string& error) {
    files.clear();
    for (const std::uint32_t size : kAppIconSizes) if (find_size(pngs, size) == nullptr) { error = "missing the " + std::to_string(size) + " pixel PNG"; return false; }
    if (logos.size() != 4 * kSplashLogoHeights.size()) { error = "missing splash logo PNGs"; return false; }
    for (const IconPng& p : pngs) files.emplace_back("png/jage-" + std::to_string(p.size) + ".png", p.png);
    for (const SplashLogoPng& p : logos) files.emplace_back("png/" + splash_logo_name(p) + ".png", p.png);
    Bytes icns = build_icns(pngs), ico = build_ico(pngs);
    if (icns.empty() || ico.empty()) { error = "cannot build the icon containers"; return false; }
    files.emplace_back("jage.icns", std::move(icns));
    files.emplace_back("jage.ico", std::move(ico));
    const std::string src = build_app_icon_source(pngs, logos);
    files.emplace_back("app_icon_data.cpp", Bytes(src.begin(), src.end()));
    return true;
}

bool read_icns(std::span<const std::uint8_t> bytes, std::vector<IcnsEntry>& out, std::string& error) {
    out.clear();
    if (bytes.size() < 8 || std::memcmp(bytes.data(), "icns", 4) != 0) { error = "icns: bad magic"; return false; }
    if (get_be32(bytes.data() + 4) != bytes.size()) { error = "icns: length field does not match the file"; return false; }
    std::size_t pos = 8;
    while (pos < bytes.size()) {
        if (pos + 8 > bytes.size()) { error = "icns: truncated record header"; return false; }
        const std::uint32_t len = get_be32(bytes.data() + pos + 4);
        if (len < 8 || pos + len > bytes.size()) { error = "icns: bad record length"; return false; }
        IcnsEntry e;
        e.type.assign(reinterpret_cast<const char*>(bytes.data() + pos), 4);
        e.data.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos + 8), bytes.begin() + static_cast<std::ptrdiff_t>(pos + len));
        out.push_back(std::move(e));
        pos += len;
    }
    return true;
}

bool read_ico(std::span<const std::uint8_t> bytes, std::vector<IcoEntry>& out, std::string& error) {
    out.clear();
    if (bytes.size() < 6 || get_le16(bytes.data()) != 0 || get_le16(bytes.data() + 2) != 1) { error = "ico: bad ICONDIR"; return false; }
    const std::uint32_t count = get_le16(bytes.data() + 4);
    if (bytes.size() < 6 + 16 * static_cast<std::size_t>(count)) { error = "ico: truncated directory"; return false; }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* e = bytes.data() + 6 + 16 * static_cast<std::size_t>(i);
        IcoEntry r;
        r.width = e[0] == 0 ? 256 : e[0];
        r.height = e[1] == 0 ? 256 : e[1];
        r.planes = static_cast<std::uint16_t>(get_le16(e + 4));
        r.bit_count = static_cast<std::uint16_t>(get_le16(e + 6));
        const std::uint32_t size = get_le32(e + 8);
        r.offset = get_le32(e + 12);
        if (std::uint64_t{r.offset} + size > bytes.size()) { error = "ico: entry outside the file"; return false; }
        r.data.assign(bytes.begin() + static_cast<std::ptrdiff_t>(r.offset), bytes.begin() + static_cast<std::ptrdiff_t>(r.offset + size));
        out.push_back(std::move(r));
    }
    return true;
}

bool decode_icns_argb(std::span<const std::uint8_t> data, std::uint32_t size, Image& out, std::string& error) {
    if (data.size() < 4 || std::memcmp(data.data(), "ARGB", 4) != 0) { error = "icns: missing the ARGB tag"; return false; }
    const std::size_t n = static_cast<std::size_t>(size) * size;
    std::size_t pos = 4;
    out = Image{};
    out.width = out.height = size;
    out.pixels.assign(n * 4, 0);
    Bytes channel(n);
    for (const std::size_t c : {3u, 0u, 1u, 2u}) {
        if (!icns_rle_decode(data, pos, n, channel.data())) { error = "icns: bad channel data"; return false; }
        for (std::size_t i = 0; i < n; ++i) out.pixels[i * 4 + c] = channel[i];
    }
    return true;
}

namespace {

bool read_sources(const std::string& dir, std::string& mark, std::string& dark, std::string& light, std::string& error) {
    for (const auto& [rel, out] : {std::pair<const char*, std::string*>{kAppIconMarkSource, &mark}, {kSplashDarkSource, &dark}, {kSplashLightSource, &light}})
        if (!platform::read_text(platform::join(dir, rel), *out)) { error = "cannot read " + platform::join(dir, rel); return false; }
    return true;
}

// Every size on a dark grey sheet, smallest first, so a reviewer sees them side by side.
Image contact_sheet(const std::vector<Image>& images) {
    std::uint32_t width = 16;
    for (const Image& i : images) width += i.width + 16;
    Image sheet;
    sheet.width = width;
    sheet.height = 1024 + 32;
    sheet.pixels.assign(static_cast<std::size_t>(sheet.width) * sheet.height * 4, 0);
    for (std::size_t i = 0; i < sheet.pixels.size(); i += 4) { sheet.pixels[i] = sheet.pixels[i + 1] = sheet.pixels[i + 2] = 96; sheet.pixels[i + 3] = 255; }
    std::uint32_t x0 = 16;
    for (const Image& img : images) {
        const std::uint32_t y0 = 16 + (1024 - img.height);
        for (std::uint32_t y = 0; y < img.height; ++y) for (std::uint32_t x = 0; x < img.width; ++x) {
            const std::uint8_t* s = img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4;
            std::uint8_t* d = sheet.pixels.data() + (static_cast<std::size_t>(y0 + y) * sheet.width + x0 + x) * 4;
            for (int c = 0; c < 3; ++c) d[c] = static_cast<std::uint8_t>((s[c] * s[3] + d[c] * (255 - s[3]) + 127) / 255);
        }
        x0 += img.width + 16;
    }
    return sheet;
}

int cmd_app_icon(std::span<const std::string_view> args) {
    std::string src = "engine/platform/icon", out, sheet;
    bool check = false;
    int tolerance = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--src" && i + 1 < args.size()) src = std::string(args[++i]);
        else if (args[i] == "--out" && i + 1 < args.size()) out = std::string(args[++i]);
        else if (args[i] == "--sheet" && i + 1 < args.size()) sheet = std::string(args[++i]);
        else if (args[i] == "--tolerance" && i + 1 < args.size()) tolerance = std::atoi(std::string(args[++i]).c_str());
        else if (args[i] == "--check") check = true;
        else { std::printf("usage: jage app-icon [--src <dir>] [--out <dir>] [--check [--tolerance N]] [--sheet <png>]\n"); return 2; }
    }
    if (out.empty()) out = src;
    std::string mark, dark, light, error;
    std::vector<IconPng> pngs;
    std::vector<SplashLogoPng> logos;
    std::vector<Image> images, logo_images;
    if (!read_sources(src, mark, dark, light, error) || !render_app_icon(mark, pngs, images, error) || !render_splash_logos(dark, light, logos, logo_images, error)) { std::printf("app-icon: %s\n", error.c_str()); return 1; }
    if (!sheet.empty() && !platform::write_file(sheet, encode_png(contact_sheet(images)))) { std::printf("app-icon: cannot write %s: %s\n", sheet.c_str(), platform::write_failure(sheet).c_str()); return 1; }
    if (check) {
        // The committed PNGs must match a fresh render within `tolerance` levels per channel; the containers must be exact.
        int stale = 0;
        std::vector<IconPng> committed;
        for (std::size_t k = 0; k < kAppIconSizes.size(); ++k) {
            const std::string rel = "png/jage-" + std::to_string(kAppIconSizes[k]) + ".png";
            IconPng c;
            c.size = kAppIconSizes[k];
            Image img;
            if (!platform::read_file(platform::join(out, rel), c.png) || !decode_png(c.png, img, error) || img.width != c.size || img.height != c.size || img.format != PixelFormat::RGBA8) {
                std::printf("app-icon: %s is missing or not a %ux%u RGBA PNG\n", rel.c_str(), c.size, c.size);
                ++stale;
                continue;
            }
            int worst = 0;
            for (std::size_t b = 0; b < img.pixels.size(); ++b) worst = std::max(worst, std::abs(static_cast<int>(img.pixels[b]) - static_cast<int>(images[k].pixels[b])));
            if (worst > tolerance) { std::printf("app-icon: %s differs from a fresh render (largest channel difference %d)\n", rel.c_str(), worst); ++stale; }
            committed.push_back(std::move(c));
        }
        std::vector<SplashLogoPng> committed_logos;
        for (std::size_t k = 0; k < logos.size(); ++k) {
            const std::string rel = "png/" + splash_logo_name(logos[k]) + ".png";
            SplashLogoPng c = logos[k];
            Image img;
            if (!platform::read_file(platform::join(out, rel), c.png) || !decode_png(c.png, img, error) || img.width != c.width || img.height != c.height || img.format != PixelFormat::RGBA8) {
                std::printf("app-icon: %s is missing or not a %ux%u RGBA PNG\n", rel.c_str(), c.width, c.height);
                ++stale;
                continue;
            }
            int worst = 0;
            for (std::size_t b = 0; b < img.pixels.size(); ++b) worst = std::max(worst, std::abs(static_cast<int>(img.pixels[b]) - static_cast<int>(logo_images[k].pixels[b])));
            if (worst > tolerance) { std::printf("app-icon: %s differs from a fresh render (largest channel difference %d)\n", rel.c_str(), worst); ++stale; }
            committed_logos.push_back(std::move(c));
        }
        std::vector<std::pair<std::string, Bytes>> files;
        if (committed.size() == kAppIconSizes.size() && committed_logos.size() == logos.size() && build_app_icon_files(committed, committed_logos, files, error)) {
            for (const auto& [rel, bytes] : files) {
                Bytes have;
                if (!platform::read_file(platform::join(out, rel), have) || have != bytes) { std::printf("app-icon: %s is not what the committed PNGs build\n", rel.c_str()); ++stale; }
            }
        }
        if (stale != 0) { std::printf("app-icon: stale, run: jage app-icon\n"); return 1; }
        std::printf("app-icon: %zu files current\n", files.size());
        return 0;
    }
    std::vector<std::pair<std::string, Bytes>> files;
    if (!build_app_icon_files(pngs, logos, files, error)) { std::printf("app-icon: %s\n", error.c_str()); return 1; }
    for (const auto& [rel, bytes] : files) {
        const std::string path = platform::join(out, rel);
        if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::write_file(path, bytes)) { std::printf("app-icon: cannot write %s: %s\n", path.c_str(), platform::write_failure(path).c_str()); return 1; }
        std::printf("wrote %s (%zu bytes)\n", rel.c_str(), bytes.size());
    }
    return 0;
}

// Test-scene probe: the containers re-read to the PNG set they were built from.
bool probe_app_icon_containers() {
    std::vector<IconPng> pngs;
    for (const std::uint32_t size : kAppIconSizes) {
        Image img;
        img.width = img.height = size;
        img.pixels.assign(static_cast<std::size_t>(size) * size * 4, 200);
        IconPng p;
        p.size = size;
        p.png = encode_png(img);
        pngs.push_back(std::move(p));
    }
    std::vector<IcnsEntry> icns;
    std::vector<IcoEntry> ico;
    std::string error;
    return read_icns(build_icns(pngs), icns, error) && icns.size() == 10 && read_ico(build_ico(pngs), ico, error) && ico.size() == 6;
}

}  // namespace
}  // namespace jage::assets

JAGE_COMMAND("app-icon", "assets", "render the JAGE Engine application icon and splash logos from the brand set into the PNG set, .icns, .ico and the embedded table, or check the committed files", "[--src <dir>] [--out <dir>] [--check [--tolerance N]] [--sheet <png>]", &jage::assets::cmd_app_icon, None,
             {.values = "tolerance", .paths = "src out sheet", .flags = "check"});
JAGE_TEST_SCENE_PROBE("app-icon-containers", "assets", &jage::assets::probe_app_icon_containers);
