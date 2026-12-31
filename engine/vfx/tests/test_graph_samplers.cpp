// vfx.graph_samplers (manual 49, "Samplers"): point cache files and the bakes, the GPU form's 3D, cube, signed distance, vector field,
// depth and colour samplers on the device, the skinned mesh's pose, and the meshes, point caches, 3D and cube textures bound by asset id.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "graph_fixtures.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/sample_assets.hpp"
#include "jage/vfx/vfx.hpp"

namespace {
namespace g = jage::vfx::graph;
namespace tg = jage::vfx::test_graphs;
namespace v = jage::vfx;
namespace sc = jage::schema;
using W = std::uint32_t;

g::Program compiled(const g::Graph& graph) {
    g::Program p;
    const bool ok = g::compile(graph, g::CompileOptions{}, p);
    if (!ok) for (const g::Issue& i : p.issues) std::printf("    issue %s: %s\n", i.node.c_str(), i.message.c_str());
    JAGE_CHECK(ok);
    return p;
}
g::GpuProgram generated(const g::Graph& graph, const g::Program& p) {
    g::GpuProgram gp;
    const bool ok = g::generate_gpu(graph, p, 0, gp);
    if (!ok) for (const g::Issue& i : gp.issues) std::printf("    %s: %s\n", i.node.c_str(), i.message.c_str());
    JAGE_CHECK(ok);
    return gp;
}
// a burst in the first of `count` frames; the property block's frame values: constants, the seconds and each asset's handle by its name
std::vector<v::GraphProbeFrame> probe_frames(const g::Program& p, std::uint32_t spawn, int count, const std::map<std::string, W>& handles) {
    std::vector<v::GraphProbeFrame> out;
    const float dt = 1.0f / 60.0f;
    for (int f = 0; f < count; ++f) {
        v::GraphProbeFrame fr;
        fr.first_serial = f == 0 ? 0 : spawn;
        fr.spawn = f == 0 ? spawn : 0;
        fr.seed = 99;
        fr.dt = dt;
        fr.total = dt * static_cast<float>(f + 1);
        fr.props.assign(static_cast<std::size_t>(p.properties.slots) * 4, 0.0f);
        for (const g::FrameValue& fv : p.properties.frame_values) {
            const g::Op& op = p.frame.ops[fv.reg];
            std::vector<float> lanes(fv.width, 0.0f);
            if (op.code == g::Opcode::DeltaTime) lanes[0] = dt;
            else if (op.code == g::Opcode::Const)
                for (std::uint32_t k = 0; k < fv.width; ++k) lanes[k] = static_cast<float>(p.constants[op.imm].value[std::min<std::size_t>(k, p.constants[op.imm].value.size() - 1)]);
            else if (op.code == g::Opcode::AssetHandle) { const auto it = handles.find(p.assets[op.imm]); lanes[0] = std::bit_cast<float>(it != handles.end() ? it->second : 0u); }
            for (std::uint32_t k = 0; k < fv.width; ++k) {
                const std::uint32_t at = fv.width > 4 ? (fv.slot + k / 4) * 4 + k % 4 : fv.slot * 4 + fv.lane + k;
                if (at < fr.props.size()) fr.props[at] = lanes[k];
            }
        }
        fr.tables = g::gpu_tables(p);
        out.push_back(std::move(fr));
    }
    return out;
}
W word(const std::vector<float>& f, std::size_t at) { return std::bit_cast<W>(f[at]); }
bool alive(const g::GpuProgram& gp, const std::vector<float>& state, std::uint32_t slot) { return word(state, (static_cast<std::size_t>(slot) * gp.rows + gp.alive_row) * 4 + gp.alive_lane) != 0; }
const float* record(const g::GpuProgram& gp, const std::vector<float>& records, std::uint32_t slot) { return records.data() + (static_cast<std::size_t>(gp.output_base(0)) + slot * 4) * 4; }
float length3(const float* p) { return std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]); }

// a sphere of radius 0.5 in a box of side 2 at the origin, `n` texels a side
std::vector<std::uint8_t> sphere_sdf(std::uint32_t n) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(n) * n * n * 4);
    for (std::uint32_t z = 0; z < n; ++z)
        for (std::uint32_t y = 0; y < n; ++y)
            for (std::uint32_t x = 0; x < n; ++x) {
                const float px = ((static_cast<float>(x) + 0.5f) / static_cast<float>(n) - 0.5f) * 2, py = ((static_cast<float>(y) + 0.5f) / static_cast<float>(n) - 0.5f) * 2,
                            pz = ((static_cast<float>(z) + 0.5f) / static_cast<float>(n) - 0.5f) * 2;
                const auto t = v::encode_sdf_texel((std::sqrt(px * px + py * py + pz * pz) - 0.5f) / 2.0f);
                std::memcpy(&out[((static_cast<std::size_t>(z) * n + y) * n + x) * 4], t.data(), 4);
            }
    return out;
}

// the warnings of subsystem "vfx" while it lives
struct Warnings {
    std::vector<std::string> said;
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    Warnings() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* w = static_cast<Warnings*>(u);
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "vfx") w->said.emplace_back(d.message);
            if (w->prev != nullptr) w->prev(d, w->prev_user);
        }, this);
    }
    ~Warnings() { jage::core::set_diagnostic_sink(prev, prev_user); }
    Warnings(const Warnings&) = delete;
    Warnings& operator=(const Warnings&) = delete;
    [[nodiscard]] bool any(std::string_view a, std::string_view b = {}) const {
        return std::any_of(said.begin(), said.end(), [&](const std::string& m) { return m.find(a) != std::string::npos && m.find(b) != std::string::npos; });
    }
};

// a unit cube's twelve triangles, outward wound
v::ShapeMesh cube_mesh() {
    v::ShapeMesh m;
    for (int i = 0; i < 8; ++i) m.positions.push_back({(i & 1) ? 0.5f : -0.5f, (i & 2) ? 0.5f : -0.5f, (i & 4) ? 0.5f : -0.5f});
    m.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    return m;
}
}  // namespace

// A point cache writes and reads back its bytes; every defect is refused by name before anything is allocated.
JAGE_TEST(graph_samplers, point_cache_files_read_back_and_refuse_their_defects_by_name) {
    v::PointCache c;
    c.positions = {{0, 1, 2}, {-1, 0.5f, 3}, {4, 4, 4}};
    c.normals = {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}};
    c.colors = {{1, 0, 0, 1}, {0, 1, 0, 0.5f}, {0, 0, 1, 0.25f}};
    std::vector<std::uint8_t> bytes, again;
    std::string error;
    JAGE_CHECK(v::serialize_point_cache(c, bytes, error) && bytes.size() == 16 + 3 * 40);
    v::PointCache back;
    JAGE_CHECK(v::deserialize_point_cache(bytes, back, error) && back.positions.size() == 3 && back.colors[2].a == 0.25f && back.normals[1].x == 1.0f);
    JAGE_CHECK(v::serialize_point_cache(back, again, error) && again == bytes);
    const auto refused = [&](std::vector<std::uint8_t> b, const char* says) {
        v::PointCache out;
        std::string why;
        const bool no = !v::deserialize_point_cache(b, out, why) && why.find(says) != std::string::npos && out.positions.empty();
        if (!no) std::printf("    expected '%s', got '%s'\n", says, why.c_str());
        return no;
    };
    std::vector<std::uint8_t> b = bytes;
    b[0] = 'X';
    JAGE_CHECK(refused(b, "not a JAGEPCH1 file"));
    b = bytes;
    b[12] = 4;
    JAGE_CHECK(refused(b, "flags 4"));
    b = bytes;
    b.pop_back();
    JAGE_CHECK(refused(b, "bytes where the header names"));
    b = bytes;
    const W huge = 0xFFFFFFFFu;
    std::memcpy(&b[8], &huge, 4);
    JAGE_CHECK(refused(b, "points, not 1 to"));
    b = bytes;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(&b[16], &nan, 4);
    JAGE_CHECK(refused(b, "not a finite number"));
    v::PointCache none;
    JAGE_CHECK(!v::serialize_point_cache(none, again, error) && again.empty());
    // as a sample set: its points are vertices without triangles
    const v::ShapeMesh m = v::point_cache_mesh(c);
    JAGE_CHECK(m.positions.size() == 3 && m.indices.empty() && m.colors.size() == 3);
}

// A point cache baked from a cube lies on its faces; a signed distance field baked from it measures the box, negative inside.
JAGE_TEST(graph_samplers, the_bakes_put_points_on_the_surface_and_measure_the_distance_to_it) {
    if (!jage::jobs::started()) jage::jobs::start();
    const v::ShapeMesh cube = cube_mesh();
    const v::PointCache c = v::bake_point_cache(cube, 500, 3);
    bool on = c.positions.size() == 500 && c.normals.size() == 500;
    for (const sc::Vec3& p : c.positions) on = on && std::abs(std::max({std::abs(p.x), std::abs(p.y), std::abs(p.z)}) - 0.5f) < 1e-5f;
    JAGE_CHECK(on);
    const v::PointCache same = v::bake_point_cache(cube, 500, 3);
    JAGE_CHECK(std::memcmp(same.positions.data(), c.positions.data(), 500 * sizeof(sc::Vec3)) == 0);
    jage::assets::TextureFile tf;
    v::SdfBox box;
    std::string error;
    JAGE_CHECK(v::bake_sdf(cube, 16, 0.25f, tf, box, error));
    JAGE_CHECK(tf.kind == jage::assets::TextureFile::Kind::Texture3D && tf.width == 16 && tf.height == 16 && tf.depth == 16 && std::abs(box.size.x - 1.5f) < 1e-5f);
    float worst = 0;
    for (std::uint32_t z = 0; z < 16; ++z)
        for (std::uint32_t y = 0; y < 16; ++y)
            for (std::uint32_t x = 0; x < 16; ++x) {
                const float p[3] = {((static_cast<float>(x) + 0.5f) / 16 - 0.5f) * 1.5f, ((static_cast<float>(y) + 0.5f) / 16 - 0.5f) * 1.5f, ((static_cast<float>(z) + 0.5f) / 16 - 0.5f) * 1.5f};
                float out = 0, in = -1e9f;
                for (int k = 0; k < 3; ++k) { const float d = std::abs(p[k]) - 0.5f; out += d > 0 ? d * d : 0; in = std::max(in, d); }
                const float exact = in > 0 ? std::sqrt(out) : in;
                const std::size_t at = ((static_cast<std::size_t>(z) * 16 + y) * 16 + x) * 4;
                worst = std::max(worst, std::abs(v::decode_sdf_texel(tf.rgba8[at], tf.rgba8[at + 1]) * 1.5f - exact));
            }
    std::printf("    the baked field is within %g m of the box's distance\n", static_cast<double>(worst));
    JAGE_CHECK(worst < 1e-3f);
    JAGE_CHECK(!v::bake_sdf(v::ShapeMesh{}, 16, 0, tf, box, error) && error.find("no triangles") != std::string::npos);
    jage::jobs::stop();
}

// On the device: particles placed on a signed distance field sit on its surface, its sample measures their distance, a collision keeps
// falling ones out of it; a 3D texture, a cube map, a vector field, the last frame's depth and colour reach the particles.
JAGE_TEST(graph_samplers, the_gpu_form_samples_fields_textures_depth_and_colour) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-samplers", true, "the VFX graph's samplers");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    // the textures: the sphere's field, a 2x2x2 volume whose texel x+ is red, a cube whose +X face is green
    const std::vector<std::uint8_t> sdf = sphere_sdf(24);
    JAGE_CHECK(rn.textures().add_volume("samplers/sdf", 24, 24, 24, sdf, false) != 0);
    std::vector<std::uint8_t> texels(2 * 2 * 2 * 4, 0);
    for (std::size_t t = 0; t < 8; ++t) { texels[t * 4] = (t & 1) ? 255 : 0; texels[t * 4 + 1] = 128; texels[t * 4 + 2] = 128; texels[t * 4 + 3] = 255; }
    JAGE_CHECK(rn.textures().add_volume("samplers/volume", 2, 2, 2, texels, false) != 0);
    std::array<jage::assets::Image, 6> faces;
    for (std::uint32_t f = 0; f < 6; ++f) {
        faces[f].width = faces[f].height = 1;
        faces[f].format = jage::assets::PixelFormat::RGBA8;
        faces[f].srgb = false;
        faces[f].pixels = {0, static_cast<std::uint8_t>(f == 0 ? 255 : 0), 0, 255};
    }
    JAGE_CHECK(rn.textures().add_cube("samplers/cube", faces) != 0);
    const auto id = [](const char* hex) { return std::strtoull(hex, nullptr, 16); };
    rn.bind_asset_texture(id(tg::kSampleSdf), "samplers/sdf");
    rn.bind_asset_texture(id(tg::kSampleVolume), "samplers/volume");
    rn.bind_asset_texture(id(tg::kSampleCube), "samplers/cube");
    const std::map<std::string, W> handles = {{tg::kSampleSdf, rn.asset_texture_index(id(tg::kSampleSdf))}, {tg::kSampleVolume, rn.asset_texture_index(id(tg::kSampleVolume))},
                                              {tg::kSampleCube, rn.asset_texture_index(id(tg::kSampleCube))}};
    for (const auto& [name, h] : handles) JAGE_CHECK(h != 0);
    const auto field = [](tg::Builder& b, const std::string& node) { b.input(node, "sdf", std::string(R"({"asset": ")") + tg::kSampleSdf + "\"}"); b.input(node, "field", R"({"value": [0, 0, 0, 0, 0, 0, 2, 2, 2]})"); };
    const auto run = [&](const g::Graph& graph, int frames, v::GraphProbeResult& r, g::GpuProgram& gp, const std::function<void(v::GraphProbeFrame&)>& edit = {}) {
        const g::Program p = compiled(graph);
        gp = generated(graph, p);
        std::vector<v::GraphProbeFrame> fs = probe_frames(p, 32, frames, handles);
        for (v::GraphProbeFrame& f : fs) f.sampler = rn.textures().clamp_sampler();
        if (edit) for (v::GraphProbeFrame& f : fs) edit(f);
        const bool ok = v::run_graph_probe(*dev, gp, fs, r, error);
        if (!ok) std::printf("    %s: %s\n", graph.name.c_str(), error.c_str());
        return ok;
    };
    if (!v::gpu_simulates(rn)) { std::printf("    the device has no GPU form\n"); jage::jobs::stop(); return; }
    // placed on the surface: every particle 0.5 m from the centre; its size the sample's distance at (1, 0, 0), 0.5 m
    {
        tg::Builder b("g_sdf_place", R"({"capacity": 32, "space": "world"})");
        b.lifetime(R"({"value": [1]})");
        field(b, b.block(b.init, "PositionSdf", R"({"placement": "surface"})"));
        const std::string sample = b.node("SampleSdf");
        field(b, sample);
        b.input(sample, "position", R"({"value": [0.75, 0, 0]})");
        b.wire(sample, "distance", b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value");
        v::GraphProbeResult r;
        g::GpuProgram gp;
        JAGE_CHECK(run(b.g, 1, r, gp));
        float worst = 0, size = 0;
        for (std::uint32_t i = 0; i < 32; ++i) { worst = std::max(worst, std::abs(length3(record(gp, r.records, i)) - 0.5f)); size = record(gp, r.records, i)[4]; }
        std::printf("    placed on the field: %g m off the sphere at worst, the sample at (0.75, 0, 0) %g m\n", static_cast<double>(worst), static_cast<double>(size));
        JAGE_CHECK(worst < 0.02f && std::abs(size - 0.25f) < 0.01f);
    }
    // falling onto it from above: none goes inside
    {
        tg::Builder b("g_sdf_collide", R"({"capacity": 32, "space": "world"})");
        b.lifetime(R"({"value": [3]})");
        const std::string at = b.block(b.init, "PositionBox", R"({"placement": "volume"})");
        b.input(at, "box", R"({"value": [0, 1.5, 0, 0.4, 0.2, 0.4]})");
        const std::string down = b.block(b.init, "SetAttribute", R"({"attribute": "velocity"})");
        b.input(down, "value", R"({"value": [0, -3, 0]})");
        field(b, b.block(b.update, "CollideSdf"));
        v::GraphProbeResult r;
        g::GpuProgram gp;
        JAGE_CHECK(run(b.g, 60, r, gp));
        float nearest = 10;
        for (std::uint32_t i = 0; i < 32; ++i) if (alive(gp, r.state, i)) nearest = std::min(nearest, length3(record(gp, r.records, i)));
        std::printf("    after 60 frames of falling onto the field the nearest particle is %g m from its centre\n", static_cast<double>(nearest));
        JAGE_CHECK(nearest > 0.45f && nearest < 1.0f);
    }
    // a 3D texture's texel at x+ (red), a cube's +X face (green), a vector field that pushes along +x, the scene's colour and depth
    {
        tg::Builder b("g_textures", R"({"capacity": 32, "space": "world"})");
        b.lifetime(R"({"value": [1]})");
        const std::string vol = b.node("SampleTexture3D"), cube = b.node("SampleCubemap"), scene = b.node("SampleSceneColor"), depth = b.node("SampleSceneDepth");
        b.input(vol, "texture", std::string(R"({"asset": ")") + tg::kSampleVolume + "\"}");
        b.input(vol, "uvw", R"({"value": [0.75, 0.25, 0.25]})");
        b.input(cube, "cubemap", std::string(R"({"asset": ")") + tg::kSampleCube + "\"}");
        b.input(cube, "direction", R"({"value": [1, 0, 0]})");
        b.input(scene, "uv", R"({"value": [0.9, 0.5]})");
        b.input(depth, "uv", R"({"value": [0.1, 0.5]})");
        b.wire(vol, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
        b.wire(cube, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "add"})"), "value");
        b.wire(scene, "color", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "add"})"), "value");
        b.wire(depth, "depth", b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value");
        b.input(b.block(b.init, "SetAttribute", R"({"attribute": "position"})"), "value", R"({"value": [0.25, 0, 0]})");
        const std::string vf = b.block(b.update, "VectorFieldForce", R"({"encoding": "unsigned_normalized", "mode": "absolute"})");
        b.input(vf, "field_texture", std::string(R"({"asset": ")") + tg::kSampleVolume + "\"}");
        b.input(vf, "field", R"({"value": [0, 0, 0, 0, 0, 0, 1, 1, 1]})");
        b.input(vf, "drag", R"({"value": [0]})");
        // an orthographic camera at the origin looking down -z: depth 5 on the left half, 50 on the right; the colour blue on the right
        const auto scene_frame = [](v::GraphProbeFrame& f) {
            f.depth = {5, 5, 50, 50};
            f.depth_width = 4; f.depth_height = 1; f.depth_row = 4;
            f.depth_view_projection.m[0] = 0.1f; f.depth_view_projection.m[5] = 0.1f; f.depth_view_projection.m[10] = 0;
            f.depth_orthographic = true;
            f.depth_ortho_half = 10;
            const std::uint16_t one = 0x3C00, zero = 0;
            const W rg = zero | (static_cast<W>(zero) << 16), ba = one | (static_cast<W>(one) << 16);
            f.color = {0, 0, 0, 0, rg, ba, rg, ba};
            f.color_width = 4; f.color_height = 1; f.color_row = 8; f.color_half = true;
        };
        v::GraphProbeResult r;
        g::GpuProgram gp;
        JAGE_CHECK(run(b.g, 30, r, gp, scene_frame));
        JAGE_CHECK(gp.depth && gp.color);
        const float* rec = record(gp, r.records, 0);
        const W packed = std::bit_cast<W>(rec[7]);
        const int red = static_cast<int>(packed & 255u), green = static_cast<int>((packed >> 8) & 255u), blue = static_cast<int>((packed >> 16) & 255u);
        std::printf("    colour %d %d %d (red the volume, green the cube, blue the scene), size %g (the depth), velocity %g %g %g\n", red, green, blue, static_cast<double>(rec[4]),
                    static_cast<double>(rec[8]), static_cast<double>(rec[9]), static_cast<double>(rec[10]));
        JAGE_CHECK(red >= 250 && green >= 250 && blue >= 250 && std::abs(rec[4] - 5.0f) < 1e-3f);
        JAGE_CHECK(rec[8] > 0.4f && std::abs(rec[9]) < 0.05f && std::abs(rec[10]) < 0.05f);
    }
    // placed on the last frame's depth, half a metre towards the camera: z at -4.5 on the left half
    {
        tg::Builder b("g_depth_place", R"({"capacity": 32, "space": "world"})");
        b.lifetime(R"({"value": [1]})");
        const std::string at = b.block(b.init, "PositionDepth", R"({"mode": "custom", "cull": "far_plane"})");
        b.input(at, "uv", R"({"value": [0.1, 0.5]})");
        b.input(at, "depth_offset", R"({"value": [0.5]})");
        v::GraphProbeResult r;
        g::GpuProgram gp;
        JAGE_CHECK(run(b.g, 1, r, gp, [](v::GraphProbeFrame& f) {
            f.depth = {5, 5, 50, 50};
            f.depth_width = 4; f.depth_height = 1; f.depth_row = 4;
            f.depth_orthographic = true;
            f.depth_ortho_half = 10;
            f.depth_far = 50;
        }));
        const float* rec = record(gp, r.records, 0);
        std::printf("    placed on the depth at %g %g %g\n", static_cast<double>(rec[0]), static_cast<double>(rec[1]), static_cast<double>(rec[2]));
        JAGE_CHECK(alive(gp, r.state, 0) && std::abs(rec[2] + 4.5f) < 1e-3f && std::abs(rec[0] + 8.0f) < 1e-3f);
    }
    jage::jobs::stop();
}

// A skinned mesh sampler takes the pose of the entity that draws the mesh skinned: a bone moved 2 m moves the particles with it, and
// without a skinned holder it samples the mesh at rest.
JAGE_TEST(graph_samplers, a_skinned_mesh_sampler_follows_the_bones_of_its_holder) {
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    jage::renderer::link_renderer_components();
    const std::uint64_t mesh_id = 0x00000000000d0001ull;
    v::ShapeMesh m = cube_mesh();
    m.joints.assign(m.positions.size() * 4, 0);
    m.weights.assign(m.positions.size() * 4, 0.0f);
    for (std::size_t k = 0; k < m.positions.size(); ++k) m.weights[k * 4] = 1.0f;
    m.inverse_bind = {jage::scene::Mat4{}};
    v::bind_shape_mesh(mesh_id, m);
    tg::Builder b("g_skinned", R"({"capacity": 64})");
    b.lifetime(R"({"value": [5]})");
    b.input(b.block(b.init, "PositionSkinnedMesh", R"({"placement": "vertex"})"), "mesh", R"({"asset": "00000000000d0001"})");
    b.input(b.burst, "count", R"({"value": [16]})");
    const std::uint64_t graph_id = 0x00000000000d0002ull;
    JAGE_CHECK(v::bind_graph(graph_id, b.g)->ok);
    const auto positions = [&](bool skinned, float bone_x, std::vector<float>& xs) {
        jage::ecs::World w;
        const jage::ecs::Entity fx = w.create<jage::scene::Transform, v::ParticleGraph>();
        v::ParticleGraph& pg = *w.get<v::ParticleGraph>(fx);
        pg.asset.id = graph_id;
        pg.auto_random_seed = false;
        if (skinned) {
            const jage::ecs::Entity body = w.create<jage::scene::Transform, jage::renderer::MeshRenderer, jage::renderer::SkinnedMesh>();
            const jage::ecs::Entity bone = w.create<jage::scene::Transform>();
            w.get<jage::scene::Transform>(bone)->position = {bone_x, 0, 0};
            w.get<jage::renderer::MeshRenderer>(body)->mesh.id = mesh_id;
            w.get<jage::renderer::SkinnedMesh>(body)->bones.push_back(sc::EntityRef{bone.id()});
            JAGE_CHECK(jage::ecs::set_parent(w, body, fx));
        }
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem t;
        for (int f = 0; f < 2; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); }
        for (const v::GraphCpuDraw& d : v::graph_cpu_draws(sys))
            for (const v::ExpandRecord& rec : d.records->records) xs.push_back(rec.a[0]);
        v::release_system(w);
    };
    std::vector<float> rest, moved, alone;
    positions(true, 0, rest);
    positions(true, 2, moved);
    positions(false, 2, alone);
    const auto range = [](const std::vector<float>& xs) { return std::make_pair(*std::min_element(xs.begin(), xs.end()), *std::max_element(xs.begin(), xs.end())); };
    JAGE_CHECK(rest.size() == 16 && moved.size() == 16 && alone.size() == 16);
    if (rest.size() != 16 || moved.size() != 16 || alone.size() != 16) { jage::jobs::stop(); return; }
    const auto [r0, r1] = range(rest);
    const auto [m0, m1] = range(moved);
    const auto [a0, a1] = range(alone);
    std::printf("    x of the particles: rest %g to %g, bone at 2 m %g to %g, no holder %g to %g\n", static_cast<double>(r0), static_cast<double>(r1), static_cast<double>(m0), static_cast<double>(m1),
                static_cast<double>(a0), static_cast<double>(a1));
    JAGE_CHECK(r0 >= -0.5f - 1e-4f && r1 <= 0.5f + 1e-4f && m0 >= 1.5f - 1e-4f && m1 <= 2.5f + 1e-4f && a1 <= 0.5f + 1e-4f);
    JAGE_CHECK(r1 - r0 > 0.9f && m1 - m0 > 0.9f);
    jage::jobs::stop();
}

// A scene's graph binds the point cache it names and the 3D and cube texture files by asset id, for both forms and the renderer.
JAGE_TEST(graph_samplers, a_scene_binds_the_point_caches_and_3d_and_cube_textures_its_graphs_name) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-samplers", false, "the VFX graph's sample assets");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    namespace pf = jage::platform;
    namespace json = jage::core::json;
    const jage::test::TempDir temp("vfx-samplers");
    const std::string& root = temp.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/vfx")));
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"), R"({"format": "jage-project", "version": 1, "name": "Samplers", "documents": [], "settings": {}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [
        {"id": "5a3e000000000001", "path": "vfx/fire.vfxgraph.json", "licence": "proprietary", "settings": {}},
        {"id": "5a3e000000000002", "path": "vfx/house.pointcache", "licence": "proprietary", "settings": {}},
        {"id": "5a3e000000000003", "path": "vfx/smoke.texture", "licence": "proprietary", "settings": {}},
        {"id": "5a3e000000000004", "path": "vfx/sky.texture", "licence": "proprietary", "settings": {}}]})"));
    v::PointCache c;
    c.positions = {{0, 0, 0}, {1, 1, 1}};
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(v::serialize_point_cache(c, bytes, error) && pf::write_file(pf::join(root, "assets/vfx/house.pointcache"), bytes));
    jage::assets::TextureFile vol;
    vol.kind = jage::assets::TextureFile::Kind::Texture3D;
    vol.width = vol.height = vol.depth = 2;
    vol.rgba8.assign(32, 200);
    JAGE_CHECK(jage::assets::serialize_texture_file(vol, bytes, error) && pf::write_file(pf::join(root, "assets/vfx/smoke.texture"), bytes));
    jage::assets::TextureFile cube;
    cube.kind = jage::assets::TextureFile::Kind::Cube;
    cube.width = cube.height = 1;
    cube.rgba8.assign(24, 90);
    JAGE_CHECK(jage::assets::serialize_texture_file(cube, bytes, error) && pf::write_file(pf::join(root, "assets/vfx/sky.texture"), bytes));
    tg::Builder b("fire", R"({"capacity": 32})");
    b.lifetime(R"({"value": [1]})");
    b.input(b.block(b.init, "PositionPointCache"), "point_cache", R"({"asset": "house.pointcache"})");
    const std::string vs = b.node("SampleTexture3D"), cs = b.node("SampleCubemap");
    b.input(vs, "texture", R"({"asset": "smoke.texture"})");
    b.input(cs, "cubemap", R"({"asset": "5a3e000000000004"})");
    b.wire(vs, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
    b.wire(cs, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "add"})"), "value");
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/vfx/fire.vfxgraph.json"), b.g.write()));
    jage::scene::Project project;
    JAGE_CHECK(project.open(root, error));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    jage::scene::Document doc;
    doc.create("burning house", jage::scene::LocalId{}).components["ParticleGraph"] = json::Value(json::Object{{"asset", json::Value("5a3e000000000001")}});
    jage::renderer::Renderer rn(*dev);
    JAGE_CHECK(rn.init(error));
    const bool bound = jage::renderer::bind_project_assets(rn, project, db, doc, error);
    if (!bound) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(bound);
    const std::shared_ptr<const v::ShapeMesh> cache = v::shape_mesh(0x5a3e000000000002ull);
    JAGE_CHECK(cache != nullptr && cache->positions.size() == 2 && cache->indices.empty() && !cache->packed.empty());
    const W volume = rn.asset_texture_index(0x5a3e000000000003ull), sky = rn.asset_texture_index(0x5a3e000000000004ull);
    std::printf("    the point cache has %zu points; the 3D texture reads at index %u, the cube at %u\n", cache != nullptr ? cache->positions.size() : 0, volume, sky);
    JAGE_CHECK(volume != 0 && sky != 0);
    jage::jobs::stop();
}

// Review M1: a 3D, cube, signed distance or vector field sampler without a texture of its kind (handle 0: none given, unbound, another
// kind) reads its default on the device: zero, no field, no force, no hit; the bind names each such node.
JAGE_TEST(graph_samplers, samplers_without_their_texture_read_defaults_and_the_bind_names_them) {
    tg::Builder b("g_missing", R"({"capacity": 8, "space": "world"})");
    b.lifetime(R"({"value": [1]})");
    const std::string vol = b.node("SampleTexture3D"), cube = b.node("SampleCubemap"), sdf = b.node("SampleSdf");
    b.input(vol, "texture", R"({"asset": "fields/missing.texture"})");
    b.wire(vol, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
    b.wire(cube, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "add"})"), "value");
    b.wire(sdf, "distance", b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value");
    b.input(b.block(b.init, "SetAttribute", R"({"attribute": "velocity"})"), "value", R"({"value": [0, -1, 0]})");
    b.block(b.update, "VectorFieldForce", R"({"mode": "absolute"})");
    const std::string collide = b.block(b.update, "CollideSdf", R"({"mode": "inverted"})");
    {
        Warnings w;
        JAGE_CHECK(v::bind_graph(0x00000000000e0001ull, b.g)->ok);
        for (const std::string& n : {vol, cube, sdf, collide}) {
            const bool named = w.any("node " + n + " ");
            if (!named) std::printf("    no warning names %s\n", n.c_str());
            JAGE_CHECK(named);
        }
        JAGE_CHECK(w.any("node " + vol + " ", "'fields/missing.texture' names no asset"));
    }
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-samplers", true, "the VFX graph's samplers without textures");
    if (!dev) return;
    const g::Program p = compiled(b.g);
    const g::GpuProgram gp = generated(b.g, p);
    std::vector<v::GraphProbeFrame> fs = probe_frames(p, 4, 10, {});
    v::GraphProbeResult r;
    std::string error;
    const bool ok = v::run_graph_probe(*dev, gp, fs, r, error);
    if (!ok && error.find("does not run on it") != std::string::npos) return;
    JAGE_CHECK(ok);
    const float* rec = record(gp, r.records, 0);
    const W packed = std::bit_cast<W>(rec[7]);
    std::printf("    colour %u %u %u, size %g, velocity %g %g %g\n", packed & 255u, (packed >> 8) & 255u, (packed >> 16) & 255u, static_cast<double>(rec[4]), static_cast<double>(rec[8]),
                static_cast<double>(rec[9]), static_cast<double>(rec[10]));
    JAGE_CHECK((packed & 0xFFFFFFu) == 0u && rec[4] == 1.0e9f && rec[8] == 0.0f && rec[9] == -1.0f && rec[10] == 0.0f && alive(gp, r.state, 0));
}

// Review M3: a model's meshes are placed by their nodes: a glTF of one triangle under two nodes, the second at (5, 0, 0) scaled by 2.
JAGE_TEST(graph_samplers, the_model_reader_of_the_bakes_places_each_mesh_by_its_node) {
    std::vector<std::uint8_t> buffer(44, 0);
    const float positions[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    const std::uint16_t indices[3] = {0, 1, 2};
    std::memcpy(buffer.data(), positions, sizeof positions);
    std::memcpy(buffer.data() + 36, indices, sizeof indices);
    static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string base64;
    for (std::size_t i = 0; i < buffer.size(); i += 3) {
        const W n = (static_cast<W>(buffer[i]) << 16) | (i + 1 < buffer.size() ? static_cast<W>(buffer[i + 1]) << 8 : 0u) | (i + 2 < buffer.size() ? buffer[i + 2] : 0u);
        base64 += kDigits[(n >> 18) & 63u];
        base64 += kDigits[(n >> 12) & 63u];
        base64 += i + 1 < buffer.size() ? kDigits[(n >> 6) & 63u] : '=';
        base64 += i + 2 < buffer.size() ? kDigits[n & 63u] : '=';
    }
    const std::string gltf = R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1]}],
        "nodes": [{"mesh": 0}, {"mesh": 0, "translation": [5, 0, 0], "scale": [2, 2, 2]}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
        "buffers": [{"byteLength": 44, "uri": "data:application/octet-stream;base64,)" + base64 + R"("}],
        "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 6}],
        "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
                      {"bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR"}]})";
    const jage::test::TempDir temp("vfx-model-nodes");
    const std::string file = jage::platform::join(temp.path(), "two.gltf");
    JAGE_CHECK(jage::platform::write_text(file, gltf));
    v::ShapeMesh m;
    std::string error;
    const bool ok = v::load_model_meshes(file, m, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && m.positions.size() == 6 && m.indices.size() == 6);
    if (!ok || m.positions.size() != 6) return;
    float far = 0;
    for (const sc::Vec3& q : m.positions) far = std::max(far, q.x);
    std::printf("    the second node's triangle reaches x %g\n", static_cast<double>(far));
    JAGE_CHECK(far == 7.0f && m.positions[4].x == 7.0f && m.positions[5].y == 2.0f && m.positions[0].x == 0.0f);
    // the baked points lie on both placed triangles, the larger one four times as often
    const v::PointCache c = v::bake_point_cache(m, 1000, 5);
    std::size_t on_second = 0;
    for (const sc::Vec3& q : c.positions) on_second += q.x >= 5.0f ? 1u : 0u;
    std::printf("    %zu of 1000 baked points on the second triangle\n", on_second);
    JAGE_CHECK(on_second > 720 && on_second < 880);
}

// Review M2: a skinned sampler follows a rig of bone entities that an Animator poses (the presented worlds, which no component holds),
// on the CPU form's records and in the GPU form's sample set.
JAGE_TEST(graph_samplers, a_skinned_sampler_follows_an_animator_posing_bone_entities_on_both_forms) {
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    jage::renderer::link_renderer_components();
    jage::animation::link_animation_components();
    jage::scene::link_builtin_components();
    namespace an = jage::animation;
    // a clip that holds the bone "Bone" at x = 2
    an::ClipSource src;
    src.name = "Move";
    src.duration = 1;
    src.sample_rate = 30;
    src.settings.loop = true;
    an::BoneCurves bone;
    bone.bone = "Bone";
    bone.has_t = true;
    for (const float t : {0.0f, 1.0f}) {
        bone.t[0].keys.push_back(an::CurveKey{t, 2, 0, 0, false});
        bone.t[1].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
        bone.t[2].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
    }
    src.bones.push_back(bone);
    an::register_clip(0x7a15000000000001ull, an::compress(src));
    an::Graph ag;
    ag.name = "move";
    ag.motions.push_back(an::Motion{"Move", "7a15000000000001", an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::Layer layer;
    layer.name = "Base Layer";
    an::State st;
    st.name = "Move";
    st.path = "Base Layer.Move";
    st.motion = 0;
    layer.states.push_back(st);
    an::Machine machine;
    machine.name = machine.path = layer.name;
    machine.states = {0};
    machine.default_state = 0;
    layer.machines.push_back(machine);
    ag.layers.push_back(layer);
    an::register_graph(0x7a15000000000002ull, ag);
    // the mesh: the unit cube on one joint
    const std::uint64_t mesh_id = 0x7a15000000000003ull;
    v::ShapeMesh m = cube_mesh();
    m.joints.assign(m.positions.size() * 4, 0);
    m.weights.assign(m.positions.size() * 4, 0.0f);
    for (std::size_t k = 0; k < m.positions.size(); ++k) m.weights[k * 4] = 1.0f;
    m.inverse_bind = {jage::scene::Mat4{}};
    v::bind_shape_mesh(mesh_id, m);
    tg::Builder b("g_animated", R"({"capacity": 64, "path": "gpu"})");
    b.lifetime(R"({"value": [5]})");
    b.input(b.block(b.init, "PositionSkinnedMesh", R"({"placement": "vertex"})"), "mesh", R"({"asset": "7a15000000000003"})");
    b.input(b.burst, "count", R"({"value": [16]})");
    JAGE_CHECK(v::bind_graph(0x7a15000000000004ull, b.g)->ok);
    const an::NameOf before = an::name_resolver();
    jage::ecs::World w;
    const jage::ecs::Entity root = w.create<jage::scene::Transform, an::Animator>(), bone_e = w.create<jage::scene::Transform>();
    const jage::ecs::Entity body = w.create<jage::scene::Transform, jage::renderer::MeshRenderer, jage::renderer::SkinnedMesh>();
    const jage::ecs::Entity fx = w.create<jage::scene::Transform, v::ParticleGraph>();
    an::set_name_resolver([bone_e, body](const jage::ecs::World&, jage::ecs::Entity e) { return e == bone_e ? std::string("Bone") : e == body ? std::string("Body") : std::string("Other"); });
    w.get<an::Animator>(root)->graph.id = 0x7a15000000000002ull;
    JAGE_CHECK(jage::ecs::set_parent(w, bone_e, root) && jage::ecs::set_parent(w, body, root) && jage::ecs::set_parent(w, fx, root));
    w.get<jage::renderer::MeshRenderer>(body)->mesh.id = mesh_id;
    w.get<jage::renderer::SkinnedMesh>(body)->bones.push_back(sc::EntityRef{bone_e.id()});
    v::ParticleGraph& pg = *w.get<v::ParticleGraph>(fx);
    pg.asset.id = 0x7a15000000000004ull;
    pg.auto_random_seed = false;
    v::System& sys = v::system_for(w);
    jage::scene::TransformSystem t;
    const float dt = 1.0f / 60.0f;
    std::vector<float> cpu_x;
    for (int f = 0; f < 3; ++f) {
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
        (void)t.update(w);
        sys.update(dt, 1);
    }
    const an::Presented shown = an::presented(w);
    const bool presented = shown.worlds != nullptr && shown.worlds->count(bone_e.id()) != 0;
    std::printf("    the bone's presented x %g, its transform's %g\n", presented ? static_cast<double>(shown.worlds->at(bone_e.id()).m[12]) : -1.0,
                static_cast<double>(w.get_read<jage::scene::Transform>(bone_e)->position.x));
    JAGE_CHECK(presented);
    for (const v::GraphCpuDraw& d : v::graph_cpu_draws(sys)) for (const v::ExpandRecord& rec : d.records->records) cpu_x.push_back(rec.a[0]);
    // the GPU form: a second effect beside it once the device simulates, its update's posed set (header row, then three rows a vertex)
    sys.set_gpu(true);
    const jage::ecs::Entity fx2 = w.create<jage::scene::Transform, v::ParticleGraph>();
    JAGE_CHECK(jage::ecs::set_parent(w, fx2, root));
    v::ParticleGraph& pg2 = *w.get<v::ParticleGraph>(fx2);
    pg2.asset.id = 0x7a15000000000004ull;
    pg2.auto_random_seed = false;
    std::vector<float> gpu_x;
    for (int f = 0; f < 2; ++f) { an::tick_world(w, static_cast<double>(dt)); an::present_world(w, 1, dt); (void)t.update(w); sys.update(dt, 1); }
    for (const v::GraphGpuUpdate& u : sys.graph_updates())
        for (const v::GraphSampleSet& set : u.sample_sets)
            if (set.per_frame && set.data != nullptr)
                for (std::size_t vtx = 0; vtx < std::bit_cast<W>((*set.data)[0]) && (1 + vtx * 3) * 4 < set.data->size(); ++vtx) gpu_x.push_back((*set.data)[(1 + vtx * 3) * 4]);
    an::set_name_resolver(before);
    v::release_system(w);
    const auto lo = [](const std::vector<float>& xs) { return xs.empty() ? -9.0f : *std::min_element(xs.begin(), xs.end()); };
    const auto hi = [](const std::vector<float>& xs) { return xs.empty() ? -9.0f : *std::max_element(xs.begin(), xs.end()); };
    std::printf("    CPU form x %g to %g (%zu particles), GPU form's posed vertices x %g to %g (%zu)\n", static_cast<double>(lo(cpu_x)), static_cast<double>(hi(cpu_x)), cpu_x.size(),
                static_cast<double>(lo(gpu_x)), static_cast<double>(hi(gpu_x)), gpu_x.size());
    JAGE_CHECK(cpu_x.size() == 16 && lo(cpu_x) >= 1.5f - 1e-4f && hi(cpu_x) <= 2.5f + 1e-4f);
    JAGE_CHECK(gpu_x.size() == 8 && lo(gpu_x) >= 1.5f - 1e-4f && hi(gpu_x) <= 2.5f + 1e-4f);
    jage::jobs::stop();
}

// Through the renderer a GPU form system places on a mesh and a skinned mesh (a mesh bound again between frames), samples
// the scene's colour, reads a 2D texture on its 3D port as none (told once); once the effect left the colour copy stops and its buffer goes.
JAGE_TEST(graph_samplers, the_renderer_feeds_sample_sets_and_the_scene_colour_and_drops_the_copy_when_unasked) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-samplers", true, "the renderer's VFX graph samplers");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    if (!v::gpu_simulates(rn)) { std::printf("    the device has no GPU form\n"); v::detach_renderer(rn); jage::jobs::stop(); return; }
    const std::uint64_t plane = 0x7a16000000000001ull, skinned = 0x7a16000000000002ull, flat = 0x7a16000000000003ull;
    v::ShapeMesh quad;
    quad.positions = {{-0.5f, 0, -0.5f}, {0.5f, 0, -0.5f}, {-0.5f, 0, 0.5f}, {0.5f, 0, 0.5f}};
    quad.indices = {0, 2, 1, 1, 2, 3};
    v::bind_shape_mesh(plane, quad);
    v::ShapeMesh cube = cube_mesh();
    cube.joints.assign(cube.positions.size() * 4, 0);
    cube.weights.assign(cube.positions.size() * 4, 0.0f);
    for (std::size_t k = 0; k < cube.positions.size(); ++k) cube.weights[k * 4] = 1.0f;
    cube.inverse_bind = {jage::scene::Mat4{}};
    v::bind_shape_mesh(skinned, cube);
    const std::uint64_t tex = rn.create_texture("samplers-flat", 4, 4);
    JAGE_CHECK(rn.apply_texture(tex));
    rn.bind_asset_texture(flat, jage::renderer::Renderer::texture_reference(tex));
    tg::Builder b("g_renderer_samplers", R"({"capacity": 256, "path": "gpu"})");
    b.lifetime(R"({"value": [0.5]})");
    const std::string rate = b.block(b.spawn, "ConstantRate");
    b.input(rate, "rate", R"({"value": [200]})");
    b.input(b.block(b.init, "PositionMesh", R"({"placement": "surface"})"), "mesh", R"({"asset": "7a16000000000001"})");
    b.input(b.block(b.init, "PositionSkinnedMesh", R"({"placement": "vertex", "composition": "add"})"), "mesh", R"({"asset": "7a16000000000002"})");
    b.input(b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value", R"({"value": [0.4]})");
    std::string prop, node;
    JAGE_CHECK(g::add_property(b.g, "texture3d", "Field", prop, error) && g::set_property(b.g, prop, "value", tg::json(R"({"asset": "7a16000000000003"})"), error));
    JAGE_CHECK(g::add_node(b.g, "Property", 0, 0, tg::json("{\"property\": \"" + prop + "\"}"), node, error));
    const std::string vol = b.node("SampleTexture3D"), scene = b.node("SampleSceneColor");
    b.wire(node, "value", vol, "texture");
    b.wire(vol, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
    b.wire(scene, "color", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "add"})"), "value");
    const std::uint64_t graph_id = 0x7a16000000000004ull;
    JAGE_CHECK(v::bind_graph(graph_id, b.g)->ok);
    Warnings warnings;
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    const jage::ecs::Entity fx = w.create<jage::scene::Transform, v::ParticleGraph>();
    w.get<jage::scene::Transform>(fx)->position = {0, 1, 0.5f};
    w.get<v::ParticleGraph>(fx)->asset.id = graph_id;
    const jage::ecs::Entity body = w.create<jage::scene::Transform, jage::renderer::MeshRenderer, jage::renderer::SkinnedMesh>(), bone = w.create<jage::scene::Transform>();
    w.get<jage::renderer::MeshRenderer>(body)->mesh.id = skinned;
    w.get<jage::renderer::SkinnedMesh>(body)->bones.push_back(sc::EntityRef{bone.id()});
    JAGE_CHECK(jage::ecs::set_parent(w, body, fx));
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    jage::scene::TransformSystem t;
    std::vector<std::uint8_t> img, none;
    JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), none, error));
    std::uint64_t colour_bytes = 0;
    for (int f = 0; f < 24; ++f) {
        if (f == 12) { quad.positions[0].y = 0.25f; v::bind_shape_mesh(plane, quad); }
        w.get<jage::scene::Transform>(bone)->position.x = 0.02f * static_cast<float>(f);
        (void)t.update(w);
        sys.update(1.0f / 60.0f, 1);
        JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
        colour_bytes = std::max(colour_bytes, v::particle_arena_bytes(rn).color_history);
    }
    std::size_t changed = 0;
    for (std::size_t i = 0; i + 3 < img.size() && i + 3 < none.size(); i += 4) changed += std::abs(static_cast<int>(img[i]) - static_cast<int>(none[i])) > 24 ? 1u : 0u;
    const bool on_gpu = w.get_read<v::ParticleGraphState>(fx)->systems[0].on_gpu;
    std::printf("    on the GPU form %d, %zu pixels changed, colour history %llu bytes\n", on_gpu ? 1 : 0, changed, static_cast<unsigned long long>(colour_bytes));
    JAGE_CHECK(on_gpu && changed > 50 && colour_bytes > 0);
    JAGE_CHECK(warnings.any("7a16000000000003", "is not the 3D texture its sampler reads"));
    // the effect gone: no program asks for the scene's colour, the copy stops and its buffer goes after 8 frames
    w.destroy(fx);
    for (int f = 0; f < 12; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error)); }
    std::printf("    colour history after the effect left: %llu bytes\n", static_cast<unsigned long long>(v::particle_arena_bytes(rn).color_history));
    JAGE_CHECK(v::particle_arena_bytes(rn).color_history == 0);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: Sample Scene Colour gave a particle the copy with the camera's exposure on it, and the output exposed it once more.
// A particle over a grey field that shows the colour it samples there has the field's brightness, also while the exposure moves
JAGE_TEST(graph_samplers, a_particle_that_shows_the_scene_colour_has_its_brightness_at_every_exposure) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-scene-colour", true, "the VFX graph's scene colour under an exposure");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    if (!v::gpu_simulates(rn)) { std::printf("    the device has no GPU form\n"); v::detach_renderer(rn); jage::jobs::stop(); return; }
    tg::Builder b("g_scene_colour", R"({"capacity": 4, "path": "gpu"})");
    b.lifetime(R"({"value": [100]})");
    b.input(b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value", R"({"value": [1.5]})");
    const std::string scene = b.node("SampleSceneColor");
    b.input(scene, "uv", R"({"value": [0.05, 0.05]})");
    b.wire(scene, "color", b.block(b.update, "SetAttribute", R"({"attribute": "color"})"), "value");
    JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "blend", tg::json(R"("opaque")"), error));
    const std::uint64_t graph_id = 0x7a16000000000005ull;
    JAGE_CHECK(v::bind_graph(graph_id, b.g)->ok);
    jage::ecs::World w;
    const jage::ecs::Entity eye = w.create<jage::scene::Transform, jage::renderer::Camera>(), fx = w.create<jage::scene::Transform, v::ParticleGraph>();
    w.get<jage::scene::Transform>(eye)->position = {0, 0, 3};
    w.get<v::ParticleGraph>(fx)->asset.id = graph_id;
    jage::renderer::Camera& cam = *w.get<jage::renderer::Camera>(eye);
    cam.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
    cam.exposure_mode = jage::renderer::ExposureMode::Fixed;
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    jage::renderer::RenderSettings settings;
    settings.width = settings.height = 96;
    settings.msaa = 1;
    settings.post = false;
    jage::scene::TransformSystem t;
    // the particle's middle over the field's corner
    const auto frame = [&](float ev) {
        cam.ev100 = ev;
        (void)t.update(w);
        sys.update(1.0f / 60.0f, 1);
        std::vector<float> out;
        JAGE_CHECK(rn.render_to_float(w, settings, out, error) && out.size() >= 96u * 96u * 4u);
        const float field = out[(4 * 96 + 91) * 4 + 1], middle = out[(48 * 96 + 48) * 4 + 1];
        return std::make_pair(middle / field, field);
    };
    const auto grey = [&](float ev) { const float c = 0.3f * std::exp2(ev - 15.0f); cam.clear_color = {c, c, c, 1}; };
    for (const float ev : {15.0f, 12.0f, 6.0f, 0.0f}) {
        grey(ev);
        std::pair<float, float> seen;
        for (int f = 0; f < 6; ++f) seen = frame(ev);
        std::printf("    EV100 %g: the field %.4f, the particle %.4f of it\n", static_cast<double>(ev), static_cast<double>(seen.second), static_cast<double>(seen.first));
        JAGE_CHECK(std::fabs(seen.second - 0.3f) < 0.01f && std::fabs(seen.first - 1.0f) < 0.02f);
    }
    // a constant field while the exposure climbs a quarter of a stop a frame, then jumps two stops back
    grey(9);
    float low = 10, high = 0;
    for (int f = 0; f < 4; ++f) (void)frame(10);
    for (int f = 0; f <= 9; ++f) {
        const float seen = frame(f < 9 ? 10.0f - 0.25f * static_cast<float>(f) : 10.0f).first;
        low = std::min(low, seen); high = std::max(high, seen);
    }
    std::printf("    while the exposure moves the particle is between %.4f and %.4f of the field\n", static_cast<double>(low), static_cast<double>(high));
    JAGE_CHECK(rn.stats().draws > 0 && low > 0.97f && high < 1.03f);
    w.destroy(fx);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// The meshes and point caches a scene's graphs name go once no effect names them: bound and never played, and a scene loaded,
// played and unloaded twice, each leaves the registry as empty as before.
JAGE_TEST(graph_samplers, a_scene_loaded_and_unloaded_twice_leaves_no_sample_mesh_bound) {
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    jage::scene::link_builtin_components();
    namespace pf = jage::platform;
    namespace json = jage::core::json;
    const jage::test::TempDir temp("vfx-sample-release");
    const std::string& root = temp.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/vfx")));
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"), R"({"format": "jage-project", "version": 1, "name": "Release", "documents": [], "settings": {}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [
        {"id": "5a3f000000000001", "path": "vfx/burn.vfxgraph.json", "licence": "proprietary", "settings": {}},
        {"id": "5a3f000000000002", "path": "vfx/wall.pointcache", "licence": "proprietary", "settings": {}},
        {"id": "5a3f000000000003", "path": "vfx/roof.pointcache", "licence": "proprietary", "settings": {}}]})"));
    std::string error;
    for (const char* name : {"wall", "roof"}) {
        v::PointCache c;
        c.positions = {{0, 0, 0}, {1, 1, 1}, {2, 0, 1}};
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(v::serialize_point_cache(c, bytes, error) && pf::write_file(pf::join(root, std::string("assets/vfx/") + name + ".pointcache"), bytes));
    }
    // a literal point cache and one through a property's default
    tg::Builder b("burn", R"({"capacity": 64})");
    b.lifetime(R"({"value": [1]})");
    b.input(b.block(b.init, "PositionPointCache"), "point_cache", R"({"asset": "wall.pointcache"})");
    std::string prop, node;
    JAGE_CHECK(g::add_property(b.g, "point_cache", "Roof", prop, error) && g::set_property(b.g, prop, "value", tg::json(R"({"asset": "roof.pointcache"})"), error));
    JAGE_CHECK(g::add_node(b.g, "Property", 0, 0, tg::json("{\"property\": \"" + prop + "\"}"), node, error));
    const std::string sample = b.node("SamplePointCache");
    b.wire(node, "value", sample, "point_cache");
    b.wire(sample, "color", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/vfx/burn.vfxgraph.json"), b.g.write()));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    jage::scene::Document doc;
    doc.create("house", jage::scene::LocalId{}).components["ParticleGraph"] = json::Value(json::Object{{"asset", json::Value("5a3f000000000001")}});
    const std::uint64_t wall = 0x5a3f000000000002ull, roof = 0x5a3f000000000003ull;
    // an empty registry of sampled bindings: what earlier tests bound and no effect holds goes after two sweeps
    (void)v::release_unused_sample_meshes();
    (void)v::release_unused_sample_meshes();
    const std::size_t before = v::sample_mesh_count();
    JAGE_CHECK(before == 0);
    // bound and never played: no effect holds them, and two updates later they are gone
    {
        std::vector<jage::renderer::SinkDocument> bind_too;
        JAGE_CHECK(v::bind_document_assets(db, doc, bind_too, error) && v::sample_mesh_count() == 2);
        jage::ecs::World w;
        v::System& sys = v::system_for(w);
        for (int f = 0; f < 2; ++f) sys.update(1.0f / 60.0f, 1);
        std::printf("    bound and never played: %zu sample meshes after two updates\n", v::sample_mesh_count());
        JAGE_CHECK(v::shape_mesh(wall) == nullptr && v::shape_mesh(roof) == nullptr && v::sample_mesh_count() == 0);
        v::release_system(w);
    }
    for (int round = 0; round < 2; ++round) {
        std::vector<jage::renderer::SinkDocument> bind_too;
        const bool bound = v::bind_document_assets(db, doc, bind_too, error);
        if (!bound) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(bound && v::shape_mesh(wall) != nullptr && v::shape_mesh(roof) != nullptr && v::sample_mesh_count() == before + 2);
        jage::ecs::World w;
        const jage::ecs::Entity fx = w.create<jage::scene::Transform, v::ParticleGraph>();
        w.get<v::ParticleGraph>(fx)->asset.id = 0x5a3f000000000001ull;
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem t;
        for (int f = 0; f < 3; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); }
        const bool sampled = v::graph_alive(w, fx) > 0 && v::shape_mesh(wall) != nullptr && v::shape_mesh(roof) != nullptr;
        w.destroy(fx);
        for (int f = 0; f < 2; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); }
        std::printf("    round %d: sampled %d, %zu sample meshes after the effect left (%zu before the scene)\n", round, sampled ? 1 : 0, v::sample_mesh_count(), before);
        JAGE_CHECK(sampled && v::shape_mesh(wall) == nullptr && v::shape_mesh(roof) == nullptr && v::sample_mesh_count() == before);
        v::release_system(w);
    }
    jage::jobs::stop();
}
