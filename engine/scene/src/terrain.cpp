#include "jage/scene/terrain.hpp"
#include "jage/core/file_format.hpp"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>

static_assert(jage::core::format_version("JAGEPANT") == jage::scene::kQuadFileVersion, "core/file_format.hpp names the version this file reads and writes");

static_assert(jage::core::format_version("JAGEHGHT") == jage::scene::kHeightsVersion, "core/file_format.hpp names the version this file reads and writes");
static_assert(jage::core::format_version("JAGETREE") == jage::scene::kSurveyTreesVersion, "core/file_format.hpp names the version this file reads and writes");

namespace jage::scene {

bool WorldSurvey::valid(std::string& error) const {
    if (!set) return true;
    if (crs == 0) { error = "survey crs must be a positive EPSG code"; return false; }
    if (!std::isfinite(origin_east) || !std::isfinite(origin_north)) { error = "survey origin must be finite"; return false; }
    if (!(scale > 0.0) || !std::isfinite(scale)) { error = "survey scale must be positive and finite"; return false; }
    if (!std::isfinite(convergence) || convergence < -180.0 || convergence > 180.0) { error = "survey convergence must be in [-180, 180] degrees"; return false; }
    if (credit.size() > 4096) { error = "survey credit exceeds 4096 bytes"; return false; }
    return true;
}

bool WorldTerrain::valid(std::string& error) const {
    if (samples < kMinHeightSamples || samples > kMaxHeightSamples) { error = "samples per tile " + std::to_string(samples) + ", expected " + std::to_string(kMinHeightSamples) + " to " + std::to_string(kMaxHeightSamples); return false; }
    if (!std::isfinite(base) || !(std::abs(base) < 1e9)) { error = "the base is not a finite height"; return false; }
    if (!(quantum > 0) || !std::isfinite(quantum)) { error = "the quantum is not a positive number of metres"; return false; }
    // the top code's height is an f32 sample: finite and below FLT_MAX, physics' no-collision marker
    if (const float top = static_cast<float>(base + quantum * 65535.0); !std::isfinite(top) || top >= FLT_MAX) { error = "the grid's top, base + 65535 quantum, is no finite f32 height below FLT_MAX"; return false; }
    if (layers.size() > kMaxTerrainLayers) { error = std::to_string(layers.size()) + " layers, at most " + std::to_string(kMaxTerrainLayers); return false; }
    for (const std::string& l : layers) if (l.empty()) { error = "a layer has no name"; return false; }
    if (layer_materials.size() > layers.size()) { error = std::to_string(layer_materials.size()) + " layer materials for " + std::to_string(layers.size()) + " layers"; return false; }
    if (survey.set && !survey.valid(error)) return false;
    return true;
}

std::vector<std::uint8_t> heights_bytes(const HeightsHead& head, std::span<const float> heights) {
    HeightsHead h = head;
    std::memcpy(h.magic, kHeightsMagic, 8);
    h.version = kHeightsVersion;
    h.zero = 0;
    std::vector<std::uint8_t> out(sizeof h + heights.size_bytes());
    std::memcpy(out.data(), &h, sizeof h);
    if (!heights.empty()) std::memcpy(out.data() + sizeof h, heights.data(), heights.size_bytes());
    return out;
}

bool check_heights(std::span<const std::uint8_t> bytes, HeightsHead& head, std::string& error) {
    if (bytes.size() < sizeof head) { error = "shorter than the 64-byte head"; return false; }
    std::memcpy(&head, bytes.data(), sizeof head);
    if (!check_heights_head(head, error)) return false;
    const std::uint64_t count = static_cast<std::uint64_t>(head.samples) * head.samples;
    if (bytes.size() != sizeof head + count * 4) { error = std::to_string(bytes.size()) + " bytes, expected " + std::to_string(sizeof head + count * 4) + " for " + std::to_string(head.samples) + " samples per axis"; return false; }
    for (std::uint64_t i = 0; i < count; ++i) {
        float h;
        std::memcpy(&h, bytes.data() + sizeof head + i * 4, 4);
        if (!std::isfinite(h)) { error = "height " + std::to_string(i) + " is not finite"; return false; }
        if (h == FLT_MAX) { error = "height " + std::to_string(i) + " is FLT_MAX, physics' no-collision marker; a hole goes into terrain.holes"; return false; }
    }
    return true;
}

bool check_heights_head(const HeightsHead& head, std::string& error) {
    if (std::memcmp(head.magic, kHeightsMagic, 8) != 0) { error = "not a heights file (magic JAGEHGHT)"; return false; }
    if (head.version > kHeightsVersion) { error = core::newer_format_text("terrain.heights", head.version, kHeightsVersion); return false; }
    if (head.version != kHeightsVersion) { error = "heights version " + std::to_string(head.version) + ", this engine reads " + std::to_string(kHeightsVersion); return false; }
    if (head.samples < kMinHeightSamples || head.samples > kMaxHeightSamples) { error = "samples per axis " + std::to_string(head.samples) + ", expected " + std::to_string(kMinHeightSamples) + " to " + std::to_string(kMaxHeightSamples); return false; }
    if (!(head.spacing > 0.0f) || !std::isfinite(head.spacing)) { error = "the spacing is not a positive number"; return false; }
    if (!std::isfinite(head.friction) || head.friction < 0 || !std::isfinite(head.restitution) || head.restitution < 0) { error = "the friction or restitution is not a number of 0 or more"; return false; }
    if (head.layer > 15 || head.zero != 0) { error = "the layer is not 0 to 15"; return false; }
    if (head.stable < (std::uint64_t{1} << 30)) { error = "the terrain has no stable id (2^30 or more)"; return false; }
    for (const double c : head.corner) if (!std::isfinite(c)) { error = "the corner is not finite"; return false; }
    return true;
}

namespace {

constexpr std::size_t kQuadHead = 16;

std::vector<std::uint8_t> quad_file(const char* magic, std::uint32_t quads, std::size_t payload) {
    std::vector<std::uint8_t> out(kQuadHead + payload, 0);
    std::memcpy(out.data(), magic, 8);
    const std::uint32_t head[2] = {kQuadFileVersion, quads};
    std::memcpy(out.data() + 8, head, 8);
    return out;
}

bool check_quad_head(std::span<const std::uint8_t> bytes, const char* magic, std::string_view what, std::uint32_t quads, std::size_t payload, std::string& error) {
    if (bytes.size() < kQuadHead) { error = "shorter than the 16-byte head"; return false; }
    if (std::memcmp(bytes.data(), magic, 8) != 0) { error = "not a " + std::string(what) + " file (magic " + std::string(magic, 8) + ")"; return false; }
    std::uint32_t head[2];
    std::memcpy(head, bytes.data() + 8, 8);
    if (head[0] > kQuadFileVersion) { error = core::newer_format_text(what, head[0], kQuadFileVersion); return false; }
    if (head[0] != kQuadFileVersion) { error = std::string(what) + " version " + std::to_string(head[0]) + ", this engine reads " + std::to_string(kQuadFileVersion); return false; }
    if (head[1] != quads) { error = std::to_string(head[1]) + " quads per axis, the tile has " + std::to_string(quads); return false; }
    if (bytes.size() != kQuadHead + payload) { error = std::to_string(bytes.size()) + " bytes, expected " + std::to_string(kQuadHead + payload) + " for " + std::to_string(quads) + " quads per axis"; return false; }
    return true;
}

}  // namespace

std::vector<std::uint8_t> paint_bytes(std::uint32_t quads, std::span<const std::uint8_t> indices) {
    std::vector<std::uint8_t> out = quad_file(kPaintMagic, quads, indices.size());
    if (!indices.empty()) std::memcpy(out.data() + kQuadHead, indices.data(), indices.size());
    return out;
}

bool check_paint(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::uint32_t layers, std::span<const std::uint8_t>& indices, std::string& error) {
    const std::size_t n = static_cast<std::size_t>(quads) * quads;
    if (!check_quad_head(bytes, kPaintMagic, "paint", quads, n, error)) return false;
    indices = bytes.subspan(kQuadHead, n);
    if (layers != 0)
        for (std::size_t i = 0; i < n; ++i)
            if (indices[i] >= layers) { error = "quad " + std::to_string(i) + " paints layer " + std::to_string(indices[i]) + ", the world has " + std::to_string(layers); return false; }
    return true;
}

std::vector<std::uint8_t> blend_bytes(std::uint32_t quads, std::span<const std::uint16_t> blend) {
    std::vector<std::uint8_t> out = quad_file(kBlendMagic, quads, blend.size() * 2);
    for (std::size_t i = 0; i < blend.size(); ++i) {
        out[kQuadHead + i * 2] = static_cast<std::uint8_t>(blend[i] & 0xFFu);
        out[kQuadHead + i * 2 + 1] = static_cast<std::uint8_t>(blend[i] >> 8);
    }
    return out;
}

bool check_blend(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::uint32_t layers, std::vector<std::uint16_t>& blend, std::string& error) {
    const std::size_t n = static_cast<std::size_t>(quads) * quads;
    blend.clear();
    if (!check_quad_head(bytes, kBlendMagic, "blend", quads, n * 2, error)) return false;
    bool any = false;
    std::vector<std::uint16_t> read(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t layer = bytes[kQuadHead + i * 2], share = bytes[kQuadHead + i * 2 + 1];
        if (share == 0 && layer != 0) { error = "quad " + std::to_string(i) + " names a second layer without a share"; return false; }
        if (layers != 0 && layer >= layers) { error = "quad " + std::to_string(i) + " blends layer " + std::to_string(layer) + ", the world has " + std::to_string(layers) + ": an engine that does not know this file removed the layer; delete the file, and the tile keeps its paint with hard borders"; return false; }
        any = any || share != 0;
        read[i] = static_cast<std::uint16_t>(layer | (share << 8));
    }
    if (!any) { error = "no quad has a second layer; a tile without one has no blend file"; return false; }
    blend = std::move(read);
    return true;
}

std::vector<std::uint8_t> holes_bytes(std::uint32_t quads, std::span<const std::uint8_t> cut) {
    const std::size_t n = static_cast<std::size_t>(quads) * quads;
    std::vector<std::uint8_t> out = quad_file(kHolesMagic, quads, (n + 7) / 8);
    for (std::size_t i = 0; i < n && i < cut.size(); ++i)
        if (cut[i] != 0) out[kQuadHead + i / 8] = static_cast<std::uint8_t>(out[kQuadHead + i / 8] | (1u << (i % 8)));
    return out;
}

bool check_holes(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::vector<std::uint8_t>& cut, std::uint32_t& count, std::string& error) {
    const std::size_t n = static_cast<std::size_t>(quads) * quads;
    count = 0;
    if (!check_quad_head(bytes, kHolesMagic, "holes", quads, (n + 7) / 8, error)) return false;
    const std::span<const std::uint8_t> bits = bytes.subspan(kQuadHead);
    if (n % 8 != 0 && (bits.back() >> (n % 8)) != 0) { error = "bits past the last quad are set"; return false; }
    cut.assign(n, 0);
    for (std::size_t i = 0; i < n; ++i) cut[i] = static_cast<std::uint8_t>((bits[i / 8] >> (i % 8)) & 1u);
    for (const std::uint8_t b : bits) count += static_cast<std::uint32_t>(std::popcount(b));
    if (count == 0) { error = "a holes file without a cut quad; a tile without holes has none"; return false; }
    return true;
}

namespace {
constexpr std::size_t kSurveyTreesHead = 24;

bool tree_before(const SurveyTree& a, const SurveyTree& b) noexcept {
    if (a.local_z != b.local_z) return a.local_z < b.local_z;
    if (a.local_x != b.local_x) return a.local_x < b.local_x;
    if (a.height != b.height) return a.height < b.height;
    if (a.crown != b.crown) return a.crown < b.crown;
    return a.confidence < b.confidence;
}

void put_u32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}
void put_f32(std::uint8_t* p, float v) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, 4);
    put_u32(p, bits);
}
std::uint32_t get_u32(const std::uint8_t* p) noexcept {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[3]} << 24);
}
float get_f32(const std::uint8_t* p) noexcept {
    const std::uint32_t bits = get_u32(p);
    float v = 0;
    std::memcpy(&v, &bits, 4);
    return v;
}
}  // namespace

std::vector<std::uint8_t> survey_trees_bytes(std::span<const SurveyTree> trees) {
    const std::uint32_t count = static_cast<std::uint32_t>(std::min<std::size_t>(trees.size(), kMaxSurveyTreesPerChunk));
    std::vector<std::uint8_t> out(kSurveyTreesHead + std::size_t{count} * 24, 0);
    std::memcpy(out.data(), kSurveyTreesMagic, 8);
    put_u32(out.data() + 8, kSurveyTreesVersion);
    put_u32(out.data() + 12, count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint8_t* dst = out.data() + kSurveyTreesHead + std::size_t{i} * 24;
        put_f32(dst + 0, trees[i].local_x);
        put_f32(dst + 4, trees[i].local_z);
        put_f32(dst + 8, trees[i].ground);
        put_f32(dst + 12, trees[i].height);
        put_f32(dst + 16, trees[i].crown);
        put_f32(dst + 20, trees[i].confidence);
    }
    return out;
}

bool check_survey_trees(std::span<const std::uint8_t> bytes, double cell, std::vector<SurveyTree>& out, std::string& error) {
    out.clear();
    if (bytes.size() < kSurveyTreesHead) { error = "survey.trees shorter than 24-byte header"; return false; }
    if (std::memcmp(bytes.data(), kSurveyTreesMagic, 8) != 0) { error = "not a survey.trees file (magic JAGETREE)"; return false; }
    const std::uint32_t version = get_u32(bytes.data() + 8);
    if (version > kSurveyTreesVersion) { error = core::newer_format_text("survey.trees", version, kSurveyTreesVersion); return false; }
    if (version != kSurveyTreesVersion) { error = "survey.trees version " + std::to_string(version) + ", this engine reads " + std::to_string(kSurveyTreesVersion); return false; }
    const std::uint32_t count = get_u32(bytes.data() + 12);
    const std::uint32_t res_lo = get_u32(bytes.data() + 16), res_hi = get_u32(bytes.data() + 20);
    if (res_lo != 0 || res_hi != 0) { error = "survey.trees header reserved bytes are non-zero"; return false; }
    if (count > kMaxSurveyTreesPerChunk) { error = "survey.trees count " + std::to_string(count) + " exceeds limit " + std::to_string(kMaxSurveyTreesPerChunk); return false; }
    const std::uint64_t expected = std::uint64_t{kSurveyTreesHead} + std::uint64_t{count} * 24u;
    if (bytes.size() != expected) { error = "survey.trees has " + std::to_string(bytes.size()) + " bytes, expected " + std::to_string(expected); return false; }
    out.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* src = bytes.data() + kSurveyTreesHead + std::size_t{i} * 24;
        SurveyTree t;
        t.local_x = get_f32(src + 0);
        t.local_z = get_f32(src + 4);
        t.ground = get_f32(src + 8);
        t.height = get_f32(src + 12);
        t.crown = get_f32(src + 16);
        t.confidence = get_f32(src + 20);
        if (!std::isfinite(t.local_x) || !std::isfinite(t.local_z) || !std::isfinite(t.ground) ||
            !std::isfinite(t.height) || !std::isfinite(t.crown) || !std::isfinite(t.confidence)) {
            error = "survey.trees entry " + std::to_string(i) + " holds a non-finite value";
            out.clear();
            return false;
        }
        if (t.local_x < 0.0f || t.local_z < 0.0f || (cell > 0.0 && (static_cast<double>(t.local_x) > cell + 1e-3 || static_cast<double>(t.local_z) > cell + 1e-3))) {
            error = "survey.trees entry " + std::to_string(i) + " lies outside chunk bounds";
            out.clear();
            return false;
        }
        if (!(t.height > 0.0f) || !(t.crown > 0.0f) || t.confidence < 0.0f || t.confidence > 1.0f) {
            error = "survey.trees entry " + std::to_string(i) + " has out-of-range height, crown or confidence";
            out.clear();
            return false;
        }
        if (i > 0 && tree_before(t, out[i - 1])) {
            error = "survey.trees entries are not sorted at index " + std::to_string(i);
            out.clear();
            return false;
        }
        out[i] = t;
    }
    return true;
}

}  // namespace jage::scene
