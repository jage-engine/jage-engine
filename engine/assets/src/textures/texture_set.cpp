// Texture sets: the file, its questions, the packed mask and the set's importer. source: own, manual 10 "Texture sets"
#include "jage/assets/texture_set.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage_pixel_files.hpp"
#include "jage_texture_keys.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string lowered(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}
bool text_of(const Value& v, std::string_view key, std::string& out, std::string& error) {
    const Value* x = v.find(key);
    if (x == nullptr) return true;
    if (x->type() != Type::String) { error = std::string(key) + " is no text"; return false; }
    out = x->as_string();
    return true;
}
bool pair_of(const Value& v, std::string_view key, const char* first, const char* second, std::optional<std::array<double, 2>>& out, std::string& error) {
    const Value* x = v.find(key);
    if (x == nullptr) return true;
    const Value *a = x->type() == Type::Object ? x->find(first) : nullptr, *b = x->type() == Type::Object ? x->find(second) : nullptr;
    if (a == nullptr || b == nullptr || !a->is_number() || !b->is_number()) { error = std::string(key) + " takes the numbers " + first + " and " + second; return false; }
    out = {a->as_double(), b->as_double()};
    return true;
}
// A name below the set's folder: no way up, no drive, no empty part.
bool file_below(std::string_view file) {
    std::string folded, why;
    return !file.empty() && platform::fold_relative(file, folded, why) && folded == file && !file.starts_with("..");
}
bool map_of(const Value& v, TextureSetMap& out, std::vector<std::string>& unknown, std::string& error) {
    if (v.type() != Type::Object) { error = "an entry of maps is no object"; return false; }
    std::string map, green;
    if (!text_of(v, "file", out.file, error) || !text_of(v, "map", map, error) || !text_of(v, "green", green, error) || !text_of(v, "name", out.name, error)) return false;
    if (!file_below(out.file)) { error = "maps: \"" + out.file + "\" is no file beside the set or below it"; return false; }
    if (!parse_texture_map(map, out.map) || out.map == TextureMap::None) { error = out.file + ": \"" + map + "\" is no map"; return false; }
    if (!green.empty() && green != "up" && green != "down") { error = out.file + ": green takes up or down"; return false; }
    out.green = green == "up" ? NormalGreen::Up : green == "down" ? NormalGreen::Down : NormalGreen::Unknown;
    const Value* channels = v.find("channels");
    if (out.map == TextureMap::Packed || channels != nullptr) {
        if (channels == nullptr || channels->type() != Type::Array || channels->as_array().size() != 4) { error = out.file + ": channels takes four names for r, g, b and a"; return false; }
        for (std::size_t i = 0; i < 4; ++i) {
            const Value& c = channels->as_array()[i];
            if (c.type() != Type::String || !parse_texture_map(c.as_string(), out.channels[i]) || out.channels[i] == TextureMap::Packed) { error = out.file + ": channels takes names of maps or none"; return false; }
        }
    }
    out.other = Value(Object{});
    for (const auto& [key, value] : v.as_object()) {
        if (key == "file" || key == "map" || key == "channels" || key == "green" || key == "name") continue;
        out.other.set(key, value);
        unknown.push_back("maps." + key);
    }
    return true;
}
Value map_json(const TextureSetMap& m) {
    Value o(Object{{"file", Value(m.file)}, {"map", Value(std::string(texture_map_name(m.map)))}});
    if (m.map == TextureMap::Packed) {
        Array channels;
        for (const TextureMap c : m.channels) channels.emplace_back(std::string(texture_map_name(c)));
        o.set("channels", Value(std::move(channels)));
    }
    if (m.green != NormalGreen::Unknown) o.set("green", Value(std::string(m.green == NormalGreen::Up ? "up" : "down")));
    if (!m.name.empty()) o.set("name", Value(m.name));
    if (m.other.type() == Type::Object) for (const auto& [key, value] : m.other.as_object()) o.set(key, value);
    return o;
}
constexpr bool fits(TextureMap held, TextureMap wanted) noexcept {
    return held == wanted || (wanted == TextureMap::Smoothness && held == TextureMap::Roughness) || (wanted == TextureMap::Roughness && held == TextureMap::Smoothness);
}

// One channel of a pixel as 16 bits.
std::uint32_t value16(const Image& img, std::size_t pixel, std::size_t channel) noexcept {
    const std::uint8_t* p = img.pixels.data() + pixel * img.bytes_per_pixel();
    if (img.format == PixelFormat::RGBA8) return p[channel] * 257u;
    if (img.format == PixelFormat::RGBA16) { std::uint16_t v; std::memcpy(&v, p + channel * 2, 2); return v; }
    float f;
    std::memcpy(&f, p + channel * 4, 4);
    return f >= 1.0f ? 65535u : f > 0.0f ? static_cast<std::uint32_t>(f * 65535.0f + 0.5f) : 0u;
}
// The same at a pixel of a picture of another size, between the four nearest.
std::uint32_t value16_at(const Image& img, std::size_t channel, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height) noexcept {
    if (img.width == width && img.height == height) return value16(img, std::size_t{y} * width + x, channel);
    const auto place = [](std::uint32_t at, std::uint32_t side, std::uint32_t of) { return std::clamp<std::int64_t>((2 * std::int64_t{at} + 1) * of * 32768 / side - 32768, 0, (std::int64_t{of} - 1) * 65536); };
    const std::int64_t fx = place(x, width, img.width), fy = place(y, height, img.height);
    const std::size_t x0 = static_cast<std::size_t>(fx >> 16), y0 = static_cast<std::size_t>(fy >> 16);
    const std::size_t x1 = std::min<std::size_t>(x0 + 1, img.width - 1), y1 = std::min<std::size_t>(y0 + 1, img.height - 1);
    const auto row = [&](std::size_t r) { return std::int64_t{value16(img, r * img.width + x0, channel)} * (65536 - (fx & 65535)) + std::int64_t{value16(img, r * img.width + x1, channel)} * (fx & 65535); };
    return static_cast<std::uint32_t>(((row(y0) >> 16) * (65536 - (fy & 65535)) + (row(y1) >> 16) * (fy & 65535) + 32768) >> 16);
}

void import_texture_set(const ImportInput& in, ImportOutput& out) {
    TextureSet set;
    Image mask;
    std::vector<PixelFile> files;
    const bool read = read_set_mask(in.path, in.bytes, mask, out.error, &files, &set);
    for (const std::string& field : set.unknown) core::emit(core::Severity::Info, "assets", in.relative + ": the field " + field + " is kept and not read");
    observe_pixel_files(in.relative, files, out);
    if (!read) return;
    for (const PixelFile& f : files) if (!f.present) out.warnings.push_back("no file " + f.file);
    for (std::string& question : texture_set_questions(set)) out.warnings.push_back(std::move(question));
    if (!platform::write_file(platform::join(in.intermediate_dir, "image.bin"), serialize_image(mask, TextureRole::Mask))) { out.error = "cannot write the intermediate"; return; }
    out.kind = Kind::Texture;
    out.files = {"image.bin"};
    Object meta{{"width", Value(static_cast<std::int64_t>(mask.width))}, {"height", Value(static_cast<std::int64_t>(mask.height))}, {"format", Value("rgba8")},
                {"channels", Value(std::int64_t{4})}, {"srgb", Value(false)}, {"opaque", Value(image_is_opaque(mask))}, {"role", Value(std::string(role_name(TextureRole::Mask)))}, {"pixels", Value(pixels_hash(mask).hex())}};
    SamplerSettings sampler;
    if (set.point_filter) sampler.filter = TextureFilter::Point;
    write_sampler_settings(sampler, meta);
    if (!out.warnings.empty()) {
        Array warnings;
        for (const std::string& w : out.warnings) warnings.emplace_back(w);
        meta.emplace_back("warnings", Value(std::move(warnings)));
    }
    out.metadata = Value(std::move(meta));
}
}  // namespace

bool parse_pixel_settings(std::string_view path, const Value& settings, PixelSettings& out, std::string& error) {
    out = {};
    if (settings.type() != Type::Object) return true;
    PixelSettings read;
    std::string green;
    if (!parse_alpha_source(settings, read.alpha, error) || !text_of(settings, texture_keys::alpha_map, read.alpha_map, error) || !text_of(settings, texture_keys::normal_green, green, error)) return false;
    if (!read.alpha_map.empty() && !file_below(read.alpha_map)) { error = "alpha_map names no file beside the texture or below its folder"; return false; }
    if (!green.empty() && green != "up" && green != "down") { error = "normal_green takes up or down"; return false; }
    read.green_down = green == "down" && texture_colour(path, texture_effective_settings(&settings), false).role == TextureRole::Normal;
    out = std::move(read);
    return true;
}
bool pixels_composed(std::string_view path, const PixelSettings& settings) noexcept { return !settings.alpha_map.empty() || settings.green_down || is_texture_set_path(path); }

bool is_texture_set_path(std::string_view path) noexcept {
    if (path.size() <= kTextureSetEnding.size()) return false;
    const std::string_view tail = path.substr(path.size() - kTextureSetEnding.size());
    return std::ranges::equal(tail, kTextureSetEnding, [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; });
}

bool parse_texture_set(std::string_view text, TextureSet& out, std::string& error) {
    out = {};
    core::json::ParseError perr;
    if (!core::json::parse(text, out.document, perr)) { error = "malformed JSON: " + perr.message; return false; }
    const Value& v = out.document;
    std::string format;
    if (v.type() != Type::Object || !text_of(v, "format", format, error) || format != kTextureSetFormat) { error = "no texture set: format is not \"" + std::string(kTextureSetFormat) + "\""; return false; }
    const Value* version = v.find("version");
    if (version == nullptr || version->type() != Type::Int || version->as_int() < 1) { error = "version is no number from 1"; return false; }
    if (version->as_int() > kTextureSetVersion) { error = "the texture set has version " + std::to_string(version->as_int()) + ", this JAGE reads up to version " + std::to_string(kTextureSetVersion); return false; }
    if (!text_of(v, "name", out.name, error) || !text_of(v, "tool", out.tool, error)) return false;
    if (out.name.empty()) { error = "name is empty"; return false; }
    if (!pair_of(v, "tile", "width", "height", out.tile, error) || !pair_of(v, "depth", "range", "surface", out.depth, error) || !pair_of(v, "second_reading", "x", "y", out.second_reading, error)) return false;
    if (out.tile && !((*out.tile)[0] > 0 && (*out.tile)[1] > 0)) { error = "tile takes sizes above 0"; return false; }
    if (const Value* sampler = v.find("sampler")) {
        std::string filter;
        if (sampler->type() != Type::Object || !text_of(*sampler, "filter", filter, error)) { error = "sampler takes an object with filter"; return false; }
        out.point_filter = filter == "point";
        for (const auto& [key, value] : sampler->as_object()) if (key != "filter" || !out.point_filter) out.unknown.push_back("sampler." + key);
    }
    const Value* maps = v.find("maps");
    if (maps == nullptr || maps->type() != Type::Array) { error = "maps is no list"; return false; }
    for (const Value& entry : maps->as_array()) if (!map_of(entry, out.maps.emplace_back(), out.unknown, error)) return false;
    constexpr std::string_view kFields[] = {"format", "version", "name", "tool", "maps", "tile", "depth", "second_reading", "sampler", "made_with"};
    for (const auto& [key, value] : v.as_object()) if (std::ranges::find(kFields, std::string_view(key)) == std::end(kFields)) out.unknown.push_back(key);
    std::ranges::sort(out.unknown);
    out.unknown.erase(std::ranges::unique(out.unknown).begin(), out.unknown.end());
    return true;
}

std::string texture_set_json(const TextureSet& set) {
    Value v = set.document.type() == Type::Object ? set.document : Value(Object{});
    v.set("format", Value(std::string(kTextureSetFormat)));
    v.set("version", Value(kTextureSetVersion));
    v.set("name", Value(set.name));
    v.set("tool", Value(set.tool));
    Array maps;
    for (const TextureSetMap& m : set.maps) maps.push_back(map_json(m));
    v.set("maps", Value(std::move(maps)));
    const auto pair = [&](const char* key, const char* first, const char* second, const std::optional<std::array<double, 2>>& given) {
        if (!given) { (void)v.erase(key); return; }
        Value o = v.find(key) != nullptr ? *v.find(key) : Value(Object{});
        // a number that says the same stays as it is written
        const auto put = [&](const char* part, double number) { if (const Value* x = o.find(part); x == nullptr || !x->is_number() || x->as_double() != number) o.set(part, Value(number)); };
        put(first, (*given)[0]);
        put(second, (*given)[1]);
        v.set(key, std::move(o));
    };
    pair("tile", "width", "height", set.tile);
    pair("depth", "range", "surface", set.depth);
    pair("second_reading", "x", "y", set.second_reading);
    if (set.point_filter) {
        Value o = v.find("sampler") != nullptr ? *v.find("sampler") : Value(Object{});
        o.set("filter", Value("point"));
        v.set("sampler", std::move(o));
    } else if (const Value* sampler = v.find("sampler"); sampler != nullptr) {
        const Value* filter = sampler->find("filter");
        if (filter != nullptr && filter->type() == Type::String && filter->as_string() == "point") (void)v.erase("sampler");
    }
    return core::json::write(v);
}

const TextureSetMap* texture_set_map(const TextureSet& set, TextureMap map) noexcept {
    for (const TextureSetMap& m : set.maps) if (fits(m.map, map)) return &m;
    for (const TextureSetMap& m : set.maps) if (m.map == TextureMap::Packed && std::ranges::any_of(m.channels, [&](TextureMap c) { return fits(c, map); })) return &m;
    return nullptr;
}

std::vector<TextureSetClaim> texture_set_rivals(const TextureSet& set) {
    std::vector<TextureSetClaim> out;
    for (const TextureMap map : {TextureMap::Color, TextureMap::Normal, TextureMap::Metallic, TextureMap::Smoothness, TextureMap::Occlusion, TextureMap::Height, TextureMap::Emissive, TextureMap::Opacity}) {
        std::vector<std::size_t> own, packed;
        for (std::size_t i = 0; i < set.maps.size(); ++i) {
            const TextureSetMap& m = set.maps[i];
            if (fits(m.map, map)) own.push_back(i);
            else if (m.map == TextureMap::Packed && std::ranges::any_of(m.channels, [&](TextureMap c) { return fits(c, map); })) packed.push_back(i);
        }
        // a height of its own beside a mask that holds it is the same height with more steps
        if (map != TextureMap::Height || own.size() > 1 || packed.size() > 1) own.insert(own.end(), packed.begin(), packed.end());
        if (own.size() > 1) out.push_back({map, std::move(own)});
    }
    return out;
}
std::vector<std::string> texture_set_claims(const TextureSet& set) {
    std::vector<std::string> out;
    for (const TextureSetClaim& claim : texture_set_rivals(set)) {
        std::string files;
        for (std::size_t i = 0; i < claim.maps.size(); ++i) files += (i == 0 ? "" : i + 1 == claim.maps.size() ? " and " : ", ") + set.maps[claim.maps[i]].file;
        out.push_back(files + " claim the same map, " + std::string(texture_map_name(claim.map)) + ": say which one it is");
    }
    return out;
}
void settle_claims(TextureSet& set, std::span<const std::string> files) {
    for (const TextureSetClaim& claim : texture_set_rivals(set)) {
        const auto taken = std::ranges::find_if(claim.maps, [&](std::size_t i) { return std::ranges::find(files, set.maps[i].file) != files.end(); });
        if (taken == claim.maps.end()) continue;
        for (const std::size_t i : claim.maps) {
            if (i == *taken) continue;
            TextureSetMap& m = set.maps[i];
            if (m.map != TextureMap::Packed) { m.map = TextureMap::None; continue; }
            for (TextureMap& c : m.channels) if (fits(c, claim.map)) c = TextureMap::None;
            if (m.channels == kNoChannels) m.map = TextureMap::None;
        }
    }
    std::erase_if(set.maps, [](const TextureSetMap& m) { return m.map == TextureMap::None; });
}
std::vector<std::string> texture_set_questions(const TextureSet& set) {
    std::vector<std::string> out = texture_set_claims(set);
    for (const TextureSetMap& m : set.maps) if (m.map == TextureMap::Normal && m.green == NormalGreen::Unknown) out.push_back(m.file + " does not say where its green points: up (OpenGL) or down (DirectX)");
    return out;
}

MaskPlan plan_mask(const TextureSet& set) {
    MaskPlan plan;
    for (std::size_t c = 0; c < 4; ++c) {
        MaskSource& s = plan.channels[c];
        // a file of its own gives the channel before a packed one
        for (std::size_t i = 0; i < set.maps.size() && !s.given; ++i)
            if (fits(set.maps[i].map, kMaskChannels[c])) s = {i, 0, set.maps[i].map == TextureMap::Roughness, true};
        for (std::size_t i = 0; i < set.maps.size() && !s.given; ++i)
            for (std::size_t k = 0; k < 4 && set.maps[i].map == TextureMap::Packed && !s.given; ++k)
                if (fits(set.maps[i].channels[k], kMaskChannels[c])) s = {i, static_cast<std::uint8_t>(k), set.maps[i].channels[k] == TextureMap::Roughness, true};
    }
    for (std::size_t i = 0; i < set.maps.size() && !plan.ready; ++i) {
        const TextureSetMap& m = set.maps[i];
        if (m.map != TextureMap::Packed || m.channels[0] != kMaskChannels[0] || m.channels[3] != kMaskChannels[3]) continue;
        const bool whole = (m.channels[1] == kMaskChannels[1] || !plan.channels[1].given) && (m.channels[2] == kMaskChannels[2] || !plan.channels[2].given);
        if (whole && plan.channels[0].map == i && plan.channels[3].map == i) plan.ready = i;
    }
    return plan;
}

Image pack_mask(const MaskPlan& plan, std::span<const Image* const> sources) {
    Image out;
    out.width = out.height = 1;
    out.srgb = false;
    const auto source = [&](const MaskSource& s) { return s.given && s.map < sources.size() ? sources[s.map] : nullptr; };
    for (const MaskSource& s : plan.channels) if (const Image* img = source(s)) { out.width = std::max(out.width, img->width); out.height = std::max(out.height, img->height); }
    out.pixels.resize(std::size_t{out.width} * out.height * 4);
    constexpr std::uint8_t kAbsent[4] = {0, 255, 128, 255};
    for (std::size_t c = 0; c < 4; ++c) {
        const Image* img = source(plan.channels[c]);
        std::uint8_t* p = out.pixels.data() + c;
        for (std::uint32_t y = 0; y < out.height; ++y) for (std::uint32_t x = 0; x < out.width; ++x, p += 4) {
            if (img == nullptr) { *p = kAbsent[c]; continue; }
            const std::uint32_t v = (value16_at(*img, plan.channels[c].channel, x, y, out.width, out.height) * 255 + 32767) / 65535;
            *p = static_cast<std::uint8_t>(plan.channels[c].inverted ? 255 - v : v);
        }
    }
    return out;
}

bool read_set_mask(const std::string& file, std::span<const std::uint8_t> bytes, Image& out, std::string& error, std::vector<PixelFile>* files, TextureSet* parsed) {
    TextureSet own;
    TextureSet& set = parsed != nullptr ? *parsed : own;
    if (!parse_texture_set(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), set, error)) return false;
    // two files of one map are not guessed: the set has no mask until it is told
    if (const std::vector<std::string> claims = texture_set_claims(set); !claims.empty()) { error = claims.front(); return false; }
    const std::string folder(platform::parent_path(file));
    const MaskPlan plan = plan_mask(set);
    std::vector<Image> images(set.maps.size());
    std::vector<const Image*> sources(set.maps.size(), nullptr);
    for (std::size_t i = 0; i < set.maps.size(); ++i) {
        const std::string map = platform::join(folder, set.maps[i].file);
        // a map the mask does not hold is watched for its presence alone
        if (plan.ready || std::ranges::none_of(plan.channels, [&](const MaskSource& s) { return s.given && s.map == i; })) {
            if (files != nullptr) files->push_back({set.maps[i].file, false, platform::exists(map), {}});
            continue;
        }
        std::vector<std::uint8_t> held;
        const bool read = platform::read_file(map, held);
        if (files != nullptr) files->push_back({set.maps[i].file, true, read, read ? core::sha256(held) : core::Sha256{}});
        std::string why;
        if (!read) error = "no file " + set.maps[i].file;
        else if (!decode_image(held, images[i], why)) error = set.maps[i].file + ": " + why;
        else sources[i] = &images[i];
        if (sources[i] == nullptr) return false;
    }
    out = pack_mask(plan.ready ? MaskPlan{} : plan, sources);
    return true;
}

void take_alpha(Image& image, const Image& alpha) {
    const std::size_t step = image.bytes_per_pixel(), at = step / 4 * 3;
    for (std::uint32_t y = 0; y < image.height; ++y) for (std::uint32_t x = 0; x < image.width; ++x) {
        std::uint8_t* p = image.pixels.data() + (std::size_t{y} * image.width + x) * step + at;
        const std::uint32_t v = value16_at(alpha, 0, x, y, image.width, image.height);
        if (image.format == PixelFormat::RGBA8) *p = static_cast<std::uint8_t>((v * 255 + 32767) / 65535);
        else if (image.format == PixelFormat::RGBA16) { const auto half = static_cast<std::uint16_t>(v); std::memcpy(p, &half, 2); }
        else { const float whole = static_cast<float>(v) / 65535.0f; std::memcpy(p, &whole, 4); }
    }
    image.channels = 4;
}

void turn_green(Image& image) noexcept {
    const std::size_t step = image.bytes_per_pixel();
    for (std::size_t at = step / 4; at < image.pixels.size(); at += step) {
        std::uint8_t* p = image.pixels.data() + at;
        if (image.format == PixelFormat::RGBA8) *p = static_cast<std::uint8_t>(255 - *p);
        else if (image.format == PixelFormat::RGBA16) { std::uint16_t v; std::memcpy(&v, p, 2); v = static_cast<std::uint16_t>(65535 - v); std::memcpy(p, &v, 2); }
        else { float v; std::memcpy(&v, p, 4); v = 1.0f - v; std::memcpy(p, &v, 4); }
    }
}

NormalGreen green_by_height(const Image& normal, const Image& height) {
    if (normal.pixels.empty() || height.width < 3 || height.height < 3) return NormalGreen::Unknown;
    // a normal leans away from the climb: red against the slope to the right, green up against the slope to the upper edge
    double with_x = 0, red = 0, slope_x = 0, with_y = 0, green = 0, slope_y = 0;
    const auto h = [&](std::uint32_t x, std::uint32_t y) { return static_cast<double>(value16(height, std::size_t{y} * height.width + x, 0)) / 65535.0; };
    for (std::uint32_t y = 1; y + 1 < height.height; ++y) for (std::uint32_t x = 1; x + 1 < height.width; ++x) {
        const double r = value16_at(normal, 0, x, y, height.width, height.height) / 65535.0 - 0.5, g = value16_at(normal, 1, x, y, height.width, height.height) / 65535.0 - 0.5;
        const double dx = h(x - 1, y) - h(x + 1, y), dy = h(x, y + 1) - h(x, y - 1);
        with_x += r * dx; red += r * r; slope_x += dx * dx;
        with_y += g * dy; green += g * g; slope_y += dy * dy;
    }
    constexpr double kClear = 0.25;  // the share of the slopes that must agree
    const double x = red > 0 && slope_x > 0 ? with_x / std::sqrt(red * slope_x) : 0, y = green > 0 && slope_y > 0 ? with_y / std::sqrt(green * slope_y) : 0;
    if (std::fabs(y) < kClear) return NormalGreen::Unknown;
    const bool sunk = x <= -kClear;  // the height counts depth: red says so
    return (y > 0) != sunk ? NormalGreen::Up : NormalGreen::Down;
}

std::vector<TextureSet> group_texture_files(std::span<const std::string> paths, std::vector<std::string>& folders, std::vector<std::string>& left) {
    struct Group { std::string folder, key, stem; std::uint32_t tile = 0; std::vector<std::pair<std::string, TextureNameMatch>> files; bool named = false; };
    std::vector<Group> groups;
    for (const std::string& path : paths) {
        const Importer* importer = importer_for(path);
        if (importer == nullptr || importer->kind != Kind::Texture || is_texture_set_path(path)) { left.push_back(path); continue; }
        const TextureNameMatch m = match_texture_name(path);
        const std::string folder(platform::parent_path(path)), key = lowered(m.stem);
        auto at = std::ranges::find_if(groups, [&](const Group& g) { return g.folder == folder && g.key == key && g.tile == m.tile; });
        if (at == groups.end()) at = groups.insert(groups.end(), Group{folder, key, std::string(m.stem), m.tile, {}, false});
        at->files.emplace_back(path, m);
        at->named = at->named || m.name != nullptr;
    }
    std::vector<TextureSet> sets;
    folders.clear();
    for (const Group& g : groups) {
        // _alpha alone is a colour picture with transparency
        const bool alone = g.files.size() == 1 && g.files[0].second.name != nullptr && g.files[0].second.name->map == TextureMap::Opacity;
        if (!g.named || alone || g.stem.empty()) { for (const auto& [path, match] : g.files) left.push_back(path); continue; }
        TextureSet set;
        // a number that no other tile stands beside is the picture's size or the only tile: the name goes without it
        const bool tiled = g.tile != 0 && std::ranges::any_of(groups, [&](const Group& o) { return &o != &g && o.folder == g.folder && o.key == g.key && o.tile != 0; });
        set.name = g.stem + (tiled ? "_" + std::to_string(g.tile) : "");
        for (const auto& [path, m] : g.files) {
            TextureSetMap map;
            map.file = path.substr(g.folder.empty() ? 0 : g.folder.size() + 1);
            if (m.name != nullptr) {
                map.map = m.name->map;
                map.channels = m.name->channels;
                map.green = m.name->green;
                if (map.map == TextureMap::Extra) map.name = std::string(m.name->ending.substr(1));
            }
            set.maps.push_back(std::move(map));
        }
        sets.push_back(std::move(set));
        folders.push_back(g.folder);
    }
    return sets;
}

void register_texture_set_importer() {
    Importer importer{"textureset", {std::string(kTextureSetEnding)}, 1, Kind::Texture, &import_texture_set};
    importer.path_in_key = true;  // the maps are found from the set's folder
    register_importer(std::move(importer));
}

}  // namespace jage::assets
