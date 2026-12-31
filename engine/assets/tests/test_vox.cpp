#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "server_fixture.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/vox.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace js = jage::core::json;

namespace {

using Bytes = std::vector<std::uint8_t>;
using Voxels = std::vector<std::array<std::uint8_t, 4>>;

std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
Bytes fixture(const char* name) { Bytes b; (void)p::read_file(p::join(fixtures(), std::string("vox/") + name), b); return b; }

void put32(Bytes& b, std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
Bytes chunk(const char* id, const Bytes& content, const Bytes& children = {}) {
    Bytes b(id, id + 4);
    put32(b, static_cast<std::uint32_t>(content.size()));
    put32(b, static_cast<std::uint32_t>(children.size()));
    b.insert(b.end(), content.begin(), content.end());
    b.insert(b.end(), children.begin(), children.end());
    return b;
}
Bytes size_chunk(std::uint32_t x, std::uint32_t y, std::uint32_t z) { Bytes c; put32(c, x); put32(c, y); put32(c, z); return chunk("SIZE", c); }
Bytes xyzi_chunk(const Voxels& v) { Bytes c; put32(c, static_cast<std::uint32_t>(v.size())); for (const auto& e : v) c.insert(c.end(), e.begin(), e.end()); return chunk("XYZI", c); }
Bytes model_chunks(std::uint32_t x, std::uint32_t y, std::uint32_t z, const Voxels& v) { Bytes b = size_chunk(x, y, z), c = xyzi_chunk(v); b.insert(b.end(), c.begin(), c.end()); return b; }
Bytes vox_file(const Bytes& children, std::uint32_t version = 150) {
    Bytes b{'V', 'O', 'X', ' '};
    put32(b, version);
    const Bytes main = chunk("MAIN", {}, children);
    b.insert(b.end(), main.begin(), main.end());
    return b;
}
void put_string(Bytes& b, const std::string& s) { put32(b, static_cast<std::uint32_t>(s.size())); b.insert(b.end(), s.begin(), s.end()); }
void put_dict(Bytes& b, const std::vector<std::pair<std::string, std::string>>& d) { put32(b, static_cast<std::uint32_t>(d.size())); for (const auto& [k, v] : d) { put_string(b, k); put_string(b, v); } }
Bytes transform_node(std::int32_t id, std::int32_t child, const std::vector<std::pair<std::string, std::string>>& attrs, const std::vector<std::pair<std::string, std::string>>& frame, std::int32_t layer = 0) {
    Bytes c;
    put32(c, static_cast<std::uint32_t>(id));
    put_dict(c, attrs);
    put32(c, static_cast<std::uint32_t>(child));
    put32(c, 0xFFFFFFFFu);
    put32(c, static_cast<std::uint32_t>(layer));
    put32(c, 1);
    put_dict(c, frame);
    return chunk("nTRN", c);
}
Bytes group_node(std::int32_t id, const std::vector<std::int32_t>& children) {
    Bytes c;
    put32(c, static_cast<std::uint32_t>(id));
    put_dict(c, {});
    put32(c, static_cast<std::uint32_t>(children.size()));
    for (const std::int32_t k : children) put32(c, static_cast<std::uint32_t>(k));
    return chunk("nGRP", c);
}
Bytes shape_node(std::int32_t id, std::int32_t model) {
    Bytes c;
    put32(c, static_cast<std::uint32_t>(id));
    put_dict(c, {});
    put32(c, 1);
    put32(c, static_cast<std::uint32_t>(model));
    put_dict(c, {});
    return chunk("nSHP", c);
}
Bytes cat(std::initializer_list<Bytes> parts) { Bytes b; for (const Bytes& x : parts) b.insert(b.end(), x.begin(), x.end()); return b; }

bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
bool near(float x, float y, float eps = 1e-5f) { return std::fabs(x - y) <= eps; }

bool load(const Bytes& b, a::VoxFile& f, std::string& error) { error.clear(); return a::load_vox(b, f, error); }
bool refuses(const Bytes& b, const char* reason) {
    a::VoxFile f;
    std::string error;
    const bool refused = !load(b, f, error) && contains(error, reason);
    if (!refused) std::printf("expected an error with \"%s\", got \"%s\"\n", reason, error.c_str());
    return refused;
}

a::VoxGrid grid_of(std::uint32_t x, std::uint32_t y, std::uint32_t z, const Voxels& v) {
    a::VoxModel m;
    m.size[0] = x;
    m.size[1] = y;
    m.size[2] = z;
    for (const auto& e : v) m.voxels.push_back(a::VoxVoxel{e[0], e[1], e[2], e[3]});
    return a::vox_grid(m);
}
struct Meshed { a::MeshPrimitive surface; std::vector<std::pair<std::uint8_t, a::MeshPrimitive>> glowing; };
Meshed mesh_of(const a::VoxGrid& g, bool ao = true, bool greedy = false, float voxel_size = 1.0f) {
    a::VoxMeshOptions o;
    o.voxel_size = voxel_size;
    o.ao = ao;
    o.greedy = greedy;
    o.full = {g.sx, g.sy, g.sz};
    Meshed m;
    const auto palette = a::vox_default_palette();
    JAGE_CHECK(a::mesh_vox_grid(g, palette, o, m.surface, m.glowing));
    return m;
}
a::Vec3 cross(const a::Vec3& u, const a::Vec3& v) { return {u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x}; }
a::Vec3 sub(const a::Vec3& u, const a::Vec3& v) { return {u.x - v.x, u.y - v.y, u.z - v.z}; }
a::Vec3 rotate(const a::Vec4& q, const a::Vec3& v) {
    const a::Vec3 u{q.x, q.y, q.z};
    const a::Vec3 t = cross(u, v);
    const a::Vec3 w{t.x + q.w * v.x, t.y + q.w * v.y, t.z + q.w * v.z};
    const a::Vec3 c = cross(u, w);
    return {v.x + 2 * c.x, v.y + 2 * c.y, v.z + 2 * c.z};
}
const a::MeshData* mesh_named(const a::Model& m, std::string_view name) { for (const a::MeshData& d : m.meshes) if (d.name == name) return &d; return nullptr; }
const a::NodeData* node_named(const a::Model& m, std::string_view name) { for (const a::NodeData& d : m.nodes) if (d.name == name) return &d; return nullptr; }
const a::MeshPrimitive* first_primitive(const a::Model& m, std::string_view name) { const a::MeshData* d = mesh_named(m, name); return d != nullptr && !d->primitives.empty() ? &d->primitives.front() : nullptr; }

// The quad with normal `n` whose corners span the box lo to hi; -1 when there is none.
int find_quad(const a::MeshPrimitive& m, const a::Vec3& n, const a::Vec3& lo, const a::Vec3& hi) {
    for (std::size_t q = 0; q + 3 < m.positions.size(); q += 4) {
        a::Vec3 mn = m.positions[q], mx = m.positions[q];
        for (std::size_t k = 1; k < 4; ++k) {
            const a::Vec3& v = m.positions[q + k];
            mn = {std::min(mn.x, v.x), std::min(mn.y, v.y), std::min(mn.z, v.z)};
            mx = {std::max(mx.x, v.x), std::max(mx.y, v.y), std::max(mx.z, v.z)};
        }
        if (near(mn.x, lo.x) && near(mn.y, lo.y) && near(mn.z, lo.z) && near(mx.x, hi.x) && near(mx.y, hi.y) && near(mx.z, hi.z) && near(m.normals[q].x, n.x) && near(m.normals[q].y, n.y) && near(m.normals[q].z, n.z)) return static_cast<int>(q / 4);
    }
    return -1;
}
// The Y-up box of the +z face (the top) of cell (x, y, z) of a model of the given size at voxel size 1.
void top_face(std::uint32_t sx, std::uint32_t sy, std::uint32_t x, std::uint32_t y, std::uint32_t z, a::Vec3& lo, a::Vec3& hi) {
    const float px = static_cast<float>(sx) / 2, py = static_cast<float>(sy) / 2;
    lo = {static_cast<float>(x) - px, static_cast<float>(z + 1), -(static_cast<float>(y + 1) - py)};
    hi = {static_cast<float>(x + 1) - px, static_cast<float>(z + 1), -(static_cast<float>(y) - py)};
}

}  // namespace

JAGE_TEST(vox_format, a_file_without_a_palette_reads_with_the_default_palette_and_a_file_with_one_keeps_it) {
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(fixture("single.vox"), f, error));
    JAGE_CHECK(f.version == 150 && f.models.size() == 1 && f.models[0].size[0] == 4 && f.models[0].size[1] == 3 && f.models[0].size[2] == 2 && f.models[0].voxels.size() == 5);
    JAGE_CHECK(!f.custom_palette && f.nodes.empty());
    // entries of the format's default table: the first and last of the 215 websafe steps, the four ramps and the empty entry
    const std::array<std::uint32_t, 256>& d = f.palette;
    JAGE_CHECK(d[0] == 0 && d[1] == 0xffffffffu && d[2] == 0xffccffffu && d[7] == 0xffffccffu && d[36] == 0xff0000ffu && d[37] == 0xffffffccu && d[215] == 0xff330000u);
    JAGE_CHECK(d[216] == 0xff0000eeu && d[225] == 0xff000011u && d[226] == 0xff00ee00u && d[236] == 0xffee0000u && d[246] == 0xffeeeeeeu && d[255] == 0xff111111u);
    a::VoxFile s;
    JAGE_CHECK(load(fixture("scene.vox"), s, error));
    JAGE_CHECK(s.version == 200 && s.custom_palette && s.palette[1] == 0xff0000ffu && s.palette[2] == 0xff00ff00u && s.palette[4] == 0xffff0000u && s.palette[0] == 0);
}

JAGE_TEST(vox_format, the_scene_graph_folds_into_transform_nodes_with_the_rotation_of_the_format) {
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(fixture("scene.vox"), f, error));
    JAGE_CHECK(f.models.size() == 2 && f.nodes.size() == 3);
    if (f.nodes.size() != 3) return;
    JAGE_CHECK(f.nodes[0].parent == -1 && f.nodes[0].model == -1);
    JAGE_CHECK(f.nodes[1].parent == 0 && f.nodes[1].model == 0 && f.nodes[1].name == "left" && f.nodes[1].translation[0] == -4 && f.nodes[1].translation[2] == 1);
    // the format's example byte 105 is R = (0 1 0; 0 0 -1; -1 0 0)
    const std::int32_t example[9] = {0, 1, 0, 0, 0, -1, -1, 0, 0};
    JAGE_CHECK(f.nodes[2].parent == 0 && f.nodes[2].model == 1 && f.nodes[2].name == "right" && std::memcmp(f.nodes[2].rotation, example, sizeof(example)) == 0);
    JAGE_CHECK(f.nodes[2].translation[0] == 5 && f.nodes[2].translation[1] == 2 && f.nodes[2].translation[2] == 1);
    JAGE_CHECK(f.emit[3] && !f.emit[1] && !f.emit[4]);
}

JAGE_TEST(vox_format, hidden_transforms_and_hidden_layers_keep_their_nodes_marked_hidden_and_every_model_stays) {
    const Bytes models = cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), model_chunks(1, 1, 1, {{0, 0, 0, 2}}), model_chunks(1, 1, 1, {{0, 0, 0, 3}})});
    Bytes layer;
    put32(layer, 1);
    put_dict(layer, {{"_hidden", "1"}});
    put32(layer, 0xFFFFFFFFu);
    const Bytes graph = cat({transform_node(0, 1, {}, {}), group_node(1, {2, 4, 6}), transform_node(2, 3, {{"_name", "shown"}}, {}), shape_node(3, 0), transform_node(4, 5, {{"_hidden", "1"}}, {}), shape_node(5, 1),
                             transform_node(6, 7, {}, {}, 1), shape_node(7, 2), chunk("LAYR", layer)});
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(vox_file(cat({models, graph}), 200), f, error));
    JAGE_CHECK(f.models.size() == 3 && f.nodes.size() == 4 && f.nodes[1].name == "shown" && f.nodes[1].model == 0 && !f.nodes[0].hidden && !f.nodes[1].hidden);
    JAGE_CHECK(f.nodes[2].hidden && f.nodes[2].model == 1 && f.nodes[3].hidden && f.nodes[3].model == 2);
}

JAGE_TEST(vox_malformed, a_truncated_file_and_a_chunk_longer_than_its_file_are_errors_that_name_the_chunk_and_its_offset) {
    const Bytes whole = fixture("single.vox");
    JAGE_CHECK(whole.size() > 40);
    Bytes cut(whole.begin(), whole.begin() + 36);
    JAGE_CHECK(refuses(cut, "MAIN chunk at offset 8"));
    Bytes cut_header(whole.begin(), whole.begin() + 25);
    JAGE_CHECK(refuses(cut_header, "offset"));
    Bytes lie = vox_file(model_chunks(2, 2, 2, {{0, 0, 0, 1}}));
    lie[12 + 4] = 0xFF;  // MAIN's content length
    JAGE_CHECK(refuses(lie, "MAIN chunk at offset 8: claims"));
    JAGE_CHECK(refuses(Bytes{'V', 'O', 'X', ' '}, "not a MagicaVoxel file"));
    Bytes wrong = whole;
    wrong[0] = 'W';
    JAGE_CHECK(refuses(wrong, "no \"VOX \" signature"));
    JAGE_CHECK(refuses(vox_file(model_chunks(1, 1, 1, {{0, 0, 0, 1}}), 99), "unsupported .vox version 99"));
}

JAGE_TEST(vox_malformed, a_voxel_outside_its_model_a_colour_index_of_zero_and_a_size_outside_the_limit_are_refused) {
    JAGE_CHECK(refuses(vox_file(model_chunks(2, 2, 2, {{0, 0, 0, 1}, {2, 0, 0, 1}})), "voxel 1 at (2, 0, 0) is outside the 2x2x2 model"));
    JAGE_CHECK(refuses(vox_file(model_chunks(2, 2, 2, {{0, 0, 0, 0}})), "voxel 0 has colour index 0"));
    JAGE_CHECK(refuses(vox_file(size_chunk(0, 1, 1)), "outside 1 to 256"));
    JAGE_CHECK(refuses(vox_file(size_chunk(257, 1, 1)), "outside 1 to 256"));
    JAGE_CHECK(refuses(vox_file(cat({size_chunk(1, 1, 1), size_chunk(1, 1, 1)})), "a second SIZE"));
    JAGE_CHECK(refuses(vox_file(xyzi_chunk({{0, 0, 0, 1}})), "no SIZE before it"));
    JAGE_CHECK(refuses(vox_file(size_chunk(1, 1, 1)), "SIZE chunk without its XYZI"));
    JAGE_CHECK(refuses(vox_file(chunk("PACK", {})), "no model"));
}

JAGE_TEST(vox_malformed, every_count_is_bounded_by_the_bytes_that_are_there_before_anything_is_allocated) {
    Bytes huge_voxels;
    put32(huge_voxels, 0xFFFFFFFFu);
    JAGE_CHECK(refuses(vox_file(cat({size_chunk(2, 2, 2), chunk("XYZI", huge_voxels)})), "claims 4294967295 voxels"));
    Bytes huge_children;
    put32(huge_children, 0);
    put_dict(huge_children, {});
    put32(huge_children, 0xFFFFFFFFu);
    JAGE_CHECK(refuses(vox_file(cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), chunk("nGRP", huge_children)})), "claims 4294967295 children"));
    Bytes huge_dict;
    put32(huge_dict, 0);
    put32(huge_dict, 0x7FFFFFFFu);
    JAGE_CHECK(refuses(vox_file(cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), chunk("nGRP", huge_dict)})), "nGRP chunk"));
    Bytes huge_string;
    put32(huge_string, 0);
    put32(huge_string, 1);
    put32(huge_string, 0x7FFFFFFFu);
    JAGE_CHECK(refuses(vox_file(cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), chunk("nGRP", huge_string)})), "nGRP chunk"));
    // 65 models of 256^3 voxels are 12 bytes each in the file and more than 2^30 voxels in memory
    Bytes many;
    for (int i = 0; i < 65; ++i) { const Bytes s = size_chunk(256, 256, 256), x = xyzi_chunk({}); many.insert(many.end(), s.begin(), s.end()); many.insert(many.end(), x.begin(), x.end()); }
    JAGE_CHECK(refuses(vox_file(many), "volumes add up to more than"));
    Bytes deep = chunk("PACK", {});
    for (int i = 0; i < 10; ++i) deep = chunk("PACK", {}, deep);
    JAGE_CHECK(refuses(vox_file(cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), deep})), "nested deeper than 8"));
    Bytes short_palette(100, 0);
    JAGE_CHECK(refuses(vox_file(cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), chunk("RGBA", short_palette)})), "RGBA chunk at offset"));
}

JAGE_TEST(vox_malformed, a_scene_graph_that_loops_names_a_missing_node_or_a_bad_rotation_is_refused) {
    const Bytes model = model_chunks(1, 1, 1, {{0, 0, 0, 1}});
    JAGE_CHECK(refuses(vox_file(cat({model, transform_node(0, 1, {}, {}), group_node(1, {0})})), "node 0 is referenced twice"));
    JAGE_CHECK(refuses(vox_file(cat({model, transform_node(0, 5, {}, {})})), "node 5 is not in the file"));
    JAGE_CHECK(refuses(vox_file(cat({model, transform_node(0, 1, {}, {}), shape_node(1, 3)})), "names model 3 of 1"));
    JAGE_CHECK(refuses(vox_file(cat({model, transform_node(0, 1, {}, {{"_r", "0"}}), shape_node(1, 0)})), "not a MagicaVoxel rotation byte"));
    JAGE_CHECK(refuses(vox_file(cat({model, transform_node(0, 1, {}, {{"_t", "1 2"}}), shape_node(1, 0)})), "not three whole numbers"));
    JAGE_CHECK(refuses(vox_file(cat({model, transform_node(0, 1, {}, {{"_t", "1 2 99999999999"}}), shape_node(1, 0)})), "not three whole numbers"));
    // a graph that fans out into itself would otherwise be walked exponentially: every node is visited once
    Bytes fan = model;
    for (int i = 0; i < 40; ++i) { const Bytes g = group_node(i, {i + 1, i + 1}); fan.insert(fan.end(), g.begin(), g.end()); }
    const Bytes leaf = shape_node(40, 0);
    fan.insert(fan.end(), leaf.begin(), leaf.end());
    JAGE_CHECK(refuses(vox_file(fan), "referenced twice"));
}


JAGE_TEST(vox_mesh, one_voxel_is_six_faces_at_the_bottom_centre_of_its_footprint_with_y_up) {
    const Meshed m = mesh_of(grid_of(1, 1, 1, {{0, 0, 0, 1}}), true, false, 2.0f);
    JAGE_CHECK(m.surface.positions.size() == 24 && m.surface.indices.size() == 36 && m.surface.normals.size() == 24 && m.surface.colors.size() == 24 && m.glowing.empty());
    JAGE_CHECK(m.surface.uv0.empty() && a::primitive_consistent(m.surface));
    JAGE_CHECK(near(m.surface.bounds_min.x, -1) && near(m.surface.bounds_max.x, 1) && near(m.surface.bounds_min.y, 0) && near(m.surface.bounds_max.y, 2) && near(m.surface.bounds_min.z, -1) && near(m.surface.bounds_max.z, 1));
    // MagicaVoxel's z is up: a voxel at z 2 sits two voxels above the ground, one at y 2 lies two voxels towards -z
    const Meshed up = mesh_of(grid_of(1, 1, 3, {{0, 0, 2, 1}}));
    JAGE_CHECK(near(up.surface.bounds_min.y, 2) && near(up.surface.bounds_max.y, 3));
    const Meshed forward = mesh_of(grid_of(1, 3, 1, {{0, 2, 0, 1}}));
    JAGE_CHECK(near(forward.surface.bounds_min.z, -1.5f) && near(forward.surface.bounds_max.z, -0.5f));
}

JAGE_TEST(vox_mesh, faces_between_two_voxels_are_removed_and_every_triangle_winds_to_its_outward_normal) {
    const Meshed m = mesh_of(grid_of(2, 1, 1, {{0, 0, 0, 1}, {1, 0, 0, 1}}));
    JAGE_CHECK(m.surface.positions.size() == 40);
    const Meshed l = mesh_of(grid_of(3, 3, 2, {{0, 0, 0, 1}, {1, 0, 0, 1}, {2, 0, 0, 1}, {0, 1, 0, 1}, {0, 2, 0, 1}, {0, 0, 1, 1}, {2, 2, 1, 1}, {1, 1, 0, 2}}));
    std::size_t outward = 0;
    for (std::size_t t = 0; t + 2 < l.surface.indices.size(); t += 3) {
        const a::Vec3& a0 = l.surface.positions[l.surface.indices[t]];
        const a::Vec3 n = cross(sub(l.surface.positions[l.surface.indices[t + 1]], a0), sub(l.surface.positions[l.surface.indices[t + 2]], a0));
        const a::Vec3& s = l.surface.normals[l.surface.indices[t]];
        const float length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        if (length > 0 && (n.x * s.x + n.y * s.y + n.z * s.z) / length > 0.999f) ++outward;
    }
    JAGE_CHECK(!l.surface.indices.empty() && outward == l.surface.indices.size() / 3);
}

JAGE_TEST(vox_mesh, vertex_colours_are_the_linear_palette_colour_and_the_curve_is_exact_at_its_ends) {
    a::VoxMeshOptions o;
    o.full = {1, 1, 1};
    std::array<std::uint32_t, 256> palette = a::vox_default_palette();
    palette[5] = 0xff808080u;
    palette[6] = 0xff0000ffu;
    palette[7] = 0xff00ff00u;
    palette[8] = 0xff0a0a0au;
    a::MeshPrimitive surface;
    std::vector<std::pair<std::uint8_t, a::MeshPrimitive>> glow;
    JAGE_CHECK(a::mesh_vox_grid(grid_of(1, 1, 1, {{0, 0, 0, 5}}), palette, o, surface, glow));
    JAGE_CHECK(!surface.colors.empty() && near(surface.colors[0].x, 0.2158605f, 1e-6f) && near(surface.colors[0].z, 0.2158605f, 1e-6f) && surface.colors[0].w == 1.0f);
    JAGE_CHECK(a::mesh_vox_grid(grid_of(1, 1, 1, {{0, 0, 0, 6}}), palette, o, surface, glow));
    JAGE_CHECK(surface.colors[0].x == 1.0f && surface.colors[0].y == 0.0f && surface.colors[0].z == 0.0f);
    JAGE_CHECK(a::mesh_vox_grid(grid_of(1, 1, 1, {{0, 0, 0, 7}}), palette, o, surface, glow));
    JAGE_CHECK(surface.colors[0].x == 0.0f && surface.colors[0].y == 1.0f);
    // the linear segment: sRGB 10 is 10 / 255 / 12.92
    JAGE_CHECK(a::mesh_vox_grid(grid_of(1, 1, 1, {{0, 0, 0, 8}}), palette, o, surface, glow));
    JAGE_CHECK(near(surface.colors[0].x, 10.0f / 255.0f / 12.92f, 1e-7f));
}

JAGE_TEST(vox_mesh, per_vertex_occlusion_counts_two_sides_and_the_corner_and_stores_the_four_levels) {
    const float level[4] = {136.0f / 255.0f, 178.0f / 255.0f, 218.0f / 255.0f, 1.0f};
    a::Vec3 lo, hi;
    top_face(2, 2, 0, 0, 0, lo, hi);
    // a voxel above the +x neighbour shades the two +x corners of the top of the origin voxel by one level
    const a::VoxGrid step = grid_of(2, 2, 2, {{0, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 1, 1}});
    const Meshed m = mesh_of(step);
    const int q = find_quad(m.surface, {0, 1, 0}, lo, hi);
    JAGE_CHECK(q >= 0);
    if (q < 0) return;
    const auto c = [&](int k) { return m.surface.colors[static_cast<std::size_t>(q) * 4 + static_cast<std::size_t>(k)].x; };
    JAGE_CHECK(near(c(0), level[3]) && near(c(1), level[2]) && near(c(2), level[2]) && near(c(3), level[3]));
    // two side voxels close the corner between them to level 0, whatever the corner cell holds
    const Meshed pit = mesh_of(grid_of(2, 2, 2, {{0, 0, 0, 1}, {1, 0, 1, 1}, {0, 1, 1, 1}}));
    const int r = find_quad(pit.surface, {0, 1, 0}, lo, hi);
    JAGE_CHECK(r >= 0);
    if (r < 0) return;
    const auto d = [&](int k) { return pit.surface.colors[static_cast<std::size_t>(r) * 4 + static_cast<std::size_t>(k)].x; };
    JAGE_CHECK(near(d(0), level[3]) && near(d(1), level[2]) && near(d(2), level[0]) && near(d(3), level[2]));
    const Meshed plain = mesh_of(step, false);
    bool all_full = !plain.surface.colors.empty();
    for (const a::Vec4& col : plain.surface.colors) all_full = all_full && col.x == 1.0f;
    JAGE_CHECK(all_full);
}

JAGE_TEST(vox_mesh, a_quad_splits_along_its_brighter_diagonal) {
    const auto first_triangle = [](const Meshed& m, int quad, std::uint32_t out[3]) { for (std::size_t i = 0; i < 3; ++i) out[i] = m.surface.indices[static_cast<std::size_t>(quad) * 6 + i] - static_cast<std::uint32_t>(quad) * 4; };
    a::Vec3 lo, hi;
    // the voxel diagonally above the +x,+y corner darkens vertex 2 alone: 3 + 2 < 3 + 3, the diagonal runs from 1 to 3
    top_face(2, 2, 0, 0, 0, lo, hi);
    const Meshed flip = mesh_of(grid_of(2, 2, 2, {{0, 0, 0, 1}, {1, 1, 1, 1}}));
    const int a_quad = find_quad(flip.surface, {0, 1, 0}, lo, hi);
    JAGE_CHECK(a_quad >= 0);
    if (a_quad < 0) return;
    std::uint32_t t[3];
    first_triangle(flip, a_quad, t);
    JAGE_CHECK(t[0] == 1 && t[1] == 2 && t[2] == 3);
    // and vertex 1 alone darkened: 3 + 3 >= 2 + 3, the diagonal stays from 0 to 2
    top_face(2, 2, 0, 1, 0, lo, hi);
    const Meshed keep = mesh_of(grid_of(2, 2, 2, {{0, 1, 0, 1}, {1, 0, 1, 1}}));
    const int b_quad = find_quad(keep.surface, {0, 1, 0}, lo, hi);
    JAGE_CHECK(b_quad >= 0);
    if (b_quad < 0) return;
    first_triangle(keep, b_quad, t);
    JAGE_CHECK(t[0] == 0 && t[1] == 1 && t[2] == 2);
}

JAGE_TEST(vox_mesh, a_glowing_colour_is_its_own_primitive_drawn_without_occlusion_and_leaves_the_surface) {
    a::VoxMeshOptions o;
    o.full = {3, 1, 1};
    o.glow[2] = true;
    const auto palette = a::vox_default_palette();
    a::MeshPrimitive surface;
    std::vector<std::pair<std::uint8_t, a::MeshPrimitive>> glow;
    JAGE_CHECK(a::mesh_vox_grid(grid_of(3, 1, 1, {{0, 0, 0, 1}, {1, 0, 0, 2}, {2, 0, 0, 1}}), palette, o, surface, glow));
    JAGE_CHECK(surface.positions.size() == 40 && glow.size() == 1 && glow[0].first == 2 && glow[0].second.positions.size() == 16);
    if (glow.size() != 1) return;
    const float expected = glow[0].second.colors.empty() ? 0.0f : glow[0].second.colors[0].z;
    bool flat = !glow[0].second.colors.empty();
    for (const a::Vec4& col : glow[0].second.colors) flat = flat && col.z == expected && col.x == 1.0f && col.w == 1.0f;
    JAGE_CHECK(flat && near(expected, 0.604f, 2e-3f));  // 0xffccffff: the same linear blue on every vertex, whatever its neighbours
}

namespace {
template <typename T> bool same_stream(const std::vector<T>& x, const std::vector<T>& y) { return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size() * sizeof(T)) == 0); }
bool same_primitive(const a::MeshPrimitive& x, const a::MeshPrimitive& y) {
    return same_stream(x.positions, y.positions) && same_stream(x.normals, y.normals) && same_stream(x.colors, y.colors) && same_stream(x.indices, y.indices) && same_stream(std::vector<a::Vec3>{x.bounds_min, x.bounds_max}, std::vector<a::Vec3>{y.bounds_min, y.bounds_max});
}
}  // namespace

JAGE_TEST(vox_mesh, a_scratch_kept_between_meshings_leaves_no_trace_of_the_earlier_grid_and_keeps_its_buffers) {
    a::VoxMeshOptions o;
    o.glow[2] = true;
    o.glow[3] = true;
    o.greedy = true;
    const auto palette = a::vox_default_palette();
    Voxels bigger;
    for (std::uint8_t y = 0; y < 6; ++y) for (std::uint8_t x = 0; x < 6; ++x) bigger.push_back({x, y, 0, 1});
    bigger.push_back({1, 1, 1, 2});
    bigger.push_back({4, 4, 1, 3});
    const Voxels smaller = {{0, 0, 0, 1}, {1, 0, 0, 1}, {1, 1, 0, 1}, {1, 1, 1, 2}};
    // the grids too come from a model through the scratch, as the services' voxel meshing does it
    a::VoxScratch scratch;
    a::VoxGrid first, second, blocks;
    a::VoxModel m;
    m.size[0] = m.size[1] = 6;
    m.size[2] = 2;
    for (const auto& e : bigger) m.voxels.push_back(a::VoxVoxel{e[0], e[1], e[2], e[3]});
    a::vox_grid(m, first, scratch);
    m.voxels.clear();
    m.size[0] = m.size[1] = 3;
    for (const auto& e : smaller) m.voxels.push_back(a::VoxVoxel{e[0], e[1], e[2], e[3]});
    a::vox_grid(m, second, scratch);
    a::vox_downsample(first, 2, blocks, scratch);
    const a::VoxGrid expected_second = grid_of(3, 3, 2, smaller), expected_blocks = a::vox_downsample(grid_of(6, 6, 2, bigger), 2);
    JAGE_CHECK(second.sx == 3 && second.voxels.size() == expected_second.voxels.size() && std::memcmp(second.voxels.data(), expected_second.voxels.data(), second.voxels.size() * sizeof(a::VoxVoxel)) == 0);
    JAGE_CHECK(blocks.sx == 3 && blocks.voxels.size() == expected_blocks.voxels.size() && std::memcmp(blocks.voxels.data(), expected_blocks.voxels.data(), blocks.voxels.size() * sizeof(a::VoxVoxel)) == 0);
    a::MeshPrimitive surface, fresh_surface;
    std::vector<std::pair<std::uint8_t, a::MeshPrimitive>> glowing, fresh_glowing;
    o.full = {6, 6, 2};
    JAGE_CHECK(a::mesh_vox_grid(first, palette, o, surface, glowing, nullptr, &scratch) && glowing.size() == 2);
    const std::size_t big_vertices = surface.positions.size(), big_capacity = surface.positions.capacity();
    o.full = {3, 3, 2};
    JAGE_CHECK(a::mesh_vox_grid(second, palette, o, surface, glowing, nullptr, &scratch));
    JAGE_CHECK(a::mesh_vox_grid(second, palette, o, fresh_surface, fresh_glowing));
    JAGE_CHECK(same_primitive(surface, fresh_surface) && glowing.size() == 1 && fresh_glowing.size() == 1);
    if (glowing.size() == 1 && fresh_glowing.size() == 1) JAGE_CHECK(glowing[0].first == 2 && fresh_glowing[0].first == 2 && same_primitive(glowing[0].second, fresh_glowing[0].second));
    // the second meshing was smaller and wrote into the first one's buffers
    JAGE_CHECK(surface.positions.size() < big_vertices && surface.positions.capacity() >= big_capacity);
}

JAGE_TEST(vox_mesh, greedy_meshing_merges_equal_faces_with_one_occlusion_level_and_keeps_colours_apart) {
    Voxels plate;
    for (std::uint8_t y = 0; y < 4; ++y) for (std::uint8_t x = 0; x < 4; ++x) plate.push_back({x, y, 0, 1});
    const Meshed per_face = mesh_of(grid_of(4, 4, 1, plate));
    const Meshed greedy = mesh_of(grid_of(4, 4, 1, plate), true, true);
    JAGE_CHECK(per_face.surface.positions.size() == 48 * 4 && greedy.surface.positions.size() == 6 * 4);
    Voxels two;
    for (std::uint8_t y = 0; y < 4; ++y) for (std::uint8_t x = 0; x < 4; ++x) two.push_back({x, y, 0, static_cast<std::uint8_t>(x < 2 ? 1 : 2)});
    const Meshed halves = mesh_of(grid_of(4, 4, 1, two), true, true);
    JAGE_CHECK(halves.surface.positions.size() == 10 * 4);
    // a face with a shaded corner stays whole: its occlusion is not one level
    const Meshed shaded = mesh_of(grid_of(2, 2, 2, {{0, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 1, 1}}), true, true);
    const Meshed shaded_face = mesh_of(grid_of(2, 2, 2, {{0, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 1, 1}}), true, false);
    JAGE_CHECK(shaded.surface.positions.size() <= shaded_face.surface.positions.size());
}

JAGE_TEST(vox_mesh, a_grid_with_more_faces_than_the_bound_is_refused_with_both_outputs_empty) {
    Voxels checker;
    for (std::uint8_t z = 0; z < 4; ++z) for (std::uint8_t y = 0; y < 4; ++y) for (std::uint8_t x = 0; x < 4; ++x) if (((x + y + z) & 1) == 0) checker.push_back({x, y, z, 1});
    const a::VoxGrid g = grid_of(4, 4, 4, checker);
    a::VoxMeshOptions o;
    o.full = {4, 4, 4};
    o.glow[2] = true;
    const auto palette = a::vox_default_palette();
    a::MeshPrimitive surface;
    std::vector<std::pair<std::uint8_t, a::MeshPrimitive>> glow;
    o.max_quads = 191;
    JAGE_CHECK(!a::mesh_vox_grid(g, palette, o, surface, glow) && surface.positions.empty() && surface.indices.empty() && glow.empty());
    o.max_quads = 192;
    JAGE_CHECK(a::mesh_vox_grid(g, palette, o, surface, glow) && surface.positions.size() == 192 * 4);
    JAGE_CHECK(!a::mesh_vox_grid(g, std::span<const std::uint32_t>(palette).first(255), o, surface, glow));
}

JAGE_TEST(vox_mesh, the_occlusion_strength_scales_the_darkening_and_the_bounds_grow_by_the_padding) {
    const a::VoxGrid pit = grid_of(2, 2, 2, {{0, 0, 0, 1}, {1, 0, 1, 1}, {0, 1, 1, 1}});
    a::VoxMeshOptions o;
    o.full = {2, 2, 2};
    const auto palette = a::vox_default_palette();
    a::MeshPrimitive full, soft, none, padded;
    std::vector<std::pair<std::uint8_t, a::MeshPrimitive>> glow;
    JAGE_CHECK(a::mesh_vox_grid(pit, palette, o, full, glow));
    o.ao_strength = 0.35f;
    JAGE_CHECK(a::mesh_vox_grid(pit, palette, o, soft, glow));
    o.ao_strength = 0;
    JAGE_CHECK(a::mesh_vox_grid(pit, palette, o, none, glow));
    o.ao_strength = 1;
    o.voxel_size = 0.5f;
    o.bounds_padding = 2;
    JAGE_CHECK(a::mesh_vox_grid(pit, palette, o, padded, glow));
    o.bounds_padding = 0;
    a::MeshPrimitive tight;
    JAGE_CHECK(a::mesh_vox_grid(pit, palette, o, tight, glow));
    JAGE_CHECK(full.colors.size() == soft.colors.size() && full.colors.size() == none.colors.size() && !full.colors.empty());
    // the darkest corner of the pit keeps 136 of 255 at full strength, 1 - 0.35 * (1 - 136 / 255) with the strength of 0.35, and the plain colour at 0
    float darkest_full = 2, darkest_soft = 2, darkest_none = 2;
    for (std::size_t i = 0; i < full.colors.size(); ++i) { darkest_full = std::min(darkest_full, full.colors[i].x); darkest_soft = std::min(darkest_soft, soft.colors[i].x); darkest_none = std::min(darkest_none, none.colors[i].x); }
    JAGE_CHECK(darkest_none == 1.0f && near(darkest_soft / darkest_none, 1.0f - 0.35f * (1.0f - 136.0f / 255.0f)) && near(darkest_full / darkest_none, 136.0f / 255.0f));
    JAGE_CHECK(near(padded.bounds_min.x, tight.bounds_min.x - 1.0f) && near(padded.bounds_max.y, tight.bounds_max.y + 1.0f) && near(padded.bounds_min.z, tight.bounds_min.z - 1.0f) && near(padded.bounds_max.z, tight.bounds_max.z + 1.0f));
}

JAGE_TEST(vox_mesh, a_file_of_many_empty_models_costs_cells_by_its_voxels_and_never_by_the_sizes_of_its_models) {
    Bytes models;
    for (int i = 0; i < 60; ++i) {
        const Bytes one = model_chunks(256, 256, 256, i % 2 == 0 ? Voxels{} : Voxels{{255, 255, 255, 1}});
        models.insert(models.end(), one.begin(), one.end());
    }
    const Bytes file = vox_file(models);
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(file.size() < 3000 && load(file, f, error));
    a::VoxSettings s;
    s.lods = 3;
    a::Model m;
    a::VoxMeshStats stats;
    JAGE_CHECK(a::build_vox_model(f, s, "many", m, error, &stats) && m.nodes.size() == 60);
    // 30 voxels of six faces each, a neighbour and four corners of three cells per face: about 100 cells a voxel; the sizes are 60 * 2^24 cells
    JAGE_CHECK(stats.cells > 0 && stats.cells < 60 * 100);
}

JAGE_TEST(vox_lod, a_block_stays_with_two_of_eight_or_twelve_of_sixty_four_voxels_and_takes_its_most_frequent_colour) {
    // factor 2: block (0,0,0) holds one voxel and goes, (1,0,0) two of colour 3, (0,1,0) three of 4, 4, 6
    const a::VoxGrid g = grid_of(4, 4, 4, {{0, 0, 0, 5}, {2, 0, 0, 3}, {3, 0, 0, 3}, {0, 2, 0, 6}, {1, 2, 0, 4}, {1, 3, 0, 4}});
    const a::VoxGrid half = a::vox_downsample(g, 2);
    JAGE_CHECK(half.sx == 2 && half.sy == 2 && half.sz == 2 && half.at(0, 0, 0) == 0 && half.at(1, 0, 0) == 3 && half.at(0, 1, 0) == 4);
    // factor 4: a 2x2x4 trunk of sixteen voxels stays, a 1x1x4 stick of four does not
    Voxels trunk, stick;
    for (std::uint8_t z = 0; z < 4; ++z) { for (std::uint8_t y = 0; y < 2; ++y) for (std::uint8_t x = 0; x < 2; ++x) trunk.push_back({x, y, z, 9}); stick.push_back({1, 1, z, 9}); }
    JAGE_CHECK(a::vox_downsample(grid_of(4, 4, 4, trunk), 4).at(0, 0, 0) == 9 && a::vox_downsample(grid_of(4, 4, 4, stick), 4).at(0, 0, 0) == 0);
    const a::VoxGrid odd = a::vox_downsample(grid_of(5, 5, 5, {{4, 4, 4, 1}, {4, 4, 3, 1}}), 4);
    JAGE_CHECK(odd.sx == 2 && odd.sy == 2 && odd.sz == 2);
}

JAGE_TEST(vox_lod, the_pivot_stays_at_the_bottom_centre_of_the_full_model_at_every_lod) {
    Voxels full;
    for (std::uint8_t z = 0; z < 2; ++z) for (std::uint8_t y = 0; y < 6; ++y) for (std::uint8_t x = 0; x < 4; ++x) full.push_back({x, y, z, 1});
    a::VoxFile f;
    f.palette = a::vox_default_palette();
    a::VoxModel m;
    m.size[0] = 4;
    m.size[1] = 6;
    m.size[2] = 2;
    for (const auto& e : full) m.voxels.push_back(a::VoxVoxel{e[0], e[1], e[2], e[3]});
    f.models.push_back(m);
    a::VoxSettings s;
    s.lods = 3;
    s.voxel_size = 1;
    a::Model model;
    std::string error;
    JAGE_CHECK(a::build_vox_model(f, s, "block", model, error));
    const a::MeshPrimitive* l0 = first_primitive(model, "block");
    const a::MeshPrimitive* l1 = first_primitive(model, "block.lod1");
    const a::MeshPrimitive* l2 = first_primitive(model, "block.lod2");
    JAGE_CHECK(model.meshes.size() == 3 && l0 != nullptr && l1 != nullptr && l2 != nullptr);
    if (l0 == nullptr || l1 == nullptr || l2 == nullptr) return;
    JAGE_CHECK(near(l0->bounds_min.x, -2) && near(l0->bounds_max.x, 2) && near(l0->bounds_max.z, 3) && near(l0->bounds_min.z, -3) && near(l0->bounds_min.y, 0));
    JAGE_CHECK(near(l1->bounds_min.x, -2) && near(l1->bounds_max.x, 2) && near(l1->bounds_max.z, 3) && near(l1->bounds_min.z, -3) && near(l1->bounds_min.y, 0));
    // the 4x4x4 blocks cover 4 x 8 x 4: the model's edge at the pivot stays where it is
    JAGE_CHECK(near(l2->bounds_min.x, -2) && near(l2->bounds_max.x, 2) && near(l2->bounds_max.z, 3) && near(l2->bounds_min.z, -5) && near(l2->bounds_max.y, 4));
    JAGE_CHECK(l2->positions.size() < l1->positions.size() + 1 && l1->positions.size() <= l0->positions.size());
}

JAGE_TEST(vox_model, models_are_named_by_their_transform_and_placed_at_their_transform_with_the_pivot_at_the_bottom_centre) {
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(fixture("scene.vox"), f, error));
    a::VoxSettings s;
    s.voxel_size = 0.5f;
    a::Model m;
    JAGE_CHECK(a::build_vox_model(f, s, "scene", m, error));
    JAGE_CHECK(m.meshes.size() == 2 && mesh_named(m, "left") != nullptr && mesh_named(m, "right") != nullptr);
    const a::NodeData* left = node_named(m, "left");
    const a::NodeData* right = node_named(m, "right");
    JAGE_CHECK(left != nullptr && right != nullptr && m.roots.size() == 1 && m.nodes.size() == 3);
    if (left == nullptr || right == nullptr) return;
    // 2x2x2 model at t = (-4, 0, 1): its bottom centre lands at (-4, 0, 0) of MagicaVoxel's z-up frame, which is (-2, 0, 0) at half a metre per voxel
    JAGE_CHECK(near(left->translation.x, -2) && near(left->translation.y, 0) && near(left->translation.z, 0) && near(left->rotation.w, 1) && left->scale.x == 1);
    // 3x1x1 model at t = (5, 2, 1) turned by the example rotation: its pivot (1.5, 0.5, 0) less the centre cell (1, 0, 0), turned, is (0.5, 0, -0.5) from t
    JAGE_CHECK(near(right->translation.x, 2.75f) && near(right->translation.y, 0.25f) && near(right->translation.z, -1.0f) && right->scale.x == 1 && right->parent == 0);
    // the matrix of a rotation's quaternion carries x to (0, -1, 0), y to (0, 0, 1) and z to (-1, 0, 0) after the change of frame
    const a::Vec3 x = rotate(right->rotation, {1, 0, 0}), y = rotate(right->rotation, {0, 1, 0}), z = rotate(right->rotation, {0, 0, 1});
    JAGE_CHECK(near(x.x, 0) && near(x.y, -1) && near(x.z, 0) && near(y.x, 0) && near(y.y, 0) && near(y.z, 1) && near(z.x, -1) && near(z.y, 0) && near(z.z, 0));
    JAGE_CHECK(left->mesh == 0 && right->mesh == 1 && m.nodes[0].children.size() == 2);
}

JAGE_TEST(vox_model, models_with_one_name_get_numbered_names_in_order_and_every_mesh_name_is_unique) {
    a::VoxFile f;
    f.palette = a::vox_default_palette();
    for (int i = 0; i < 3; ++i) {
        a::VoxModel m;
        m.voxels.push_back({0, 0, 0, 1});
        f.models.push_back(m);
        a::VoxNode n;
        n.model = i;
        n.name = i == 2 ? "x_2" : "x";
        f.nodes.push_back(n);
    }
    a::VoxSettings s;
    s.lods = 2;
    a::Model m;
    std::string error;
    JAGE_CHECK(a::build_vox_model(f, s, "file", m, error));
    JAGE_CHECK(m.meshes.size() == 6 && m.meshes[0].name == "x" && m.meshes[1].name == "x.lod1" && m.meshes[2].name == "x_2" && m.meshes[3].name == "x_2.lod1" && m.meshes[4].name == "x_2_2" && m.meshes[5].name == "x_2_2.lod1");
}

JAGE_TEST(vox_model, a_hidden_root_keeps_its_transform_and_draws_nothing_instead_of_dropping_the_graph) {
    const Bytes graph = cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), transform_node(0, 1, {{"_hidden", "1"}}, {{"_t", "6 0 0"}}), shape_node(1, 0)});
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(vox_file(graph), f, error));
    a::VoxSettings s;
    s.voxel_size = 1;
    a::Model m;
    JAGE_CHECK(a::build_vox_model(f, s, "hidden", m, error));
    // the node stays where the file put it (6 voxels along x and half a voxel of pivot), the model it holds is not meshed, and no model lands at the origin
    JAGE_CHECK(m.nodes.size() == 1 && m.roots.size() == 1 && m.nodes[0].mesh == -1 && m.meshes.empty() && near(m.nodes[0].translation.x, 6.5f));
    const Bytes shown = cat({model_chunks(1, 1, 1, {{0, 0, 0, 1}}), transform_node(0, 1, {}, {{"_t", "6 0 0"}}), shape_node(1, 0)});
    JAGE_CHECK(load(vox_file(shown), f, error) && a::build_vox_model(f, s, "shown", m, error) && m.nodes.size() == 1 && m.nodes[0].mesh == 0 && m.meshes.size() == 1);
}

JAGE_TEST(vox_model, a_mirroring_rotation_is_baked_into_the_vertices_with_the_winding_flipped_and_no_scale_is_negative) {
    // _r 20: the x row negated, a mirror along x; the model is 3 wide with its one voxel in the first column
    const Bytes graph = cat({model_chunks(3, 1, 1, {{0, 0, 0, 1}}), transform_node(0, 1, {}, {{"_r", "20"}}), shape_node(1, 0)});
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(vox_file(graph), f, error));
    a::VoxSettings s;
    s.voxel_size = 1;
    s.ao = false;
    a::Model m;
    JAGE_CHECK(a::build_vox_model(f, s, "flip", m, error));
    JAGE_CHECK(m.meshes.size() == 2 && m.nodes.size() == 1);
    if (m.meshes.size() != 2 || m.nodes.size() != 1) return;
    const a::NodeData& n = m.nodes[0];
    JAGE_CHECK(n.scale.x == 1 && n.scale.y == 1 && n.scale.z == 1 && n.mesh == 1 && m.meshes[1].name == "flip.mirror" && near(n.rotation.w, 1));
    const a::MeshPrimitive& plain = m.meshes[0].primitives[0];
    const a::MeshPrimitive& mirror = m.meshes[1].primitives[0];
    JAGE_CHECK(mirror.name == "flip.mirror" && mirror.positions.size() == plain.positions.size() && mirror.indices.size() == plain.indices.size());
    // the voxel stood at x 0 to 1 of the model, 1.5 left of its pivot; mirrored it is 0.5 to 1.5 right of the pivot, and the node's offset of the file's centre puts it at 0 to 1
    JAGE_CHECK(near(mirror.bounds_min.x + n.translation.x, 0) && near(mirror.bounds_max.x + n.translation.x, 1) && near(mirror.bounds_min.y, 0) && near(mirror.bounds_max.y, 1));
    JAGE_CHECK(near(mirror.bounds_min.z + n.translation.z, -1) && near(mirror.bounds_max.z + n.translation.z, 0));
    // every triangle winds to the normal stored with its vertices
    bool outward = !mirror.indices.empty();
    for (std::size_t t = 0; t + 2 < mirror.indices.size(); t += 3) {
        const a::Vec3 p0 = mirror.positions[mirror.indices[t]], p1 = mirror.positions[mirror.indices[t + 1]], p2 = mirror.positions[mirror.indices[t + 2]];
        const a::Vec3 e1{p1.x - p0.x, p1.y - p0.y, p1.z - p0.z}, e2{p2.x - p0.x, p2.y - p0.y, p2.z - p0.z};
        const a::Vec3 c = cross(e1, e2), nrm = mirror.normals[mirror.indices[t]];
        outward = outward && c.x * nrm.x + c.y * nrm.y + c.z * nrm.z > 0;
    }
    JAGE_CHECK(outward);
    // the +x face of the plain model is the -x face of the mirrored one
    bool plus_x = false, minus_x = false;
    for (const a::Vec3& v : plain.normals) plus_x = plus_x || v.x == 1;
    for (const a::Vec3& v : mirror.normals) minus_x = minus_x || v.x == -1;
    JAGE_CHECK(plus_x && minus_x);
}

JAGE_TEST(vox_model, a_lone_model_takes_the_file_name_and_glowing_colours_get_a_material_each) {
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(fixture("single.vox"), f, error));
    a::VoxSettings s;
    a::Model m;
    JAGE_CHECK(a::build_vox_model(f, s, "crate", m, error));
    JAGE_CHECK(m.meshes.size() == 1 && m.meshes[0].name == "crate" && m.materials.size() == 1 && m.materials[0].name == "vox" && m.materials[0].vertex_colors && m.materials[0].metallic == 0 && m.nodes.size() == 1 && m.nodes[0].mesh == 0);
    // the scene file's material chunk makes colour 3 emissive: a primitive and a material of its own, the glow factor on the linear colour
    JAGE_CHECK(load(fixture("scene.vox"), f, error));
    s.emissive_strength = 2;
    JAGE_CHECK(a::build_vox_model(f, s, "scene", m, error));
    JAGE_CHECK(m.materials.size() == 2 && m.materials[1].name == "glow-3");
    JAGE_CHECK(m.materials[1].emissive.x == 2.0f && m.materials[1].emissive.y == 2.0f && m.materials[1].emissive.z == 0.0f);
    const a::MeshData* left = mesh_named(m, "left");
    JAGE_CHECK(left != nullptr && left->primitives.size() == 2 && left->primitives[1].material == 1 && left->primitives[1].name == "left.glow3");
    // the palette's alpha marks glow only when asked to
    a::VoxFile g;
    g.palette = a::vox_default_palette();
    g.palette[1] = 0x80ffffffu;
    a::VoxModel one;
    one.voxels.push_back(a::VoxVoxel{0, 0, 0, 1});
    g.models.push_back(one);
    JAGE_CHECK(a::vox_glowing(g, a::VoxSettings{}).empty());
    a::VoxSettings alpha;
    alpha.emissive_from_alpha = true;
    JAGE_CHECK(a::vox_glowing(g, alpha).size() == 1);
}

JAGE_TEST(vox_model, the_settings_are_read_with_their_ranges_and_a_wrong_one_names_its_key) {
    a::VoxSettings s;
    std::string error;
    js::Value v;
    js::ParseError perr;
    JAGE_CHECK(js::parse(R"({"voxel_size": 0.0625, "ao": false, "greedy": true, "lods": 3, "emissive_from_alpha": true, "emissive_strength": 1.5, "ao_strength": 0.35, "bounds_padding": 2, "tags": ["props"]})", v, perr) && a::parse_vox_settings(v, s, error));
    JAGE_CHECK(s.voxel_size == 0.0625f && !s.ao && s.greedy && s.lods == 3 && s.emissive_from_alpha && s.emissive_strength == 1.5f && s.ao_strength == 0.35f && s.bounds_padding == 2.0f);
    const char* bad[][2] = {{R"({"ao_strength": 1.5})", "ao_strength"}, {R"({"bounds_padding": -1})", "bounds_padding"}, {R"({"voxel_size": 0})", "voxel_size"}, {R"({"voxel_size": "big"})", "voxel_size"}, {R"({"lods": 4})", "lods"}, {R"({"lods": 1.5})", "lods"}, {R"({"ao": 1})", "ao"}, {R"({"emissive_strength": -1})", "emissive_strength"}, {R"([1])", "not an object"}};
    for (const auto& b : bad) {
        a::VoxSettings t;
        js::Value w;
        JAGE_CHECK(js::parse(b[0], w, perr));
        error.clear();
        JAGE_CHECK(!a::parse_vox_settings(w, t, error) && contains(error, b[1]));
    }
}

JAGE_TEST(vox_model, an_import_is_bit_identical_across_runs_and_machines) {
    a::VoxFile f;
    std::string error;
    JAGE_CHECK(load(fixture("scene.vox"), f, error));
    a::VoxSettings s;
    s.lods = 3;
    a::Model one, two;
    JAGE_CHECK(a::build_vox_model(f, s, "scene", one, error) && a::build_vox_model(f, s, "scene", two, error));
    const Bytes x = a::serialize_model(one);
    JAGE_CHECK(x == a::serialize_model(two));
    a::VoxFile g;
    JAGE_CHECK(load(fixture("single.vox"), g, error));
    a::Model single;
    JAGE_CHECK(a::build_vox_model(g, a::VoxSettings{}, "single", single, error));
    JAGE_CHECK(jage::core::sha256(x).hex() == "fbe942c37bb84ff0046c21cd1eaa0bd315b7504bef05638ba75a976bdca54642");
    JAGE_CHECK(jage::core::sha256(a::serialize_model(single)).hex() == "7c58bcfaff29ea02d1fc4b2ed810ee746f9bdbffb44871dcb4802427ad5f51dc");
}

namespace {

jage::test::TempDir project(const char* name) {
    jage::test::TempDir root_dir(name, false);
    (void)p::create_directories(p::join(root_dir.path(), "assets/props"));
    return root_dir;
}
bool write_text_file(const std::string& path, const std::string& text) { return p::write_file(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); }
bool model_of(const std::shared_ptr<const a::AssetRecord>& r, a::Model& m) {
    Bytes inter;
    return r != nullptr && r->imported && !r->intermediate_files.empty() && p::read_file(p::join(r->intermediate_dir, "model.bin"), inter) && a::deserialize_model(inter, m);
}
double meta_number(const a::AssetRecord* r, const char* key) { const js::Value* v = r != nullptr ? r->metadata.find(key) : nullptr; return v != nullptr ? v->as_double() : -1; }
double meta_number(const std::shared_ptr<const a::AssetRecord>& r, const char* key) { return meta_number(r.get(), key); }

}  // namespace

JAGE_TEST(vox_db, a_vox_file_imports_as_a_model_whose_settings_come_from_its_entry_over_its_folders_over_the_project) {
    jage::jobs::start();
    const jage::test::TempDir root_dir = project("vox");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::write_file(p::join(root, "assets/props/crate.vox"), fixture("single.vox")));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("props/crate.vox");
    JAGE_CHECK(r != nullptr && r->imported && r->kind == a::Kind::Model && db.issues().empty());
    if (r == nullptr) return;
    bool mesh_sub = false, material_sub = false;
    for (const a::SubAsset& s : r->subassets) { mesh_sub = mesh_sub || (s.name == "mesh:crate" && s.id == a::AssetId::sub(r->id, "mesh:crate")); material_sub = material_sub || s.name == "material:vox"; }
    JAGE_CHECK(mesh_sub && material_sub && meta_number(r, "voxels") == 5 && meta_number(r, "models") == 1 && meta_number(r, "meshes") == 1);
    a::Model m;
    JAGE_CHECK(model_of(r, m) && m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1);
    // the default is 0.1 m per voxel: the voxels of the 4 voxel wide model reach from 2 left of the pivot to 1 right of it
    JAGE_CHECK(!m.meshes[0].primitives.empty() && near(m.meshes[0].primitives[0].bounds_max.x, 0.1f) && near(m.meshes[0].primitives[0].bounds_min.x, -0.2f));
    const std::vector<std::string>& deps = r->dependencies;
    JAGE_CHECK(std::find(deps.begin(), deps.end(), "props/vox.settings.json") != deps.end() && std::find(deps.begin(), deps.end(), "vox.settings.json") != deps.end());
    const a::AssetId id = r->id;
    const auto bound = [&](float& x) { a::Model n; const auto q = db.find(id); const bool ok = model_of(q, n) && !n.meshes.empty() && !n.meshes[0].primitives.empty(); x = ok ? n.meshes[0].primitives[0].bounds_max.x : -1; return ok; };
    float x = 0;
    // a folder's file is a dependency even before it exists: creating it imports the model again
    JAGE_CHECK(write_text_file(p::join(root, "assets/props/vox.settings.json"), R"({"voxel_size": 0.5})"));
    db.scan();
    JAGE_CHECK(bound(x) && near(x, 0.5f));
    // the project's file sits farther: its keys apply where the folder's file says nothing
    JAGE_CHECK(write_text_file(p::join(root, "assets/vox.settings.json"), R"({"voxel_size": 9, "ao": false})"));
    db.scan();
    JAGE_CHECK(bound(x) && near(x, 0.5f) && meta_number(db.find(id), "voxel_size") == 0.5 && db.find(id)->metadata.find("ao") != nullptr && !db.find(id)->metadata.find("ao")->as_bool());
    // the asset's own settings win over both
    db.manifest().find(id)->settings = js::Value(js::Object{{"voxel_size", js::Value(0.25)}});
    db.retry(id);
    db.scan();
    JAGE_CHECK(bound(x) && near(x, 0.25f) && !db.find(id)->metadata.find("ao")->as_bool());
    // and an edit of the nearer file imports again once the asset has none of its own
    db.manifest().find(id)->settings = js::Value();
    JAGE_CHECK(write_text_file(p::join(root, "assets/props/vox.settings.json"), R"({"voxel_size": 1})"));
    db.scan();
    JAGE_CHECK(bound(x) && near(x, 1.0f));
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(vox_db, a_malformed_file_or_settings_file_is_an_issue_that_names_it_and_the_same_bytes_import_to_the_same_intermediate_in_two_projects) {
    jage::jobs::start();
    const jage::test::TempDir root_dir = project("vox-bad"), other_dir = project("vox-same");
    const std::string& root = root_dir.path();
    const std::string& other = other_dir.path();
    const Bytes whole = fixture("scene.vox");
    JAGE_CHECK(p::write_file(p::join(root, "assets/props/cut.vox"), Bytes(whole.begin(), whole.begin() + 200)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/props/scene.vox"), whole));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto bad = db.find_path("props/cut.vox");
    JAGE_CHECK(bad != nullptr && !bad->imported && contains(bad->error, " chunk at offset "));
    bool named = false;
    for (const a::Issue& i : db.issues()) named = named || (i.path == "props/cut.vox" && contains(i.reason, " chunk at offset "));
    JAGE_CHECK(named && db.find_path("props/scene.vox") != nullptr && db.find_path("props/scene.vox")->imported);
    // a folder file that is no JSON fails the vox files below it by its own name, and mending it imports them again
    JAGE_CHECK(write_text_file(p::join(root, "assets/props/vox.settings.json"), "{\"voxel_size\": "));
    db.scan();
    auto scene = db.find_path("props/scene.vox");
    JAGE_CHECK(scene != nullptr && !scene->imported && contains(scene->error, "props/vox.settings.json: malformed JSON"));
    JAGE_CHECK(write_text_file(p::join(root, "assets/props/vox.settings.json"), "{}"));
    db.scan();
    scene = db.find_path("props/scene.vox");
    JAGE_CHECK(scene != nullptr && scene->imported);
    JAGE_CHECK(p::write_file(p::join(other, "assets/props/scene.vox"), whole));
    a::Database second(other);
    JAGE_CHECK(second.open());
    second.scan();
    const auto y = second.find_path("props/scene.vox");
    JAGE_CHECK(scene != nullptr && y != nullptr && y->imported);
    if (scene == nullptr || y == nullptr) return;
    Bytes bx, by;
    JAGE_CHECK(p::read_file(p::join(scene->intermediate_dir, "model.bin"), bx) && p::read_file(p::join(y->intermediate_dir, "model.bin"), by) && bx == by && !bx.empty());
    (void)p::remove_directory(root);
    (void)p::remove_directory(other);
    jage::jobs::stop();
}

JAGE_TEST(vox_db, a_file_with_an_unknown_extension_is_tracked_as_raw_data_a_game_can_read) {
    jage::jobs::start();
    const jage::test::TempDir root_dir = project("raw");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/data")));
    const Bytes payload{1, 2, 3, 250, 0, 7};
    JAGE_CHECK(p::write_file(p::join(root, "assets/data/level.xyz"), payload));
    JAGE_CHECK(p::write_file(p::join(root, "assets/data/ICON.ABC"), payload));
    JAGE_CHECK(p::write_file(p::join(root, "assets/data/noextension"), payload));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.issues().empty() && db.records().size() == 3);
    for (const a::AssetRecord& r : db.records()) JAGE_CHECK(r.imported && r.kind == a::Kind::Other && r.error.empty() && r.size == payload.size() && meta_number(&r, "bytes") == 6);
    const auto r = db.find_path("data/level.xyz");
    JAGE_CHECK(r != nullptr && db.manifest().find_path("data/level.xyz") != nullptr && db.manifest().find_path("data/level.xyz")->id == r->id);
    JAGE_CHECK(a::importer_for("anything.qqq") != nullptr && a::importer_for("anything.qqq")->name == "raw" && a::importer_for("a.vox")->name == "vox" && a::importer_for("a.bytes")->name == "data" && a::importer_for("a.PNG")->name == "texture");
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(vox_db, the_same_bytes_in_two_folders_with_different_settings_get_their_own_derivation_on_a_first_scan_and_after_a_cache_hit) {
    jage::jobs::start();
    const jage::test::TempDir a_dir = project("vox-folders-a"), b_dir = project("vox-folders-b"), server_tmp("vox-server", false);
    const std::string& a_root = a_dir.path();
    const std::string& b_root = b_dir.path();
    const std::string& server_dir = server_tmp.path();
    a::CacheServerConfig config;
    config.directory = server_dir;
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const Bytes whole = fixture("single.vox");
    for (const std::string& root : {a_root, b_root}) {
        JAGE_CHECK(p::create_directories(p::join(root, "assets/characters")));
        JAGE_CHECK(p::write_file(p::join(root, "assets/props/a.vox"), whole) && p::write_file(p::join(root, "assets/characters/a.vox"), whole));
        JAGE_CHECK(write_text_file(p::join(root, "assets/props/vox.settings.json"), R"({"voxel_size": 0.25})"));
        JAGE_CHECK(write_text_file(p::join(root, "assets/characters/vox.settings.json"), R"({"voxel_size": 0.0625})"));
        JAGE_CHECK(p::write_text(p::join(root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
    }
    const auto sizes = [](a::Database& db, float& props, float& characters) {
        a::Model x, y;
        const auto r = db.find_path("props/a.vox");
        const auto c = db.find_path("characters/a.vox");
        const bool ok = r != nullptr && c != nullptr && r->imported && c->imported && model_of(r, x) && model_of(c, y) && !x.meshes.empty() && !y.meshes.empty() && !x.meshes[0].primitives.empty() && !y.meshes[0].primitives.empty();
        props = ok ? x.meshes[0].primitives[0].bounds_max.x : -1;
        characters = ok ? y.meshes[0].primitives[0].bounds_max.x : -1;
        return ok;
    };
    float props = 0, characters = 0;
    {
        a::Database db(a_root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 2 && db.imports_restored() == 0 && db.issues().empty());
        JAGE_CHECK(sizes(db, props, characters) && near(props, 0.25f) && near(characters, 0.0625f));
        JAGE_CHECK(db.find_path("props/a.vox")->intermediate_dir != db.find_path("characters/a.vox")->intermediate_dir);
    }
    {
        a::Database db(b_root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 0 && db.imports_restored() == 2 && db.issues().empty());
        JAGE_CHECK(sizes(db, props, characters) && near(props, 0.25f) && near(characters, 0.0625f));
    }
    (void)p::remove_directory(a_root);
    (void)p::remove_directory(b_root);
    (void)p::remove_directory(server_dir);
    jage::jobs::stop();
}

namespace {
std::vector<std::string>& diagnostics_seen() { static std::vector<std::string> v; return v; }
void collect_diagnostic(const jage::core::Diagnostic& d, void*) { if (d.severity == jage::core::Severity::Info) diagnostics_seen().emplace_back(d.message); }
}  // namespace

JAGE_TEST(vox_db, backup_and_os_names_are_left_out_a_settings_file_is_no_asset_and_a_file_without_importer_is_named_as_raw_data) {
    jage::jobs::start();
    const jage::test::TempDir root_dir = project("vox-ignore");
    const std::string& root = root_dir.path();
    const Bytes whole = fixture("single.vox");
    const char* noise[] = {"props/hero.vox~", "props/a.bak", "props/b.orig", "props/c.meta", "props/Thumbs.db", "props/desktop.ini", "props/d.psd", "props/e.blend", "props/f.blend1"};
    for (const char* n : noise) JAGE_CHECK(p::write_file(p::join(root, std::string("assets/") + n), whole));
    JAGE_CHECK(p::write_file(p::join(root, "assets/props/crate.vox"), whole) && p::write_file(p::join(root, "assets/props/model.glbb"), whole) && p::write_file(p::join(root, "assets/props/ok.xyz"), whole));
    JAGE_CHECK(write_text_file(p::join(root, "assets/props/vox.settings.json"), R"({"voxel_size": 0.5})"));
    diagnostics_seen().clear();
    jage::core::set_diagnostic_sink(&collect_diagnostic, nullptr);
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    JAGE_CHECK(db.records().size() == 3 && db.find_path("props/crate.vox") != nullptr && db.find_path("props/model.glbb") != nullptr && db.find_path("props/ok.xyz") != nullptr && db.issues().empty());
    JAGE_CHECK(db.find_path("props/vox.settings.json") == nullptr && db.manifest().find_path("props/vox.settings.json") == nullptr && db.manifest().find_path("props/hero.vox~") == nullptr);
    int raw_notes = 0;
    bool glbb = false, xyz = false, crate = false;
    for (const std::string& m : diagnostics_seen()) {
        if (!contains(m, "tracked as raw data")) continue;
        ++raw_notes;
        glbb = glbb || (contains(m, "props/model.glbb") && contains(m, ".glbb"));
        xyz = xyz || contains(m, "props/ok.xyz");
        crate = crate || contains(m, "crate.vox");
    }
    JAGE_CHECK(raw_notes == 2 && glbb && xyz && !crate);
    JAGE_CHECK(a::tracked_by_fallback("props/model.glbb") && !a::tracked_by_fallback("props/crate.vox") && !a::tracked_by_fallback("props/level.bytes") && !a::tracked_by_fallback("x.png"));
    JAGE_CHECK(a::ignore_matches("*.bak", "a/b/c.BAK") && a::ignore_matches("Thumbs.db", "x/thumbs.db") && a::ignore_matches("props/*.xyz", "props/ok.xyz") && !a::ignore_matches("props/*.xyz", "other/ok.xyz") && a::ignore_matches("a?c", "abc") && !a::ignore_matches("a?c", "ac"));
    // assets/.ignore replaces the built-in names: the names it lists go, the others (the backup files above) are assets now
    JAGE_CHECK(write_text_file(p::join(root, "assets/.ignore"), "# ours\n*.xyz\r\nprops/model.glbb\n"));
    db.scan();
    JAGE_CHECK(db.find_path("props/ok.xyz") == nullptr && db.find_path("props/model.glbb") == nullptr && db.find_path("props/hero.vox~") != nullptr && db.find_path("props/d.psd") != nullptr && db.find_path("props/vox.settings.json") == nullptr);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(vox_cli, vox_info_and_vox_export_run_the_importer_with_its_settings_and_refuse_what_the_importer_refuses) {
    const jage::core::Command* info = jage::core::find_command("vox-info");
    const jage::core::Command* exporter = jage::core::find_command("vox-export");
    JAGE_CHECK(info != nullptr && exporter != nullptr);
    if (info == nullptr || exporter == nullptr) return;
    const jage::test::TempDir dir_tmp_2("voxcli", false);
    const std::string& dir = dir_tmp_2.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string single = p::join(dir, "single.vox"), cut = p::join(dir, "cut.vox"), glb = p::join(dir, "single.glb");
    const Bytes whole = fixture("single.vox");
    JAGE_CHECK(p::write_file(single, whole) && p::write_file(cut, Bytes(whole.begin(), whole.begin() + 30)));
    const std::string_view plain[] = {single};
    JAGE_CHECK(info->fn(plain) == 0);
    const std::string_view options[] = {single, "--voxel-size", "0.5", "--lods", "2", "--greedy", "--no-ao", "--emissive-from-alpha", "--emissive-strength", "1"};
    JAGE_CHECK(info->fn(options) == 0);
    const std::string_view bad_lods[] = {single, "--lods", "4"};
    const std::string_view fractional_lods[] = {single, "--lods", "2.5"};
    const std::string_view huge_lods[] = {single, "--lods", "1e30"};
    const std::string_view bad_option[] = {single, "--colour"};
    const std::string_view none[] = {"--greedy"};
    const std::string_view truncated[] = {cut};
    const std::string_view missing[] = {"/nonexistent/none.vox"};
    JAGE_CHECK(info->fn(bad_lods) == 2 && info->fn(fractional_lods) == 2 && info->fn(huge_lods) == 2 && info->fn(bad_option) == 2 && info->fn(none) == 2 && info->fn(truncated) == 1 && info->fn(missing) == 1);
    const std::string_view write[] = {single, "--out", glb, "--voxel-size", "0.5"};
    JAGE_CHECK(exporter->fn(write) == 0);
    Bytes bytes;
    a::Model back;
    std::string error;
    JAGE_CHECK(p::read_file(glb, bytes) && bytes.size() > 12 && std::memcmp(bytes.data(), "glTF", 4) == 0 && a::load_gltf(bytes, dir, back, error));
    a::VoxFile f;
    a::Model built;
    a::VoxSettings s;
    s.voxel_size = 0.5f;
    JAGE_CHECK(load(whole, f, error) && a::build_vox_model(f, s, "single", built, error));
    JAGE_CHECK(!back.meshes.empty() && !back.meshes[0].primitives.empty() && back.meshes[0].primitives[0].positions.size() == built.meshes[0].primitives[0].positions.size());
    const std::string png = p::join(dir, "single.png");
    const std::string_view wrong_extension[] = {single, "--out", png};
    const std::string_view no_output[] = {single};
    JAGE_CHECK(exporter->fn(wrong_extension) == 2 && exporter->fn(no_output) == 2 && exporter->fn(truncated) == 2);
    (void)p::remove_directory(dir);
}
