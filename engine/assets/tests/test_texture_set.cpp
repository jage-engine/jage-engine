// Texture sets: the table of map names, the set file, the packed mask and the textures its maps become.
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_names.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {
j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, v, error));
    return v;
}

// The role importer 10 gave a name before the table.
a::TextureRole role_before(std::string_view name) {
    std::string stem(name.substr(0, name.find_last_of('.')));
    for (char& c : stem) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    using enum a::TextureRole;
    constexpr std::pair<std::string_view, a::TextureRole> kBefore[] = {
        {"_n", Normal}, {"_nrm", Normal}, {"_normal", Normal}, {"_nor", Normal}, {"_norm", Normal}, {"_r", Roughness}, {"_rough", Roughness}, {"_roughness", Roughness},
        {"_m", Metallic}, {"_metal", Metallic}, {"_metallic", Metallic}, {"_metalness", Metallic}, {"_mask", Mask}, {"_orm", Mask}, {"_ao", Mask}, {"_occlusion", Mask}, {"_mra", Mask},
        {"_h", Height}, {"_height", Height}, {"_disp", Height}, {"_displacement", Height}, {"_e", Emissive}, {"_emissive", Emissive}, {"_emission", Emissive}, {"_glow", Emissive},
        {"_data", Data}, {"_lut", Data}, {"_flow", Data}};
    for (const auto& [ending, role] : kBefore) if (stem.ends_with(ending)) return role;
    return Color;
}

constexpr std::uint32_t kSide = 32;
using Texel = std::array<std::uint8_t, 4>;
a::Image picture(const std::function<Texel(std::uint32_t, std::uint32_t)>& at) {
    a::Image img;
    img.width = img.height = kSide;
    img.pixels.resize(std::size_t{kSide} * kSide * 4);
    for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) std::ranges::copy(at(x, y), img.pixels.begin() + static_cast<std::ptrdiff_t>((std::size_t{y} * kSide + x) * 4));
    return img;
}
std::uint8_t metallic(std::uint32_t x, std::uint32_t) { return x < 8 ? 255 : 10; }
std::uint8_t roughness(std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>(x * 5 + y); }
std::uint8_t occlusion(std::uint32_t, std::uint32_t y) { return static_cast<std::uint8_t>(255 - y * 3); }
// A dome: the slopes of both directions speak.
std::uint8_t height(std::uint32_t x, std::uint32_t y) {
    const int dx = static_cast<int>(x) - 16, dy = static_cast<int>(y) - 16;
    return static_cast<std::uint8_t>(std::max(0, 240 - (dx * dx + dy * dy) / 2));
}
Texel normal(std::uint32_t x, std::uint32_t y, bool up) {
    const auto h = [](std::uint32_t at_x, std::uint32_t at_y) { return static_cast<int>(height(std::min(at_x, kSide - 1), std::min(at_y, kSide - 1))); };
    const int right = h(x == 0 ? 0 : x - 1, y) - h(x + 1, y), above = h(x, y + 1) - h(x, y == 0 ? 0 : y - 1);
    return {static_cast<std::uint8_t>(128 + right * 2), static_cast<std::uint8_t>(up ? 128 + above * 2 : 127 - above * 2), 220, 255};
}
a::Image grey(std::uint8_t (*of)(std::uint32_t, std::uint32_t)) {
    return picture([of](std::uint32_t x, std::uint32_t y) { const std::uint8_t v = of(x, y); return Texel{v, v, v, 255}; });
}
struct Project {
    explicit Project(const char* name) : dir(name, false), root(dir.path()) { jage::jobs::start(); JAGE_CHECK(p::create_directories(p::join(root, "assets/crate"))); }
    ~Project() { jage::jobs::stop(); }
    void put(const std::string& file, const a::Image& img) const { JAGE_CHECK(p::write_file(p::join(root, "assets/crate/" + file), a::encode_png(img))); }
    void put(const std::string& file, const std::string& text) const { JAGE_CHECK(p::write_text(p::join(root, "assets/crate/" + file), text)); }
    jage::test::TempDir dir;
    std::string root;
};
// The set that dropped files of these names make, its folder the crate's.
a::TextureSet set_of(const std::vector<std::string>& files) {
    a::register_basic_importers();
    std::vector<std::string> paths, folders, left;
    for (const std::string& f : files) paths.push_back("crate/" + f);
    const std::vector<a::TextureSet> sets = a::group_texture_files(paths, folders, left);
    JAGE_CHECK(sets.size() == 1 && left.empty() && folders.size() == 1 && folders[0] == "crate");
    return sets.empty() ? a::TextureSet{} : sets.front();
}
std::vector<std::uint8_t> imported(const a::Database& db, std::string_view path, a::TextureRole& role) {
    a::Image img;
    const auto r = db.find_path(path);
    JAGE_CHECK(r != nullptr && r->kind == a::Kind::Texture && a::read_texture_image(db, r->id, img, role));
    return img.pixels;
}
}  // namespace

JAGE_TEST(texture_names, the_output_names_of_painting_programs_get_their_role) {
    using enum a::TextureRole;
    constexpr std::pair<std::string_view, a::TextureRole> kNames[] = {
        {"crate_BaseColor.png", Color}, {"crate_Normal_OpenGL.png", Normal}, {"crate_Normal_DirectX.png", Normal}, {"crate_ambientOcclusion.png", Mask},
        {"crate_OcclusionRoughnessMetallic.tga", Mask}, {"crate_MetallicSmoothness.tif", Mask}, {"crate_Opacity.png", Color}, {"leaf_Alpha.tga", Color}, {"leaf-alpha.1001.png", Color}, {"crate_Roughness.1001.png", Roughness},
        {"crate_Normal_1002.png", Normal}, {"crate_1002_Height.png", Height}, {"crate_Ambient Occlusion.png", Mask}, {"crate.png", Color}, {"crate_1001.png", Color}};
    for (const auto& [name, role] : kNames) jage::test::check(a::detect_role(name) == role, name.data());

    const a::TextureNameMatch down = a::match_texture_name("props/Crate_Lid_Normal_DirectX.1012.png");
    JAGE_CHECK(down.name != nullptr && down.name->green == a::NormalGreen::Down && down.stem == "Crate_Lid" && down.tile == 1012);
    const a::TextureNameMatch packed = a::match_texture_name("Crate_1003_OcclusionRoughnessMetallic.png");
    JAGE_CHECK(packed.name != nullptr && packed.stem == "Crate" && packed.tile == 1003 && packed.name->channels[1] == a::TextureMap::Roughness);
    const a::TextureNameMatch none = a::match_texture_name("crate_1001.png");
    JAGE_CHECK(none.name == nullptr && none.stem == "crate" && none.tile == 1001);
}

JAGE_TEST(texture_names, only_a_texture_whose_role_changed_gets_a_new_import_key) {
    a::register_basic_importers();
    const a::Importer* importer = a::importer_for("crate.png");
    JAGE_CHECK(importer != nullptr && importer->key_version != nullptr);
    if (importer == nullptr) return;
    const j::Value empty = parse("{}"), own = parse(R"({"role": "color"})"), sprite = parse(R"({"sprite_mode": "single"})");
    const jage::core::Sha256 content = jage::core::sha256(std::string_view("crate"));
    std::size_t changed = 0, kept = 0;
    std::vector<std::string> names = {"crate.png", "crate_1001.png", "crate_Base Color.png", "crate_Ambient Occlusion.png", "crate_Mixed-AO.png", "crate-normal.png", "normal.png"};
    for (const a::TextureName& n : a::texture_names())
        for (const std::string_view after : {".png", ".1001.png", "_1002.png"}) names.push_back("Crate" + std::string(n.ending) + std::string(after));
    for (const std::string& name : names) {
        const bool other = role_before(name) != a::detect_role(name);
        const std::uint32_t version = a::import_key_version(*importer, &empty, name);
        jage::test::check((version != 0) == other, name.c_str());
        a::DerivationKey before;
        before.input("source", content);
        before.input("importer", importer->name);
        before.input("version", static_cast<std::uint64_t>(importer->version));
        before.input("container", a::kIntermediateMark);
        before.input("settings", j::write(empty));
        jage::test::check((a::import_key(*importer, content, empty, name) != before.finish()) == other, name.c_str());
        // a role of its own, as a sprite's, does not come from the name
        JAGE_CHECK(a::import_key_version(*importer, &own, name) == 0 && a::import_key_version(*importer, &sprite, name) == a::kSpriteTableVersion);
        ++(other ? changed : kept);
    }
    JAGE_CHECK(changed > 0 && kept > 0);
}

// Six files with the names of a painting program, the same maps in one packed file, and the mask a person packs by hand are the same mask.
JAGE_TEST(texture_sets, maps_of_their_own_and_packed_ones_give_the_mask_packed_by_hand) {
    const Project project("assets-set");
    project.put("crate_BaseColor.png", grey(&occlusion));
    project.put("crate_Normal_OpenGL.png", picture([](std::uint32_t x, std::uint32_t y) { return normal(x, y, true); }));
    project.put("crate_Metallic.png", grey(&metallic));
    project.put("crate_Roughness.png", grey(&roughness));
    project.put("crate_AmbientOcclusion.png", grey(&occlusion));
    project.put("crate_Height.png", grey(&height));
    project.put("packed_OcclusionRoughnessMetallic.png", picture([](std::uint32_t x, std::uint32_t y) { return Texel{occlusion(x, y), roughness(x, y), metallic(x, y), 255}; }));
    project.put("packed_Height.png", grey(&height));
    const a::Image by_hand = picture([](std::uint32_t x, std::uint32_t y) { return Texel{metallic(x, y), occlusion(x, y), height(x, y), static_cast<std::uint8_t>(255 - roughness(x, y))}; });
    project.put("hand_mask.png", by_hand);
    project.put("crate.textureset.json", a::texture_set_json(set_of({"crate_BaseColor.png", "crate_Normal_OpenGL.png", "crate_Metallic.png", "crate_Roughness.png", "crate_AmbientOcclusion.png", "crate_Height.png"})));
    project.put("packed.textureset.json", a::texture_set_json(set_of({"packed_OcclusionRoughnessMetallic.png", "packed_Height.png"})));
    a::Database db(project.root);
    JAGE_CHECK(db.open());
    db.scan();
    a::TextureRole role{};
    JAGE_CHECK(imported(db, "crate/crate.textureset.json", role) == by_hand.pixels && role == a::TextureRole::Mask);
    JAGE_CHECK(imported(db, "crate/packed.textureset.json", role) == by_hand.pixels);
    // a file in the engine's own order is taken as it is
    JAGE_CHECK(a::plan_mask(set_of({"hand_mask.png"})).ready.has_value() && !a::plan_mask(set_of({"packed_OcclusionRoughnessMetallic.png"})).ready);
    // another picture of a source map packs the mask again
    project.put("crate_Roughness.png", grey(&metallic));
    db.scan(a::ScanMode::Verify);
    JAGE_CHECK(imported(db, "crate/crate.textureset.json", role) != by_hand.pixels);
}

JAGE_TEST(texture_sets, a_normal_map_with_green_down_is_found_by_the_height_and_turned) {
    const a::Image up = picture([](std::uint32_t x, std::uint32_t y) { return normal(x, y, true); }), down = picture([](std::uint32_t x, std::uint32_t y) { return normal(x, y, false); });
    a::Image sunk = grey(&height);
    for (std::uint8_t& v : sunk.pixels) v = static_cast<std::uint8_t>(255 - v);
    const a::Image flat = picture([](std::uint32_t, std::uint32_t) { return Texel{128, 128, 255, 255}; });
    JAGE_CHECK(a::green_by_height(up, grey(&height)) == a::NormalGreen::Up && a::green_by_height(down, grey(&height)) == a::NormalGreen::Down);
    JAGE_CHECK(a::green_by_height(up, sunk) == a::NormalGreen::Up && a::green_by_height(down, sunk) == a::NormalGreen::Down);
    JAGE_CHECK(a::green_by_height(flat, grey(&height)) == a::NormalGreen::Unknown);

    const Project project("assets-set-green");
    project.put("crate_Normal.png", down);
    project.put("crate_BaseColor.png", grey(&occlusion));
    project.put("crate_Opacity.png", grey(&metallic));
    a::Database db(project.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto colour = db.find_path("crate/crate_BaseColor.png"), turned = db.find_path("crate/crate_Normal.png");
    JAGE_CHECK(colour != nullptr && turned != nullptr);
    if (colour == nullptr || turned == nullptr) return;
    JAGE_CHECK(db.set_entry_settings(turned->id, parse(R"({"normal_green": "down"})")) && db.set_entry_settings(colour->id, parse(R"({"alpha_map": "crate_Opacity.png"})")));
    db.scan();
    a::TextureRole role{};
    JAGE_CHECK(imported(db, "crate/crate_Normal.png", role) == up.pixels);
    const std::vector<std::uint8_t> cut = imported(db, "crate/crate_BaseColor.png", role);
    JAGE_CHECK(cut.size() == std::size_t{kSide} * kSide * 4 && cut[3] == 255 && cut[20 * 4 + 3] == 10 && cut[0] == occlusion(0, 0));
}

JAGE_TEST(texture_sets, two_files_of_one_map_are_named_and_wait_for_an_answer) {
    const Project project("assets-set-claim");
    project.put("crate_Roughness.png", grey(&roughness));
    project.put("crate_Rough.png", grey(&metallic));
    a::TextureSet set = set_of({"crate_Roughness.png", "crate_Rough.png"});
    const std::vector<std::string> questions = a::texture_set_questions(set);
    JAGE_CHECK(questions.size() == 1 && questions[0].find("crate_Roughness.png and crate_Rough.png") != std::string::npos);
    project.put("crate.textureset.json", a::texture_set_json(set));
    a::Database db(project.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("crate/crate.textureset.json");
    JAGE_CHECK(r != nullptr && !r->imported && r->error.find(questions[0]) != std::string::npos);
    // a normal map that does not say where green points asks as well, a height beside a mask that holds it does not
    JAGE_CHECK(a::texture_set_questions(set_of({"crate_Normal.png"})).size() == 1 && a::texture_set_questions(set_of({"crate_mask.png", "crate_height.png"})).empty());
}

JAGE_TEST(texture_sets, two_sets_and_three_uv_tiles_are_five_sets) {
    a::register_basic_importers();
    std::vector<std::string> folders, left;
    const std::vector<std::string> paths = {"a/Lid_BaseColor.png", "a/Lid_Normal_OpenGL.png", "a/Body_Roughness.1024.png", "a/body_BaseColor.1024.png", "a/Wall_BaseColor.1001.png", "a/Wall_1002_BaseColor.png",
                                            "a/Wall_BaseColor.1003.png", "a/Wall_Height.1003.png", "a/Lid.png", "a/Leaf_Alpha.png", "a/photo.png", "a/notes.txt"};
    const std::vector<a::TextureSet> sets = a::group_texture_files(paths, folders, left);
    std::vector<std::string> names;
    for (const a::TextureSet& s : sets) names.push_back(s.name + ":" + std::to_string(s.maps.size()));
    JAGE_CHECK(names == std::vector<std::string>({"Lid:3", "Body:2", "Wall_1001:1", "Wall_1002:1", "Wall_1003:2"}));
    std::ranges::sort(left);
    JAGE_CHECK(left == std::vector<std::string>({"a/Leaf_Alpha.png", "a/notes.txt", "a/photo.png"}));
}

JAGE_TEST(texture_sets, the_file_keeps_what_it_does_not_know_and_refuses_a_newer_version) {
    const std::string text = R"({"format": "jage-textureset", "version": 1, "name": "Bark", "tool": "jage-texturegraph", "maps": [{"file": "bark_mask.png", "map": "packed", "channels": ["metallic", "occlusion", "height", "smoothness"], "later": 3}],
        "tile": {"width": 1.2, "height": 2.4}, "depth": {"range": 0.036, "surface": 0.7}, "second_reading": {"x": 3, "y": 5}, "sampler": {"filter": "point"}, "made_with": {"key": "k", "seed": 7}, "glow": true})";
    a::TextureSet set, again;
    std::string error;
    JAGE_CHECK(a::parse_texture_set(text, set, error) && set.unknown == std::vector<std::string>({"glow", "maps.later"}));
    JAGE_CHECK(set.tile && (*set.tile)[1] == 2.4 && set.depth && (*set.depth)[0] == 0.036 && set.second_reading && (*set.second_reading)[0] == 3 && set.point_filter && a::plan_mask(set).ready);
    JAGE_CHECK(a::parse_texture_set(a::texture_set_json(set), again, error) && j::write(again.document) == j::write(set.document));
    JAGE_CHECK(!a::parse_texture_set(R"({"format": "jage-textureset", "version": 2, "name": "Bark", "maps": []})", again, error) && error.find("version 2") != std::string::npos && error.find("version 1") != std::string::npos);
    JAGE_CHECK(!a::parse_texture_set(R"({"format": "jage-textureset", "version": 1, "name": "Bark", "maps": [{"file": "../x.png", "map": "color"}]})", again, error));
}

// Bug: every file of a set was imported as soon as it was found, so a set that a program still wrote was taken over in pieces.
JAGE_TEST(texture_sets, a_set_that_is_being_written_is_taken_over_whole) {
    const std::vector<std::string> maps{"crate_BaseColor.png", "crate_Metallic.png", "crate_Roughness.png", "crate_AmbientOcclusion.png"};
    const Project project("assets-set-written");
    for (const std::string& map : maps) project.put(map, grey(&occlusion));
    project.put("crate.textureset.json", a::texture_set_json(set_of(maps)));
    a::Database db(project.root);
    JAGE_CHECK(db.open());
    db.scan();
    (void)db.take_events();
    constexpr std::int64_t kMs = 1'000'000;
    a::ClockSeam clock;
    clock.monotonic_ns = 1000 * kMs;
    db.set_clock_seam(&clock);
    db.wait_for_sets(true);
    const auto imports = [&](std::int64_t after) {
        clock.monotonic_ns += after * kMs;
        std::ptrdiff_t all = 0, most = 0;
        do {
            (void)db.poll();
            const std::ptrdiff_t now = std::ranges::count_if(db.take_events(), [](const a::ChangeEvent& e) { return e.type == a::ChangeEvent::Imported; });
            all += now;
            most = std::max(most, now);
        } while (db.in_flight() != 0);
        return most == all ? all : -1;  // not in one pass
    };
    JAGE_CHECK(imports(0) == 0 && !db.sets_written());
    // one after the other: nothing until the last one stands still, then the four maps and the mask in one pass
    for (const std::string& map : maps) {
        project.put(map, grey(&metallic));
        JAGE_CHECK(imports(600) == 0 && db.sets_written());
    }
    JAGE_CHECK(imports(200) == 0 && db.set_look()().empty());
    clock.monotonic_ns += 100 * kMs;
    JAGE_CHECK(db.set_look()().size() == 5 && imports(0) == 5 && !db.sets_written());
    // a program that writes two of them only, with a pause of 0.9 s: twice the longest pause ends the wait
    project.put(maps[0], grey(&roughness));
    JAGE_CHECK(imports(0) == 0);
    clock.monotonic_ns += 900 * kMs;
    project.put(maps[1], grey(&roughness));
    JAGE_CHECK(imports(0) == 0 && imports(1700) == 0 && imports(200) == 3);
    // one map saved every 0.4 s without an end: its changes come after twice the 1.8 s the whole set took
    std::int64_t waited = 0;
    std::ptrdiff_t shown = 0;
    for (std::uint32_t n = 0; shown == 0 && waited < 8000; waited += 400) {
        a::Image saved = grey(n % 2 == 0 ? &occlusion : &roughness);
        saved.height /= 1u + ++n % 3;
        saved.pixels.resize(std::size_t{saved.width} * saved.height * 4);
        project.put(maps[3], saved);
        shown = imports(200);
        if (shown == 0) shown = imports(200);
    }
    std::printf("    a map saved every 0.4 s is taken over after %.1f s\n", static_cast<double>(waited) / 1000);
    JAGE_CHECK(shown == 2 && waited >= 3600 && waited <= 4400);
    // a scan takes what is there
    project.put(maps[2], grey(&occlusion));
    db.scan();
    (void)db.take_events();
    JAGE_CHECK(db.find_path("crate/" + maps[2])->imported);
    JAGE_CHECK(imports(0) == 0 && !db.sets_written());
    db.set_clock_seam(nullptr);
}

// A checkout that changes many sets at once: a walk reads no more of them than its share holds.
JAGE_TEST(texture_sets, a_walk_reads_as_many_whole_sets_as_its_share_holds) {
    const std::vector<std::string> names{"crate", "lid", "lock"};
    const Project project("assets-sets-share");
    for (const std::string& name : names) {
        project.put(name + "_Roughness.png", grey(&occlusion));
        project.put(name + ".textureset.json", a::texture_set_json(set_of({name + "_Roughness.png"})));
    }
    a::Database db(project.root);
    JAGE_CHECK(db.open());
    db.scan();
    (void)db.take_events();
    a::ClockSeam clock;
    clock.monotonic_ns = 1'000'000'000;
    db.set_clock_seam(&clock);
    db.wait_for_sets(true);
    a::Database::WalkShare share;
    share.sources = 2;  // one set: its map and its file
    for (const std::string& name : names) project.put(name + "_Roughness.png", grey(&metallic));
    (void)db.poll(db.walker(a::ScanMode::Stamps, share)());
    JAGE_CHECK(db.sets_written());
    clock.monotonic_ns += 300'000'000;
    (void)db.poll(db.walker(a::ScanMode::Stamps, share)());
    JAGE_CHECK(db.sources_left() == 2);
    std::ptrdiff_t imported = 0;
    for (const jage::test::HangDeadline deadline; imported < 6 && deadline.open();) {
        (void)db.poll(db.walker(a::ScanMode::Stamps, share)());
        imported += std::ranges::count_if(db.take_events(), [](const a::ChangeEvent& e) { return e.type == a::ChangeEvent::Imported; });
    }
    JAGE_CHECK(imported == 6 && db.sources_left() == 0);
    db.set_clock_seam(nullptr);
}
