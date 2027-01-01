// The world terrain, a graph that samples it and a Lit object in a program without the shader compiler, as a built game's player draws them (manual 28, "A request the pack lacks").
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/terrain/render.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/start.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../src/render_internal.hpp"

namespace tr = jage::terrain;
namespace rn = jage::renderer;
namespace sh = jage::shaders;
namespace p = jage::platform;

namespace {
constexpr std::uint32_t kSide = 32;
constexpr std::string_view kReduced = "JAGE_TERRAIN_REDUCED", kLitForward = "lit.slang\tfsLit<", kSampleCells = "JAGE_TERRAIN_SAMPLE_CELLS=1", kPackLacks = "is not in the game's shader pack: its draws";
enum class Shot { Terrain, Sampler, Lit };

float flat_ground(std::int64_t, std::int64_t, const void*) { return 0.0f; }

// What the renderer said about variants the pack lacks, from any thread.
struct Said {
    std::mutex mutex;
    std::vector<std::string> errors, warnings;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto& s = *static_cast<Said*>(user);
        const std::lock_guard lock(s.mutex);
        if (d.message.find(kPackLacks) == std::string_view::npos) return;
        if (d.severity == jage::core::Severity::Error) s.errors.emplace_back(d.message);
        if (d.severity == jage::core::Severity::Warning) s.warnings.emplace_back(d.message);
    }
    [[nodiscard]] std::vector<std::string> warned(std::string_view part) const {
        std::vector<std::string> out;
        for (const std::string& w : warnings) if (w.find(part) != std::string::npos) out.push_back(w);
        return out;
    }
};

struct Drawn {
    bool rendered = false;
    std::vector<std::uint8_t> pixels;
    std::vector<std::uint32_t> variants;  // of every bucket of the shot's own kind in the last frame
    std::uint64_t worker_stages = 0;
    int frames = 0;
    Said said;
};

bool centre_drawn(const std::vector<std::uint8_t>& px) {
    if (px.size() != static_cast<std::size_t>(kSide) * kSide * 4) return false;
    const std::uint8_t* c = &px[(static_cast<std::size_t>(kSide / 2) * kSide + kSide / 2) * 4];
    return !(c[0] == 255 && c[1] == 0 && c[2] == 255);
}

// A flat tile with stochastic layers in a frame of the low forms, bare or under a plate whose graph samples it, or a Lit cube in a frame with gi.bounce, from straight above; no shadow view, so only the forward pass asks a variant.
void draw(jage::rhi::Device& dev, Shot shot, bool threaded, Drawn& out, std::uint32_t samples = 0, bool dynamic_gi = false) {
    std::string error;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&Said::sink, &out.said);
    struct Restore {
        jage::core::DiagnosticSink sink;
        void* user;
        ~Restore() { jage::core::set_diagnostic_sink(sink, user); }
    } restore{previous, previous_user};
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return;
    tr::detail::Stage stage;
    rn::RenderSettings s = tr::detail::check_settings(kSide, kSide);
    std::unique_ptr<tr::TerrainRenderer> terrain;
    if (shot != Shot::Lit) {
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0", "l1"};
        jage::scene::WorldGrid wg;
        wg.cell = 512.0; wg.count_x = wg.count_z = 1;
        tr::WorldTiles tiles;
        if (!tiles.open_function(wt, wg, &flat_ground, nullptr, error)) return;
        tr::TerrainMaterial tm;
        tm.layers = tr::synthetic_layers(2, 32);
        tm.stochastic.enabled = true;
        terrain = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        tr::RenderTile tile;
        if (terrain == nullptr || !tiles.bake(0, 0, tile, error) || !terrain->add(std::move(tile), error)) return;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
        tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
        s.low_forms = true;
        s.shadow_filter = 1;
        s.terrain_shadows = false;
        if (shot == Shot::Sampler) {
            namespace j = jage::core::json;
            constexpr std::uint64_t kPlate = 3593;
            std::string text;
            j::Value look;
            j::ParseError bad;
            if (!p::read_text(p::join(JAGE_TERRAIN_FIXTURES, "terrain_at_position_unlit.material.json"), text) || !j::parse(text, look, bad)) return;
            if (j::Value* props = look.find("properties")) props->set("_Marker", j::Value(1.0));
            std::vector<std::string> issues;
            const auto plate = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
            stage.world.get<jage::scene::Transform>(plate)->position = {256, 1, 256};
            rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(plate);
            mr->mesh.id = kPlate;
            mr->material.id = kPlate;
            rnd.bind_mesh(kPlate, rnd.meshes().add_primitive("pack-fallback/plate", rn::make_plane(20.0f, 1)));
            rnd.bind_material(kPlate, rn::load_graph_material(rnd.materials(), rnd.textures(), "pack-fallback/sampler", look, JAGE_TERRAIN_FIXTURES, {}, issues));
            stage.world.advance_tick();
            if (!issues.empty()) return;
        }
    } else {
        constexpr std::uint64_t kCube = 3592;
        const auto cube = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
        rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(cube);
        mr->mesh.id = kCube;
        mr->material.id = rnd.create_material("pack-fallback/lit", rn::RuntimeMaterial("Lit"));
        rnd.bind_mesh(kCube, rnd.meshes().add_primitive("pack-fallback/cube", rn::make_cube(4)));
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 200.0f);
        tr::detail::aim(stage, {0, 10, 0}, {0, 0, 0}, {0, 0, -1});
        stage.world.advance_tick();
        s.shadows = false;
        s.scene_clipmap = rn::SceneClipmapTier::Low;
        s.gi_bounce = rn::GiBounce::Pixel;
    }
    if (samples != 0) {
        s.msaa = samples;
        s.gi_bounce = rn::GiBounce::Off;
        s.dynamic_gi = dynamic_gi;
        stage.world.get<rn::Camera>(stage.camera)->msaa = 4;
    }
    if (threaded) rnd.set_threaded_pipelines(true, 0, 0);
    // the worker's frames end with one that drew the surface in the environment it asked, nothing left in the making before it and nothing
    // asked by it, or when nothing is left and the surface still is not there
    int idle = 0;
    for (const int most = threaded ? 600 : 2; out.frames < most;) {
        const std::uint64_t left = rnd.threaded_jobs_unfinished(), asked = rnd.threaded_jobs_asked();
        if (!rnd.render_to_image(stage.world, s, out.pixels, error)) break;
        ++out.frames;
        if (!threaded) continue;
        const bool settled = left == 0 && rnd.threaded_jobs_asked() == asked && rnd.environment_shown() == rnd.environment_change();
        if (settled && centre_drawn(out.pixels)) break;
        idle = settled ? idle + 1 : 0;
        if (idle > 8) break;
        p::sleep_ns(5'000'000);
    }
    out.rendered = out.frames > 0 && error.empty();
    for (const rn::Bucket& b : rnd.buckets())
        if (shot == Shot::Lit || (shot == Shot::Sampler ? b.shader.starts_with("ShaderGraph:") : b.shader == rn::kTerrainShader || b.shader == rn::kTerrainHolesShader)) out.variants.push_back(b.variant);
    out.worker_stages = rnd.threaded_stages_made();
    if (threaded) rnd.set_threaded_pipelines(false);
    dev.wait_idle();
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string line = text.substr(at, end - at);
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) out.push_back(std::move(line));
        at = end + 1;
    }
    return out;
}

// One pack for the program, since it reports each miss once: every request the shots' frames miss but the terrain's reduced form, a graph's
// form with the ground's cells and Lit's specialised forward fragments, compiled by the engine's own program until a round misses nothing new.
struct Pack {
    jage::test::TempDir tmp{"pack-fallback"};
    std::string dir = tmp.child("pack"), cache = tmp.child("cache");
    std::set<std::string> packed, reduced, sampled, lit;
    bool complete = false;

    // request lines, compiled into the pack
    bool add(const std::string& lines) {
        const std::string requests = tmp.child("requests.txt");
        JAGE_CHECK(p::write_text(requests, lines));
        const std::string_view args[] = {"shader-precompile", requests, "--cache", dir, "--project", tmp.path()};
        p::ProcessResult made;
        const bool ran = p::run_process(p::ProgramClass::Engine, JAGE_CLI, args, made) && made.exit_code == 0;
        if (!ran) std::printf("    jage shader-precompile: %s%s\n", made.stdout_text.c_str(), made.stderr_text.c_str());
        JAGE_CHECK(ran);
        return ran;
    }

    // what it holds from its rounds once more with Metal's quad guard: a program without the compiler lists no stages of its own
    bool add_guarded() {
        std::string lines;
        for (const std::string& line : packed) {
            sh::CompileRequest q;
            if (!sh::parse_request_line(line, q)) { std::printf("    no request: %s\n", line.c_str()); return false; }
            q.metal_quad_guard = sh::MetalQuadGuard::On;
            lines += sh::request_line(q) + "\n";
        }
        return add(lines);
    }

    void fill(jage::rhi::Device& dev, bool bounce) {
        const jage::test::StartRefusalExpected unpacked;  // a renderer starts once the pack holds its own shaders
        int rounds = 0;
        for (; rounds < 512; ++rounds) {
            for (const Shot shot : {Shot::Terrain, Shot::Sampler, Shot::Lit}) {
                if (shot == Shot::Lit && !bounce) continue;
                Drawn d;
                draw(dev, shot, false, d);
            }
            std::string text, fresh;
            (void)p::read_text(sh::missing_requests_file(), text);
            for (std::string& line : lines_of(text)) {
                std::set<std::string>* out = line.find(kReduced) != std::string::npos ? &reduced : line.find(kSampleCells) != std::string::npos ? &sampled : line.find(kLitForward) != std::string::npos ? &lit : nullptr;
                if (out != nullptr) out->insert(std::move(line));
                else if (packed.insert(line).second) fresh += line + "\n";
            }
            complete = fresh.empty();
            if (complete) break;
            if (!add(fresh)) return;
        }
        std::printf("    pack: %zu requests in %d rounds, %zu reduced requests, %zu with the ground's cells and %zu of Lit's specialised fragments left out\n", packed.size(), rounds, reduced.size(), sampled.size(),
                    lit.size());
    }
};

// The program's pack in front of the shader lookup while a test runs.
class PackScope {
public:
    explicit PackScope(jage::rhi::Device& dev) : cache_(sh::cache_directory()), pack_(sh::precompiled_directory()) {
        static Pack pack;
        pack_made = &pack;
        JAGE_CHECK(p::create_directories(pack.dir) && p::create_directories(pack.cache));
        sh::set_precompiled_directory(pack.dir);
        sh::set_cache_directory(pack.cache);
        project_.emplace(pack.tmp.path());  // the graph's generated source lies in the pack's folder, and a request names it from the project's root
        if (pack.packed.empty()) pack.fill(dev, rn::feature_refusal(dev.capabilities(), "gi.bounce").empty());
    }
    ~PackScope() { sh::set_precompiled_directory(pack_); sh::set_cache_directory(cache_); }
    PackScope(const PackScope&) = delete;
    PackScope& operator=(const PackScope&) = delete;
    Pack* pack_made = nullptr;
private:
    std::string cache_, pack_;
    std::optional<sh::ProjectRootScope> project_;
};

void print_drawn(const char* where, const Drawn& d) {
    for (const std::string& e : d.said.errors) std::printf("    %s: error: %s\n", where, e.c_str());
    for (const std::string& w : d.said.warnings) std::printf("    %s: warning: %s\n", where, w.c_str());
    std::printf("    %s: %d frames, %zu buckets, %llu stages made by the worker, surface %s\n", where, d.frames, d.variants.size(), static_cast<unsigned long long>(d.worker_stages), centre_drawn(d.pixels) ? "drawn" : "left out");
}

// A renderer started as a player starts it on the wall clock, with its first frames, and the pipelines made with one of the fragment stages.
struct LiveStart {
    bool started = false, rested = false;
    std::uint64_t misses = 0;                  // of the start
    std::size_t at_start = 0, on_frame = 0, beside = 0;
};
LiveStart live_start(jage::rhi::Device& dev, const std::uint64_t (&fragments)[2]) {
    LiveStart s;
    const std::uint64_t misses = sh::cache_misses(), self = p::current_thread_id();
    std::string error;
    rn::Renderer r(dev);
    (void)r.shader_maker();
    const auto count = [&](std::size_t& here, std::size_t& beside) {
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects())
            if (o.kind == "pipeline" && std::ranges::any_of(fragments, [&](std::uint64_t f) { return std::ranges::find(o.keys, f) != o.keys.end(); })) ++(o.thread == self ? here : beside);
    };
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    s.started = r.init(error);
    s.misses = sh::cache_misses() - misses;
    count(s.at_start, s.at_start);
    if (s.started) {
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 200.0f);
        stage.world.advance_tick();
        rn::RenderSettings settings = tr::detail::check_settings(kSide, kSide);
        settings.shadows = false;
        settings.metal_quad_guard = sh::metal_quad_guard();  // else the first frame drops the start's
        std::vector<std::uint8_t> px;
        r.set_threaded_pipelines(true, 0, 0);
        r.start_is_over();
        std::uint64_t asked = ~std::uint64_t{0};
        for (const jage::test::HangDeadline limit(120.0); !s.rested && limit.open();) {
            if (!r.render_to_image(stage.world, settings, px, error)) break;
            const std::uint64_t now = r.threaded_jobs_asked();
            s.rested = std::exchange(asked, now) == now && r.threaded_jobs_unfinished() == 0 && !r.plain_water_comes();
        }
        count(s.on_frame, s.beside);
        r.set_threaded_pipelines(false);
        dev.wait_idle();
    }
    jage::rhi::note_objects(false);
    std::printf("    a start on the wall clock: %s, %llu misses, %zu pipelines of the plain water at the start, %zu on the frame, %zu beside it\n", s.started ? "started" : error.c_str(),
                static_cast<unsigned long long>(s.misses), s.at_start, s.on_frame, s.beside);
    return s;
}

// The worker's picture is the frame's.
void check_same_picture(const Drawn& frame, const Drawn& worker) {
    JAGE_CHECK(frame.pixels.size() == worker.pixels.size());
    int worst = 0;
    std::size_t place = 0, over = 0;
    for (std::size_t i = 0; i < std::min(frame.pixels.size(), worker.pixels.size()); ++i) {
        const int off = std::abs(static_cast<int>(frame.pixels[i]) - static_cast<int>(worker.pixels[i]));
        over += off > 1 ? 1u : 0u;
        if (off > worst) { worst = off; place = i; }
    }
    if (worst != 0)
        std::printf("    the worker's picture is off by %d of 255 at most, at %zu, %zu channel %zu (%d, the frame's %d); %zu channels by more than 1\n", worst, place / 4 % kSide, place / 4 / kSide, place % 4,
                    static_cast<int>(worker.pixels[place]), static_cast<int>(frame.pixels[place]), over);
    JAGE_CHECK(worst <= 1);
}
}  // namespace

// Bugs: a pack without the terrain's reduced form but with its full one called the stochastic ground an error that draws plain tiling,
// and under the pipeline worker left the ground out for good. It draws through the full lighting, stochastic, after one warning.
JAGE_TEST(pack_fallback, a_pack_without_the_reduced_form_draws_the_stochastic_terrain_through_the_full_lighting_on_the_frame_and_the_worker) {
    JAGE_CHECK(!sh::compiler_available());
    auto dev = jage::test::create_native_device("terrain-pack-fallback");
    if (!dev) return;
    const PackScope scope(*dev);
    JAGE_CHECK(scope.pack_made->complete && !scope.pack_made->reduced.empty());
    if (!scope.pack_made->complete) return;

    Drawn frame, worker;
    draw(*dev, Shot::Terrain, false, frame);
    draw(*dev, Shot::Terrain, true, worker);
    for (const Drawn* d : {&frame, &worker}) {
        print_drawn(d == &frame ? "frame" : "worker", *d);
        JAGE_CHECK(d->rendered && centre_drawn(d->pixels));
        // the frame asked the stochastic ground in the reduced form
        JAGE_CHECK(!d->variants.empty());
        for (const std::uint32_t v : d->variants) JAGE_CHECK((v & rn::kLitStochastic) != 0u && (v & rn::kLitReduced) != 0u);
        // said once, as a warning, and the variant drawn instead keeps the stochastic sampling
        const std::vector<std::string> full_lighting = d->said.warned("with the full lighting");
        JAGE_CHECK(d->said.errors.empty() && full_lighting.size() == 1);
        if (full_lighting.size() != 1) continue;
        const std::string& said = full_lighting[0];
        const std::size_t at = said.find("go through variant ");
        JAGE_CHECK(at != std::string::npos);
        if (at == std::string::npos) continue;
        const std::uint32_t through = static_cast<std::uint32_t>(std::strtoul(said.c_str() + at + 19, nullptr, 10));
        JAGE_CHECK((through & rn::kLitStochastic) != 0u && (through & rn::kTerrainFrameBits) == 0u);
    }
    JAGE_CHECK(frame.worker_stages == 0 && worker.worker_stages > 0);
    check_same_picture(frame, worker);
}

// A graph whose form with the ground's cells is in no pack draws its plain form after one warning.
JAGE_TEST(pack_fallback, a_sampling_graph_without_its_form_with_the_grounds_cells_draws_the_plain_one_on_the_frame_and_the_worker) {
    JAGE_CHECK(!sh::compiler_available());
    auto dev = jage::test::create_native_device("sampler-pack-fallback");
    if (!dev || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
    const PackScope scope(*dev);
    JAGE_CHECK(scope.pack_made->complete && !scope.pack_made->sampled.empty());
    if (!scope.pack_made->complete) return;

    Drawn frame, worker;
    draw(*dev, Shot::Sampler, false, frame);
    draw(*dev, Shot::Sampler, true, worker);
    for (const Drawn* d : {&frame, &worker}) {
        print_drawn(d == &frame ? "frame" : "worker", *d);
        JAGE_CHECK(d->rendered && centre_drawn(d->pixels) && !d->variants.empty());
        for (const std::uint32_t v : d->variants) JAGE_CHECK((v & rn::kLitGraphCells) != 0u);
        JAGE_CHECK(d->said.errors.empty() && d->said.warned("without the ground's stochastic sampling").size() == 1);
    }
    check_same_picture(frame, worker);
}

// Bug: the search for a missing Lit variant of a tier with gi.bounce ended at its twin without it, which such a pack lacks as well, and the
// object was left out of the game. It draws through the every-path stages, said once for the variant.
JAGE_TEST(pack_fallback, a_lit_variant_whose_twin_without_the_bounce_is_missing_too_draws_through_the_every_path_stages_on_the_frame_and_the_worker) {
    JAGE_CHECK(!sh::compiler_available());
    auto dev = jage::test::create_native_device("lit-pack-fallback");
    if (!dev || !rn::feature_refusal(dev->capabilities(), "gi.bounce").empty()) return;
    const PackScope scope(*dev);
    const auto has_bounce = [](const std::string& line) { return line.find("JAGE_GI_BOUNCE=1") != std::string::npos; };
    const std::set<std::string>& lit = scope.pack_made->lit;
    JAGE_CHECK(scope.pack_made->complete && std::any_of(lit.begin(), lit.end(), has_bounce) && !std::all_of(lit.begin(), lit.end(), has_bounce));
    if (!scope.pack_made->complete) return;

    Drawn frame, worker;
    draw(*dev, Shot::Lit, false, frame);
    draw(*dev, Shot::Lit, true, worker);
    for (const Drawn* d : {&frame, &worker}) {
        print_drawn(d == &frame ? "frame" : "worker", *d);
        JAGE_CHECK(d->rendered && centre_drawn(d->pixels));
        JAGE_CHECK(!d->variants.empty());
        for (const std::uint32_t v : d->variants) JAGE_CHECK((v & rn::kLitBounce) != 0u);
        JAGE_CHECK(d->said.errors.empty() && d->said.warned("go through the every-path stages, without gi.bounce").size() == 1);
    }
    JAGE_CHECK(frame.worker_stages == 0 && worker.worker_stages > 0);
    check_same_picture(frame, worker);
}

// A pack holds one form of Lit's inputs, that of its tier's samples: a player who changes the samples draws with the form it holds, without a word and without a missing shader.
JAGE_TEST(pack_fallback, a_change_of_the_samples_draws_through_the_programs_of_the_form_the_pack_holds) {
    JAGE_CHECK(!sh::compiler_available());
    auto dev = jage::test::create_native_device("form-pack-fallback");
    if (!dev) return;
    const PackScope scope(*dev);
    JAGE_CHECK(scope.pack_made->complete);
    if (!scope.pack_made->complete) return;
    enum Part : std::size_t { Common, Centre, Covered, Parts };
    const auto part_of = [](std::string_view line) { return line.find("JAGE_COVERED_INPUTS=1") != std::string_view::npos ? Covered : line.find(kLitForward) != std::string_view::npos ? Centre : Common; };
    const auto copy_all = [](const std::string& from, const std::string& to) {
        std::vector<p::FileInfo> files;
        bool ok = p::create_directories(to) && p::list_directory(from, files);
        for (const p::FileInfo& file : files) ok = p::copy_file(p::join(from, file.name), p::join(to, file.name)) && ok;
        return ok;
    };
    const jage::test::TempDir tmp("pack-form");
    const std::string requests = tmp.child("requests.txt");
    std::set<std::string> known = scope.pack_made->packed;
    known.insert(scope.pack_made->sampled.begin(), scope.pack_made->sampled.end());
    known.insert(scope.pack_made->reduced.begin(), scope.pack_made->reduced.end());
    std::vector<std::string> missed(scope.pack_made->lit.begin(), scope.pack_made->lit.end());  // reported once, by the pack's own rounds
    for (const Part held : {Centre, Covered}) {
        const std::string dir = tmp.child(held == Centre ? "of-one" : "of-four"), log = dir + ".txt";
        JAGE_CHECK(copy_all(scope.pack_made->dir, dir));
        sh::set_precompiled_directory(dir);
        std::size_t asked[Parts] = {};
        bool complete = false;
        for (int round = 0; round < 64 && !complete; ++round) {
            Drawn d;
            draw(*dev, Shot::Lit, false, d, held == Centre ? 1 : 4);
            std::string text, fresh;
            (void)p::read_text(sh::missing_requests_file(), text);
            for (std::string& line : lines_of(text)) missed.push_back(std::move(line));
            for (const std::string& line : missed) {
                if (part_of(line) == (held == Centre ? Covered : Centre) || !known.insert(line).second) continue;
                fresh += line + "\n";
                ++asked[part_of(line)];
            }
            complete = fresh.empty();
            if (complete) break;
            const std::string_view args[] = {"shader-precompile", requests, "--cache", dir};
            p::ProcessResult made;
            JAGE_CHECK(p::write_text(requests, fresh) && p::run_process(p::ProgramClass::Engine, JAGE_CLI, args, made) && made.exit_code == 0);
        }
        std::printf("    a pack of %s samples: %zu more requests of both forms, %zu of the centre's and %zu of the covered part's\n", held == Centre ? "one" : "four", asked[Common], asked[Centre], asked[Covered]);
        JAGE_CHECK(complete && asked[held] > 0);
        const std::uint64_t misses = sh::cache_misses();
        sh::set_request_log(log);
        Drawn frame, worker;
        draw(*dev, Shot::Lit, false, frame, held == Centre ? 4 : 1);
        draw(*dev, Shot::Lit, true, worker, held == Centre ? 4 : 1);
        sh::set_request_log("");
        std::string text;
        JAGE_CHECK(p::read_text(log, text));
        std::size_t used[Parts] = {};
        for (const std::string& line : lines_of(text)) ++used[part_of(line)];
        std::printf("    drawn with %s samples: %zu stages of the centre's form and %zu of the covered part's, %llu missing shaders\n", held == Centre ? "four" : "one", used[Centre], used[Covered], static_cast<unsigned long long>(sh::cache_misses() - misses));
        JAGE_CHECK(used[held] > 0 && used[held == Centre ? Covered : Centre] == 0 && sh::cache_misses() == misses);
        for (const Drawn* d : {&frame, &worker}) {
            print_drawn(d == &frame ? "frame" : "worker", *d);
            JAGE_CHECK(d->rendered && centre_drawn(d->pixels) && !d->variants.empty() && d->said.errors.empty() && d->said.warnings.empty());
        }
        JAGE_CHECK(frame.worker_stages == 0 && worker.worker_stages > 0);
        check_same_picture(frame, worker);
    }
}

// A pack holds the forward programs with the scene clipmap's lookup or those without (manual 15, "The form without a clipmap"). A scene without dynamic GI
// draws through the ones with it, without a word and without a missing shader; one that switches it on where nothing told the build is drawn without the clipmap and says so.
JAGE_TEST(pack_fallback, a_scene_draws_through_the_programs_with_or_without_the_clipmaps_lookup_that_the_pack_holds) {
    JAGE_CHECK(!sh::compiler_available());
    auto dev = jage::test::create_native_device("clipmap-pack-fallback");
    if (!dev || !rn::feature_refusal(dev->capabilities(), "gi.scene_clipmap").empty()) return;
    const PackScope scope(*dev);
    JAGE_CHECK(scope.pack_made->complete);
    if (!scope.pack_made->complete) return;
    const auto without = [](std::string_view line) { return line.find("JAGE_NO_CLIPMAP=1") != std::string_view::npos; };
    const auto forward = [](std::string_view line) { return line.find(kLitForward) != std::string_view::npos; };
    const jage::test::TempDir tmp("pack-clipmap");
    const std::string requests = tmp.child("requests.txt");
    std::vector<std::string> missed(scope.pack_made->lit.begin(), scope.pack_made->lit.end());  // reported once, by the pack's own rounds
    for (const bool lookup : {true, false}) {
        const std::string dir = tmp.child(lookup ? "with" : "without"), log = dir + ".txt";
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::create_directories(dir) && p::list_directory(scope.pack_made->dir, files));
        for (const p::FileInfo& file : files) JAGE_CHECK(p::copy_file(p::join(scope.pack_made->dir, file.name), p::join(dir, file.name)));
        sh::set_precompiled_directory(dir);
        std::set<std::string> known = scope.pack_made->packed;
        known.insert(scope.pack_made->sampled.begin(), scope.pack_made->sampled.end());
        bool complete = false;
        for (int round = 0; round < 64 && !complete; ++round) {
            for (const bool dynamic_gi : {false, true}) { Drawn d; draw(*dev, Shot::Lit, false, d, 1, dynamic_gi); }
            std::string text, fresh;
            (void)p::read_text(sh::missing_requests_file(), text);
            for (std::string& line : lines_of(text)) missed.push_back(std::move(line));
            for (const std::string& line : missed) if (!(forward(line) && without(line) == lookup) && known.insert(line).second) fresh += line + "\n";
            complete = fresh.empty();
            if (complete) break;
            const std::string_view args[] = {"shader-precompile", requests, "--cache", dir};
            p::ProcessResult made;
            JAGE_CHECK(p::write_text(requests, fresh) && p::run_process(p::ProgramClass::Engine, JAGE_CLI, args, made) && made.exit_code == 0);
        }
        JAGE_CHECK(complete);
        const std::uint64_t misses = sh::cache_misses();
        sh::set_request_log(log);
        Drawn frame, worker;
        draw(*dev, Shot::Lit, false, frame, 1, !lookup);
        draw(*dev, Shot::Lit, true, worker, 1, !lookup);
        sh::set_request_log("");
        std::string text;
        JAGE_CHECK(p::read_text(log, text));
        std::size_t used[2] = {};
        for (const std::string& line : lines_of(text)) if (forward(line)) ++used[without(line) ? 1 : 0];
        std::printf("    a pack %s the lookup: %zu forward fragments with it and %zu without, %llu missing shaders\n", lookup ? "with" : "without", used[0], used[1], static_cast<unsigned long long>(sh::cache_misses() - misses));
        JAGE_CHECK(used[lookup ? 0 : 1] > 0 && used[lookup ? 1 : 0] == 0 && sh::cache_misses() == misses);
        for (const Drawn* d : {&frame, &worker}) {
            print_drawn(d == &frame ? "frame" : "worker", *d);
            JAGE_CHECK(d->rendered && centre_drawn(d->pixels) && !d->variants.empty() && d->said.errors.empty());
            JAGE_CHECK(lookup ? d->said.warnings.empty() : d->said.warned("without the scene clipmap").size() == 1);
        }
        JAGE_CHECK(frame.worker_stages == 0 && worker.worker_stages > 0);
        check_same_picture(frame, worker);
    }
}

// Bug: a change of the level asked ahead for the sun's read of the level before it, a ground program no level draws and no pack holds.
JAGE_TEST(pack_fallback, a_change_of_the_level_asks_only_for_programs_of_the_two_levels_and_its_first_picture_keeps_every_draw) {
    JAGE_CHECK(!sh::compiler_available());
    auto dev = jage::test::create_native_device("level-pack-fallback");
    if (!dev) return;
    const PackScope scope(*dev);
    JAGE_CHECK(scope.pack_made->complete);
    if (!scope.pack_made->complete) return;
    rn::RenderSettings levels[2] = {tr::detail::check_settings(kSide * 4, kSide * 4), {}};
    levels[0].sun_visibility = levels[0].depth_normals_prepass = true;
    levels[0].scene_clipmap = rn::SceneClipmapTier::Off;
    levels[1] = levels[0];
    levels[1].sun_visibility = levels[1].depth_normals_prepass = false;
    levels[1].low_forms = true;
    levels[1].shadow_filter = 1;
    levels[1].terrain_stochastic = false;
    // the ground, in its cells on the high level alone, and a Lit cube in the sun
    struct Scene {
        tr::detail::Stage stage;
        tr::WorldTiles tiles;
        std::unique_ptr<tr::TerrainRenderer> terrain;
        bool make(rn::Renderer& r, std::string& error) {
            jage::scene::WorldTerrain wt;
            wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0", "l1"};
            jage::scene::WorldGrid wg;
            wg.cell = 512.0; wg.count_x = wg.count_z = 1;
            tr::TerrainMaterial tm;
            tm.layers = tr::synthetic_layers(2, 32);
            tm.stochastic.enabled = true;
            tr::RenderTile tile;
            if (!tiles.open_function(wt, wg, &flat_ground, nullptr, error)) return false;
            terrain = tr::TerrainRenderer::create(r, wt, wg, 1, tm, error);
            if (terrain == nullptr || !tiles.bake(0, 0, tile, error) || !terrain->add(std::move(tile), error)) return false;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 6, 290}, {256, 1, 270});
            constexpr std::uint64_t kCube = 3593;
            const auto cube = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
            rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(cube);
            mr->mesh.id = kCube;
            mr->material.id = r.create_material("pack-level/lit", rn::RuntimeMaterial("Lit"));
            r.bind_mesh(kCube, r.meshes().add_primitive("pack-level/cube", rn::make_cube(4)));
            stage.world.get<jage::scene::Transform>(cube)->position = {256, 1, 270};
            stage.world.advance_tick();
            return true;
        }
    };
    const jage::test::TempDir tmp("pack-level");
    const std::string dir = tmp.child("pack"), log = tmp.child("asked.txt"), requests = tmp.child("requests.txt");
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::create_directories(dir) && p::list_directory(scope.pack_made->dir, files));
    for (const p::FileInfo& file : files) JAGE_CHECK(p::copy_file(p::join(scope.pack_made->dir, file.name), p::join(dir, file.name)));
    sh::set_precompiled_directory(dir);
    // the programs the two levels list, and a pack of those their frames draw with
    const auto line_of = [](const std::string& logged) { return sh::request_without_site(logged.substr(logged.find('\t', logged.find('\t') + 1) + 1)); };
    std::set<std::string> listed, known = scope.pack_made->packed;
    std::vector<std::string> features, missed(scope.pack_made->lit.begin(), scope.pack_made->lit.end());  // reported once, by the pack's own rounds
    missed.insert(missed.end(), scope.pack_made->reduced.begin(), scope.pack_made->reduced.end());
    std::string error, text;
    bool complete = false;
    for (int round = 0; round < 64 && !complete; ++round) {
        for (const rn::RenderSettings& s : levels) {
            rn::Renderer r(*dev);
            Scene scene;
            std::vector<std::uint8_t> px;
            JAGE_CHECK(r.init(error) && scene.make(r, error));
            if (round == 0) {
                rn::ShaderCensus c;
                c.list_only = c.content_known = c.plain_scene = c.sun_shadow = true;
                c.content_components = {"Camera", "MeshRenderer", "Light"};
                c.light_effects = c.penumbra_switch = c.dynamic_gi = false;
                c.camera_msaa = 1;
                sh::set_request_log(log);
                (void)r.census(s, c);
                sh::set_request_log("");
                JAGE_CHECK(p::read_text(log, text));
                for (const std::string& line : lines_of(text)) listed.insert(line_of(line));
                for (const std::string& f : r.census_listed_features()) if (std::ranges::find(features, f) == features.end()) features.push_back(f);
            }
            r.set_listed_forms(features);
            for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_image(scene.stage.world, s, px, error) && error.empty());
            dev->wait_idle();
        }
        (void)p::read_text(sh::missing_requests_file(), text);
        for (std::string& line : lines_of(text)) missed.push_back(std::move(line));
        std::string fresh;
        for (const std::string& line : missed) if (known.insert(line).second) fresh += line + "\n";
        complete = fresh.empty();
        if (complete) break;
        const std::string_view args[] = {"shader-precompile", requests, "--cache", dir, "--project", scope.pack_made->tmp.path()};
        p::ProcessResult made;
        const bool ran = p::write_text(requests, fresh) && p::run_process(p::ProgramClass::Engine, JAGE_CLI, args, made) && made.exit_code == 0;
        if (!ran) std::printf("    jage shader-precompile: %s%s\n", made.stdout_text.c_str(), made.stderr_text.c_str());
        JAGE_CHECK(ran);
    }
    JAGE_CHECK(complete && !listed.empty());
    if (!complete) return;
    for (const bool lowers : {true, false}) {
        const rn::RenderSettings &from = levels[lowers ? 0 : 1], &to = levels[lowers ? 1 : 0];
        rn::Renderer r(*dev);
        Scene scene;
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r.init(error) && scene.make(r, error));
        r.set_listed_forms(features);
        r.set_threaded_pipelines(true, 0, 0);
        r.set_settings_wait(std::int64_t{600} * 1'000'000'000);
        const auto frame = [&](const rn::RenderSettings& s) { JAGE_CHECK(r.render_to_image(scene.stage.world, s, px, error) && error.empty()); };
        const auto drawn = [&] { return std::ranges::count_if(r.buckets(), [](const rn::Bucket& b) { return !b.undrawn && b.stands_for == 0xFFFFFFFFu; }); };
        const auto ground = [&] { return std::ranges::count_if(r.buckets(), [](const rn::Bucket& b) { return b.shader == rn::kTerrainShader && !b.undrawn; }); };
        bool rested = false;
        int idle = 0;
        for (const jage::test::HangDeadline limit(600); !rested && limit.open();) {
            const std::uint64_t asked = r.threaded_jobs_asked();
            frame(from);
            idle = r.threaded_jobs_unfinished() == 0 && r.threaded_jobs_asked() == asked ? idle + 1 : 0;
            rested = idle > 8;
            p::sleep_ns(2'000'000);
        }
        const auto before = drawn();
        JAGE_CHECK(rested && before == static_cast<std::ptrdiff_t>(r.buckets().size()) && ground() > 0 && r.stats().sun_visibility == from.sun_visibility);
        const std::uint64_t misses = sh::cache_misses();
        sh::set_request_log(log);
        JAGE_CHECK(p::write_text(log, ""));
        int held = 0;
        bool ready = false;
        for (const jage::test::HangDeadline limit(600); !ready && limit.open();) {
            ready = r.settings_ready(scene.stage.world, to);
            frame(ready ? to : from);
            held += ready ? 0 : 1;
            JAGE_CHECK(drawn() == static_cast<std::ptrdiff_t>(r.buckets().size()));
        }
        sh::set_request_log("");
        const auto first = drawn();
        std::size_t outside = 0;
        JAGE_CHECK(p::read_text(log, text));
        for (const std::string& line : lines_of(text)) if (!listed.contains(line_of(line))) { ++outside; std::printf("    in no level: %s\n", line_of(line).substr(0, 300).c_str()); }
        std::printf("    %s: %d frames held, %zu stages asked and %zu of them in no level, %llu missing shaders; the first picture draws %td of %zu, %u in a former form, sun pass %d\n", lowers ? "down" : "up", held, lines_of(text).size(), outside,
                    static_cast<unsigned long long>(sh::cache_misses() - misses), first, r.buckets().size(), r.stats().kept_forms, r.stats().sun_visibility ? 1 : 0);
        JAGE_CHECK(ready && held > 0 && outside == 0 && sh::cache_misses() == misses);
        JAGE_CHECK(first == before && ground() > 0 && r.stats().kept_forms == 0 && r.stats().sun_visibility == to.sun_visibility);
        r.set_threaded_pipelines(false);
        dev->wait_idle();
    }
}

// Bug: a start on the wall clock asked a pack without water for the plain water surface, and a test build ends at the first shader its pack
// lacks. Once the start is over a frame asks a pack that holds the stages, with Metal's quad guard too, whose fragment stages have keys of their own.
JAGE_TEST(pack_fallback, a_start_has_the_plain_water_made_after_it_that_its_pack_holds_and_asks_for_none_it_lacks) {
    JAGE_CHECK(!sh::compiler_available());
    auto dev = jage::test::create_native_device("pack-live-start");
    if (!dev) return;
    const PackScope scope(*dev);
    const auto missed_water = [] {
        std::string text;
        (void)p::read_text(sh::missing_requests_file(), text);
        return text.find("water.slang") != std::string::npos;
    };
    for (const bool guard : {false, true}) {
        if (guard && dev->capabilities().backend != jage::rhi::Backend::Metal) continue;
        const sh::ScopedMetalQuadGuard with(guard);
        const bool holds = !guard || scope.pack_made->add_guarded();
        JAGE_CHECK(holds);
        if (!holds) return;
        const LiveStart dry = live_start(*dev, {0, 0});
        JAGE_CHECK(dry.started && dry.misses == 0 && dry.rested && !missed_water());

        std::vector<sh::CompileRequest> water = rn::Renderer(*dev).stand_in_requests();
        std::erase_if(water, [](const sh::CompileRequest& q) { return p::file_name(q.source_path) != "water.slang"; });
        std::string lines;
        for (sh::CompileRequest& q : water) {
            if (guard) q.metal_quad_guard = sh::MetalQuadGuard::On;
            lines += sh::request_line(q) + "\n";
        }
        JAGE_CHECK(water.size() == 3 && scope.pack_made->add(lines));
        if (water.size() != 3) return;
        const LiveStart wet = live_start(*dev, {sh::compile(water[1]).key, sh::compile(water[2]).key});
        JAGE_CHECK(wet.started && wet.misses == 0 && wet.rested && !missed_water());
        JAGE_CHECK(wet.at_start == 0 && wet.on_frame == 0 && wet.beside == 1);
    }
}
