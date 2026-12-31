#include <algorithm>
#include <cstdio>
#include <cmath>
#include <set>

#include "jage/core/hash.hpp"
#include "jage/scene/prefab.hpp"

#include "jage/test/test.hpp"
#include "jage/streaming/package.hpp"
#include "bank_asset.hpp"
#include "jage/water/bank.hpp"

namespace {
using namespace jage;
using namespace water;

BankRule rule_of(std::string_view name = "mountain-stream") {
    BankRule rule;
    std::string error;
    JAGE_CHECK(read_bank(bank_preset(name), rule, error));
    return rule;
}
spline::SweepMesh straight(float width, float level = 0) {
    spline::Spline path;
    path.points.push_back({32, level, 0});
    path.points.push_back({32, level, 1000});
    spline::SplineSweep sweep;
    sweep.widths.push_back(width);
    sweep.widths.push_back(width);
    return spline::sweep_mesh(spline::Curve::from(path), spline::sweep_params(sweep));
}

JAGE_TEST(bank, worn_stones_have_four_shapes_and_three_levels) {
    for (auto name : {"round","broken","block"}) {
        std::set<std::uint64_t> shapes;
        for (unsigned v = 0; v < 4; ++v) {
            std::size_t previous = 5001;
            for (unsigned level = 0; level < 3; ++level) {
                const auto mesh = water::detail::bank_stone(name,v,level);
                const auto triangles = mesh.indices.size()/3;
                JAGE_CHECK(triangles > 0 && triangles < previous && (level || triangles >= 2000));
                JAGE_CHECK(mesh.normals.size() == mesh.positions.size() && mesh.uv.size() == mesh.positions.size());
                JAGE_CHECK(!mesh.indices.empty() && *std::max_element(mesh.indices.begin(),mesh.indices.end()) < mesh.positions.size());
                if (level == 0) shapes.insert(core::xxh64(mesh.positions.data(),mesh.positions.size()*sizeof(Vec3)));
                previous = triangles;
            }
        }
        JAGE_CHECK(shapes.size() == 4);
    }
}

JAGE_TEST(bank, a_streamed_water_row_carries_its_rule_and_reuses_unchanged_chunks) {
    link_water_components();
    const auto section = streaming::flow_section();
    JAGE_CHECK(section.bake && section.decode);
    if (!section.bake || !section.decode) return;
    scene::Document doc;
    auto& lake = doc.create("Bank",{},{},123456789012ULL);
    Water body;
    body.size = {12,2,14};
    body.bank_rule = schema::intern("built-quay");
    lake.components["Water"] = schema::to_json(*schema::find_type("Water"),&body,scene::scene_ref_codec());
    std::string error;
    std::vector<std::uint8_t> bytes;
    scene::SceneBinding bind;
    JAGE_CHECK(section.bake(nullptr,doc,bytes,error) && !bytes.empty());
    JAGE_CHECK(section.decode(bytes,bind,error) && bind);
    if (!bind || bytes.empty()) return;
    ecs::World world;
    const auto e = world.create<Water>();
    *world.get<Water>(e) = body;
    bind(world,std::span<const ecs::Entity>(&e,1));
    const auto asset = water::detail::bank_asset(world,e);
    JAGE_CHECK(asset && asset->read() && asset->read()->packed.contains(lake.stable));
    if (!asset || !asset->read() || !asset->read()->packed.contains(lake.stable)) return;
    const auto ctx = asset->read();
    const auto& baked = *ctx->packed.at(lake.stable);
    water::detail::BankBody input;
    input.id = lake.stable;
    input.water = body;
    water::detail::Layout loaded;
    JAGE_CHECK(water::detail::build_bank(input,*ctx,nullptr,loaded,error));
    JAGE_CHECK(!loaded.chunks.empty() && loaded.chunks == baked.chunks);
    LakeOutline shore;
    shore.points = {{0,0},{8,0},{8,3},{4,3},{4,8},{0,8},{1,1},{2,1},{2,2},{1,2}};
    shore.islands = {6};
    input.outline = std::make_shared<LakeShape>(lake_shape(shore));
    water::detail::Layout clipped;
    JAGE_CHECK(water::detail::build_bank(input, *ctx, nullptr, clipped, error) && clipped.metres == 36);
    bytes.pop_back();
    JAGE_CHECK(!section.decode(bytes,bind,error));
}

JAGE_TEST(bank, a_relaid_or_removed_bank_keeps_hand_cells) {
    const auto check = []<class T>() {
        std::vector<T> cells{0,7,0,0};
        water::detail::BankPaint<T> marks;
        JAGE_CHECK(marks.put(cells,0,4) && !marks.put(cells,1,4) && marks.put(cells,2,4) && marks.put(cells,3,4));
        cells[2] = 8;
        cells[3] = 0;
        JAGE_CHECK(marks.clear(cells));
        JAGE_CHECK(cells[0] == 0 && cells[1] == 7 && cells[2] == 8 && cells[3] == 0);
        JAGE_CHECK(!marks.put(cells,2,5) && marks.put(cells,0,5));
        JAGE_CHECK(marks.clear(cells) && cells[0] == 0 && cells[2] == 8);
    };
    check.operator()<std::uint8_t>();
    check.operator()<std::uint32_t>();
}

JAGE_TEST(bank, a_kilometre_saves_only_the_rule_and_hand_work) {
    auto river = straight(8);
    const auto rule = rule_of();
    const auto plan = plan_bank(rule, 101, 57, bank_edges({}, {}, &river), {});
    JAGE_CHECK(plan.size() == 17);
    std::size_t count = 0, bytes = 0;
    std::set<std::uint64_t> ids;
    std::set<unsigned> seen;
    bool left = false, right = false, wet = false, dry = false, gravel = false, grass = false;
    for (const auto& [cell, tile] : plan) {
        const auto chunk = lay_bank(rule, tile, {}, {}, 64);
        count += chunk.pieces.size();
        for (auto p : chunk.pieces) {
            JAGE_CHECK(ids.insert(p.id).second);
            JAGE_CHECK(p.position.z >= float(cell.z*64) && p.position.z < float((cell.z+1)*64));
            seen.insert(p.band);
            left |= p.position.x < 32; right |= p.position.x > 32;
            wet |= std::abs(p.position.x - 32) < 4; dry |= std::abs(p.position.x - 32) > 4;
        }
        for (auto m : chunk.marks) {
            gravel |= !rule.bands[m.band].layer.empty();
            grass |= !rule.bands[m.band].plant.empty();
        }
        auto data = bank_bytes(chunk);
        bytes += data.size();
        BankChunk back;
        JAGE_CHECK(read_bank_chunk(data, rule, back) && bank_bytes(back) == data);
        data.pop_back();
        JAGE_CHECK(!read_bank_chunk(data, rule, back));
    }
    JAGE_CHECK(count > 1000 && left && right && wet && dry && gravel && grass && seen.contains(0) && seen.contains(1) && seen.contains(2));
    Water water;
    water.bank_rule = schema::intern("mountain-stream");
    water.bank_seed = 57;
    BankEdits changes;
    if (!ids.empty()) changes[*ids.begin()].removed = true;
    water.bank_edits = schema::intern(write_bank_edits(changes));
    link_water_components();
    const auto* type = schema::find_type("Water");
    JAGE_CHECK(type != nullptr);
    if (!type) return;
    const auto saved = core::json::write(schema::to_json(*type, &water, scene::scene_ref_codec())).size() + bank_preset("mountain-stream").size();
    std::printf("    1 km: %zu stones, %zu bytes packed, %zu bytes of bank input\n", count, bytes, saved);
    JAGE_CHECK(saved < 1000000 && saved < bytes);
}

JAGE_TEST(bank, band_bounds_density_seed_and_sink_are_reproducible) {
    std::string error;
    BankRule rule;
    JAGE_CHECK(read_bank(R"({"version":1,"bands":[{"prefabs":["round"],"distance":[-1,2],"spacing":0.6,"density":1,"scale":[0.3,0.3],"sink":0.1,"fade":0}]})",rule,error));
    if (rule.bands.empty()) return;
    const auto ring = bank_edges(scene::Mat4::translation(32,0,32),{24,2,24},nullptr);
    const auto laid = [&](std::uint64_t body, std::uint32_t seed) {
        const auto plan = plan_bank(rule,body,seed,ring,{});
        return plan.empty() ? BankChunk{} : lay_bank(rule,plan.begin()->second,{});
    };
    const auto full = laid(613,6);
    JAGE_CHECK(!full.pieces.empty() && bank_bytes(full) == bank_bytes(laid(613,6)));
    for (auto p : full.pieces) {
        const float reach = std::max(std::abs(p.position.x-32),std::abs(p.position.z-32));
        JAGE_CHECK(reach >= 11 && reach <= 14 && p.position.y == 0.9f && p.scale == 0.3f);
    }
    const auto changed = laid(613,7);
    const auto other = laid(614,6);
    JAGE_CHECK(!changed.pieces.empty() && !other.pieces.empty());
    if (!full.pieces.empty() && !changed.pieces.empty() && !other.pieces.empty())
        JAGE_CHECK(full.pieces.front().id != changed.pieces.front().id && full.pieces.front().id != other.pieces.front().id);
    rule.bands.front().density = 0;
    JAGE_CHECK(laid(613,6).pieces.empty());
    JAGE_CHECK(!read_bank(R"({"version":1,"bands":[{"plant":"Grass","layer":"Gravel"}]})",rule,error));
    JAGE_CHECK(!read_bank(R"({"version":1,"bands":[{"prefabs":["prefabs/../a"]}]})",rule,error));
    BankEdits bad;
    JAGE_CHECK(!read_bank_edits(R"({"0000000000000001":null})",bad,error));
}

JAGE_TEST(bank, a_local_change_invalidates_only_the_banks_that_meet_it) {
    auto river = straight(8);
    const auto rule = rule_of();
    const auto plan = [&] { return plan_bank(rule, 123, 21, bank_edges({}, {}, &river), {}); };
    const auto before = plan();
    JAGE_CHECK(!before.empty());
    if (before.empty()) return;
    for (std::size_t i = 0; i < river.ring_stride; ++i) river.positions[i].x += 2;
    const auto moved = plan();
    river.positions[0].y += 1;
    const auto raised = plan();
    river.positions[0].x -= 1;
    const auto wider = plan();
    const auto changed = [](const BankPlan& a, const BankPlan& b) {
        return std::count_if(a.begin(), a.end(), [&](const auto& p) { return !b.contains(p.first) || b.at(p.first).source != p.second.source; });
    };
    JAGE_CHECK(changed(before,moved) == 2 && changed(moved,raised) == 2 && changed(raised,wider) == 2);
    const auto& last = before.rbegin()->second;
    const auto first = bank_bytes(lay_bank(rule,last,{}));
    (void)lay_bank(rule,before.begin()->second,{});
    JAGE_CHECK(first == bank_bytes(lay_bank(rule,wider.rbegin()->second,{})));
}

JAGE_TEST(bank, four_shores_keep_a_move_a_hole_and_an_addition) {
    const auto rule = rule_of("lake-shore");
    const auto shape = bank_edges(scene::Mat4::translation(32,0,32), {40,2,40}, nullptr);
    auto plan = plan_bank(rule, 91, 73, shape, {});
    JAGE_CHECK(plan.size() == 1 && shape.size() == 4);
    if (plan.empty()) return;
    const auto chunk = lay_bank(rule, plan.begin()->second, {});
    bool north = false, south = false, west = false, east = false;
    for (const auto& p : chunk.pieces) {
        north |= p.position.z < 14; south |= p.position.z > 50;
        west |= p.position.x < 14; east |= p.position.x > 50;
    }
    JAGE_CHECK(north && south && west && east && chunk.pieces.size() > 2);
    if (chunk.pieces.size() < 2) return;
    auto moved = chunk.pieces[0], gone = chunk.pieces[1];
    moved.position.x = 93;
    auto added = moved; added.id = 0x123456789abcULL; added.position.z += 2;
    BankEdits changes{{moved.id,{moved,false}}, {gone.id,{gone,true}}, {added.id,{added,false}}}, back;
    std::string error;
    JAGE_CHECK(read_bank_edits(write_bank_edits(changes), back, error));
    std::size_t found = 0;
    for (const auto& [cell, tile] : plan_bank(rule, 91, 73, shape, back)) {
        for (auto p : lay_bank(rule, tile, back).pieces) {
            JAGE_CHECK(p.id != gone.id);
            if (p.id == moved.id || p.id == added.id) { JAGE_CHECK(cell.x == 1 && p.position.x == 93); ++found; }
        }
    }
    JAGE_CHECK(found == 2);
    changes[moved.id].prefab = "round";
    changes[added.id].prefab = "broken";
    water::detail::BankBody body;
    body.id = 91;
    body.matrix = scene::Mat4::translation(32,0,32);
    body.water.size = {40,2,40};
    body.water.bank_edits = schema::intern(write_bank_edits(changes));
    for (auto name : {"built-quay",""}) {
        body.water.bank_rule = schema::intern(name);
        water::detail::Layout layout;
        JAGE_CHECK(water::detail::build_bank(body,{},nullptr,layout,error));
        found = 0;
        for (const auto& pair : layout.chunks) for (const auto& p : pair.second->pieces) {
            JAGE_CHECK(p.id != gone.id);
            if (p.id == added.id || p.id == moved.id) {
                const auto* model = water::detail::piece_model(layout,p);
                JAGE_CHECK(model && *model == changes.at(p.id).prefab && p.position.x == 93);
                ++found;
            } else JAGE_CHECK(*name != 0);
        }
        JAGE_CHECK(found == 2);
    }
}

JAGE_TEST(bank, resident_tiles_arrive_in_either_order_and_skip_holes) {
    water::detail::BankBody body;
    body.id = 265;
    body.water.bank_rule = schema::intern("meadow-river");
    body.water.size = {36,2,24};
    body.matrix = scene::Mat4::translation(64,0,32);
    water::detail::BankContext ctx;
    ctx.streamed = ctx.terrain.set = true;
    ctx.terrain.samples = 65;
    ctx.terrain.quantum = 0.125;
    ctx.grid.cell = 64;
    ctx.grid.count_x = 2;
    water::detail::Layout layout;
    std::string error;
    JAGE_CHECK(water::detail::build_bank(body,ctx,nullptr,layout,error));
    JAGE_CHECK(layout.plan.size() == 2 && layout.chunks.empty());
    const std::vector<std::uint16_t> heights(67*67,8);
    std::vector<std::uint8_t> surface(66*66);
    const auto arrive = [&](int x) { return water::detail::from_tile(layout,{x,0},ctx.terrain,heights,surface); };
    const auto right = arrive(1);
    const auto left = arrive(0);
    JAGE_CHECK(!left.pieces.empty() && !right.pieces.empty() && !right.marks.empty());
    JAGE_CHECK(bank_bytes(left) == bank_bytes(arrive(0)) && bank_bytes(right) == bank_bytes(arrive(1)));
    auto edges = bank_edges(body.matrix,body.water.size,nullptr);
    std::reverse(edges.begin(),edges.end());
    const auto plan = plan_bank(layout.rule,body.id,body.water.bank_seed,edges,{},&ctx.grid);
    JAGE_CHECK(plan.size() == 2 && plan.begin()->second.source == left.source);
    std::fill(surface.begin(),surface.end(),std::uint8_t{255});
    const auto empty = arrive(0);
    JAGE_CHECK(empty.pieces.empty() && empty.marks.empty());
}

JAGE_TEST(bank, bend_and_ground_control_the_band) {
    for (auto name : {"meadow-river", "built-quay", "lake-shore", "mountain-stream"}) JAGE_CHECK(!rule_of(name).bands.empty());
    BankRule bad;
    std::string error;
    JAGE_CHECK(!read_bank(R"({"version":1,"bands":[{"prefabs":["round"],"density":2}]})", bad, error));
    JAGE_CHECK(!bank_name("../path"));
    spline::SweepMesh bend;
    bend.ring_count = 3; bend.ring_stride = 2;
    bend.positions = {{10,1,6},{14,1,6},{10,1,32},{14,1,28},{56,1,32},{56,1,28}};
    auto edges = bank_edges({}, {}, &bend);
    JAGE_CHECK(edges.size() == 4 && edges[0].bend == Bend::Outer && edges[1].bend == Bend::Inner);
    auto rule = rule_of();
    const auto plan = plan_bank(rule, 24, 8, edges, {});
    JAGE_CHECK(!plan.empty());
    if (plan.empty()) return;
    const auto& t = plan.begin()->second;
    const auto flat = lay_bank(rule, t, {});
    const auto steep = lay_bank(rule, t, {}, [](double, double, BankGround& g) { g = {2,{0,1,1}}; return true; }, 64);
    const auto cliff = [](auto p) { return p.band == 4; };
    JAGE_CHECK(std::none_of(flat.pieces.begin(),flat.pieces.end(),cliff) && std::any_of(steep.pieces.begin(),steep.pieces.end(),cliff));
    for (auto p : steep.pieces) JAGE_CHECK(p.position.y < 2 && p.rotation.x*p.rotation.x + p.rotation.z*p.rotation.z > 0.1f);
    for (auto m : steep.marks) JAGE_CHECK(rule.bands[m.band].plant.empty());
    JAGE_CHECK(lay_bank(rule,t,{},[](double,double,BankGround&) { return false; }).pieces.empty());
}
}  // namespace
