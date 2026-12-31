// vfx.graph_gpu (manual 49, "The GPU form"): generated programs, their compiles for Metal, SPIR-V and D3D12, the device's simulation, the
// renderer's draws and the shader census.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "graph_fixtures.hpp"
#include "graph_batch.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/vfx.hpp"

namespace {
namespace g = jage::vfx::graph;
namespace tg = jage::vfx::test_graphs;
namespace v = jage::vfx;

g::Program compiled(const g::Graph& graph) {
    g::Program p;
    const bool ok = g::compile(graph, g::CompileOptions{}, p);
    if (!ok)
        for (const g::Issue& i : p.issues) std::printf("    issue %s: %s\n", i.node.c_str(), i.message.c_str());
    JAGE_CHECK(ok);
    return p;
}
g::GpuProgram generated(const g::Graph& graph, const g::Program& p, std::uint32_t system = 0) {
    g::GpuProgram gp;
    const bool ok = g::generate_gpu(graph, p, system, gp);
    if (!ok)
        for (const g::Issue& i : gp.issues) std::printf("    %s: %s\n", i.node.c_str(), i.message.c_str());
    JAGE_CHECK(ok);
    return gp;
}
std::uint32_t word(const std::vector<float>& f, std::size_t at) { std::uint32_t u; std::memcpy(&u, &f[at], 4); return u; }
bool alive(const g::GpuProgram& gp, const std::vector<float>& state, std::uint32_t slot) { return word(state, (static_cast<std::size_t>(slot) * gp.rows + gp.alive_row) * 4 + gp.alive_lane) != 0; }
bool same(const std::vector<float>& a, const std::vector<float>& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * 4) == 0; }
bool live_record(const g::GpuProgram& gp, const std::vector<float>& records, std::uint32_t output, std::uint32_t slot) {
    return (word(records, (static_cast<std::size_t>(gp.output_base(output)) + slot * 4 + 3) * 4 + 2) & 4u) != 0;
}
// the frame of a burst at the start, then frames without spawns
std::vector<v::GraphProbeFrame> frames(std::uint32_t spawn, int count, float dt) {
    std::vector<v::GraphProbeFrame> out;
    for (int f = 0; f < count; ++f) {
        v::GraphProbeFrame fr;
        fr.first_serial = f == 0 ? 0 : spawn;
        fr.spawn = f == 0 ? spawn : 0;
        fr.seed = 1234;
        fr.dt = dt;
        fr.total = dt * static_cast<float>(f + 1);
        out.push_back(fr);
    }
    return out;
}
// the frame values: each frame section register the property block reads, set by the leaf operations these effects use
std::vector<float> props(const g::Program& p, float dt) {
    std::vector<float> out(static_cast<std::size_t>(p.properties.slots) * 4, 0.0f);
    for (const g::FrameValue& fv : p.properties.frame_values) {
        const g::Op& op = p.frame.ops[fv.reg];
        std::vector<float> lanes(fv.width, 0.0f);
        if (op.code == g::Opcode::DeltaTime) lanes[0] = dt;
        else if (op.code == g::Opcode::Const)
            for (std::uint32_t k = 0; k < fv.width; ++k) lanes[k] = static_cast<float>(p.constants[op.imm].value[std::min<std::size_t>(k, p.constants[op.imm].value.size() - 1)]);
        else if (op.code == g::Opcode::Camera) { lanes = {0, 0, 10}; lanes.resize(fv.width, 0.0f); }
        else if (op.code == g::Opcode::LocalToWorld) for (std::uint32_t k = 0; k < 16 && k < fv.width; ++k) lanes[k] = k % 5 == 0 ? 1.0f : 0.0f;
        for (std::uint32_t k = 0; k < fv.width; ++k) {
            const std::uint32_t at = fv.width > 4 ? (fv.slot + k / 4) * 4 + k % 4 : fv.slot * 4 + fv.lane + k;
            if (at < out.size()) out[at] = lanes[k];
        }
    }
    return out;
}
std::vector<v::GraphProbeFrame> with_inputs(std::vector<v::GraphProbeFrame> fs, const g::Program& p) {
    for (v::GraphProbeFrame& f : fs) {
        f.props = props(p, f.dt);
        f.tables = g::gpu_tables(p);
    }
    return fs;
}
}  // namespace

// every fixture's systems generate; the operations without a GPU form are exactly those of the parts that bring their data
JAGE_TEST(graph_gpu, every_fixture_generates_and_only_the_named_operations_have_no_gpu_form) {
    for (const tg::Named& n : tg::all()) {
        const g::Graph graph = n.make();
        const g::Program p = compiled(graph);
        for (std::uint32_t s = 0; s < p.systems.size(); ++s) {
            const g::GpuProgram gp = generated(graph, p, s);
            JAGE_CHECK(gp.issues.empty() && gp.source.find("import vfx_sim;") != std::string::npos && gp.buffers.size() == 7);
        }
    }
    std::vector<std::string> without;
    for (std::size_t i = 0; i < g::opcode_table().size(); ++i)
        if (!g::has_gpu_form(static_cast<g::Opcode>(i))) without.emplace_back(g::opcode_table()[i].name);
    const std::vector<std::string> expected = {"load_property", "asset_handle", "world_to_local", "view_matrix", "camera", "gust_row"};
    JAGE_CHECK(without == expected);
    // a parent and its child agree on one event buffer
    tg::Builder b("events");
    b.lifetime(R"({"value": [1]})");
    const std::string trigger = b.block(b.update, "TriggerEventOnDie");
    std::string event, child, child_out, error;
    JAGE_CHECK(g::add_context(b.g, "GPUEvent", 1, 0, tg::json("{}"), event, error) && g::add_context(b.g, "Initialize", 1, 1, tg::json("{}"), child, error));
    JAGE_CHECK(g::add_context(b.g, "OutputQuad", 1, 2, tg::json("{}"), child_out, error));
    JAGE_CHECK(g::connect_flow(b.g, trigger, 0, event, 0, error) && g::connect_flow(b.g, event, 0, child, 0, error) && g::connect_flow(b.g, child, 0, child_out, 0, error));
    const g::Program p = compiled(b.g);
    g::GpuProgram gp;
    JAGE_CHECK(g::generate_gpu(b.g, p, 0, gp));
    g::GpuProgram child_program;
    JAGE_CHECK(g::generate_gpu(b.g, p, 1, child_program));
    JAGE_CHECK(gp.triggers.size() == 1 && child_program.event_slots == gp.capacity);
    JAGE_CHECK(gp.event_vectors > 0 && gp.event_vectors == child_program.event_vectors);
    if (jage::shaders::compiler_available()) {
        for (const char* target : {"metal", "spirv", "hlsl"}) {
            std::string report;
            JAGE_CHECK(v::check_graph_program(gp, target, "", report, error));
            JAGE_CHECK(v::check_graph_program(child_program, target, "", report, error));
        }
    }
    // an OutputMesh writes its records as a quad output does
    tg::Builder m("meshes", "{}", 0);
    m.lifetime(R"({"value": [1]})");
    std::string mesh;
    JAGE_CHECK(g::add_context(m.g, "OutputMesh", 0, 3, tg::json(R"({"mesh": "00000000000c0be0"})"), mesh, error) && g::connect_flow(m.g, m.update, 0, mesh, 0, error));
    const g::Program pm = compiled(m.g);
    g::GpuProgram gm;
    JAGE_CHECK(g::generate_gpu(m.g, pm, 0, gm) && gm.issues.empty() && gm.outputs == 1);
}

// review M3: no text of the document enters the program; a line feed, a trailing backslash and a long name leave it as a plain one's
JAGE_TEST(graph_gpu, names_of_the_document_never_enter_the_program_text) {
    g::Graph plain = tg::basic(), odd = tg::basic();
    odd.name = "a\nb\\" + std::string(196, 'n');
    std::string init, error;
    for (const g::Node& n : odd.nodes) if (n.kind == "Initialize") init = n.id;
    JAGE_CHECK(g::set_setting(odd, init, "system", tg::json(R"("x\ny\\")"), error));
    const g::GpuProgram a = generated(plain, compiled(plain)), b = generated(odd, compiled(odd));
    JAGE_CHECK(odd.name.size() == 200 && a.source == b.source && a.hash == b.hash);
    const std::string head = "// VFX graph program (manual 49, \"The GPU form\"): GPU form " + std::to_string(g::kGpuFormVersion) + ", compiler " + std::to_string(g::kCompilerVersion) + "\nimport vfx_sim;\n";
    JAGE_CHECK(b.source.rfind(head, 0) == 0 && b.source.find("x\ny") == std::string::npos);
    if (!jage::shaders::compiler_available()) return;
    std::string report;
    JAGE_CHECK(v::check_graph_program(b, "metal", "", report, error));
}

// a legal capacity with many outputs is refused before a 32-bit size could wrap
JAGE_TEST(graph_gpu, a_system_past_the_gpu_forms_sizes_is_refused_at_its_initialize) {
    tg::Builder b("big", R"({"capacity": 16777216})", 61);
    b.lifetime(R"({"value": [1]})");
    const g::Program p = compiled(b.g);
    g::GpuProgram gp;
    JAGE_CHECK(!g::generate_gpu(b.g, p, 0, gp));
    JAGE_CHECK(std::any_of(gp.issues.begin(), gp.issues.end(), [&](const g::Issue& i) { return i.node == b.init && i.message.find("exceed the GPU form's") != std::string::npos; }));
    tg::Builder c("many", R"({"capacity": 16})", 64);
    c.lifetime(R"({"value": [1]})");
    const g::Program pc = compiled(c.g);
    JAGE_CHECK(!g::generate_gpu(c.g, pc, 0, gp));
    JAGE_CHECK(std::any_of(gp.issues.begin(), gp.issues.end(), [&](const g::Issue& i) { return i.node == c.init && i.message.find("more than the GPU form's 63") != std::string::npos; }));
}

// review M2: an update the renderer has not simulated stays and merges into the next: seconds and spawns add, shifts compose, events follow
JAGE_TEST(graph_gpu, an_update_the_renderer_did_not_simulate_merges_into_the_next) {
    jage::ecs::World w;
    v::System& sys = v::system_for(w);
    const jage::ecs::Entity e = w.create();
    g::GpuProgram rows;
    rows.source_rows = 1;
    v::GraphGpuUpdate a;
    a.entity = e;
    a.spawn = 10;
    a.dt = 0.1f;
    a.update = 1;
    a.shifted = true;
    a.shift = jage::scene::Mat4::translation(1, 0, 0);
    a.sources = g::gpu_sources(rows, {g::SourceEvent{0, 10, {1, 2, 3, 4}}});
    sys.submit_graph_update(a);
    sys.update(1.0f / 60.0f, 1);
    JAGE_CHECK(sys.graph_updates().size() == 1);
    v::GraphGpuUpdate b = a;
    b.first_serial = 10;
    b.spawn = 5;
    b.dt = 0.2f;
    b.update = 2;
    b.shift = jage::scene::Mat4::translation(0, 2, 0);
    b.sources = g::gpu_sources(rows, {g::SourceEvent{0, 5, {5, 6, 7, 8}}});
    sys.submit_graph_update(b);
    JAGE_CHECK(sys.graph_updates().size() == 1);
    const v::GraphGpuUpdate& m = sys.graph_updates()[0];
    std::uint32_t events = 0, second = 0;
    std::memcpy(&events, &m.sources[0], 4);
    std::memcpy(&second, &m.sources[12], 4);
    JAGE_CHECK(m.first_serial == 0 && m.spawn == 15 && std::fabs(m.dt - 0.3f) < 1e-6f && m.update == 2 && m.shifted && m.shift.m[12] == 1 && m.shift.m[13] == 2);
    JAGE_CHECK(events == 2 && second == 10 && m.sources[16] == 5 && m.sources[8] == 1);
    sys.consume_graph_update(e, 0, 2);
    sys.update(1.0f / 60.0f, 1);
    JAGE_CHECK(sys.graph_updates().empty());
    v::release_system(w);
}

// the derivation: equal documents give equal text, a changed input another hash and file
JAGE_TEST(graph_gpu, the_generated_text_is_deterministic_and_follows_the_document) {
    const g::Graph a = tg::basic(), b = tg::basic();
    const g::GpuProgram ga = generated(a, compiled(a)), gb = generated(b, compiled(b));
    JAGE_CHECK(ga.source == gb.source && ga.hash == gb.hash && ga.hash != 0);
    g::Graph c = tg::basic();
    std::string life;
    for (const g::Node& n : c.nodes) if (n.kind == "SetAttribute" && n.setting("attribute") == "lifetime") life = n.id;
    std::string error;
    JAGE_CHECK(g::set_input(c, life, "value", tg::json(R"({"value": [3]})"), error));
    const g::GpuProgram gc = generated(c, compiled(c));
    JAGE_CHECK(gc.hash != ga.hash);
    std::string path;
    JAGE_CHECK(v::write_graph_program(ga, path, error));
    char name[40];
    std::snprintf(name, sizeof name, "vg_%016llx.slang", static_cast<unsigned long long>(ga.hash));
    std::string text;
    JAGE_CHECK(path.ends_with(std::string("vfx/") + name) && jage::platform::read_text(path, text) && text == ga.source);
    JAGE_CHECK(ga.capacity == 256 && ga.outputs == 1 && ga.rows >= 2 && ga.state_vectors() == ga.capacity * ga.rows);
}

// One generated text compiles for Metal, SPIR-V and D3D12 (DXIL where DXC runs, HLSL elsewhere), and texture handles come
// from the property block, so the low profile finds no resource index that differs per particle
JAGE_TEST(graph_gpu, every_fixture_compiles_for_metal_spirv_and_d3d12_and_the_low_profile_finds_no_non_uniform_index) {
    if (!jage::shaders::compiler_available()) { std::printf("    no shader compiler in this build\n"); return; }
    std::vector<const char*> targets = {"metal", "spirv", "hlsl"};
#ifdef _WIN32
    targets.push_back("dxil");
#endif
    for (const tg::Named& n : tg::all()) {
        const g::Graph graph = n.make();
        const g::Program p = compiled(graph);
        const g::GpuProgram gp = generated(graph, p);
        for (const char* t : targets) {
            std::string report, error;
            const bool ok = v::check_graph_program(gp, t, "", report, error);
            if (!ok) std::printf("    %s %s: %s\n", n.name, t, error.c_str());
            JAGE_CHECK(ok);
        }
    }
    // texture handles reach the GPU form from the property block with the runtime's asset binding: a 2D texture samples
    // at an explicit level on every target and the low profile, a cube map stays refused at its node
    tg::Builder b("g_texture");
    b.lifetime(R"({"value": [1]})");
    std::string prop, error;
    JAGE_CHECK(g::add_property(b.g, "texture2d", "Flame", prop, error));
    const std::string get = b.node("Property", "{\"property\": \"" + prop + "\"}"), sample = b.node("SampleTexture2D"), pos = b.node("GetAttribute", R"({"attribute": "position"})");
    const std::string swz = b.node("Swizzle", R"({"mask": "xy"})");
    b.wire(get, "value", sample, "texture");
    b.wire(pos, "value", swz, "x");
    b.wire(swz, "out", sample, "uv");
    const std::string colour = b.block(b.outputs[0], "SetAttribute", R"({"attribute": "color"})");
    b.wire(sample, "out", colour, "value");
    const g::GpuProgram textured = generated(b.g, compiled(b.g));
    JAGE_CHECK(textured.source.find("WaveReadLaneFirst") == std::string::npos);
    JAGE_CHECK(textured.source.find("gProps[gFrames[0].offsets.z") != std::string::npos);
    JAGE_CHECK(textured.ok && textured.source.find("import bindless;") != std::string::npos && textured.source.find("sample_bindless_level(") != std::string::npos);
    for (const char* t : targets) {
        std::string report;
        const bool ok = v::check_graph_program(textured, t, "", report, error);
        if (!ok) std::printf("    g_texture %s: %s\n", t, error.c_str());
        JAGE_CHECK(ok);
    }
    {
        std::string report;
        JAGE_CHECK(v::check_graph_program(textured, "spirv", "low", report, error));
    }
    // the samplers: meshes and point caches, 3D and cube textures, the signed distance and vector fields, the scene's depth
    // and colour compile on every target and the low profile, with the handles from the property block uniform per dispatch
    for (const g::Graph& sg : {tg::samplers(), tg::gpu_samplers()}) {
        const g::GpuProgram sp = generated(sg, compiled(sg));
        JAGE_CHECK(sp.samples && sp.source.find("import vfx_graph_sample;") != std::string::npos && sp.buffers.size() == 9);
        for (const char* t : targets) {
            std::string report;
            const bool ok = v::check_graph_program(sp, t, "", report, error);
            if (!ok) std::printf("    %s %s: %s\n", sg.name.c_str(), t, error.c_str());
            JAGE_CHECK(ok);
        }
        std::string report;
        JAGE_CHECK(v::check_graph_program(sp, "spirv", "low", report, error));
        std::printf("    %s low profile:\n%s", sg.name.c_str(), report.c_str());
        JAGE_CHECK(report.find(" 1 non-uniform") == std::string::npos);
    }
    const g::Graph gs = tg::gpu_samplers();
    const g::GpuProgram gsp = generated(gs, compiled(gs));
    JAGE_CHECK(gsp.depth && gsp.color);
    // the low profile: no resource index differs per particle
    const g::Graph graph = tg::forces();
    const g::GpuProgram gp = generated(graph, compiled(graph));
    std::string report;
    JAGE_CHECK(v::check_graph_program(gp, "spirv", "low", report, error));
    std::printf("    low profile:\n%s", report.c_str());
    JAGE_CHECK(report.find("csSimulate: ") != std::string::npos && report.find(" 0 non-uniform") != std::string::npos && report.find(" 1 non-uniform") == std::string::npos);
}

// one frame spawns a burst into its slots, every spawned particle lives in the sphere, the next frames age them and the lifetime reaps them;
// the same frames give the same bits
JAGE_TEST(graph_gpu, the_device_spawns_ages_and_reaps_a_burst_and_repeats_its_bits) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-gpu", true, "the VFX graph's GPU form");
    if (!dev) return;
    const g::Graph graph = tg::basic();
    const g::Program p = compiled(graph);
    const g::GpuProgram gp = generated(graph, p);
    v::GraphProbeResult one, again, later, gone;
    std::string error;
    const bool ok = v::run_graph_probe(*dev, gp, with_inputs(frames(100, 1, 1.0f / 60.0f), p), one, error);
    if (!ok && error.find("does not run on it") != std::string::npos) { std::printf("    %s\n", error.c_str()); return; }
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
    std::uint32_t born = 0, live = 0;
    bool inside = true;
    const g::StoredAttribute* position = nullptr;
    for (const g::StoredAttribute& s : p.systems[0].layout.attributes) if (s.name == "position") position = &s;
    for (std::uint32_t i = 0; i < gp.capacity; ++i) {
        born += alive(gp, one.state, i) ? 1 : 0;
        live += live_record(gp, one.records, 0, i) ? 1 : 0;
        if (i < 100 && position != nullptr) {
            const std::size_t at = (static_cast<std::size_t>(i) * gp.rows + position->row) * 4 + position->lane;
            const float r = std::sqrt(one.state[at] * one.state[at] + one.state[at + 1] * one.state[at + 1] + one.state[at + 2] * one.state[at + 2]);
            inside = inside && std::isfinite(r) && r <= 1.0f + 2.0f / 60.0f + 1e-4f;
        }
    }
    std::printf("    %u of %u slots alive after the burst, %u live records\n", born, gp.capacity, live);
    JAGE_CHECK(born == 100 && live == 100 && alive(gp, one.state, 99) && !alive(gp, one.state, 100) && inside);
    JAGE_CHECK(v::run_graph_probe(*dev, gp, with_inputs(frames(100, 1, 1.0f / 60.0f), p), again, error));
    JAGE_CHECK(same(again.state, one.state) && same(again.records, one.records));
    JAGE_CHECK(v::run_graph_probe(*dev, gp, with_inputs(frames(100, 60, 1.0f / 60.0f), p), later, error));
    v::GraphProbeResult later_again;
    JAGE_CHECK(v::run_graph_probe(*dev, gp, with_inputs(frames(100, 60, 1.0f / 60.0f), p), later_again, error) && same(later.state, later_again.state) && same(later.records, later_again.records));
    bool moved = false;
    if (position != nullptr) moved = later.state[position->row * 4 + position->lane + 1] < one.state[position->row * 4 + position->lane + 1];
    JAGE_CHECK(alive(gp, later.state, 0) && moved);
    JAGE_CHECK(v::run_graph_probe(*dev, gp, with_inputs(frames(100, 130, 1.0f / 60.0f), p), gone, error));
    std::uint32_t left = 0;
    for (std::uint32_t i = 0; i < gp.capacity; ++i) left += alive(gp, gone.state, i) || live_record(gp, gone.records, 0, i) ? 1 : 0;
    JAGE_CHECK(left == 0);
}

// every fixture runs on the device with finite state; three outputs each write their own records with their own axes
JAGE_TEST(graph_gpu, every_fixture_runs_on_the_device_and_each_output_writes_its_own_records) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-gpu", true, "the VFX graph's GPU form");
    if (!dev) return;
    for (const tg::Named& n : tg::all()) {
        const g::Graph graph = n.make();
        const g::Program p = compiled(graph);
        const g::GpuProgram gp = generated(graph, p);
        v::GraphProbeResult r;
        std::string error;
        const bool ok = v::run_graph_probe(*dev, gp, with_inputs(frames(40, 10, 1.0f / 60.0f), p), r, error);
        if (!ok && error.find("does not run on it") != std::string::npos) return;
        if (!ok) std::printf("    %s: %s\n", n.name, error.c_str());
        JAGE_CHECK(ok);
        bool finite = true;
        std::uint32_t born = 0;
        for (std::uint32_t i = 0; i < gp.capacity; ++i) {
            if (!alive(gp, r.state, i)) continue;
            ++born;
            for (std::uint32_t k = 0; k < gp.rows * 4; ++k) finite = finite && std::isfinite(r.state[static_cast<std::size_t>(i) * gp.rows * 4 + k]);
        }
        std::printf("    %s: %u alive of 40, %u rows a slot\n", n.name, born, gp.rows);
        JAGE_CHECK(finite && born > 0);
        if (std::string(n.name) != "g_orient") continue;
        JAGE_CHECK(gp.outputs == 3);
        bool distinct = false;
        for (std::uint32_t o = 0; o < 3; ++o) JAGE_CHECK(live_record(gp, r.records, o, 0) == alive(gp, r.state, 0));
        const std::size_t r0 = static_cast<std::size_t>(gp.output_base(0)) * 4, r2 = static_cast<std::size_t>(gp.output_base(2)) * 4;
        for (std::size_t k = 0; k < 16; ++k) distinct = distinct || r.records[r0 + k] != r.records[r2 + k];
        JAGE_CHECK(distinct);
    }
}

// review M1: a world-space system collides with the depth where its particles are, not where the emitter's matrix would move them
JAGE_TEST(graph_gpu, a_world_space_system_collides_with_the_depth_at_its_particles) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-gpu", true, "the VFX graph's depth collision");
    if (!dev) return;
    tg::Builder b("g_depth", R"({"capacity": 64, "space": "world"})");
    b.lifetime(R"({"value": [1]})");
    const std::string at = b.block(b.init, "SetAttribute", R"({"attribute": "position"})");
    b.input(at, "value", R"({"value": [-3, 0, -6]})");
    const std::string collide = b.block(b.update, "CollideDepth");
    b.input(collide, "lifetime_loss", R"({"value": [1]})");
    const g::Program p = compiled(b.g);
    const g::GpuProgram gp = generated(b.g, p);
    JAGE_CHECK(gp.depth);
    std::vector<v::GraphProbeFrame> fs = with_inputs(frames(1, 1, 1.0f / 60.0f), p);
    v::GraphProbeFrame& f = fs[0];
    // the emitter 8 m to the right; an orthographic depth camera at the origin looking down -z: 5.5 m on the left half, 50 m on the right
    f.local_to_world = jage::scene::Mat4::translation(8, 0, 0);
    f.depth = {5.5f, 5.5f, 50.0f, 50.0f};
    f.depth_width = 4; f.depth_height = 1; f.depth_row = 4;
    f.depth_view_projection = jage::scene::Mat4{};
    f.depth_view_projection.m[0] = 0.1f; f.depth_view_projection.m[5] = 0.1f; f.depth_view_projection.m[10] = 0.0f;
    f.depth_orthographic = true;
    f.depth_ortho_half = 10;
    v::GraphProbeResult r;
    std::string error;
    const bool ok = v::run_graph_probe(*dev, gp, fs, r, error);
    if (!ok && error.find("does not run on it") != std::string::npos) return;
    JAGE_CHECK(ok);
    if (ok) tg::check_batch(*dev, {&gp, 1}, {&fs, 1}, {&r, 1});
    std::printf("    the particle at x -3 is %s after its frame\n", alive(gp, r.state, 0) ? "alive" : "dead (hit the surface 5.5 m away, its lifetime lost)");
    JAGE_CHECK(!alive(gp, r.state, 0) && !live_record(gp, r.records, 0, 0));
}

// a submitted graph system is simulated in vfx-simulate and drawn in vfx-expand: the picture differs from the scene without it
JAGE_TEST(graph_gpu, the_renderer_simulates_and_draws_a_submitted_graph_system) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-gpu", true, "the VFX graph's GPU form");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    if (!v::gpu_simulates(rn)) { std::printf("    %s runs no GPU simulation\n", dev->capabilities().device_name.c_str()); v::detach_renderer(rn); return; }
    const g::Graph graph = tg::basic();
    const g::Program p = compiled(graph);
    const auto gp = std::make_shared<g::GpuProgram>(generated(graph, p));
    auto render = [&](bool with, std::vector<std::uint8_t>& img) {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        v::System& sys = v::system_for(w);
        sys.set_gpu(true);
        jage::scene::TransformSystem t;
        const jage::ecs::Entity entity = w.create();
        for (int f = 0; f < 6; ++f) {
            (void)t.update(w);
            sys.update(1.0f / 60.0f, 1);
            if (with) {
                v::GraphGpuUpdate u;
                u.entity = entity;
                u.program = gp;
                u.first_serial = f == 0 ? 0 : 200;
                u.spawn = f == 0 ? 200 : 0;
                u.live_first = 0;
                u.live = 200;
                u.dt = 1.0f / 60.0f;
                u.total = static_cast<float>(f + 1) / 60.0f;
                u.seed = 7;
                u.local_to_world = jage::scene::Mat4::translation(0, 1.2f, 0.5f);
                u.props = props(p, u.dt);
                u.update = static_cast<std::uint64_t>(f + 1);
                u.bounds_min = {-3, -2, -2.5f};
                u.bounds_max = {3, 4, 3.5f};
                sys.submit_graph_update(u);
            }
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
        }
        v::release_system(w);
    };
    std::vector<std::uint8_t> without, with;
    render(false, without);
    render(true, with);
    std::size_t differ = 0;
    for (std::size_t i = 0; i < with.size() && i < without.size(); ++i) differ += with[i] != without[i] ? 1 : 0;
    std::printf("    %zu bytes of the picture differ with the graph system, records %llu bytes\n", differ, static_cast<unsigned long long>(v::particle_arena_bytes(rn).records));
    JAGE_CHECK(differ > 0 && v::particle_arena_bytes(rn).records > 0);
    // review S3: a system without an output (authoring) is taken and draws nothing, with no device error
    {
        tg::Builder bare("bare", "{}", 0);
        bare.lifetime(R"({"value": [1]})");
        const g::Program pb = compiled(bare.g);
        const auto gb = std::make_shared<g::GpuProgram>(generated(bare.g, pb));
        jage::ecs::World w;
        v::System& sys = v::system_for(w);
        sys.set_gpu(true);
        std::vector<std::uint8_t> img;
        for (int f = 0; f < 3; ++f) {
            sys.update(1.0f / 60.0f, 1);
            v::GraphGpuUpdate u;
            u.entity = w.create();
            u.program = gb;
            u.spawn = 8;
            u.live = 8;
            u.dt = 1.0f / 60.0f;
            u.update = static_cast<std::uint64_t>(f + 1);
            sys.submit_graph_update(u);
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
        }
        v::release_system(w);
        JAGE_CHECK(jage::rhi::gpu_error_text(*dev).empty());
    }
    v::detach_renderer(rn);
}

// review M2: a burst whose program's pipelines play still makes off the frame is kept: the frame that can simulate it draws it
JAGE_TEST(graph_gpu, a_burst_before_the_pipelines_are_made_is_drawn_once_they_are) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-gpu", true, "the VFX graph's GPU form");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    if (!v::gpu_simulates(rn)) { v::detach_renderer(rn); return; }
    const g::Graph graph = tg::basic();
    const g::Program p = compiled(graph);
    const auto gp = std::make_shared<g::GpuProgram>(generated(graph, p));
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    std::vector<std::uint8_t> without, img;
    JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), without, error));
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    const jage::ecs::Entity entity = w.create();
    const auto frame = [&](int f, bool burst) {
        sys.update(1.0f / 60.0f, 1);
        v::GraphGpuUpdate u;
        u.entity = entity;
        u.program = gp;
        u.first_serial = burst ? 0 : 200;
        u.spawn = burst ? 200 : 0;
        u.live = 200;
        u.dt = 1.0f / 60.0f;
        u.total = static_cast<float>(f + 1) / 60.0f;
        u.seed = 7;
        u.local_to_world = jage::scene::Mat4::translation(0, 1.2f, 0.5f);
        u.props = props(p, u.dt);
        u.update = static_cast<std::uint64_t>(f + 1);
        u.bounds_min = {-3, -2, -2.5f};
        u.bounds_max = {3, 4, 3.5f};
        sys.submit_graph_update(u);
        JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
    };
    // the burst's frame and a few more while the worker makes the pipelines, then the same frame until the renderer has taken the burst
    jage::rhi::set_lazy_pipelines_off_frame(*dev, true);
    frame(0, true);
    for (int f = 1; f < 4; ++f) frame(f, false);
    jage::rhi::set_lazy_pipelines_off_frame(*dev, false);
    const auto taken = [&] { return std::all_of(sys.graph_updates().begin(), sys.graph_updates().end(), [](const v::GraphGpuUpdate& u) { return u.consumed; }); };
    const std::int64_t give_up = jage::platform::monotonic_ns() + 60'000'000'000;
    while (!taken() && jage::platform::monotonic_ns() < give_up) JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
    JAGE_CHECK(taken());
    for (int f = 4; f < 6; ++f) frame(f, false);
    std::size_t differ = 0;
    for (std::size_t i = 0; i < img.size() && i < without.size(); ++i) differ += img[i] != without[i] ? 1 : 0;
    std::printf("    %zu bytes of the picture differ after the burst\n", differ);
    JAGE_CHECK(differ > 0);
    v::release_system(w);
    v::detach_renderer(rn);
}

// jage build's census: every system of every graph of the project, both entries, asked through the census queue
JAGE_TEST(graph_gpu, the_census_asks_every_graph_system_of_the_project) {
    const std::vector<std::string> components = jage::renderer::shader_census_components();
    JAGE_CHECK(std::find(components.begin(), components.end(), "ParticleGraph") != components.end());
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-graph-gpu", true, "the VFX graphs' census");
    if (!dev || !jage::shaders::compiler_available()) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir scratch("vfx-graph-census");
    const std::string dir = jage::platform::join(scratch.path(), "project");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(dir, "vfx")));
    std::string error;
    JAGE_CHECK(g::save_graph(jage::platform::join(dir, "vfx/fire.vfxgraph.json"), tg::orient(), error));
    JAGE_CHECK(g::save_graph(jage::platform::join(dir, "vfx/sparks.vfxgraph.json"), tg::basic(), error));
    const std::string log = jage::platform::join(dir, "requests.txt");
    jage::shaders::set_project_root(dir);
    jage::shaders::set_request_log(log);
    {
        jage::renderer::Renderer rn(*dev);
        JAGE_CHECK(rn.init(error));
        (void)rn.census(jage::renderer::test_scene_settings(), jage::renderer::ShaderCensus{});
    }
    jage::shaders::set_request_log("");
    jage::shaders::set_project_root("");
    std::string text;
    JAGE_CHECK(jage::platform::read_text(log, text));
    std::size_t asked = 0;
    for (std::size_t at = text.find("vg_"); at != std::string::npos; at = text.find("vg_", at + 1)) ++asked;
    std::printf("    %zu requests of generated graph programs\n", asked);
    const bool captured = !(dev->capabilities().compute && dev->capabilities().compute_buffers);
    JAGE_CHECK(captured ? asked == 0 : asked >= 4);
}
