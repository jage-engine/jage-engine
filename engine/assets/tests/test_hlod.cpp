// Far-field proxies (manual 15, "Far-field proxies"): the cell bake, its material, its bytes and its reader.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/hlod.hpp"
#include "jage/core/json.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
// An n x n grid of quads in the XZ plane over [0, size]^2 facing +Y, uv over the square
a::MeshPrimitive grid(std::uint32_t n, float size) {
    a::MeshPrimitive p;
    p.name = "grid";
    for (std::uint32_t z = 0; z <= n; ++z) for (std::uint32_t x = 0; x <= n; ++x) {
        const float u = static_cast<float>(x) / static_cast<float>(n), v = static_cast<float>(z) / static_cast<float>(n);
        p.positions.push_back({u * size, 0, v * size});
        p.normals.push_back({0, 1, 0});
        p.uv0.push_back({u, v});
    }
    for (std::uint32_t z = 0; z < n; ++z) for (std::uint32_t x = 0; x < n; ++x) {
        const std::uint32_t i = z * (n + 1) + x;
        const std::uint32_t q[6] = {i, i + n + 1, i + 1, i + 1, i + n + 1, i + n + 2};
        p.indices.insert(p.indices.end(), q, q + 6);
    }
    p.bounds_min = {0, 0, 0};
    p.bounds_max = {size, 0, size};
    return p;
}
a::ImpostorPart part(const a::MeshPrimitive& mesh, float r, float g, float b, float metallic, float smoothness) {
    a::ImpostorPart pt;
    pt.mesh = mesh;
    pt.surface.base_color[0] = r; pt.surface.base_color[1] = g; pt.surface.base_color[2] = b;
    pt.surface.metallic = metallic;
    pt.surface.smoothness = smoothness;
    return pt;
}
a::Mat4 translation(float x, float y, float z) { a::Mat4 m; m.m[12] = x; m.m[13] = y; m.m[14] = z; return m; }
a::HlodProxy bake(const std::vector<a::HlodSource>& sources, const std::vector<a::HlodInstance>& instances, const a::HlodSettings& s) {
    a::HlodProxy proxy;
    std::string error;
    JAGE_CHECK(a::bake_hlod_cell(sources, instances, 0, 0, s, jage::core::sha256(std::string_view("cell")), proxy, error));
    return proxy;
}
}  // namespace

// Bug: positions rounded to 1/128 m before the floor put a member 1/512 m inside a cell's far edge into the next cell.
JAGE_TEST(hlod, a_cell_is_the_floor_of_the_position_over_the_cell_size) {
    std::int32_t x = 0, z = 0;
    a::hlod_cell_of(128.0 - 1.0 / 512, -128.0 - 1.0 / 512, 128.0f, x, z);
    JAGE_CHECK(x == 0 && z == -2);
    a::hlod_cell_of(128.0, -128.0, 128.0f, x, z);
    JAGE_CHECK(x == 1 && z == -1);
}

// Two red and blue grids in one cell merge into one mesh within the budget; every vertex carries its own grid's material.
JAGE_TEST(hlod, a_cell_merges_within_its_budget_and_bakes_each_surface_into_its_vertices) {
    const a::ImpostorPart red = part(grid(16, 10), 1, 0, 0, 1, 0.2f);
    a::ImpostorPart blue = part(grid(16, 10), 0, 0, 1, 0, 0.9f);
    blue.surface.takes_snow = false;
    a::HlodSettings s;
    s.triangle_budget = 128;
    std::vector<a::HlodSource> sources(2);
    a::prepare_hlod_source(red, s, sources[0]);
    a::prepare_hlod_source(blue, s, sources[1]);
    JAGE_CHECK(!sources[0].samples.empty() && !sources[1].samples.empty());
    std::vector<a::HlodInstance> instances(2);
    instances[0].source = 0; instances[0].world = translation(0, 0, 0); instances[0].layers = 1;
    instances[1].source = 1; instances[1].world = translation(20, 0, 0); instances[1].layers = 4;
    const a::HlodProxy proxy = bake(sources, instances, s);
    JAGE_CHECK(proxy.source_triangles == 1024 && proxy.indices.size() / 3 <= 128 && proxy.indices.size() / 3 >= 4);
    JAGE_CHECK(proxy.members == 2 && proxy.layers == 5 && proxy.casts);
    std::size_t reds = 0, blues = 0;
    for (const a::HlodVertex& v : proxy.vertices) {
        const bool left = v.position[0] < 15;
        JAGE_CHECK(left ? (v.base_color[0] == 255 && v.base_color[2] == 0 && v.metallic == 1 && std::fabs(v.smoothness - 0.2f) < 1e-5f) : (v.base_color[2] == 255 && v.base_color[0] == 0 && v.metallic == 0 && std::fabs(v.smoothness - 0.9f) < 1e-5f));
        JAGE_CHECK(std::fabs(v.normal[1] - 1.0f) < 1e-5f && v.base_color[3] == (left ? 255 : 15));  // the lying snow on one of them, the rain on both
        (left ? reds : blues) += 1;
    }
    JAGE_CHECK(reds > 0 && blues > 0);
    JAGE_CHECK(proxy.bounds_min[0] == 0 && proxy.bounds_max[0] == 30 && proxy.bounds_max[2] == 10);
}

// The same inputs bake the same bytes; a rotated, mirrored instance keeps its normals facing out.
JAGE_TEST(hlod, the_bake_is_deterministic_and_maps_normals_through_the_world_matrix) {
    const a::ImpostorPart red = part(grid(8, 4), 1, 0, 0, 0, 0.5f);
    a::HlodSettings s;
    s.triangle_budget = 40;
    std::vector<a::HlodSource> sources(1);
    a::prepare_hlod_source(red, s, sources[0]);
    std::vector<a::HlodInstance> instances(3);
    instances[1].world = translation(10, 0, 0);
    // a mirror in x and a quarter turn about z: +Y turns to -X, the mirror keeps the face's outside
    a::Mat4 m;
    m.m[0] = 0; m.m[1] = -1; m.m[4] = -1; m.m[5] = 0; m.m[12] = 30;
    instances[2].world = m;
    const std::vector<std::uint8_t> first = a::serialize_hlod(bake(sources, instances, s));
    const std::vector<std::uint8_t> second = a::serialize_hlod(bake(sources, instances, s));
    JAGE_CHECK(first == second);
    // the same bytes on every platform (manual 02, "Floating point")
    const std::string pinned = jage::core::sha256(first).hex();
    std::printf("    hlod cell sha256 %s\n", pinned.c_str());
    JAGE_CHECK(pinned == "2e446ba70b773c2971877d4448bcd03d3818f46fd53cab8ebb045d3d8b0d03ec");
    a::HlodProxy read;
    std::string error;
    JAGE_CHECK(a::deserialize_hlod(first, read, error) && a::serialize_hlod(read) == first);
    bool turned = false;
    for (const a::HlodVertex& v : read.vertices) if (v.position[0] > 25) { turned = true; JAGE_CHECK(std::fabs(v.normal[0] + 1.0f) < 1e-4f); }
    JAGE_CHECK(turned);
    jage::core::Sha256 digest;
    JAGE_CHECK(a::hlod_digest(first, digest) && digest == jage::core::sha256(std::string_view("cell")));
}

// The reader checks every count, index and value against the file before it trusts them.
JAGE_TEST(hlod, the_reader_refuses_malformed_proxies) {
    const a::ImpostorPart red = part(grid(2, 4), 1, 0, 0, 0, 0.5f);
    a::HlodSettings s;
    std::vector<a::HlodSource> sources(1);
    a::prepare_hlod_source(red, s, sources[0]);
    std::vector<a::HlodInstance> instances(1);
    const std::vector<std::uint8_t> good = a::serialize_hlod(bake(sources, instances, s));
    a::HlodProxy out;
    std::string error;
    JAGE_CHECK(a::deserialize_hlod(good, out, error) && out.vertices.size() == 9 && out.indices.size() == 24);
    auto refused = [&](std::vector<std::uint8_t> bytes) { a::HlodProxy p; std::string e; return !a::deserialize_hlod(bytes, p, e) && !e.empty(); };
    const std::size_t counts = 108, vertices = 120;
    auto patch_u32 = [&](std::size_t at, std::uint32_t v) { std::vector<std::uint8_t> b = good; std::memcpy(b.data() + at, &v, 4); return b; };
    JAGE_CHECK(refused(std::vector<std::uint8_t>(good.begin(), good.begin() + 100)));
    JAGE_CHECK(refused(std::vector<std::uint8_t>(good.begin(), good.end() - 4)));
    JAGE_CHECK(refused(patch_u32(0, 0x30303030u)));
    JAGE_CHECK(refused(patch_u32(8, a::kHlodBakeVersion + 1)));
    JAGE_CHECK(refused(patch_u32(counts, 0xFFFFFFFFu)));
    JAGE_CHECK(refused(patch_u32(counts + 4, 0x40000000u)));
    JAGE_CHECK(refused(patch_u32(good.size() - 4, 9)));
    const float nan = std::nanf("");
    std::uint32_t bits;
    std::memcpy(&bits, &nan, 4);
    JAGE_CHECK(refused(patch_u32(vertices, bits)));
    // an index count that is no whole triangle list, with the bytes to match it
    std::vector<std::uint8_t> odd = patch_u32(counts + 4, 23);
    odd.resize(odd.size() - 4);
    JAGE_CHECK(refused(odd));
    jage::core::Sha256 d;
    JAGE_CHECK(!a::hlod_digest(patch_u32(8, a::kHlodBakeVersion + 1), d) && !a::hlod_digest(std::span<const std::uint8_t>(good.data(), 64), d));
    // member ids: nonzero, ascending, at most one a member, each counted in the file
    a::HlodProxy named = bake(sources, instances, s);
    named.member_ids = {42};
    a::HlodProxy back;
    JAGE_CHECK(a::deserialize_hlod(a::serialize_hlod(named), back, error) && back.member_ids == named.member_ids);
    JAGE_CHECK(refused(patch_u32(counts + 8, 1)));
    named.member_ids = {42, 43};
    JAGE_CHECK(refused(a::serialize_hlod(named)));
    named.member_ids = {0};
    JAGE_CHECK(refused(a::serialize_hlod(named)));
}

// The scene index names each cell by its address, round-trips, and refuses repeats, foreign files and bad digests.
JAGE_TEST(hlod, the_index_addresses_cells_and_refuses_what_it_cannot_trust) {
    a::HlodIndex index;
    index.settings.cell_size = 128;
    index.has_frame = true;
    index.frame_ecef[0] = 4027893.0;
    index.frame_ecef[1] = 307045.0;
    index.frame_ecef[2] = 4919475.0;
    for (const auto& [x, z] : {std::pair{-1, 3}, std::pair{0, -2}, std::pair{0, 5}}) {
        a::HlodIndexCell c;
        c.x = x; c.z = z;
        c.file = a::hlod_cell_file(x, z);
        c.digest = jage::core::sha256(c.file);
        c.members = 3; c.triangles = 12;
        c.bounds_max[1] = 4;
        index.cells.push_back(c);
    }
    JAGE_CHECK(index.cells[0].file == "c-1_3.jagehlod");
    const jage::core::json::Value v = a::hlod_index_json(index);
    a::HlodIndex back;
    std::string error;
    JAGE_CHECK(a::parse_hlod_index(v, back, error) && back.cells.size() == 3 && back.settings.cell_size == 128 && back.cells[1].digest == index.cells[1].digest && back.cells[2].bounds_max[1] == 4 &&
               back.has_frame && back.frame_ecef[0] == index.frame_ecef[0] && back.frame_ecef[2] == index.frame_ecef[2]);
    JAGE_CHECK(jage::core::json::write(a::hlod_index_json(back)) == jage::core::json::write(v));
    auto refused = [&](a::HlodIndex changed) { a::HlodIndex r; std::string e; return !a::parse_hlod_index(a::hlod_index_json(changed), r, e) && !e.empty(); };
    a::HlodIndex repeat = index; repeat.cells[1] = repeat.cells[0];
    JAGE_CHECK(refused(repeat));
    a::HlodIndex foreign = index; foreign.cells[0].file = "../c-1_3.jagehlod";
    JAGE_CHECK(refused(foreign));
    a::HlodIndex unordered = index; std::swap(unordered.cells[0], unordered.cells[2]);
    JAGE_CHECK(refused(unordered));
    jage::core::json::Value bad_digest = v;
    jage::core::json::Value* cells = bad_digest.find("cells");
    JAGE_CHECK(cells != nullptr && cells->type() == jage::core::json::Type::Array);
    if (cells != nullptr) {
        (void)cells->as_array()[0].set("digest", jage::core::json::Value("zz"));
        a::HlodIndex r;
        JAGE_CHECK(!a::parse_hlod_index(bad_digest, r, error));
    }
}

JAGE_TEST(hlod, a_cell_proxy_preserves_receive_shadows_across_bake_and_serialization) {
    const a::ImpostorPart red = part(grid(4, 4), 0.7f, 0.7f, 0.7f, 0, 0.5f);
    a::HlodSettings s;
    s.triangle_budget = 32;
    std::vector<a::HlodSource> sources(1);
    a::prepare_hlod_source(red, s, sources[0]);

    // All drawn members receive_shadows=false -> proxy.receive_shadows is false and round-trips through JAGEHLD1.
    std::vector<a::HlodInstance> no_recv(2);
    no_recv[0].world = translation(0, 0, 0); no_recv[0].receive_shadows = false;
    no_recv[1].world = translation(6, 0, 0); no_recv[1].receive_shadows = false;
    const a::HlodProxy p_off = bake(sources, no_recv, s);
    JAGE_CHECK(!p_off.receive_shadows);
    const std::vector<std::uint8_t> bytes_off = a::serialize_hlod(p_off);
    a::HlodProxy back_off;
    std::string error;
    JAGE_CHECK(a::deserialize_hlod(bytes_off, back_off, error) && !back_off.receive_shadows && back_off.casts == p_off.casts);

    // Mixed cell (one false, one true) -> proxy.receive_shadows stays true.
    std::vector<a::HlodInstance> mixed = no_recv;
    mixed[1].receive_shadows = true;
    const a::HlodProxy p_on = bake(sources, mixed, s);
    JAGE_CHECK(p_on.receive_shadows);
    const std::vector<std::uint8_t> bytes_on = a::serialize_hlod(p_on);
    a::HlodProxy back_on;
    JAGE_CHECK(a::deserialize_hlod(bytes_on, back_on, error) && back_on.receive_shadows);
}

JAGE_TEST(hlod, a_mirrored_instance_flips_proxy_triangle_winding) {
    const a::ImpostorPart flat = part(grid(2, 2), 0.7f, 0.7f, 0.7f, 0, 0.5f);
    a::HlodSettings s;
    s.triangle_budget = 16;
    std::vector<a::HlodSource> sources(1);
    a::prepare_hlod_source(flat, s, sources[0]);
    std::vector<a::HlodInstance> mirrored(1);
    mirrored[0].world = translation(0, 0, 0);
    mirrored[0].world.m[0] = -1.0f;
    const a::HlodProxy p = bake(sources, mirrored, s);
    JAGE_CHECK(p.indices.size() >= 3);
    std::size_t upward = 0;
    for (std::size_t i = 0; i + 2 < p.indices.size(); i += 3) {
        const a::HlodVertex& v0 = p.vertices[p.indices[i]];
        const a::HlodVertex& v1 = p.vertices[p.indices[i + 1]];
        const a::HlodVertex& v2 = p.vertices[p.indices[i + 2]];
        const float ex = v1.position[0] - v0.position[0], ez = v1.position[2] - v0.position[2];
        const float fx = v2.position[0] - v0.position[0], fz = v2.position[2] - v0.position[2];
        const float ny = ez * fx - ex * fz;
        if (ny > 0.0f) ++upward;
    }
    JAGE_CHECK(upward == p.indices.size() / 3);
}
