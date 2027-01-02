// The object brush (manual 14, "Paint Objects"): its places and rules, strokes in a scene and over chunk borders, painting again, frames that wait for nothing.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "object_brush.hpp"
#include "object_brush_points.hpp"
#include "object_brush_set.hpp"
#include "object_brush_work.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/timing.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "streamed_world.hpp"

namespace a = jage::assets;
namespace br = jage::editor::brush;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {
constexpr std::uint32_t kW = 320, kH = 180;
constexpr float kWf = 320, kHf = 180;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value json(const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }
double wide(float v) { return static_cast<double>(v); }

// ---- the reasoning alone ----

br::Dab dab(double x, double z, float radius, bool joined = false) { br::Dab d; d.x = x; d.z = z; d.radius = radius; d.joined = joined; return d; }
br::PaintSet wood() {
    br::PaintSet set;
    set.name = "Wood";
    set.entries = {br::entry_of("prefabs/Pine", br::Kind::Tree), br::entry_of("prefabs/Birch", br::Kind::Tree), br::entry_of("prefabs/Fern", br::Kind::Undergrowth)};
    set.entries[0].share = 0.7f;
    set.entries[1].share = 0.3f;
    return set;
}

// A Mind over level ground, asked and answered until it knows everything.
struct Meadow {
    br::Mind mind;
    std::function<br::Ground(const br::Mind::Ask&)> ground = [](const br::Mind::Ask&) { br::Ground g; g.asked = true; return g; };
    explicit Meadow(const br::PaintSet& set) {
        mind.set = std::make_shared<const br::PaintSet>(set);
        mind.set_id = jage::schema::intern(set.name);
        mind.roots.assign(set.entries.size(), sc::Transform{});
        mind.stables = 1000;
        mind.fields.resize(1);
        mind.fields[0].things = std::make_shared<const br::Things>();
    }
    void work() {
        for (int i = 0; i < 8; ++i) {
            mind.final = i > 0 && mind.asks.empty();
            mind.round();
            if (mind.final && mind.asks.empty()) return;
            for (const br::Mind::Ask& a : mind.asks) mind.answers.push_back({a.spot, ground(a), a.turn});
        }
        JAGE_CHECK(false);
    }
    void stroke(br::Mode mode, float density, float soft, std::vector<br::Dab> dabs, const std::string& only = {}) {
        br::Step step;
        step.op.mode = mode;
        step.op.density = density;
        step.op.soft = soft;
        step.op.only = only;
        step.dabs = std::move(dabs);
        mind.steps = {std::move(step)};
        for (std::size_t i = 0; i < mind.steps[0].dabs.size(); ++i) mind.looks.push_back({0, 0, i});
        work();
    }
};
// The scene as the edits leave it; new objects get the ids that follow.
struct Stand {
    br::Things things;
    std::vector<br::Group> groups;
    std::uint32_t next = 1;
    void take(const std::vector<br::Mind::Edit>& edits) {
        for (const br::Mind::Edit& e : edits) {
            br::Group g = e.group;
            if (!g.id.valid()) g.id = sc::LocalId{next++};
            std::erase_if(things, [&](const br::Thing& t) { return std::find(e.gone.begin(), e.gone.end(), t.id) != e.gone.end(); });
            for (br::Thing t : e.things) { t.id = sc::LocalId{next++}; t.group = g.id; things.push_back(t); }
            std::erase_if(groups, [&](const br::Group& o) { return o.id == g.id; });
            if (!e.removed) groups.push_back(g);
        }
    }
    void into(br::Mind& m) const {
        m.fields[0].things = std::make_shared<const br::Things>(things);
        m.fields[0].groups = groups;
        m.fields[0].own = br::of_set(groups, m.set_id);
        if (!m.fields[0].own.empty()) m.fields[0].seed = groups[m.fields[0].own.back()].seed;
    }
    void again(const br::PaintSet& set, std::optional<std::uint32_t> seed, float density, std::vector<br::Mind::Edit>& edits, const std::function<void(Meadow&)>& first = {}) const {
        Meadow m(set);
        into(m.mind);
        m.mind.again = true;
        m.mind.density = density;
        m.mind.seed = seed;
        for (const std::uint32_t k : m.mind.fields[0].own) m.mind.fields[0].replayed.push_back(groups[k].id);
        m.mind.steps = br::steps_of(groups, m.mind.fields[0].own);
        for (br::Step& s : m.mind.steps) { s.seed = seed.value_or(s.seed); s.times = density; }
        for (std::uint32_t k = 0; k < m.mind.steps.size(); ++k) for (std::size_t i = 0; i < m.mind.steps[k].dabs.size(); ++i) m.mind.looks.push_back({0, k, i});
        if (first) first(m);
        m.work();
        edits = std::move(m.mind.edits);
    }
};
double nearest(const br::Things& things, br::Kind kind) {
    double least = 1e9;
    for (std::size_t i = 0; i < things.size(); ++i)
        for (std::size_t k = i + 1; k < things.size(); ++k)
            if (things[i].kind == kind && things[k].kind == kind) least = std::min(least, std::hypot(things[i].x - things[k].x, things[i].z - things[k].z));
    return least;
}
}  // namespace

// The places of a pattern keep their distance, are the same whichever part is asked for first, and those of a low density are spread as evenly.
JAGE_TEST(object_brush, the_places_keep_their_distance_and_do_not_depend_on_what_was_asked_before) {
    br::Pattern whole(7, br::Kind::Tree, 5), tiled(7, br::Kind::Tree, 5), other(8, br::Kind::Tree, 5);
    std::vector<br::Place> all, parts, few, moved;
    whole.in_box(-100, -100, 100, 100, 1, all);
    for (int i = 4; i-- > 0;) for (int k = 0; k < 4; ++k) tiled.in_box(-100 + i * 50, -100 + k * 50, -50.0000001 + i * 50, -50.0000001 + k * 50, 1, parts);
    whole.in_box(-100, -100, 100, 100, 0.25, few);
    other.in_box(-100, -100, 100, 100, 1, moved);
    const auto keys = [](const std::vector<br::Place>& places) { std::set<std::uint64_t> out; for (const br::Place& at : places) out.insert(at.key); return out; };
    std::printf("    %zu places, %zu below a quarter\n", all.size(), few.size());
    JAGE_CHECK(all.size() > 900 && keys(all).size() == all.size() && keys(all) == keys(parts) && keys(all) != keys(moved));
    double least = 1e9, least_few = 1e9;
    for (std::size_t i = 0; i < all.size(); ++i) for (std::size_t k = i + 1; k < all.size(); ++k) least = std::min(least, std::hypot(all[i].x - all[k].x, all[i].z - all[k].z));
    for (std::size_t i = 0; i < few.size(); ++i) for (std::size_t k = i + 1; k < few.size(); ++k) least_few = std::min(least_few, std::hypot(few[i].x - few[k].x, few[i].z - few[k].z));
    JAGE_CHECK(least >= 5 * 0.9999 && least_few >= 5 * 1.9 && few.size() > all.size() / 8 && few.size() < all.size() / 2);
    for (const br::Place& at : all) {
        double x = 0, z = 0;
        JAGE_CHECK(whole.at(at.key, x, z) && x == at.x && z == at.z && br::Pattern::rank(7, at.key) == at.rank);
    }
}

// Each rule refuses the ground it is for and names itself.
JAGE_TEST(object_brush, a_rule_that_refuses_a_place_names_itself) {
    br::PaintSet set;
    br::Entry e = br::entry_of("prefabs/Pine", br::Kind::Tree);
    e.slope = {0, 30};
    e.height = {-5, 100};
    e.layers = {"Grass"};
    e.water = {2, 50};
    set.entries = {e};
    const std::vector<std::string> layers = {"Rock", "Grass"};
    br::Place at;
    at.key = 1;
    const auto why = [&](const std::function<void(br::Ground&)>& change) {
        br::Ground g;
        g.asked = true;
        g.layer = 1;
        g.water = 10;
        change(g);
        br::Refusal r = br::Refusal::None;
        const int entry = br::choose(set, layers, {}, at, g, r);
        JAGE_CHECK((entry < 0) == (r != br::Refusal::None));
        return r;
    };
    JAGE_CHECK(why([](br::Ground&) {}) == br::Refusal::None);
    JAGE_CHECK(why([](br::Ground& g) { g.ny = std::cos(0.6f); g.nx = std::sin(0.6f); }) == br::Refusal::Slope);
    JAGE_CHECK(why([](br::Ground& g) { g.y = 101; }) == br::Refusal::Height && why([](br::Ground& g) { g.y = -6; }) == br::Refusal::Height);
    JAGE_CHECK(why([](br::Ground& g) { g.layer = 0; }) == br::Refusal::Layer && why([](br::Ground& g) { g.layer = -1; }) == br::Refusal::Layer);
    JAGE_CHECK(why([](br::Ground& g) { g.water = 1; }) == br::Refusal::Water && why([](br::Ground& g) { g.water = 51; }) == br::Refusal::Water && why([](br::Ground& g) { g.wet = true; }) == br::Refusal::Water);
    JAGE_CHECK(why([](br::Ground& g) { g.over = 1; }) == br::Refusal::Blocked);
    JAGE_CHECK(why([](br::Ground& g) { g.refused = br::Refusal::NoGround; }) == br::Refusal::NoGround);
}

// On a 40 degree slope a new entry's plants stand upright but for their own random tilt, a rock leans with the ground.
JAGE_TEST(object_brush, plants_stand_upright_on_a_slope_and_rocks_lie_along_it) {
    br::Ground g;
    g.asked = true;
    g.nx = std::sin(0.698132f);
    g.ny = std::cos(0.698132f);
    for (const br::Kind kind : {br::Kind::Tree, br::Kind::Bush, br::Kind::Undergrowth, br::Kind::Rock}) {
        br::Entry e = br::entry_of("prefabs/Thing", kind);
        float least = 1, most = -1;
        for (std::uint64_t key = 1; key <= 64; ++key) {
            br::Place at;
            at.key = key;
            const br::Stand s = br::stand(e, at, g);
            const float up = 1 - 2 * (s.qx * s.qx + s.qz * s.qz);
            least = std::min(least, up);
            most = std::max(most, up);
        }
        const float own = std::cos(e.tilt * 0.0174532925f) - 1e-4f;
        std::printf("    %s: upward share %.3f to %.3f\n", std::string(br::kind_name(kind)).c_str(), static_cast<double>(least), static_cast<double>(most));
        JAGE_CHECK(kind == br::Kind::Rock ? most < 0.97f : least >= own);
    }
}

// Whole words of a name say that a thing lies, a standing plant's trunk, twigs and leaves do not, and a stated kind wins over the name.
JAGE_TEST(object_brush, what_lies_by_its_name_follows_the_slope) {
    for (const char* lying : {"prefabs/FallenBirch", "prefabs/FallenLog", "prefabs/Log_02", "prefabs/Driftwood", "prefabs/OAK_LOG", "prefabs/Trunk3", "prefabs/DryLeaves.prefab.json"}) {
        const br::Entry e = br::entry_of(lying);
        if (e.follow != 1) std::printf("    %s follows %.1f\n", lying, static_cast<double>(e.follow));
        JAGE_CHECK(e.follow == 1);
    }
    for (const char* standing : {"prefabs/Apfelbaum_Hochstamm", "prefabs/Birch_MultiTrunk", "prefabs/Oak_Leaves_Autumn", "prefabs/RedTwigDogwood", "prefabs/Loganberry", "prefabs/Pine_Catalog", "prefabs/GlitterGrass", "fallen/Pine"}) {
        const br::Entry e = br::entry_of(standing);
        if (e.follow != 0) std::printf("    %s follows %.1f\n", standing, static_cast<double>(e.follow));
        JAGE_CHECK(e.follow == 0);
    }
    JAGE_CHECK(br::entry_of("prefabs/Apfelbaum_Hochstamm").kind == br::Kind::Tree && br::entry_of("prefabs/FallenRock").follow == 0.7f);
    br::PaintSet back;
    std::string error;
    JAGE_CHECK(br::entry_of("prefabs/FallenBirch", br::Kind::Tree).follow == 0);
    JAGE_CHECK(br::read_set(R"({"entries": [{"prefab": "prefabs/FallenBirch"}, {"prefab": "prefabs/Log_02", "kind": "bush"}]})", back, error) && back.entries.size() == 2 && back.entries[0].follow == 1 && back.entries[1].follow == 0);
}

// A second pass over the same ground adds nothing, a denser one fills up, thinning leaves the same places evenly spread, another prefab takes them.
JAGE_TEST(object_brush, strokes_add_thin_out_and_replace_without_crowding) {
    const br::PaintSet set = wood();
    Stand scene;
    const auto stroke = [&](br::Mode mode, float density, const std::string& only = {}) {
        Meadow m(set);
        scene.into(m.mind);
        m.stroke(mode, density, 0, {dab(0, 0, 25), dab(40, 0, 25, true)}, only);
        const std::pair<std::size_t, std::size_t> out(m.mind.made.size(), m.mind.gone.size());
        scene.take(m.mind.edits);
        return out;
    };
    const auto first = stroke(br::Mode::Paint, 0.5f);
    std::printf("    %zu objects\n", first.first);
    JAGE_CHECK(first.first > 500 && first.second == 0 && scene.groups.size() == 1 && scene.groups[0].children == first.first);
    JAGE_CHECK(nearest(scene.things, br::Kind::Tree) >= 4.99 && nearest(scene.things, br::Kind::Undergrowth) >= 0.799);
    JAGE_CHECK(stroke(br::Mode::Paint, 0.5f) == std::pair(std::size_t{0}, std::size_t{0}) && scene.groups[0].painted->strokes.size() == 1);
    const auto more = stroke(br::Mode::Paint, 1);
    JAGE_CHECK(more.first > 0 && more.second < more.first && nearest(scene.things, br::Kind::Tree) >= 4.99);
    std::set<std::uint64_t> before;
    for (const br::Thing& t : scene.things) before.insert(t.place);
    const auto thinned = stroke(br::Mode::Thin, 0.25f);
    JAGE_CHECK(thinned.first == 0 && thinned.second > before.size() / 2 && std::all_of(scene.things.begin(), scene.things.end(), [&](const br::Thing& t) { return before.contains(t.place); }));
    JAGE_CHECK(nearest(scene.things, br::Kind::Tree) >= 9.4);
    const auto count = [&](std::string_view name) { return std::count_if(scene.things.begin(), scene.things.end(), [&](const br::Thing& t) { return jage::schema::intern_text(t.entry) == name; }); };
    const auto pines = count("Pine"), birches = count("Birch"), ferns = count("Fern");
    JAGE_CHECK(pines > 0 && birches > 0);
    const auto replaced = stroke(br::Mode::Replace, 1, "Birch");
    JAGE_CHECK(replaced.first == static_cast<std::size_t>(pines) && replaced.second == replaced.first && count("Pine") == 0 && count("Birch") == pines + birches && count("Fern") == ferns);
    // trees painted over undergrowth take the room they need from it
    JAGE_CHECK(stroke(br::Mode::Erase, 1).second > 0 && stroke(br::Mode::Paint, 1, "Fern").first > 2000);
    const auto trees = stroke(br::Mode::Paint, 1, "Pine");
    std::printf("    %zu trees over undergrowth, %zu ferns gave way\n", trees.first, trees.second);
    JAGE_CHECK(trees.first > 80 && trees.second > trees.first / 2 && nearest(scene.things, br::Kind::Tree) >= 4.99);
    double beside = 1e9;
    for (const br::Thing& t : scene.things) if (t.kind == br::Kind::Tree) for (const br::Thing& o : scene.things) if (o.kind == br::Kind::Undergrowth) beside = std::min(beside, std::hypot(t.x - o.x, t.z - o.z));
    JAGE_CHECK(beside >= 0.649);
    std::vector<br::Mind::Edit> edits;
    scene.again(set, std::nullopt, 1, edits);
    JAGE_CHECK(edits.empty());
    // of another set they give way to a stroke as well, their own strokes stay as they are, and painting again leaves them alone
    {
        br::PaintSet stones;
        stones.name = "Stones";
        stones.entries = {br::entry_of("prefabs/Rock", br::Kind::Rock)};
        Stand both = scene;
        Meadow m(stones);
        both.into(m.mind);
        m.stroke(br::Mode::Paint, 1, 0, {dab(20, 0, 15)});
        JAGE_CHECK(!m.mind.made.empty() && !m.mind.gone.empty() && m.mind.edits.size() == 2);
        both.take(m.mind.edits);
        JAGE_CHECK(both.groups.size() == 2 && std::all_of(both.groups.begin(), both.groups.end(), [&](const br::Group& g) { return g.painted->strokes.size() == (g.id == scene.groups[0].id ? scene.groups[0].painted->strokes.size() : 1); }));
        const auto of_other = [&] { return std::count_if(both.things.begin(), both.things.end(), [&](const br::Thing& t) { return t.group == scene.groups[0].id; }); };
        const auto stood = of_other();
        if (both.groups[0].id == scene.groups[0].id) std::swap(both.groups[0], both.groups[1]);
        both.again(stones, 7u, 1, edits);
        both.take(edits);
        JAGE_CHECK(!edits.empty() && of_other() == stood);
    }
    // one kind alone goes, then all: the object that held them goes with the last
    const auto pines_now = count("Pine");
    (void)stroke(br::Mode::Erase, 1, "Fern");
    JAGE_CHECK(count("Fern") == 0 && count("Pine") == pines_now);
    (void)stroke(br::Mode::Erase, 1);
    JAGE_CHECK(scene.things.empty() && scene.groups.empty());
}

// Painting again brings the same objects back, another seed other ones; what a hand changed or took away stays as it is.
JAGE_TEST(object_brush, painting_again_never_touches_what_a_hand_changed) {
    const br::PaintSet set = wood();
    Stand scene;
    for (const auto& [mode, density, x, radius] : {std::tuple{br::Mode::Paint, 0.8f, 0.0, 30.0f}, std::tuple{br::Mode::Erase, 1.0f, 10.0, 8.0f}, std::tuple{br::Mode::Thin, 0.3f, -15.0, 12.0f}}) {
        Meadow m(set);
        scene.into(m.mind);
        m.stroke(mode, density, 0.5f, {dab(x, 0, radius)});
        scene.take(m.mind.edits);
    }
    std::vector<br::Mind::Edit> edits;
    scene.again(set, std::nullopt, 1, edits);
    JAGE_CHECK(edits.empty());

    // a tree moved by hand, one deleted
    const auto tree = [&](std::size_t n) { for (br::Thing& t : scene.things) if (t.kind == br::Kind::Tree && n-- == 0) return &t; return static_cast<br::Thing*>(nullptr); };
    br::Thing* const moved = tree(0);
    const br::Thing deleted = *tree(3);
    const double from_x = moved->x, from_z = moved->z;
    const sc::LocalId moved_id = moved->id;
    moved->x += 1.5;
    moved->whose = br::Whose::Changed;
    auto painted = std::make_shared<br::Painted>(*scene.groups[0].painted);
    painted->kept_free.push_back({static_cast<float>(deleted.x), static_cast<float>(deleted.z), 2.5f, 0});
    scene.groups[0].painted = painted;
    std::erase_if(scene.things, [&](const br::Thing& t) { return t.id == deleted.id; });
    scene.again(set, std::nullopt, 1, edits);
    std::size_t gone = 0, made = 0;
    for (const br::Mind::Edit& e : edits) { gone += e.gone.size(); made += e.objects.size(); }
    std::printf("    with the same seed %zu made, %zu taken\n", made, gone);
    JAGE_CHECK(made < 8 && gone < 16);  // a neighbour that is too close to the moved one goes, and the undergrowth it stood on comes
    for (const std::uint32_t seed : {2u, 3u, 4u}) {
        Stand next = scene;
        next.again(set, seed, 1, edits);
        JAGE_CHECK(edits.size() == 1 && edits[0].objects.size() > 100);
        next.take(edits);
        const auto near_it = [&](double x, double z, double apart) { return std::any_of(next.things.begin(), next.things.end(), [&](const br::Thing& t) { return t.id != moved_id && t.kind == br::Kind::Tree && std::hypot(t.x - x, t.z - z) < apart; }); };
        JAGE_CHECK(std::any_of(next.things.begin(), next.things.end(), [&](const br::Thing& t) { return t.id == moved_id; }));
        JAGE_CHECK(!near_it(moved->x, moved->z, 4.99) && !near_it(from_x, from_z, 2.49) && !near_it(deleted.x, deleted.z, 2.49));
        JAGE_CHECK(next.groups[0].seed == seed && next.groups[0].painted->kept_free.size() == 1);
        // and back: all but the hand's work is as it was
        std::vector<br::Mind::Edit> back;
        next.again(set, 1, 1, back);
        next.take(back);
        std::set<std::uint64_t> was, is;
        for (const br::Thing& t : scene.things) if (t.kind == br::Kind::Tree) was.insert(t.place);
        for (const br::Thing& t : next.things) if (t.kind == br::Kind::Tree) is.insert(t.place);
        // but for a neighbour the moved one now stands too close to
        const auto crowded = std::count_if(scene.things.begin(), scene.things.end(), [&](const br::Thing& t) { return t.kind == br::Kind::Tree && t.id != moved_id && std::hypot(t.x - moved->x, t.z - moved->z) < 5; });
        JAGE_CHECK(std::includes(was.begin(), was.end(), is.begin(), is.end()) && was.size() == is.size() + static_cast<std::size_t>(crowded));
    }
    scene.again(set, std::nullopt, 0.3f, edits);
    gone = made = 0;
    for (const br::Mind::Edit& e : edits) { gone += e.gone.size(); made += e.objects.size(); }
    JAGE_CHECK(gone > scene.things.size() / 3 && made < gone);
}

// The spacing of a set changed since: where a moved one was made stays free, not where the pattern of today has that place.
JAGE_TEST(object_brush, the_place_a_moved_one_was_made_at_stays_free_when_the_spacing_changes) {
    br::PaintSet set = wood();
    Stand scene;
    Meadow m(set);
    m.stroke(br::Mode::Paint, 1, 0, {dab(0, 0, 40)});
    scene.take(m.mind.edits);
    std::vector<std::pair<double, double>> from;
    std::set<std::uint32_t> moved;
    std::size_t n = 0;
    for (br::Thing& t : scene.things) if (t.kind == br::Kind::Tree && n++ % 9 == 0) {
        from.emplace_back(t.x, t.z);
        moved.insert(t.id.value);
        t.x += 12;  // so far that it keeps nothing away from where it was made
        t.whose = br::Whose::Changed;
    }
    JAGE_CHECK(from.size() > 8);
    set.entries[0].spacing = set.entries[1].spacing = 4;
    std::vector<br::Mind::Edit> edits;
    scene.again(set, 3u, 1, edits);
    scene.take(edits);
    for (const auto& [x, z] : from) {
        double least = 1e9;
        for (const br::Thing& t : scene.things) if (t.kind == br::Kind::Tree && !moved.contains(t.id.value)) least = std::min(least, std::hypot(t.x - x, t.z - z));
        JAGE_CHECK(least >= 2.49);
    }
}

// A place takes its height from the point of the stroke nearest to it, whatever a pointer went over first.
JAGE_TEST(object_brush, a_stroke_followed_point_by_point_stands_as_the_whole_one) {
    const br::PaintSet set = wood();
    std::vector<br::Dab> dabs;
    for (int i = 0; i < 12; ++i) { dabs.push_back(dab(i * 3, i % 5, 8, i != 0)); dabs.back().y = i * 1.5; }
    const auto stands = [&](bool followed) {
        Meadow m(set);
        m.ground = [](const br::Mind::Ask& a) { br::Ground g; g.asked = true; g.y = a.y; return g; };
        if (!followed) m.stroke(br::Mode::Paint, 1, 0, dabs);
        else {
            m.mind.steps.resize(1);
            m.mind.steps[0].op.density = 1;
            m.mind.steps[0].op.soft = 0;
            const auto round = [&](std::size_t at) {
                m.mind.looks.push_back({0, 0, at});
                m.mind.round();
                for (const br::Mind::Ask& a : m.mind.asks) m.mind.answers.push_back({a.spot, m.ground(a), a.turn});
            };
            for (std::size_t i = 0; i < dabs.size(); ++i) {
                br::Dab tip = dabs[i];
                tip.x -= 1.5;
                tip.y += 4;
                m.mind.steps[0].dabs.push_back(tip);
                round(i);
                m.mind.steps[0].dabs.back() = dabs[i];
                round(i);
            }
            m.work();
        }
        std::map<std::uint64_t, float> out;
        for (const br::Mind::New& n : m.mind.made) out[br::mix(n.at.key, static_cast<std::uint64_t>(n.entry))] = static_cast<float>(n.stand.y);
        return out;
    };
    const std::map<std::uint64_t, float> whole = stands(false);
    JAGE_CHECK(whole.size() > 300 && stands(true) == whole);
}

// The strokes of a set go into as many objects as keep each one small; together they are one set that is painted again and erased.
JAGE_TEST(object_brush, many_strokes_lie_in_several_objects_of_a_set) {
    const br::PaintSet set = wood();
    Stand scene;
    const auto stroke = [&](br::Mode mode, double z, int count) {
        std::vector<br::Dab> dabs;
        for (int i = 0; i < count; ++i) dabs.push_back(dab(i * 0.5, z, 4, i != 0));
        Meadow m(set);
        scene.into(m.mind);
        m.stroke(mode, 0.7f, 0.2f, std::move(dabs));
        for (const br::Mind::Edit& e : m.mind.edits) if (e.changed) JAGE_CHECK(e.component.find("points")->as_array().size() <= br::kMostHeld * br::kPointFloats);
        scene.take(m.mind.edits);
    };
    for (int row = 0; row < 12; ++row) stroke(br::Mode::Paint, row * 6, 100);
    JAGE_CHECK(scene.groups.size() == 3);
    stroke(br::Mode::Paint, 80, 700);
    stroke(br::Mode::Erase, 30, 60);
    std::printf("    %zu objects in %zu of the set's\n", scene.things.size(), scene.groups.size());
    JAGE_CHECK(scene.groups.size() == 5 && std::all_of(scene.groups.begin(), scene.groups.end(), [](const br::Group& g) { return g.painted->size() <= br::kMostHeld && g.children > 0; }));
    std::vector<br::Mind::Edit> edits;
    scene.again(set, std::nullopt, 1, edits);
    JAGE_CHECK(edits.empty());
    Stand other = scene;
    other.again(set, 8u, 1, edits);
    JAGE_CHECK(edits.size() == 5);
    other.take(edits);
    JAGE_CHECK(std::all_of(other.groups.begin(), other.groups.end(), [](const br::Group& g) { return g.seed == 8; }) && nearest(other.things, br::Kind::Tree) >= 4.99);
    other.again(set, 1u, 1, edits);
    other.take(edits);
    const auto places = [](const Stand& of) { std::set<std::uint64_t> out; for (const br::Thing& t : of.things) out.insert(t.place); return out; };
    JAGE_CHECK(places(other) == places(scene));
    Meadow m(set);
    scene.into(m.mind);
    m.stroke(br::Mode::Erase, 1, 0, {dab(150, 40, 400)});
    scene.take(m.mind.edits);
    JAGE_CHECK(scene.things.empty() && scene.groups.empty());
}

// Nobody knows the layers of a terrain whose tile cannot be read: painting again takes nothing away that a layer rule let grow.
JAGE_TEST(object_brush, a_terrain_that_cannot_be_read_takes_nothing_away_when_it_is_painted_again) {
    br::PaintSet set = wood();
    for (br::Entry& e : set.entries) e.layers = {"Grass"};
    const std::vector<std::string> layers = {"Rock", "Grass"};
    const auto on = [](std::int32_t layer) { return [layer](const br::Mind::Ask&) { br::Ground g; g.asked = true; g.layer = layer; return g; }; };
    Meadow m(set);
    m.mind.layers = layers;
    m.ground = on(1);
    m.stroke(br::Mode::Paint, 1, 0, {dab(32, 32, 10)});
    Stand stand;
    stand.take(m.mind.edits);
    JAGE_CHECK(stand.things.size() > 20);
    // a world without a terrain block: every tile fails to read
    const auto files = std::make_shared<br::Mind::TerrainFiles>();
    files->directory = "no-such-world";
    files->terrain.samples = 65;
    files->grid.cell = 64;
    std::vector<br::Mind::Edit> edits;
    stand.again(set, 9, 1, edits, [&](Meadow& again) { again.mind.layers = layers; again.mind.terrain = files; again.ground = on(-2); });
    std::size_t gone = 0;
    for (const br::Mind::Edit& e : edits) gone += e.gone.size();
    std::printf("    %zu objects, %zu taken away over a terrain that cannot be read\n", stand.things.size(), gone);
    JAGE_CHECK(edits.empty());
}

JAGE_TEST(object_brush, a_set_reads_back_as_it_was_written_and_refuses_a_value_out_of_range) {
    br::PaintSet set = wood(), back;
    set.entries[1].layers = {"Forest floor"};
    set.entries[1].water = {1, 0};
    set.entries[2].height = {-3, 250.5f};
    std::string error;
    JAGE_CHECK(br::read_set(j::write(br::set_json(set)), back, error) && back.entries == set.entries);
    br::Entry e = set.entries[0];
    for (const char* wrong : {R"({"spacing": 0})", R"({"slope": [40, 10]})", R"({"slope": [0, 91]})", R"({"kind": "house"})", R"({"colour": 1})", R"({"share": 2})", R"({"spacing": 3, "scale": [0, 1]})"}) {
        error.clear();
        JAGE_CHECK(!br::change_entry(json(wrong), e, error) && !error.empty() && e == set.entries[0]);
    }
    JAGE_CHECK(br::change_entry(json(R"({"spacing": 3.25, "slope": [5, 35], "in_water": true})"), e, error) && e.spacing == 3.25f && (e.slope == br::Range{5, 35}) && e.in_water);
    JAGE_CHECK(!br::read_set(R"({"entries": [{"prefab": "prefabs/A"}, {"prefab": "prefabs/A"}]})", back, error) && !br::good_set_name("../x", error) && !br::good_set_name("", error));
}

// ---- in scenes and worlds ----

namespace {
a::MeshData box() {
    a::MeshPrimitive q;
    q.name = "Box";
    const float n[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const auto& f : n) {
        const a::Vec3 nn{f[0], f[1], f[2]};
        const a::Vec3 u = std::fabs(f[1]) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{0, 1, 0};
        const a::Vec3 v{nn.y * u.z - nn.z * u.y, nn.z * u.x - nn.x * u.z, nn.x * u.y - nn.y * u.x};
        const auto base = static_cast<std::uint32_t>(q.positions.size());
        for (const float s : {-1.0f, 1.0f}) for (const float t : {-1.0f, 1.0f}) {
            q.positions.push_back({0.5f * (nn.x + s * u.x + t * v.x), 0.5f * (nn.y + s * u.y + t * v.y), 0.5f * (nn.z + s * u.z + t * v.z)});
            q.normals.push_back(nn);
            q.uv0.push_back({(s + 1) / 2, (t + 1) / 2});
        }
        q.indices.insert(q.indices.end(), {base, base + 3, base + 1, base, base + 2, base + 3});
    }
    q.material = 0;
    q.bounds_min = {-0.5f, -0.5f, -0.5f};
    q.bounds_max = {0.5f, 0.5f, 0.5f};
    a::generate_tangents(q);
    return a::MeshData{"Box", {q}};
}
j::Value placed(double x, double y, double z, double sx, double sy, double sz, const char* rotation = "[0.0, 0.0, 0.0, 1.0]") {
    char text[256];
    std::snprintf(text, sizeof text, R"({"position": [%.4f, %.4f, %.4f], "rotation": %s, "scale": [%.4f, %.4f, %.4f]})", x, y, z, rotation, sx, sy, sz);
    return json(text);
}

enum class Lies { Scene, World, Terrain };
// Six cells of 64 m of level ground, with a steep ridge and a bridge in the first; the prefabs Pine, Birch (with a trunk that collides) and Fern.
// Terrain: the generator's instead, two cells with the layers layer-000 and layer-001.
struct Land {
    jage::test::TempDir owner;
    std::string dir;
    explicit Land(const std::string& tag, Lies lies) : owner(tag, false), dir(owner.path()) {
        std::string error;
        std::vector<sc::Issue> issues;
        if (lies == Lies::Terrain) {
            jage::physics::link_physics_components();
            sc::WorldSpec spec;
            spec.name = "w";
            spec.count_x = 2;
            spec.count_z = 1;
            spec.cell = 64;
            spec.entities = sc::Distribution{1, 1, 1, 1, 2};
            spec.colliders = sc::Distribution{1, 1, 1, 1, 2};
            spec.terrain = 65;
            spec.paint = 2;
            sc::WorldReport made;
            JAGE_CHECK(sc::generate_synthetic_world(dir, spec, made, error));
            if (!error.empty()) std::printf("    %s\n", error.c_str());
        } else JAGE_CHECK(sc::Project::create(dir, "Land", error));
        a::Model model;
        model.meshes = {box()};
        a::MaterialData m;
        m.name = "Grey";
        m.base_color = {0.6f, 0.6f, 0.6f, 1};
        model.materials = {m};
        JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::write_file(p::join(dir, "assets/models/box.glb"), a::save_glb(model)));
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        std::string mesh, material;
        for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& s : r.subassets) { if (s.name == "mesh:Box") mesh = s.id.str(); if (s.name == "material:Grey") material = s.id.str(); }
        JAGE_CHECK(db.save() && !mesh.empty() && !material.empty());
        const auto drawn = [&] { return obj({{"mesh", j::Value(mesh)}, {"material", j::Value(material)}}); };
        sc::Project project;
        JAGE_CHECK(project.open(dir, error));
        j::Value& settings = project.settings();
        if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
        settings.as_object().emplace_back("renderer", obj({{"scene_clipmap", j::Value("off")}}));
        for (const char* name : {"Pine", "Birch", "Fern"}) {
            sc::Document prefab;
            prefab.set_name(name);
            prefab.set_prefab(true);
            const bool tree = std::string_view(name) != "Fern";
            const sc::LocalId root = prefab.create(name, {}).id;
            prefab.find(root)->components["Transform"] = placed(0, 0, 0, 1, 1, 1);
            sc::Entity& trunk = prefab.create("Trunk", root);
            trunk.components["Transform"] = tree ? placed(0, 2, 0, 0.5, 4, 0.5) : placed(0, 0.2, 0, 0.3, 0.4, 0.3);
            trunk.components["MeshRenderer"] = drawn();
            if (tree) trunk.components["Collider"] = json(R"({"size": [1.0, 1.0, 1.0]})");
            JAGE_CHECK(project.add_document(name, "prefab") && prefab.save(p::join(dir, "prefabs/" + std::string(name)), issues));
        }
        JAGE_CHECK(project.save(error));
        if (lies == Lies::Terrain) return;
        sc::Document doc;
        JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
        const auto shape = [&](const std::string& name, j::Value at) { sc::Entity& e = doc.create(name, {}); e.components["Transform"] = std::move(at); e.components["MeshRenderer"] = drawn(); };
        for (int cell = 0; cell < 6; ++cell) shape("Ground " + std::to_string(cell), placed(64 * cell + 32, -0.5, 32, 64, 1, 64));
        shape("Ridge", placed(12, 0, 12, 12, 12, 12, "[0.0, 0.0, 0.38268343, 0.92387953]"));
        shape("Bridge", placed(16, 6, 52, 24, 1, 10));
        JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));
        if (lies == Lies::World) into_world();
    }
    // A project an earlier form of the brush wrote, from the tests' fixtures.
    Land(const std::string& tag, std::string_view fixture) : owner(tag, false), dir(owner.path()) {
        const std::string from = std::string(JAGE_REPO_ROOT) + "/engine/editor/tests/fixtures/" + std::string(fixture);
        std::vector<std::string> folders{""};
        while (!folders.empty()) {
            const std::string at = folders.back();
            folders.pop_back();
            std::vector<p::FileInfo> entries;
            JAGE_CHECK(p::list_directory(from + at, entries) && !entries.empty() && p::create_directories(dir + at));
            for (const p::FileInfo& e : entries) {
                const std::string name = at + "/" + std::string(e.name);
                std::vector<std::uint8_t> bytes;
                if (e.directory) folders.push_back(name);
                else JAGE_CHECK(p::read_file(from + name, bytes) && p::write_file(dir + name, bytes));
            }
        }
    }
    void into_world() {
        std::string error;
        sc::Project project;
        jage::streaming::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = 64;
        o.grid_set = true;
        o.count_x = 6;
        o.count_z = 1;
        jage::streaming::ConvertResult r;
        JAGE_CHECK(project.open(dir, error) && jage::streaming::convert_to_world(project, o, r, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
    }
};

struct Painter {
    std::unique_ptr<Land> made;
    Land& land;
    ed::Session s;
    std::string error;
    explicit Painter(const std::string& tag, Lies lies = Lies::Scene) : Painter(std::make_unique<Land>(tag, lies), nullptr) {}
    explicit Painter(Land& of) : Painter(nullptr, &of) {}
    Painter(std::unique_ptr<Land> own, Land* of) : made(std::move(own)), land(of != nullptr ? *of : *made) {
        s.autosave_enabled = false;
        s.install_console_sink();
        JAGE_CHECK(s.open_project(land.dir, error));
    }
    ~Painter() { s.shutdown(); }
    ed::ObjectBrush& brush() { return ed::object_brush(s); }
    ed::SceneView& view() { return ed::scene_view(s); }
    void open_main() {
        JAGE_CHECK(s.open_scene("main", error) != nullptr);
        look(32);
        view().set_size(kW, kH);
        make_set();
        JAGE_CHECK(rest());
    }
    // Opens the world and waits for the ground at x.
    void open_world(double x) {
        (void)ok("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(x)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(1.0)}, {"load", j::Value(1.0)}}));
        JAGE_CHECK(s.world_editing() != nullptr);
        look(x);
        view().set_size(kW, kH);
    }
    bool resident(std::string_view unit) { const j::Value status = ok("world.status").value; for (const j::Value& v : status.find("resident")->as_array()) if (v.as_string().ends_with(unit)) return true; return false; }
    // Frames of a window: nothing waits in them.
    bool until(const std::function<bool()>& done, double seconds = 120) {
        for (const jage::test::HangDeadline end(seconds); !done() && end.open(); p::sleep_ns(1'000'000)) { s.tick(1.0f / 60); JAGE_CHECK(view().render_now(error, false)); }
        return done();
    }
    void look(double x) { (void)ok("view.camera", obj({{"x", j::Value(x)}, {"y", j::Value(60.0)}, {"z", j::Value(78.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.9)}, {"fov", j::Value(60.0)}})); }
    ed::CommandResult ok(const char* command, const j::Value& args = obj({})) {
        ed::CommandResult r = s.run(command, args);
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        JAGE_CHECK(r.ok);
        return r;
    }
    void make_set() { (void)ok("paint.palette", json(R"({"set": "Wood", "new": true, "prefabs": ["prefabs/Pine", "prefabs/Birch", "prefabs/Fern"]})")); }
    // Frames until every stroke is in its scene and the picture is still.
    bool rest() {
        for (const jage::test::HangDeadline end(120); end.open(); p::sleep_ns(1'000'000)) {
            s.tick(1.0f / 60);
            if (view().stale() && !view().render_now(error, false)) { std::printf("    %s\n", error.c_str()); return false; }
            if (!view().stale() && !brush().waiting() && !brush().goes_on()) return true;
        }
        std::printf("    still: %s\n", brush().status().c_str());
        return false;
    }
    bool event(const char* kind, float x, float y, float z, bool shift = false) {
        const float w[3] = {x, y, z};
        float sx = 0, sy = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, kWf, kHf, w, sx, sy, depth));
        jage::ui::PointerEventRef ev;
        ev.kind = kind;
        ev.button = 1;
        ev.shift = shift;
        ev.x = sx;
        ev.y = sy;
        return brush().pointer(ev, sx, sy, kWf, kHf);
    }
    struct Tree { sc::LocalId id; std::string name; double x = 0, y = 0, z = 0; };
    // What stands in the objects the brush made in a scene, in the world.
    std::vector<Tree> painted(const std::string& document) {
        std::vector<Tree> out;
        const ed::OpenDocument* d = s.document(document);
        if (d == nullptr) return out;
        const auto at = [&](sc::LocalId id) { const j::Array& v = d->doc->find(id)->components.at("Transform").find("position")->as_array(); return std::array<double, 3>{v[0].as_double(), v[1].as_double(), v[2].as_double()}; };
        for (const sc::LocalId id : d->doc->all()) {
            const sc::Entity* e = d->doc->find(id);
            if (!e->components.contains("PaintedObjects")) continue;
            const std::array<double, 3> from = at(id);
            for (const sc::LocalId c : e->children) { const std::array<double, 3> to = at(c); out.push_back({c, d->doc->find(c)->name, from[0] + to[0], from[1] + to[1], from[2] + to[2]}); }
        }
        return out;
    }
    sc::LocalId group(const std::string& document) { const ed::OpenDocument* d = s.document(document); for (const sc::LocalId id : d->doc->all()) if (d->doc->find(id)->components.contains("PaintedObjects")) return id; return {}; }
    std::uint64_t hash(const std::string& document) { return jage::core::fnv1a64(j::write([&] { j::Array all; const ed::OpenDocument* d = s.document(document); for (const sc::LocalId id : d->doc->roots()) all.push_back(d->doc->entity_json(id)); return j::Value(std::move(all)); }())); }
};
double apart(const std::vector<Painter::Tree>& all, bool ferns) {
    double least = 1e9;
    for (std::size_t i = 0; i < all.size(); ++i) for (std::size_t k = i + 1; k < all.size(); ++k)
        if ((all[i].name == "Fern") == ferns && (all[k].name == "Fern") == ferns) least = std::min(least, std::hypot(all[i].x - all[k].x, all[i].z - all[k].z));
    return least;
}
std::map<std::string, std::uint64_t> files_below(const std::string& dir) {
    std::map<std::string, std::uint64_t> out;
    std::vector<std::string> pending{dir};
    while (!pending.empty()) {
        const std::string at = pending.back();
        pending.pop_back();
        std::vector<p::FileInfo> files;
        (void)p::list_directory(at, files);
        for (const p::FileInfo& f : files) {
            const std::string path = p::join(at, f.name);
            if (f.directory) { pending.push_back(path); continue; }
            std::string text;
            JAGE_CHECK(p::read_text(path, text));
            out[path.substr(dir.size())] = jage::core::fnv1a64(text);
        }
    }
    return out;
}
}  // namespace

namespace {
// Every PaintedObjects component below a value, as its file holds it.
void painted_in(const j::Value& v, std::vector<j::Value>& out) {
    if (v.type() == j::Type::Array) { for (const j::Value& x : v.as_array()) painted_in(x, out); return; }
    if (v.type() != j::Type::Object) return;
    for (const auto& [key, value] : v.as_object()) { if (key == "PaintedObjects") out.push_back(value); else painted_in(value, out); }
}
}  // namespace

// A point of version 1 was a struct that named its stroke: each is read as nine numbers of that stroke, in its order.
JAGE_TEST(object_brush, the_points_of_version_1_are_read_as_their_strokes) {
    std::vector<j::Value> stored;
    for (const auto& [path, hash] : files_below(std::string(JAGE_REPO_ROOT) + "/engine/editor/tests/fixtures/wood-of-version-1/scenes/main")) {
        std::string text;
        j::Value file;
        j::ParseError e;
        if (p::read_text(std::string(JAGE_REPO_ROOT) + "/engine/editor/tests/fixtures/wood-of-version-1/scenes/main" + path, text) && j::parse(text, file, e)) painted_in(file, stored);
    }
    JAGE_CHECK(stored.size() == 1);
    if (stored.size() != 1) return;
    const j::Value& old = stored.front();
    JAGE_CHECK(old.find("$v") == nullptr && old.find("points")->as_array().front().type() == j::Type::Object);
    br::Group g;
    JAGE_CHECK(br::read_group(old, g) && g.painted != nullptr);
    if (g.painted == nullptr) return;
    const br::Painted& now = *g.painted;
    const j::Array& points = old.find("points")->as_array();
    JAGE_CHECK(now.strokes.size() == old.find("strokes")->as_array().size() && now.strokes.size() > 1 && now.points.size() == points.size() * br::kPointFloats);
    std::size_t at = 0;
    for (std::size_t k = 0; k < now.strokes.size(); ++k) {
        JAGE_CHECK(now.strokes[k].terrain && now.strokes[k].objects && now.strokes[k].layers == ~0u && !now.strokes[k].goes_on);
        std::uint32_t own = 0;
        for (const j::Value& point : points) {
            if (static_cast<std::size_t>(point.find("stroke")->as_double()) != k) continue;
            ++own;
            if ((at + 1) * br::kPointFloats > now.points.size()) break;
            const float* f = now.points.data() + at++ * br::kPointFloats;
            const j::Array &position = point.find("position")->as_array(), &normal = point.find("normal")->as_array();
            const auto is = [](float a, const j::Value& b) { return a == static_cast<float>(b.as_double()); };
            JAGE_CHECK(is(f[0], position[0]) && is(f[1], position[1]) && is(f[2], position[2]) && is(f[3], normal[0]) && is(f[4], normal[1]) && is(f[5], normal[2]));
            JAGE_CHECK(is(f[6], *point.find("radius")) && is(f[7], *point.find("lift")) && (f[8] != 0) == point.find("joined")->as_bool());
        }
        JAGE_CHECK(own > 0 && now.strokes[k].points == own);
    }
    JAGE_CHECK(at == points.size());
}

// A drag shows its objects and touches no document; its end is one undo step of ordinary prefab instances that keep to the rules.
JAGE_TEST(object_brush_view, a_drag_paints_by_the_rules_and_ends_as_one_undo_step) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Painter f("editor-paint-drag");
    f.open_main();
    (void)f.ok("paint.palette", json(R"({"set": "Wood", "entry": "Fern", "fields": {"slope": [0, 30]}})"));
    (void)f.ok("tool.paint", json(R"({"set": "Wood", "radius": 14, "density": 1, "soft": 0})"));
    JAGE_CHECK(f.brush().key(p::Key::RightBracket) && f.brush().settings.radius > 15 && f.brush().key(p::Key::LeftBracket) && std::fabs(f.brush().settings.radius - 14) < 0.01f);
    const std::uint64_t before = f.hash("main"), revision = f.s.document("main")->revision;
    const std::size_t steps = f.s.undo_mark();
    JAGE_CHECK(f.event("move", 20, 0, 24) && f.event("down", 20, 0, 24) && f.event("move", 34, 0, 26) && f.event("move", 48, 0, 28));
    for (const jage::test::HangDeadline end(60); end.open() && f.brush().tally().made <= 200; p::sleep_ns(1'000'000)) { f.s.tick(1.0f / 60); JAGE_CHECK(f.view().render_now(f.error, false)); }
    JAGE_CHECK(f.brush().stroking() && f.brush().tally().preview && f.brush().tally().made > 200);
    JAGE_CHECK(f.s.document("main")->revision == revision && f.s.undo_mark() == steps);
    JAGE_CHECK(f.event("up", 48, 0, 28) && f.rest());
    const std::vector<Painter::Tree> made = f.painted("main");
    std::printf("    %zu objects: %s\n", made.size(), f.brush().status().c_str());
    JAGE_CHECK(f.s.undo_mark() == steps + 1 && made.size() > 200 && f.s.document("main")->doc->find(f.group("main"))->name == "Wood");
    JAGE_CHECK(apart(made, false) >= 4.99 && apart(made, true) >= 0.799);
    // the ridge's sides are too steep for each of the three
    JAGE_CHECK(std::none_of(made.begin(), made.end(), [](const Painter::Tree& t) { return std::fabs(t.x - 12) < 8 && std::fabs(t.z - 12) < 5.9; }) && f.brush().tally().refused[static_cast<std::size_t>(br::Refusal::Slope)] > 0);
    const sc::Entity* one = f.s.document("main")->doc->find(made.front().id);
    JAGE_CHECK(one->prefab != nullptr && one->components.contains("PaintedBy") && one->prefab->path == "prefabs/" + made.front().name);
    const std::uint64_t after = f.hash("main");
    JAGE_CHECK(f.s.run("edit.undo").ok && f.hash("main") == before && f.s.undo_mark() == steps && f.s.run("edit.redo").ok && f.hash("main") == after && f.rest());

    // Shift erases, again as one step; Escape drops a stroke that is on its way
    JAGE_CHECK(f.event("down", 34, 0, 26, true) && f.event("up", 34, 0, 26, true) && f.rest());
    const std::vector<Painter::Tree> left = f.painted("main");
    JAGE_CHECK(f.s.undo_mark() == steps + 2 && left.size() < made.size() && std::none_of(left.begin(), left.end(), [](const Painter::Tree& t) { return std::hypot(t.x - 34, t.z - 26) < 12; }));
    const std::uint64_t erased = f.hash("main");
    JAGE_CHECK(f.event("down", 34, 0, 26) && f.brush().key(p::Key::Escape) && !f.event("up", 34, 0, 26) && f.rest() && f.hash("main") == erased && f.s.undo_mark() == steps + 2);
}

// Commands paint on a bridge or below it, on meshes the person allows, and the call that is logged makes the same objects.
JAGE_TEST(object_brush_view, a_stroke_by_command_takes_the_surface_it_is_given_and_repeats) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Painter f("editor-paint-command");
    f.open_main();
    const auto heights = [&] { std::set<int> out; for (const Painter::Tree& t : f.painted("main")) out.insert(static_cast<int>(std::lround(t.y * 10))); return out; };
    const auto stroke = [&](const char* args) { const ed::CommandResult r = f.ok("paint.stroke", json(args)); std::printf("    %s\n", j::write_line(r.value).c_str()); return r; };
    const ed::CommandResult over = stroke(R"({"set": "Wood", "points": [[16, 6.5, 52]], "radius": 4, "density": 1, "soft": 0})");
    JAGE_CHECK(over.value.find("made")->as_double() > 20 && heights() == std::set<int>{65});
    // the same objects under the same stable ids in the same places
    const auto stand = [&] {
        std::map<std::uint64_t, std::string> out;
        for (const Painter::Tree& t : f.painted("main")) { const sc::Entity* e = f.s.document("main")->doc->find(t.id); out[e->stable] = t.name + j::write(e->components.at("Transform")); }
        return out;
    };
    const std::map<std::uint64_t, std::string> first = stand();
    JAGE_CHECK(f.s.run("edit.undo").ok && stand().empty() && f.s.run("paint.stroke", over.resolved).ok && stand() == first);
    JAGE_CHECK(f.s.run("edit.undo").ok);
    (void)stroke(R"({"set": "Wood", "points": [[16, 0, 52]], "radius": 4, "density": 0.4, "soft": 0})");
    JAGE_CHECK(heights() == std::set<int>{0});
    // what stands there already is no ground
    (void)stroke(R"({"set": "Wood", "points": [[16, 0, 52]], "radius": 4, "density": 1, "soft": 0})");
    JAGE_CHECK(heights() == std::set<int>{0} && apart(f.painted("main"), true) >= 0.799);
    const std::size_t steps = f.s.undo_mark();
    const ed::CommandResult none = stroke(R"({"set": "Wood", "area": [40, 40, 60, 60], "objects": false})");
    JAGE_CHECK(none.value.find("made")->as_double() == 0 && none.value.find("refused")->find("a surface the brush leaves out") != nullptr && f.s.undo_mark() == steps);

    // one entry alone, thinning and another prefab in the same places, each a command and one step
    const ed::CommandResult ferns = stroke(R"({"set": "Wood", "only": "Fern", "area": [36, 4, 60, 30], "density": 1})");
    JAGE_CHECK(ferns.ok && f.s.undo_mark() == steps + 1);
    const auto count = [&](std::string_view name) { const std::vector<Painter::Tree> all = f.painted("main"); return std::count_if(all.begin(), all.end(), [&](const Painter::Tree& t) { return t.name == name && t.x > 30 && t.z < 34; }); };
    const auto dense = count("Fern");
    JAGE_CHECK(dense > 300 && count("Pine") == 0 && count("Birch") == 0);
    JAGE_CHECK(f.ok("paint.thin", json(R"({"set": "Wood", "area": [30, 0, 64, 34], "density": 0.2, "soft": 0})")).ok && f.s.undo_mark() == steps + 2);
    JAGE_CHECK(count("Fern") > 0 && count("Fern") < dense / 2);
    (void)stroke(R"({"set": "Wood", "only": "Pine", "area": [36, 4, 60, 30], "density": 1})");
    const auto pines = count("Pine");
    JAGE_CHECK(pines > 12 && f.ok("paint.replace", json(R"({"set": "Wood", "only": "Birch", "area": [30, 0, 64, 34], "soft": 0})")).ok && count("Pine") == 0 && count("Birch") == pines);
    // an area is taken whole, its corners and the edge between two rows of the brush too
    const auto inside = [&] { const std::vector<Painter::Tree> all = f.painted("main"); return std::count_if(all.begin(), all.end(), [](const Painter::Tree& t) { return t.x > 40 && t.x < 56 && t.z > 8 && t.z < 26; }); };
    const auto stood = inside();
    JAGE_CHECK(stood > 20 && f.ok("paint.erase", json(R"({"set": "Wood", "area": [40, 8, 56, 26], "soft": 0})")).ok);
    std::printf("    in the area erased: %td before, %td after\n", stood, inside());
    JAGE_CHECK(inside() == 0 && !f.painted("main").empty());
    JAGE_CHECK(f.ok("paint.erase", json(R"({"set": "Wood", "area": [0, 0, 72, 64], "soft": 0})")).ok && f.painted("main").empty() && !f.group("main").valid());
    // a renamed prefab stays in the set
    JAGE_CHECK(f.ok("asset.document.rename", json(R"({"path": "prefabs/Fern", "name": "Bracken", "force": true})")).ok);
    const ed::CommandResult entries = f.ok("paint.palette", json(R"({"set": "Wood"})"));
    JAGE_CHECK(entries.value.find("entries")->as_array().size() == 3 && entries.value.find("entries")->as_array()[2].find("prefab")->as_string() == "prefabs/Bracken");
}

// A tree somebody moved, one pulled out of the forest and the place of a deleted one outlive every painting again; without a change there is no step.
JAGE_TEST(object_brush_view, painting_again_keeps_what_was_edited_by_hand) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Painter f("editor-paint-again");
    f.open_main();
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "area": [24, 4, 62, 60], "density": 0.9})"));
    std::size_t steps = f.s.undo_mark();
    const ed::CommandResult same = f.ok("paint.again", json(R"({"set": "Wood"})"));
    JAGE_CHECK(same.value.find("made")->as_double() == 0 && same.value.find("removed")->as_double() == 0 && f.s.undo_mark() == steps);
    std::vector<Painter::Tree> trees;
    for (const Painter::Tree& t : f.painted("main")) if (t.name != "Fern") trees.push_back(t);
    JAGE_CHECK(trees.size() > 20);
    if (trees.size() <= 20) return;
    const Painter::Tree moved = trees[2], deleted = trees[9], pulled = trees[15];
    f.s.select({moved.id}, moved.id);
    (void)f.ok("transform.move", obj({{"x", j::Value(1.5)}}));
    steps = f.s.undo_mark();
    const std::uint64_t whole = f.hash("main");
    (void)f.ok("entity.delete", obj({{"ids", j::Value(j::Array{j::Value(deleted.id.str())})}}));
    JAGE_CHECK(f.s.undo_mark() == steps + 1 && f.s.run("edit.undo").ok && f.hash("main") == whole && f.s.run("edit.redo").ok);
    (void)f.ok("entity.reparent", obj({{"id", j::Value(pulled.id.str())}, {"parent", j::Value("")}}));
    const auto free_of = [&](double x, double z, double apart_by) {
        for (const Painter::Tree& t : f.painted("main")) if (t.name != "Fern" && t.id != moved.id && std::hypot(t.x - x, t.z - z) < apart_by) return false;
        return true;
    };
    for (const int seed : {5, 6}) {
        steps = f.s.undo_mark();
        const std::uint64_t before = f.hash("main");
        const ed::CommandResult r = f.ok("paint.again", obj({{"set", j::Value("Wood")}, {"seed", j::Value(seed)}}));
        std::printf("    %s\n", j::write_line(r.value).c_str());
        JAGE_CHECK(r.value.find("made")->as_double() > 100 && f.s.undo_mark() == steps + 1);
        const std::vector<Painter::Tree> now = f.painted("main");
        const auto it = std::find_if(now.begin(), now.end(), [&](const Painter::Tree& t) { return t.id == moved.id; });
        JAGE_CHECK(it != now.end() && std::fabs(it->x - moved.x - 1.5) < 0.01 && f.s.document("main")->doc->find(pulled.id) != nullptr);
        JAGE_CHECK(free_of(moved.x + 1.5, moved.z, 4.98) && free_of(moved.x, moved.z, 2.48) && free_of(deleted.x, deleted.z, 2.48) && free_of(pulled.x, pulled.z, 2.48));
        const std::uint64_t after = f.hash("main");
        JAGE_CHECK(f.s.run("edit.undo").ok && f.hash("main") == before && f.s.run("edit.redo").ok && f.hash("main") == after);
    }
    // an object of the brush that was moved as a whole says so and keeps its trees
    f.s.select({f.group("main")}, f.group("main"));
    (void)f.ok("transform.move", obj({{"x", j::Value(3.0)}}));
    const std::uint64_t stands = f.hash("main");
    const ed::CommandResult r = f.s.run("paint.again", json(R"({"set": "Wood", "seed": 9})"));
    JAGE_CHECK(!r.ok && r.error.find("was moved") != std::string::npos && f.hash("main") == stands);
}

// A stroke over a border of a streamed world lands in the chunks it met, one undo takes all of it back, the save writes those chunks alone and the trunks collide with their chunk.
JAGE_TEST(object_brush_view, a_stroke_over_a_chunk_border_lands_in_each_chunk) {
    if (!jage::test::require_native_backend("the object brush in a streamed world")) return;
    Painter f("editor-paint-world", Lies::World);
    ed::Session& s = f.s;
    (void)f.ok("world.open", json(R"({"world": "w", "x": 64.0, "y": 30.0, "z": 60.0, "activate": 1.0, "load": 1.0})"));
    JAGE_CHECK(s.world_editing() != nullptr);
    if (s.world_editing() == nullptr) return;
    f.look(64);
    f.view().set_size(kW, kH);
    f.make_set();
    JAGE_CHECK(f.rest());
    const std::map<std::string, std::uint64_t> before = files_below(p::join(f.land.dir, "scenes/w"));
    const std::size_t steps = s.undo_mark();
    const ed::CommandResult made = f.ok("paint.stroke", json(R"({"set": "Wood", "points": [[50, 0, 32], [78, 0, 32]], "radius": 12, "density": 1, "soft": 0})"));
    std::printf("    %s\n", j::write_line(made.value).c_str());
    std::set<std::string> scenes;
    for (const j::Value& v : made.value.find("scenes")->as_array()) scenes.insert(v.as_string());
    JAGE_CHECK((scenes == std::set<std::string>{"w/000_000", "w/001_000"}) && s.undo_mark() == steps + 1);
    std::vector<Painter::Tree> left = f.painted("w/000_000"), right = f.painted("w/001_000");
    JAGE_CHECK(left.size() > 50 && right.size() > 50 && std::all_of(left.begin(), left.end(), [](const Painter::Tree& t) { return t.x < 64; }) && std::all_of(right.begin(), right.end(), [](const Painter::Tree& t) { return t.x >= 64; }));
    std::vector<Painter::Tree> all = left;
    all.insert(all.end(), right.begin(), right.end());
    JAGE_CHECK(apart(all, false) >= 4.99 && apart(all, true) >= 0.799);  // over the border as well
    JAGE_CHECK(f.ok("world.save").ok);
    std::set<std::string> written;
    for (const auto& [path, hash] : files_below(p::join(f.land.dir, "scenes/w"))) if (const auto it = before.find(path); it == before.end() || it->second != hash) written.insert(path);
    for (const std::string& path : written) if (path.find("chunks/") != std::string::npos) JAGE_CHECK(path.find("000_000") != std::string::npos || path.find("001_000") != std::string::npos);
    JAGE_CHECK(std::any_of(written.begin(), written.end(), [](const std::string& path) { return path.find("000_000") != std::string::npos; }));

    // the trunk stops a ray while its chunk is there, and goes with it
    JAGE_CHECK(f.rest());
    const auto tree = std::find_if(left.begin(), left.end(), [](const Painter::Tree& t) { return t.name != "Fern"; });
    JAGE_CHECK(tree != left.end());
    if (tree == left.end()) return;
    const auto top = [&] {
        jage::physics::Hit hit;
        return jage::physics::raycast(*f.view().shown_world(), {static_cast<float>(tree->x), 60, static_cast<float>(tree->z)}, {0, -1, 0}, 100, hit) ? wide(hit.point.y) : -1.0;
    };
    const auto resident = [&](std::string_view unit) { const j::Value status = f.ok("world.status").value; for (const j::Value& v : status.find("resident")->as_array()) if (v.as_string().ends_with(unit)) return true; return false; };
    std::printf("    the trunk's top at %.2f m\n", top());
    JAGE_CHECK(top() > 3 && resident("000_000"));
    const auto moves = [&](double x, bool there) { f.look(x); for (const jage::test::HangDeadline end(120); end.open() && (f.view().stale() || resident("000_000") != there); p::sleep_ns(1'000'000)) { s.tick(1.0f / 60); JAGE_CHECK(f.view().render_now(f.error, false)); } };
    moves(350, false);
    JAGE_CHECK(!resident("000_000") && top() < 3);
    moves(64, true);
    JAGE_CHECK(resident("000_000") && top() > 3);

    // a new seed for both chunks is one step too, and so is taking the stroke back
    const std::uint64_t one = f.hash("w/000_000"), two = f.hash("w/001_000");
    const std::size_t mark = s.undo_mark();
    const ed::CommandResult again = f.ok("paint.again", json(R"({"set": "Wood", "seed": 11})"));
    JAGE_CHECK(again.value.find("scenes")->as_array().size() == 2 && s.undo_mark() == mark + 1 && f.hash("w/000_000") != one && f.hash("w/001_000") != two);
    left = f.painted("w/000_000");
    right = f.painted("w/001_000");
    all = left;
    all.insert(all.end(), right.begin(), right.end());
    JAGE_CHECK(apart(all, false) >= 4.99);
    JAGE_CHECK(s.run("edit.undo").ok && f.hash("w/000_000") == one && f.hash("w/001_000") == two);
    JAGE_CHECK(s.run("edit.undo").ok && f.painted("w/000_000").empty() && f.painted("w/001_000").empty());
    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// The layers of the ground and what the stroke was painted on belong to its painting again, whatever the bar says by then.
JAGE_TEST(object_brush_view, painting_again_knows_the_ground_and_what_the_stroke_was_painted_on) {
    if (!jage::test::require_native_backend("the object brush on terrain")) return;
    {
        Painter f("editor-paint-layers", Lies::Terrain);
        f.open_world(64);
        f.make_set();
        for (const char* entry : {"Pine", "Birch", "Fern"}) (void)f.ok("paint.palette", obj({{"set", j::Value("Wood")}, {"entry", j::Value(entry)}, {"fields", json(R"({"layers": ["layer-001"], "slope": [0, 90]})")}}));
        JAGE_CHECK(f.rest());
        const ed::CommandResult made = f.ok("paint.stroke", json(R"({"set": "Wood", "area": [30, 8, 98, 56], "density": 1, "soft": 0, "objects": false})"));
        std::printf("    %s\n", j::write_line(made.value).c_str());
        const auto stand = [&] { std::vector<Painter::Tree> all = f.painted("w/000_000"), more = f.painted("w/001_000"); all.insert(all.end(), more.begin(), more.end()); return all; };
        const auto on_layer = [&] { const std::vector<Painter::Tree> all = stand(); return all.size() > 100 && std::all_of(all.begin(), all.end(), [](const Painter::Tree& t) { return sc::synthetic_terrain_paint(static_cast<std::int64_t>(std::floor(t.x)), static_cast<std::int64_t>(std::floor(t.z)), 1, 2) == 1; }); };
        JAGE_CHECK(on_layer() && made.value.find("refused")->find(br::refusal_text(br::Refusal::Layer)) != nullptr);
        (void)f.ok("tool.paint", json(R"({"set": "Wood", "terrain": false, "objects": true})"));
        const std::size_t steps = f.s.undo_mark(), count = stand().size();
        const ed::CommandResult same = f.ok("paint.again", json(R"({"set": "Wood"})"));
        std::printf("    %s\n", j::write_line(same.value).c_str());
        JAGE_CHECK(same.value.find("made")->as_double() == 0 && same.value.find("removed")->as_double() == 0 && f.s.undo_mark() == steps && stand().size() == count);
        (void)f.ok("paint.again", json(R"({"set": "Wood", "seed": 4})"));
        JAGE_CHECK(f.s.undo_mark() == steps + 1 && on_layer());
        JAGE_CHECK(f.s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    }
    Painter f("editor-paint-surfaces");
    f.open_main();
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "area": [30, 4, 62, 40], "density": 0.8})"));
    (void)f.ok("tool.paint", json(R"({"set": "Wood", "terrain": true, "objects": false})"));
    const std::uint64_t before = f.hash("main");
    const ed::CommandResult same = f.ok("paint.again", json(R"({"set": "Wood"})"));
    JAGE_CHECK(!f.painted("main").empty() && same.value.find("removed")->as_double() == 0 && f.hash("main") == before);
}

// Beside a lake the rules read how far its shore is, in little of each tick.
JAGE_TEST(object_brush_view, a_stroke_beside_water_keeps_the_distance_its_rule_says) {
    if (!jage::test::require_native_backend("the object brush beside water")) return;
    Painter f("editor-paint-water");
    f.open_main();
    (void)f.ok("water.add", json(R"({"position": [44, 0.5, 32], "size": [12, 1, 10]})"));
    for (const char* entry : {"Pine", "Birch", "Fern"}) (void)f.ok("paint.palette", obj({{"set", j::Value("Wood")}, {"entry", j::Value(entry)}, {"fields", json(R"({"water": [3, 9]})")}}));
    JAGE_CHECK(f.rest());
    const ed::CommandResult made = f.ok("paint.stroke", json(R"({"set": "Wood", "area": [26, 6, 63, 60], "density": 1, "soft": 0})"));
    std::printf("    %s\n", j::write_line(made.value).c_str());
    // the shore is read from samples a metre apart
    const auto shore = [](const Painter::Tree& t) { return std::hypot(std::max(std::fabs(t.x - 44) - 6, 0.0), std::max(std::fabs(t.z - 32) - 5, 0.0)); };
    const auto keeps = [&] { const std::vector<Painter::Tree> all = f.painted("main"); return all.size() > 200 && std::all_of(all.begin(), all.end(), [&](const Painter::Tree& t) { return shore(t) > 2.2 && shore(t) < 9.8; }); };
    JAGE_CHECK(keeps() && made.value.find("refused")->find(br::refusal_text(br::Refusal::Water)) != nullptr);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.rest());
    // the same between the frames of a window
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    f.s.frame_loop = true;
    jage::test::timing_bound("editor.object_brush_view longest tick of the brush's own beside water", jage::test::Bound::Below, 12.0, "ms", [&] {
        (void)f.brush().costs();
        ed::CommandResult answer;
        const ed::CommandResult asked = f.s.run("paint.stroke", made.resolved);
        JAGE_CHECK(asked.ok && asked.later && f.until([&] { return asked.later(f.s, answer); }) && answer.ok && keeps());
        const ed::ObjectBrush::Costs costs = f.brush().costs();
        std::printf("    %.2f ms a tick at most, %u rays at once\n", costs.tick_ms, costs.rays);
        JAGE_CHECK(f.s.run("edit.undo").ok && f.painted("main").empty());
        return costs.tick_ms;
    });
    f.s.frame_loop = false;
    if (!started) jage::jobs::stop();
}

// Where the ground of a chunk does not come in time or cannot be read, what is painted there stays, also where the stroke only reached over its
// border, and the chunk beside it, which keeps the same points, is painted again next to it.
JAGE_TEST(object_brush_view, a_chunk_whose_ground_does_not_load_keeps_what_is_painted_there) {
    if (!jage::test::require_native_backend("the object brush in a streamed world")) return;
    for (const char* points : {"[[50, 0, 32], [78, 0, 32]]", "[[70, 0, 32]]"}) {
        Painter f("editor-paint-no-ground", Lies::World);
        f.open_world(64);
        f.make_set();
        JAGE_CHECK(f.rest());
        (void)f.ok("paint.stroke", json(std::string(R"({"set": "Wood", "points": )") + points + R"(, "radius": 12, "density": 1, "soft": 0})"));
        JAGE_CHECK(f.rest() && f.painted("w/000_000").size() > 5);
        const std::uint64_t left = f.hash("w/000_000"), right = f.hash("w/001_000");
        f.brush().waits.ground_ns = -1;
        const ed::CommandResult late = f.ok("paint.again", json(R"({"set": "Wood", "seed": 11})"));
        std::printf("    %s\n", j::write_line(late.value).c_str());
        JAGE_CHECK(f.hash("w/000_000") == left && f.hash("w/001_000") == right && late.value.find("left_out") != nullptr && late.value.find("left_out")->as_array().size() == 2);
        f.brush().waits = {};
        JAGE_CHECK(f.rest());
        // a chunk goes once it is saved and the camera is more than two cells past all it covers, and the one beside it stays
        JAGE_CHECK(f.ok("world.save").ok);
        const auto& cover = f.view().streamed()->index.record(0).cover;
        std::printf("    w/000_000 covers the cells %d to %d\n", cover[0], cover[2]);
        f.look((cover[2] + 3.5) * 64);
        const bool gone = f.until([&] { return !f.resident("000_000"); });
        if (!gone) std::printf("    %s\n", j::write_line(f.ok("world.status").value).c_str());
        JAGE_CHECK(gone && f.rest() && f.resident("001_000"));
        using Residency = jage::streaming::Residency;
        struct Broken { Broken() { Residency::fault_reads(Residency::ReadFault::Failed, [](std::uint32_t unit) { return unit != 0; }); } ~Broken() { Residency::fault_reads(Residency::ReadFault::None); } };
        const Broken first;
        const ed::CommandResult r = f.ok("paint.again", json(R"({"set": "Wood", "seed": 11})"));
        std::printf("    %s\n", j::write_line(r.value).c_str());
        JAGE_CHECK(f.hash("w/000_000") == left && f.hash("w/001_000") != right);
        const j::Value* const kept = r.value.find("left_out");
        JAGE_CHECK(kept != nullptr && kept->as_array().size() == 1 && kept->as_array()[0].as_string() == "w/000_000: the ground a stroke was painted on is not to be seen there, so it stays as it is");
        std::vector<Painter::Tree> all = f.painted("w/000_000"), more = f.painted("w/001_000");
        all.insert(all.end(), more.begin(), more.end());
        JAGE_CHECK(more.size() > 50 && apart(all, false) >= 4.99);
        JAGE_CHECK(f.s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    }
}

// A forest painted in a plain scene lies in one chunk after the conversion: what stands past that chunk's cell stays when it is painted again.
JAGE_TEST(object_brush_view, objects_past_their_chunk_stay_when_the_set_is_painted_again) {
    if (!jage::test::require_native_backend("the object brush in a streamed world")) return;
    Land land("editor-paint-converted", Lies::Scene);
    {
        Painter f(land);
        f.open_main();
        (void)f.ok("paint.stroke", json(R"({"set": "Wood", "area": [40, 16, 88, 48], "density": 1, "soft": 0})"));
        JAGE_CHECK(f.painted("main").size() > 200 && f.ok("scene.save").ok);
    }
    land.into_world();
    Painter f(land);
    f.open_world(64);
    JAGE_CHECK(f.rest());
    for (const char* scene : {"w/000_000", "w/001_000"}) JAGE_CHECK(f.s.load_scene(scene, false, f.error) != nullptr);
    const std::string home = f.painted("w/000_000").empty() ? "w/001_000" : "w/000_000";
    const auto beyond = [&] { std::set<std::uint32_t> out; for (const Painter::Tree& t : f.painted(home)) if ((t.x < 64) != (home == "w/000_000")) out.insert(t.id.value); return out; };
    const std::set<std::uint32_t> before = beyond();
    const std::size_t all = f.painted(home).size();
    const ed::CommandResult r = f.ok("paint.again", json(R"({"set": "Wood", "seed": 5})"));
    std::printf("    %zu objects in %s, %zu past its cell; %s\n", all, home.c_str(), before.size(), j::write_line(r.value).c_str());
    JAGE_CHECK(before.size() > 50 && before.size() < all && beyond() == before && r.value.find("made")->as_double() > 50);
    JAGE_CHECK(r.value.find("left_out")->as_array().size() == 1 && r.value.find("left_out")->as_array()[0].as_string().find("stand outside their chunk and stay as they are") != std::string::npos);
    JAGE_CHECK(apart(f.painted(home), false) >= 4.99);
    JAGE_CHECK(f.s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

// Painting again asks other places than the stroke painted: where the ground of a stroke is hidden or its mesh is gone, the wood on it stays.
JAGE_TEST(object_brush_view, a_wood_whose_ground_is_not_to_be_seen_stays_when_it_is_painted_again) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Painter f("editor-paint-ground-gone");
    f.open_main();
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "points": [[16, 6.5, 52]], "radius": 4, "density": 1, "soft": 0})"));
    const std::size_t count = f.painted("main").size();
    JAGE_CHECK(count > 20);
    sc::LocalId bridge;
    for (const sc::LocalId id : f.s.document("main")->doc->all()) if (f.s.document("main")->doc->find(id)->name == "Bridge") bridge = id;
    JAGE_CHECK(bridge.valid());
    if (!bridge.valid()) return;
    const j::Value drawn = f.s.document("main")->doc->find(bridge)->components.at("MeshRenderer");
    const auto again = [&] {
        const ed::CommandResult r = f.s.run("paint.again", json(R"({"set": "Wood", "seed": 3})"));
        const std::string said = r.ok ? j::write_line(r.value) : r.error;
        std::printf("    %s\n", said.c_str());
        return said;
    };
    const auto on_bridge = [&] { const std::vector<Painter::Tree> all = f.painted("main"); return std::all_of(all.begin(), all.end(), [](const Painter::Tree& t) { return std::lround(t.y * 10) == 65; }); };
    // hidden with the eye
    (void)f.ok("view.hide", obj({{"id", j::Value(bridge.str())}, {"on", j::Value(true)}}));
    JAGE_CHECK(f.rest());
    const std::uint64_t hidden = f.hash("main");
    JAGE_CHECK(again().find("stays as it is") != std::string::npos && f.hash("main") == hidden && f.painted("main").size() == count);
    (void)f.ok("view.hide", obj({{"id", j::Value(bridge.str())}, {"on", j::Value(false)}}));
    JAGE_CHECK(f.rest());
    // its mesh names a model that is not there
    std::string mesh = drawn.find("mesh")->as_string();
    mesh.back() = mesh.back() == '0' ? '1' : '0';
    const j::Value lost = obj({{"mesh", j::Value(mesh)}, {"material", *drawn.find("material")}});
    if (!f.s.run("component.add", obj({{"id", j::Value(bridge.str())}, {"type", j::Value("MeshRenderer")}, {"value", lost}})).ok) (void)f.ok("component.remove", obj({{"id", j::Value(bridge.str())}, {"type", j::Value("MeshRenderer")}}));
    JAGE_CHECK(f.rest());
    const std::uint64_t gone = f.hash("main");
    JAGE_CHECK(again().find("stays as it is") != std::string::npos && f.hash("main") == gone && f.painted("main").size() == count);
    // with its ground back the same call paints the wood again, on the bridge
    (void)f.ok("component.add", obj({{"id", j::Value(bridge.str())}, {"type", j::Value("MeshRenderer")}, {"value", drawn}}));
    JAGE_CHECK(f.rest());
    const std::uint64_t back = f.hash("main");
    JAGE_CHECK(again().find("stays as it is") == std::string::npos && f.hash("main") != back && f.painted("main").size() > 20 && on_bridge());
}

// The rock a stroke lay on is deleted: once what stood on it was deleted or erased as well, its points keep nothing from being painted again.
JAGE_TEST(object_brush_view, a_set_is_painted_again_where_a_rock_under_it_is_gone) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Painter f("editor-paint-rock-gone");
    f.open_main();
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "points": [[16, 6.5, 52]], "radius": 4, "density": 1, "soft": 0})"));
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "area": [34, 6, 56, 28], "density": 0.8, "soft": 0})"));
    const auto above = [&] { std::vector<sc::LocalId> out; for (const Painter::Tree& t : f.painted("main")) if (t.y > 3) out.push_back(t.id); return out; };
    const auto again = [&](int seed) {
        const ed::CommandResult r = f.s.run("paint.again", obj({{"set", j::Value("Wood")}, {"seed", j::Value(seed)}}));
        const std::string said = r.ok ? j::write_line(r.value) : r.error;
        std::printf("    %s\n", said.c_str());
        return said;
    };
    const std::size_t count = f.painted("main").size();
    JAGE_CHECK(above().size() > 20 && count > above().size() + 100);
    for (const sc::LocalId id : f.s.document("main")->doc->all()) if (f.s.document("main")->doc->find(id)->name == "Bridge") { (void)f.ok("entity.delete", obj({{"id", j::Value(id.str())}})); break; }
    JAGE_CHECK(f.rest());
    // what still stands there keeps the scene
    const std::uint64_t air = f.hash("main");
    const std::size_t steps = f.s.undo_mark();
    JAGE_CHECK(again(3).find("stays as it is") != std::string::npos && f.hash("main") == air);
    for (const sc::LocalId id : above()) (void)f.ok("entity.delete", obj({{"id", j::Value(id.str())}}));
    JAGE_CHECK(f.rest());
    const std::uint64_t cleared = f.hash("main");
    JAGE_CHECK(again(3).find("stays as it is") == std::string::npos && f.hash("main") != cleared && above().empty() && f.painted("main").size() > 100);
    while (f.s.undo_mark() > steps && f.s.run("edit.undo").ok) {}
    JAGE_CHECK(f.hash("main") == air && f.rest());
    // erased, with another wood on the ground below since
    (void)f.ok("paint.erase", json(R"({"set": "Wood", "points": [[16, 6.5, 52]], "radius": 6, "soft": 0})"));
    JAGE_CHECK(above().empty());
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "points": [[16, 0, 52]], "radius": 4, "density": 1, "soft": 0})"));
    const auto below = [&] { const std::vector<Painter::Tree> all = f.painted("main"); return std::count_if(all.begin(), all.end(), [](const Painter::Tree& t) { return t.x < 22 && t.z > 44; }); };
    JAGE_CHECK(below() > 20);
    const std::uint64_t anew = f.hash("main");
    JAGE_CHECK(again(5).find("stays as it is") == std::string::npos && f.hash("main") != anew && above().empty() && below() > 20);
}

// Right after a scene is opened its ground is still read: a set painted again waits for it, and for a load that begins later as long once more.
JAGE_TEST(object_brush_view, painting_again_waits_for_a_ground_that_comes_late) {
    if (!jage::test::require_native_backend("the object brush in a window")) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    struct Hold { Hold() { on(true); } ~Hold() { on(false); } static void on(bool holds) { jage::renderer::StreamedAssets::hold_reads(holds); } };
    Land land("editor-paint-late-ground", Lies::Scene);
    std::string later;
    {
        Painter f(land);
        f.open_main();
        (void)f.ok("paint.stroke", json(R"({"set": "Wood", "points": [[16, 6.5, 52]], "radius": 4, "density": 1, "soft": 0})"));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(land.dir, "assets/models/box.glb"), bytes) && p::write_file(p::join(land.dir, "assets/models/later.glb"), bytes));
        JAGE_CHECK(f.ok("asset.scan").ok && f.ok("scene.save").ok);
        for (const a::AssetRecord& r : f.s.assets()->records()) for (const a::SubAsset& of : r.subassets) if (r.path.ends_with("later.glb") && of.name == "mesh:Box") later = of.id.str();
        JAGE_CHECK(!later.empty());
    }
    {
        const Hold reads;
        Painter f(land);
        ed::Session& s = f.s;
        s.frame_loop = true;
        JAGE_CHECK(s.open_scene("main", f.error) != nullptr);
        f.look(32);
        f.view().set_size(kW, kH);
        JAGE_CHECK(f.until([&] { return f.view().assets_loading() != 0; }));
        const std::uint64_t before = f.hash("main");
        const std::size_t count = f.painted("main").size();
        f.brush().waits.mesh_ns = 600'000'000'000;
        const ed::CommandResult asked = s.run("paint.again", json(R"({"set": "Wood", "seed": 3})"));
        ed::CommandResult answer;
        JAGE_CHECK(asked.ok && asked.later && count > 20);
        if (!asked.later) return;
        // by then it has come to the ground
        int frames = 0;
        JAGE_CHECK(f.until([&] { return ++frames > 60; }) && !asked.later(s, answer) && f.hash("main") == before);
        Hold::on(false);
        JAGE_CHECK(f.until([&] { return f.view().assets_loading() == 0; }));
        s.tick(1.0f / 60);
        // something else is read before it has seen all of its ground
        Hold::on(true);
        const sc::Entity* const ridge = s.document("main")->doc->find_name("Ridge");
        JAGE_CHECK(ridge != nullptr && s.apply_beside("main", sc::cmd_set_component(ridge->id, "MeshRenderer", obj({{"mesh", j::Value(later)}, {"material", *ridge->components.at("MeshRenderer").find("material")}}))).ok);
        for (int i = 0; i < 10 && f.view().assets_loading() == 0; ++i) JAGE_CHECK(f.view().render_now(f.error, false));
        JAGE_CHECK(f.view().assets_loading() != 0);
        f.brush().waits.mesh_ns = 1;
        s.tick(1.0f / 60);
        f.brush().waits.mesh_ns = 600'000'000'000;
        Hold::on(false);
        JAGE_CHECK(f.until([&] { return asked.later(s, answer); }) && answer.ok);
        std::printf("    %s\n", (answer.ok ? j::write_line(answer.value) : answer.error).c_str());
        JAGE_CHECK(answer.ok && answer.value.find("left_out")->as_array().empty() && answer.value.find("made")->as_double() > 0 && f.painted("main").size() > 20);
        s.frame_loop = false;
    }
    if (!started) jage::jobs::stop();
}

// What is hidden or locked is not touched by any mode, and keeps its room.
JAGE_TEST(object_brush_view, hidden_and_locked_objects_stay_whatever_is_painted_over_them) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Painter f("editor-paint-marks");
    f.open_main();
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "area": [32, 4, 60, 34], "density": 1, "soft": 0})"));
    std::vector<Painter::Tree> trees, ferns;
    for (const Painter::Tree& t : f.painted("main")) (t.name == "Fern" ? ferns : trees).push_back(t);
    JAGE_CHECK(trees.size() > 20 && ferns.size() > 200);
    if (trees.size() <= 20 || ferns.size() <= 200) return;
    const std::array<Painter::Tree, 3> kept = {trees[4], trees[11], ferns[90]};
    const auto mark = [&](const char* command, const Painter::Tree& t, bool on) { (void)f.ok(command, obj({{"id", j::Value(t.id.str())}, {"on", j::Value(on)}})); };
    mark("view.hide", kept[0], true);
    mark("view.lock", kept[1], true);
    mark("view.lock", kept[2], true);
    JAGE_CHECK(f.rest());
    const auto stand = [&] { return std::all_of(kept.begin(), kept.end(), [&](const Painter::Tree& t) { const sc::Entity* e = f.s.document("main")->doc->find(t.id); return e != nullptr && e->name == t.name; }); };
    (void)f.ok("paint.replace", json(R"({"set": "Wood", "only": "Birch", "area": [32, 4, 60, 34], "soft": 0})"));
    JAGE_CHECK(stand());
    (void)f.ok("paint.thin", json(R"({"set": "Wood", "area": [32, 4, 60, 34], "density": 0.01, "soft": 0})"));
    JAGE_CHECK(stand());
    (void)f.ok("paint.erase", json(R"({"set": "Wood", "area": [28, 0, 64, 38], "soft": 0})"));
    JAGE_CHECK(stand() && f.painted("main").size() == kept.size());
    // a tree takes the room of a fern, but not of a locked one
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "only": "Pine", "area": [32, 4, 60, 34], "density": 1, "soft": 0})"));
    JAGE_CHECK(stand() && f.painted("main").size() > 15 && apart(f.painted("main"), false) >= 4.99);
    // all of a set in a hidden object stays as well, and says why
    const std::uint64_t before = f.hash("main");
    (void)f.ok("view.hide", obj({{"id", j::Value(f.group("main").str())}, {"on", j::Value(true)}}));
    const ed::CommandResult again = f.s.run("paint.again", json(R"({"set": "Wood", "seed": 3})"));
    JAGE_CHECK(!again.ok && again.error.find("hidden or locked") != std::string::npos && f.hash("main") == before);
}

// A landing over its time limit goes in whole, a click meanwhile is a step of its own after it, and one that cannot end leaves nothing.
JAGE_TEST(object_brush_view, a_landing_ends_whole_or_leaves_nothing) {
    if (!jage::test::require_native_backend("the object brush in a window")) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        Painter f("editor-paint-landing");
        f.open_main();
        ed::Session& s = f.s;
        s.frame_loop = true;
        const std::uint64_t empty = f.hash("main");
        const std::size_t steps = s.undo_mark();
        const auto lands = [&] { return !f.painted("main").empty(); };
        ed::ObjectBrush::Request q;
        q.set = "Wood";
        q.density = 1;
        q.soft = 0;
        for (int row = 0; row < 7; ++row) for (int i = 0; i < 13; ++i) { ed::ObjectBrush::Point& at = q.points.emplace_back(); at.x = 28 + 2.5 * i; at.z = 5 + 5 * row; at.radius = 4; at.joined = i != 0; }
        std::size_t whole = 0;
        // the working out has to end within the limit, the landing past it
        for (double limit = 3; limit < 100; limit *= 2) {
            q.limit_seconds = limit;
            const std::int64_t from = p::monotonic_ns();
            const ed::CommandResult asked = f.brush().stroke(q);
            ed::CommandResult answer;
            JAGE_CHECK(asked.ok && asked.later);
            if (!asked.later || !f.until([&] { return lands() || asked.later(s, answer); })) break;
            if (!lands()) { JAGE_CHECK(s.undo_mark() == steps && f.hash("main") == empty); continue; }
            const std::size_t first = f.painted("main").size();
            JAGE_CHECK(f.brush().goes_on());
            p::sleep_ns(std::max<std::int64_t>(from + static_cast<std::int64_t>(limit * 1e9) - p::monotonic_ns() + 50'000'000, 1));
            JAGE_CHECK(f.until([&] { return asked.later(s, answer); }) && answer.ok);
            whole = f.painted("main").size();
            std::printf("    %zu objects at the limit of %.0f s, %zu in the end\n", first, limit, whole);
            JAGE_CHECK(first < whole && answer.ok && answer.value.find("made")->as_double() == static_cast<double>(whole) && s.undo_mark() == steps + 1);
            break;
        }
        JAGE_CHECK(whole > 500 && s.run("edit.undo").ok && f.hash("main") == empty && f.rest());

        // a click in the Hierarchy while the next one lands
        q.limit_seconds = 600;
        const ed::CommandResult asked = f.brush().stroke(q);
        ed::CommandResult answer;
        JAGE_CHECK(f.until(lands) && f.brush().goes_on());
        const sc::LocalId ground = s.document("main")->doc->roots().front();
        s.select_undoable({ground}, ground);
        JAGE_CHECK(f.painted("main").size() == whole && s.undo_mark() == steps + 2);
        JAGE_CHECK(asked.later && f.until([&] { return asked.later(s, answer); }) && answer.ok);
        JAGE_CHECK(s.run("edit.undo").ok && f.painted("main").size() == whole && s.run("edit.undo").ok && f.hash("main") == empty && s.undo_mark() == steps);

        // a hide, a step beside the person's own and one of those turned back find the stroke whole as well
        sc::LocalId ridge;
        for (const sc::LocalId id : s.document("main")->doc->roots()) if (s.document("main")->doc->find(id)->name == "Ridge") ridge = id;
        const auto meanwhile = [&](const std::function<bool()>& act) {
            const ed::CommandResult next = f.brush().stroke(q);
            ed::CommandResult told;
            JAGE_CHECK(f.until(lands) && f.brush().goes_on());
            JAGE_CHECK(act() && f.painted("main").size() == whole);
            JAGE_CHECK(next.later && f.until([&] { return next.later(s, told); }) && told.ok);
            for (int i = 0; i < 4 && !f.painted("main").empty(); ++i) (void)s.run("edit.undo");
            JAGE_CHECK(f.painted("main").empty() && f.rest());
        };
        meanwhile([&] { return s.run("view.hide", obj({{"id", j::Value(ridge.str())}, {"on", j::Value(true)}})).ok; });
        meanwhile([&] { return s.apply_beside("main", sc::cmd_rename(ridge, "Hill")).ok; });
        JAGE_CHECK(s.apply_beside("main", sc::cmd_rename(ridge, "Slope")).ok);
        const std::uint64_t renamed = sc::UndoStack::last_step_id();
        meanwhile([&] { bool found = false; return s.turn_beside("main", renamed, false, found).ok && found; });

        // the view shows another scene: what is going in goes in whole
        (void)s.run("scene.new", obj({{"name", j::Value("second")}}));
        JAGE_CHECK(f.until([&] { return s.document("second") != nullptr && s.files_running().empty(); }, 30));
        s.set_active("main");
        JAGE_CHECK(f.rest());
        const ed::CommandResult last = f.brush().stroke(q);
        JAGE_CHECK(f.until(lands) && f.brush().goes_on());
        s.set_active("second");
        JAGE_CHECK(last.later && f.until([&] { return last.later(s, answer); }) && answer.ok && f.painted("main").size() == whole);
        s.frame_loop = false;
    }
    // over the scenes of a world: what was made goes back in each of them, with nothing to redo
    Painter f("editor-paint-dropped", Lies::World);
    f.open_world(64);
    f.make_set();
    JAGE_CHECK(f.rest());
    (void)f.ok("paint.stroke", json(R"({"set": "Wood", "points": [[50, 0, 32], [78, 0, 32]], "radius": 10, "density": 1})"));
    JAGE_CHECK(f.ok("world.save").ok);
    const std::uint64_t left = f.hash("w/000_000"), right = f.hash("w/001_000");
    const std::size_t steps = f.s.undo_mark();
    JAGE_CHECK(f.s.begin_open_edit("w", f.s.side(), [] {}, f.error));
    for (const char* name : {"w/000_000", "w/001_000"}) JAGE_CHECK(f.s.apply_open(*f.s.document(name), sc::cmd_destroy(f.painted(name).front().id)).ok);
    JAGE_CHECK(f.hash("w/000_000") != left && f.hash("w/001_000") != right);
    f.s.drop_open_edit();
    JAGE_CHECK(f.hash("w/000_000") == left && f.hash("w/001_000") == right && f.s.undo_mark() == steps);
    JAGE_CHECK(!f.s.document("w/000_000")->dirty && !f.s.document("w/001_000")->dirty);
    (void)f.s.run("edit.redo");
    JAGE_CHECK(f.hash("w/000_000") == left && f.hash("w/001_000") == right && f.s.undo_mark() == steps);
    JAGE_CHECK(f.s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    if (!started) jage::jobs::stop();
}

// A save while a set painted again goes into its scene has all of it, also when the view shows another scene by then.
JAGE_TEST(object_brush_view, a_save_in_a_landing_writes_all_of_it) {
    if (!jage::test::require_native_backend("the object brush in a window")) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        Painter f("editor-paint-landing-saved");
        f.open_main();
        ed::Session& s = f.s;
        (void)f.ok("paint.stroke", json(R"({"set": "Wood", "area": [28, 4, 62, 60], "density": 1, "soft": 0})"));
        (void)f.ok("scene.new", obj({{"name", j::Value("second")}}));
        s.set_active("main");
        JAGE_CHECK(f.rest() && f.painted("main").size() > 1000);
        s.frame_loop = s.watch_in_background = true;
        enum class Save { Beside, Away, Now };
        for (const Save how : {Save::Beside, Save::Away, Save::Now}) {
            const ed::OpenDocument& of = *s.document("main");
            JAGE_CHECK(f.until([&] { return !f.brush().goes_on() && !f.view().stale(); }));
            const std::uint64_t before = of.revision;
            const ed::CommandResult asked = s.run("paint.again", obj({{"set", j::Value("Wood")}, {"seed", j::Value(static_cast<int>(how) + 11)}}));
            JAGE_CHECK(asked.ok && f.until([&] { return of.revision != before; }) && f.brush().goes_on());
            ed::SaveResult wrote;
            bool ended = false;
            if (how == Save::Away) s.set_active("second");
            if (how == Save::Now) ended = wrote.ok = s.save_all(f.error);
            else s.save_beside({.scenes = {"main"}}, [&](ed::Session&, const ed::SaveResult& r) { wrote = r; ended = true; });
            JAGE_CHECK(f.until([&] { return ended; }) && wrote.ok);
            sc::Document saved;
            std::vector<sc::Issue> issues;
            JAGE_CHECK(saved.load(p::join(f.land.dir, "scenes/main"), issues));
            std::size_t written = 0;
            for (const sc::LocalId id : saved.all()) written += saved.find(id)->components.contains("PaintedBy") ? 1u : 0u;
            JAGE_CHECK(f.until([&] { return !f.brush().goes_on(); }));
            std::printf("    %zu objects in the scene, %zu in its files%s\n", f.painted("main").size(), written, of.dirty ? ", unsaved" : "");
            JAGE_CHECK(written > 1000 && written == f.painted("main").size() && !of.dirty);
            s.set_active("main");
        }
        s.frame_loop = s.watch_in_background = false;
    }
    if (!started) jage::jobs::stop();
}

// Between its release and its landing a stroke is the newest there is: an undo takes it back first, a redo brings it, and a save writes it.
JAGE_TEST(object_brush_view, a_released_stroke_is_what_undo_takes_back_and_a_save_writes) {
    if (!jage::test::require_native_backend("the object brush in a window")) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        Painter f("editor-paint-released");
        f.open_main();
        ed::Session& s = f.s;
        s.frame_loop = true;
        const auto still = [&] { return !f.brush().goes_on() && !f.brush().waiting() && !f.view().stale(); };
        JAGE_CHECK(s.run("tool.paint", json(R"({"set": "Wood", "radius": 5, "density": 1, "soft": 0})")).ok);
        const auto paint = [&](float x) { JAGE_CHECK(f.event("down", x, 0, 32) && f.event("up", x, 0, 32) && f.brush().goes_on()); };
        const std::uint64_t empty = f.hash("main");
        paint(30);
        JAGE_CHECK(f.until(still));
        const std::uint64_t one = f.hash("main");
        const std::size_t steps = s.undo_mark(), count = f.painted("main").size();
        JAGE_CHECK(count > 20 && one != empty);
        const auto refused = [&](const char* command) { return ed::command_refusal(s, *ed::find_editor_command(command)); };
        paint(48);
        JAGE_CHECK(refused("edit.undo").empty());
        JAGE_CHECK(s.run("edit.undo").ok && !f.brush().goes_on() && f.hash("main") == one && s.undo_mark() == steps);
        JAGE_CHECK(f.until(still) && f.hash("main") == one);
        // the menu offers what the command does
        std::printf("    Redo in the menu: %s\n", refused("edit.redo").c_str());
        JAGE_CHECK(refused("edit.redo").empty());
        JAGE_CHECK(s.run("edit.redo").ok && f.brush().goes_on() && f.until(still));
        const std::uint64_t two = f.hash("main");
        JAGE_CHECK(f.painted("main").size() > count + 20 && s.undo_mark() == steps + 1);
        // now it is a step as any other
        JAGE_CHECK(s.run("edit.undo").ok && f.hash("main") == one && s.run("edit.undo").ok && f.hash("main") == empty && s.run("edit.redo").ok && s.run("edit.redo").ok && f.hash("main") == two && f.until(still));

        // two quick strokes: the second was let go before the first was a step, and it is still the newer one once that step is there
        const std::size_t both = s.undo_mark();
        paint(14);
        paint(22);
        JAGE_CHECK(f.until([&] { return s.undo_mark() > both; }) && s.undo_mark() == both + 1 && f.brush().goes_on());
        const std::uint64_t older = f.hash("main");
        JAGE_CHECK(older != two && s.run("edit.undo").ok && !f.brush().goes_on() && f.hash("main") == older && s.undo_mark() == both + 1);
        JAGE_CHECK(f.until(still) && f.hash("main") == older && s.run("edit.undo").ok && f.hash("main") == two);

        // the same when the second is let go while the first one lands
        const std::size_t few = f.painted("main").size();
        f.brush().settings.radius = 16;
        paint(46);
        f.brush().settings.radius = 5;
        JAGE_CHECK(f.until([&] { return f.painted("main").size() != few; }));
        paint(14);
        JAGE_CHECK(s.run("edit.undo").ok && !f.brush().goes_on() && s.undo_mark() == both + 1 && f.painted("main").size() > few + 200);
        JAGE_CHECK(f.until(still) && s.run("edit.undo").ok && f.hash("main") == two && s.undo_mark() == both && f.until(still));

        const std::size_t before = f.painted("main").size();
        paint(39);
        JAGE_CHECK(s.run("scene.save").ok);
        sc::Document saved;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(saved.load(p::join(f.land.dir, "scenes/main"), issues));
        const auto written = [&] { std::size_t n = 0; for (const sc::LocalId id : saved.all()) n += saved.find(id)->components.contains("PaintedBy") ? 1u : 0u; return n; };
        std::printf("    %zu objects before the last stroke, %zu in the saved scene\n", before, written());
        JAGE_CHECK(written() > before && f.painted("main").size() == written() && f.until(still) && f.painted("main").size() == written());

        // beside the frames of a window the save takes its turn behind the stroke: the call ends at once, and what it writes holds the stroke
        s.watch_in_background = true;
        const std::size_t third = f.painted("main").size();
        jage::core::reset_frame_load_waits();
        paint(57);
        const ed::CommandResult saving = s.run("scene.save");
        ed::CommandResult wrote;
        JAGE_CHECK(saving.ok && saving.later && f.brush().goes_on() && f.painted("main").size() == third);
        JAGE_CHECK(saving.later && f.until([&] { return saving.later(s, wrote); }) && wrote.ok && jage::core::frame_load_waits().count == 0);
        s.watch_in_background = false;
        sc::Document beside;
        std::size_t held = 0;
        JAGE_CHECK(beside.load(p::join(f.land.dir, "scenes/main"), issues));
        for (const sc::LocalId id : beside.all()) held += beside.find(id)->components.contains("PaintedBy") ? 1u : 0u;
        std::printf("    %zu objects before the stroke, %zu in the scene saved beside the frames\n", third, held);
        JAGE_CHECK(held > third && f.painted("main").size() == held && f.until(still));

        // what reads the files after such a save reads the stroke too
        s.watch_in_background = true;
        paint(6);
        const ed::CommandResult behind = s.run("scene.save");
        JAGE_CHECK(f.brush().goes_on());
        std::size_t in_files = 0;
        s.save_files({}, false, [&](ed::Session&, const std::string& why) {
            sc::Document there;
            if (!why.empty() || !there.load(p::join(f.land.dir, "scenes/main"), issues)) return;
            for (const sc::LocalId id : there.all()) in_files += there.find(id)->components.contains("PaintedBy") ? 1u : 0u;
        });
        JAGE_CHECK(behind.ok && behind.later && f.until([&] { return behind.later(s, wrote); }) && wrote.ok && f.until([&] { return in_files != 0; }));
        std::printf("    %zu objects before the stroke, %zu read after the save\n", held, in_files);
        JAGE_CHECK(in_files > held && f.painted("main").size() == in_files && f.until(still));
        s.watch_in_background = false;

        // one that is not in its scene yet is asked about when that scene closes
        JAGE_CHECK(s.run("scene.save").ok);
        (void)s.run("scene.new", obj({{"name", j::Value("second")}}));
        JAGE_CHECK(f.until([&] { return s.document("second") != nullptr && s.files_running().empty(); }, 30));
        s.set_active("main");
        JAGE_CHECK(f.until(still));
        paint(22);
        s.set_active("second");
        const ed::CommandResult closed = s.run("scene.close", obj({{"name", j::Value("main")}}));
        std::printf("    %s\n", closed.error.c_str());
        JAGE_CHECK(!closed.ok && closed.error.find("a stroke of Paint Objects that is not in the scene yet") != std::string::npos && s.document("main") != nullptr);

        // two closes right after a save that waits behind a stroke ask nothing: the save was asked for, and the scene closes with the stroke in its files
        s.set_active("main");
        JAGE_CHECK(f.brush().goes_on());
        const std::size_t fourth = f.painted("main").size();
        s.watch_in_background = true;
        const ed::CommandResult last = s.run("scene.save"), other = s.run("scene.close", obj({{"name", j::Value("second")}})), closing = s.run("scene.close", obj({{"name", j::Value("main")}}));
        ed::CommandResult ended = closing, first = other;
        JAGE_CHECK(last.ok && other.ok && (!other.later || f.until([&] { return other.later(s, first); }, 30)) && first.ok && s.document("second") == nullptr);
        JAGE_CHECK(closing.ok && (!closing.later || f.until([&] { return closing.later(s, ended); }, 30)));
        if (!ended.ok) std::printf("    %s\n", ended.error.c_str());
        JAGE_CHECK(ended.ok && s.document("main") == nullptr);
        s.watch_in_background = false;
        sc::Document shut;
        std::size_t kept = 0;
        JAGE_CHECK(shut.load(p::join(f.land.dir, "scenes/main"), issues));
        for (const sc::LocalId id : shut.all()) kept += shut.find(id)->components.contains("PaintedBy") ? 1u : 0u;
        std::printf("    %zu objects before the stroke, %zu in the scene that closed\n", fourth, kept);
        JAGE_CHECK(kept > fourth);
        s.frame_loop = false;
    }
    if (!started) jage::jobs::stop();
}

// A mesh that is still loading is no ground yet: its box is not painted on, and the answer says what it waited for.
JAGE_TEST(object_brush_view, a_mesh_that_does_not_load_is_no_ground) {
    if (!jage::test::require_native_backend("the object brush in a window")) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        Painter f("editor-paint-no-mesh");
        f.s.frame_loop = true;
        f.open_main();
        // the same stroke once, so that all but the meshes' triangles is known: these are forgotten after it, as a new import of a mesh forgets them
        const j::Value stroke = json(R"({"set": "Wood", "points": [[16, 6.5, 52]], "radius": 4, "density": 1, "soft": 0})");
        ed::CommandResult asked = f.s.run("paint.stroke", stroke), answer;
        JAGE_CHECK(asked.ok && asked.later && f.until([&] { return asked.later(f.s, answer); }) && answer.ok && f.s.run("edit.undo").ok);
        JAGE_CHECK(f.until([&] { return !f.brush().goes_on() && !f.view().stale() && f.s.files_running().empty(); }));
        JAGE_CHECK(f.s.find_command_state("editor.scene_ray") != nullptr);
        f.s.command_state("editor.scene_ray").reset();
        f.brush().waits.mesh_ns = 0;
        // their job comes behind these, and the brush's own go before them
        std::atomic<bool> held{true};
        jage::jobs::Counter behind;
        for (int i = 0; i < 40'000; ++i) jage::jobs::run(jage::jobs::JobDesc{.name = "test.held", .subsystem = "editor", .fn = [&held] { if (held.load()) p::sleep_ns(5'000'000); }, .signal = &behind, .background = true});
        asked = f.s.run("paint.stroke", stroke);
        JAGE_CHECK(asked.ok && asked.later && f.until([&] { return asked.later(f.s, answer); }) && answer.ok);
        held = false;
        jage::jobs::wait(behind);
        std::printf("    %s\n", j::write_line(answer.value).c_str());
        JAGE_CHECK(answer.ok && answer.value.find("refused")->find(br::refusal_text(br::Refusal::Loading)) != nullptr && f.painted("main").empty());
        f.brush().waits = {};
        JAGE_CHECK(f.s.run("paint.stroke", json(R"({"set": "Wood", "points": [[16, 6.5, 52]], "radius": 4, "density": 1, "soft": 0})")).ok);
        JAGE_CHECK(f.until([&] { return !f.brush().goes_on(); }) && f.painted("main").size() > 20);
        f.s.frame_loop = false;
    }
    if (!started) jage::jobs::stop();
}

// A wood painted and saved while a point was a struct: painting it again as it is leaves every object where it was saved, and with another seed
// its strokes paint as many again.
JAGE_TEST(object_brush_view, a_wood_of_version_1_is_painted_again_from_its_strokes) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Land land("editor-paint-version-1", std::string_view("wood-of-version-1"));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(land.dir, "painted.txt"), text));
    const std::size_t saved = static_cast<std::size_t>(std::atoll(text.c_str()));
    Painter f(land);
    const bool opened = f.s.open_scene("main", f.error) != nullptr;
    JAGE_CHECK(opened);
    if (!opened) return;
    f.look(32);
    f.view().set_size(kW, kH);
    JAGE_CHECK(f.rest());
    // each by the place of the pattern it stands on, with all the numbers of its Transform
    const auto wood = [&] {
        std::map<std::string, std::vector<double>> out;
        const sc::Document& doc = *f.s.document("main")->doc;
        for (const sc::LocalId id : doc.all()) {
            const sc::Entity& e = *doc.find(id);
            if (!e.components.contains("PaintedBy")) continue;
            const j::Value& by = e.components.at("PaintedBy");
            std::vector<double>& at = out[j::write_line(*by.find("place")) + " " + j::write_line(*by.find("seed")) + " " + by.find("entry")->as_string()];
            for (const char* part : {"position", "rotation", "scale"}) for (const j::Value& v : e.components.at("Transform").find(part)->as_array()) at.push_back(v.as_double());
        }
        return out;
    };
    const std::map<std::string, std::vector<double>> stood = wood();
    JAGE_CHECK(saved > 100 && f.painted("main").size() == saved && stood.size() == saved);
    const ed::CommandResult same = f.ok("paint.again", json(R"({"set": "Wood"})"));
    const std::map<std::string, std::vector<double>> stands = wood();
    double furthest = stands.size() == stood.size() ? 0 : 1;
    for (const auto& [place, at] : stood) {
        const auto it = stands.find(place);
        if (it == stands.end() || it->second.size() != at.size()) { furthest = 1; continue; }
        for (std::size_t i = 0; i < at.size(); ++i) furthest = std::max(furthest, std::fabs(at[i] - it->second[i]));
    }
    std::printf("    %zu objects saved; again as it is: %s, the furthest number %.3g off\n", saved, j::write_line(same.value).c_str(), furthest);
    // the sine of another machine may end in another bit than that of the one that painted it
    JAGE_CHECK(furthest < 1e-5 && same.value.find("made")->as_double() == same.value.find("removed")->as_double());
    const std::uint64_t before = f.hash("main");
    const std::size_t steps = f.s.undo_mark();
    const ed::CommandResult other = f.ok("paint.again", json(R"({"set": "Wood", "seed": 7})"));
    std::printf("    with another seed: %s\n", j::write_line(other.value).c_str());
    const std::size_t now = f.painted("main").size();
    JAGE_CHECK(f.s.undo_mark() == steps + 1 && now * 10 > saved * 7 && now * 7 < saved * 10 && apart(f.painted("main"), false) >= 4.99);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.hash("main") == before);
}

// About 5000 trees in view: how long the stroke, its undo and a frame of 1080 lines take, beside the empty ground's.
JAGE_TEST(object_brush_view, five_thousand_painted_trees_say_what_a_frame_takes) {
    if (!jage::test::require_native_backend("the object brush")) return;
    Painter f("editor-paint-many");
    f.open_main();
    (void)f.ok("view.camera", json(R"({"x": 192.0, "y": 150.0, "z": 210.0, "yaw": 0.0, "pitch": -0.75, "fov": 75.0})"));
    (void)f.ok("paint.palette", json(R"({"set": "Wood", "entry": "Pine", "fields": {"spacing": 1.7, "room": 0.4}})"));
    const auto frame = [&](const char* what) {
        const j::Value v = f.ok("viewport.render", json(R"({"width": 1920, "height": 1080, "frames": 60})")).value;
        const auto ms = [&](const char* key) { return v.find(key) != nullptr ? v.find(key)->as_double() : -1.0; };
        std::printf("    %s: %.0f instances, a frame %.2f ms (median %.2f, p95 %.2f), CPU %.2f, GPU %.2f\n", what, ms("instances"), ms("frame_ms_mean"), ms("frame_ms_median"), ms("frame_ms_p95"), ms("cpu_ms_mean"), ms("gpu_ms_mean"));
    };
    frame("empty ground");
    std::int64_t from = p::monotonic_ns();
    const auto since = [&] { return static_cast<double>(p::monotonic_ns() - std::exchange(from, p::monotonic_ns())) / 1e6; };
    JAGE_CHECK(f.ok("paint.stroke", json(R"({"set": "Wood", "only": "Pine", "area": [0, 0, 384, 64], "density": 1, "soft": 0})")).ok);
    const double stroke_ms = since();
    const std::size_t made = f.painted("main").size();
    std::printf("    %zu trees painted in %.0f ms\n", made, stroke_ms);
    JAGE_CHECK(made > 4000 && f.rest());
    frame("with the trees");
    (void)since();
    JAGE_CHECK(f.s.run("edit.undo").ok);
    std::printf("    their undo took %.0f ms\n", since());
    JAGE_CHECK(f.painted("main").empty());
}

// In a window no frame waits for a chunk's file, a prefab or a mesh while a stroke of thousands goes on, lands and is taken back.
JAGE_TEST(object_brush_view, no_frame_waits_while_thousands_are_painted_over_closed_chunks) {
    if (!jage::test::require_native_backend("the object brush in a window")) return;
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        Painter f("editor-paint-window", Lies::World);
        ed::Session& s = f.s;
        s.frame_loop = s.open_world_in_background = true;
        // the renderer's own start, before the world
        JAGE_CHECK(s.open_scene("main", f.error) != nullptr);
        f.view().set_size(kW, kH);
        JAGE_CHECK(f.view().render_now(f.error, false));
        f.make_set();
        std::int64_t longest = 0;
        std::uint64_t frames = 0;
        const auto frame = [&] {
            const std::int64_t from = p::monotonic_ns();
            {
                const jage::core::FrameThread here("the test's frame");
                s.tick(1.0f / 60);
                if (s.world_editing() != nullptr) JAGE_CHECK(f.view().render_now(f.error, false));
            }
            longest = std::max(longest, p::monotonic_ns() - from);
            ++frames;
        };
        const auto until = [&](const std::function<bool()>& done) { for (const jage::test::HangDeadline end(120); !done() && end.open(); p::sleep_ns(1'000'000)) frame(); return done(); };
        (void)s.run("world.open", json(R"({"world": "w", "x": 64.0, "y": 30.0, "z": 60.0, "activate": 1.0, "load": 1.0})"));
        JAGE_CHECK(until([&] { return s.world_editing() != nullptr; }));
        f.look(64);
        JAGE_CHECK(until([&] { return !f.view().stale(); }));
        JAGE_CHECK(s.document("w/000_000") == nullptr && s.document("w/001_000") == nullptr);
        const auto paint = [&] {
            longest = 0;
            (void)f.brush().costs();
            jage::core::reset_frame_load_waits();
            const std::size_t steps = s.undo_mark();
            JAGE_CHECK(s.run("tool.paint", json(R"({"set": "Wood", "radius": 26, "density": 1, "soft": 0})")).ok && f.event("down", 44, 0, 32));
            for (int i = 1; i <= 20; ++i) { { const jage::core::FrameThread here("the test's pointer"); JAGE_CHECK(f.event("move", 44 + 2 * static_cast<float>(i), 0, 32)); } frame(); }
            JAGE_CHECK(f.event("up", 84, 0, 32));
            const std::uint64_t released = frames;
            JAGE_CHECK(until([&] { return !f.brush().goes_on() && !f.brush().waiting(); }));
            const std::size_t made = f.painted("w/000_000").size() + f.painted("w/001_000").size();
            JAGE_CHECK(until([&] { return !f.view().stale(); }));
            // taken away again, the objects that held them with the last of them
            ed::CommandResult erased;
            const ed::CommandResult asked = s.run("paint.erase", json(R"({"set": "Wood", "area": [0, 0, 128, 64], "soft": 0})"));
            JAGE_CHECK(asked.ok && asked.later && until([&] { return asked.later(s, erased); }) && erased.ok && !f.group("w/000_000").valid() && !f.group("w/001_000").valid());
            JAGE_CHECK(until([&] { return !f.view().stale(); }) && s.run("edit.undo").ok && f.painted("w/000_000").size() + f.painted("w/001_000").size() == made && until([&] { return !f.view().stale(); }));
            const std::int64_t undo_from = p::monotonic_ns();
            JAGE_CHECK(s.run("edit.undo").ok);
            std::printf("    its undo took %.1f ms\n", static_cast<double>(p::monotonic_ns() - undo_from) / 1e6);
            JAGE_CHECK(f.painted("w/000_000").empty() && f.painted("w/001_000").empty() && until([&] { return !f.view().stale(); }));
            const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
            std::printf("    %zu objects in %llu frames after the release, loading waits %llu %s\n", made, static_cast<unsigned long long>(frames - released), static_cast<unsigned long long>(waits.count), waits.longest.c_str());
            JAGE_CHECK(made > 2000 && s.undo_mark() == steps && waits.count == 0 && frames - released > 3);
            const ed::ObjectBrush::Costs own = f.brush().costs();
            const double frame_ms = static_cast<double>(longest) / 1e6;
            char text[160];
            std::snprintf(text, sizeof text, "a frame %.1f ms, the brush's part of a tick %.2f ms, of a drawn frame %.2f ms, %u rays at once", frame_ms, own.tick_ms, own.frame_ms, own.rays);
            return jage::test::TimingMeasure{frame_ms < 100 && own.tick_ms < 12 && own.frame_ms < 6, text};
        };
        // about 3 ms are what it gives itself; one part of its work may take that long again
        jage::test::timing_holds("editor.object_brush_view longest while thousands are painted", "a frame < 100 ms, the brush's part of a tick < 12 ms and of a drawn frame < 6 ms", paint);

        // a call ends the same way, between frames
        ed::CommandResult answer;
        const ed::CommandResult asked = s.run("paint.stroke", json(R"({"set": "Wood", "points": [[64, 32]], "radius": 14, "density": 1})"));
        JAGE_CHECK(asked.ok && asked.later);
        JAGE_CHECK(asked.later && until([&] { return asked.later(s, answer); }) && answer.ok && answer.value.find("made")->as_double() > 100 && answer.value.find("scenes")->as_array().size() == 2);
        if (!answer.ok) std::printf("    %s\n", answer.error.c_str());
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        s.frame_loop = false;
        JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
    }
    if (!started) jage::jobs::stop();
}
