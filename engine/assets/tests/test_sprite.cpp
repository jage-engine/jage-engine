// Sprite sub-assets: the manifest keys of sprite mode, the import key of textures without them, renames through aliases (manual 46).
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_build.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

// 64 x 32: 4 x 2 cells of 16, every cell opaque in its own colour but the last, which is fully transparent
a::Image sheet() {
    a::Image img;
    img.width = 64; img.height = 32; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(64 * 32 * 4);
    for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
        const std::uint32_t cell = (y / 16) * 4 + x / 16;
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * 64 + x) * 4;
        px[0] = static_cast<std::uint8_t>(cell * 30); px[1] = static_cast<std::uint8_t>(255 - cell * 30); px[2] = 7; px[3] = cell == 7 ? 0 : 255;
    }
    return img;
}

bool write_png(const std::string& path, const a::Image& img) { return p::write_file(path, a::encode_png(img)); }

// a metadata string, empty when absent
std::string meta(const a::AssetRecord& r, std::string_view key) {
    const j::Value* v = r.metadata.find(key);
    return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
}

j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, v, error));
    return v;
}

void set_settings(a::Database& db, std::string_view path, std::string_view settings) {
    const auto r = db.find_path(path);
    JAGE_CHECK(r != nullptr);
    if (r != nullptr) JAGE_CHECK(db.set_entry_settings(r->id, parse(settings)));
    db.scan();
}

// what the import key was before sprite mode: source, importer, version and settings
jage::core::Sha256 key_without_key_version(const a::Importer& imp, const jage::core::Sha256& content, const j::Value& settings) {
    a::DerivationKey k;
    k.input("source", content);
    k.input("importer", imp.name);
    k.input("version", static_cast<std::uint64_t>(imp.version));
    k.input("container", a::kIntermediateMark);
    k.input("settings", j::write(settings));
    return k.finish();
}

std::string parse_error(std::string_view settings, std::uint32_t width = 64, std::uint32_t height = 32) {
    a::SpriteImport out;
    std::string error;
    return a::parse_sprite_import(parse(settings), width, height, out, error, "stem") ? std::string("accepted") : error;
}

}  // namespace

// settings.sprites.new_pictures: what a picture starts with that no entry names yet; the others, and what is no sprite's picture, stay (manual 46).
JAGE_TEST(sprite, new_pictures_start_with_the_projects_settings) {
    const jage::jobs::ScopedStart pool;
    const jage::test::TempDir tmp("assets-sprite-new-pictures", false);
    const std::string& root = tmp.path();
    const std::string folder = p::join(root, "assets");
    JAGE_CHECK(p::create_directories(folder) && write_png(p::join(folder, "old.png"), sheet()));
    const auto project = [&](const char* given) { return p::write_text(p::join(root, "project.json"), std::string("{\"settings\": {\"sprites\": {\"new_pictures\": ") + given + "}}}"); };
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), "{\"settings\": {}}"));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto settings = [&](const char* path) { const auto m = db.manifest_snapshot(); const a::ManifestEntry* e = m->find_path(path); return e != nullptr && e->settings.type() == j::Type::Object ? j::write_line(e->settings) : std::string("{}\n"); };
    JAGE_CHECK(project(R"({"sprite_mode": "single", "pixels_per_unit": 32, "filter_mode": "point"})"));
    for (const char* name : {"new.png", "new_n.png", "a#b.png"}) JAGE_CHECK(write_png(p::join(folder, name), sheet()));
    db.scan();
    for (const char* name : {"old.png", "new.png", "new_n.png", "a#b.png"}) std::printf("    %s %s", name, settings(name).c_str());
    const auto made = db.find_path("new.png");
    a::SpriteInfo info;
    JAGE_CHECK(settings("new.png") == "{\"sprite_mode\":\"single\",\"pixels_per_unit\":32,\"filter_mode\":\"point\"}\n" && made != nullptr && a::read_sprite(db, made->id, info) && info.pixels_per_unit == 32.0f);
    JAGE_CHECK(settings("old.png") == "{}\n" && settings("new_n.png") == "{}\n" && settings("a#b.png") == "{}\n");
    // settings that do not read leave the next picture an ordinary texture
    for (const auto& [name, given] : {std::pair<const char*, const char*>{"p.png", R"({"sprites": []})"}, {"q.png", R"({"sprite_mode": "one"})"}, {"r.png", R"({"filter": "point"})"}, {"s.png", "[1]"}}) {
        JAGE_CHECK(project(given) && write_png(p::join(folder, name), sheet()));
        db.scan();
        JAGE_CHECK(db.find_path(name) != nullptr && settings(name) == "{}\n");
    }
}

JAGE_TEST(sprite, unity_free_import_keys_map_single_and_multiple) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-keys", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites")));
    JAGE_CHECK(write_png(p::join(root, "assets/sprites/icon_n.png"), sheet()) && write_png(p::join(root, "assets/sprites/sheet.png"), sheet()) && write_png(p::join(root, "assets/sprites/mipped.png"), sheet()));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    set_settings(db, "sprites/icon_n.png", R"({"sprite_mode": "single", "pixels_per_unit": 32, "pivot": [0.5, 0], "border": [1, 2, 3, 4]})");
    set_settings(db, "sprites/sheet.png", R"({"sprite_mode": "multiple", "sprites": [{"name": "a", "rect": [0, 16, 16, 16]}, {"name": "b", "rect": [16, 0, 32, 16], "pivot": [0.25, 0.75], "border": [4, 0, 4, 0]}]})");
    set_settings(db, "sprites/mipped.png", R"({"sprite_mode": "single", "mipmaps": true, "wrap_u": "repeat", "role": "normal"})");
    // Single: one sprite named after the file stem; the texture defaults to no mips, clamped edges and the colour role whatever its name says
    const auto icon = db.find_path("sprites/icon_n.png");
    JAGE_CHECK(icon != nullptr && icon->imported && icon->subassets.size() == 1);
    if (icon == nullptr || icon->subassets.size() != 1) { jage::jobs::stop(); return; }
    JAGE_CHECK(icon->subassets[0].name == "sprite:icon_n" && icon->subassets[0].id == a::AssetId::sub(icon->id, "sprite:icon_n"));
    JAGE_CHECK(meta(*icon, "role") == "color" && icon->metadata.find("srgb") != nullptr && icon->metadata.find("srgb")->as_bool());
    JAGE_CHECK(icon->metadata.find("mipmaps") != nullptr && !icon->metadata.find("mipmaps")->as_bool());
    JAGE_CHECK(meta(*icon, "wrap_u") == "clamp" && meta(*icon, "wrap_v") == "clamp");
    a::SpriteInfo info, by_texture;
    JAGE_CHECK(a::read_sprite(db, icon->subassets[0].id, info) && a::read_sprite(db, icon->id, by_texture));
    JAGE_CHECK(info.id == icon->subassets[0].id && by_texture.id == info.id && info.texture == icon->id && info.def.name == "icon_n");
    JAGE_CHECK(info.def.rect == (a::SpriteRect{0, 0, 64, 32}) && info.def.pivot.x == 0.5f && info.def.pivot.y == 0.0f && info.pixels_per_unit == 32.0f);
    JAGE_CHECK(info.def.border[0] == 1 && info.def.border[1] == 2 && info.def.border[2] == 3 && info.def.border[3] == 4 && info.texture_width == 64 && info.texture_height == 32);
    // Multiple: one sub-asset per entry, absent pivot and border at their defaults, pixels per unit 100
    const auto multi = db.find_path("sprites/sheet.png");
    JAGE_CHECK(multi != nullptr && multi->imported && multi->subassets.size() == 2 && multi->subassets[1].name == "sprite:b");
    JAGE_CHECK(a::read_sprite(db, a::AssetId::sub(multi->id, "sprite:a"), info) && info.def.rect == (a::SpriteRect{0, 16, 16, 16}) && info.def.pivot.x == 0.5f && info.def.border[0] == 0 && info.pixels_per_unit == 100.0f);
    JAGE_CHECK(a::read_sprite(db, a::AssetId::sub(multi->id, "sprite:b"), info) && info.def.rect == (a::SpriteRect{16, 0, 32, 16}) && info.def.pivot.x == 0.25f && info.def.pivot.y == 0.75f && info.def.border[2] == 4);
    JAGE_CHECK(!a::read_sprite(db, multi->id, info) && !a::read_sprite(db, a::AssetId::sub(multi->id, "sprite:c"), info));
    a::SpriteImport table;
    std::string error;
    JAGE_CHECK(a::read_sprite_table(multi->metadata, table, error) && table.mode == a::SpriteMode::Multiple && table.sprites.size() == 2);
    // an explicit key keeps its value
    const auto mipped = db.find_path("sprites/mipped.png");
    JAGE_CHECK(mipped != nullptr && mipped->imported && mipped->metadata.find("mipmaps") == nullptr && mipped->metadata.find("wrap_u") == nullptr && meta(*mipped, "wrap_v") == "clamp");
    JAGE_CHECK(mipped != nullptr && meta(*mipped, "role") == "normal");
    // sprite_mode none: no sprites, no table
    set_settings(db, "sprites/mipped.png", R"({"sprite_mode": "none", "sprites": [{"name": "x", "rect": [0, 0, 1, 1]}]})");
    const auto none = db.find_path("sprites/mipped.png");
    JAGE_CHECK(none != nullptr && none->imported && none->subassets.empty() && none->metadata.find("sprites") == nullptr && none->metadata.find("mipmaps") == nullptr);
    // a wrong key fails the import naming the key
    set_settings(db, "sprites/sheet.png", R"({"sprite_mode": "multiple", "sprites": [{"name": "a", "rect": [60, 0, 16, 16]}]})");
    const auto failed = db.find_path("sprites/sheet.png");
    JAGE_CHECK(failed != nullptr && !failed->imported && failed->error.find("sprites[0].rect") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "multiple", "sprites": [{"name": "a", "rect": [0, 0, 8, 8], "border": [5, 0, 4, 0]}]})").find("sprites[0].border is wider") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "multiple", "sprites": [{"name": "a", "rect": [0, 0, 8, 8]}, {"name": "a", "rect": [8, 0, 8, 8]}]})").find("sprites[1].name a is taken") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "multiple", "sprites": [{"name": "", "rect": [0, 0, 8, 8]}]})").find("sprites[0].name") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "multiple", "sprites": [{"name": ")" + std::string(65, 'n') + R"(", "rect": [0, 0, 8, 8]}]})").find("sprites[0].name") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "multiple", "sprites": [{"name": ")" + std::string(64, 'n') + R"(", "rect": [0, 0, 8, 8]}]})") == "accepted");
    JAGE_CHECK(parse_error(R"({"sprite_mode": "single", "border": [40, 0, 40, 0]})").find("border") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "single", "pixels_per_unit": 0})").find("pixels_per_unit") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "single", "pixels_per_unit": 10001})").find("pixels_per_unit") != std::string::npos);
    for (const char* bad : {"a#b", "a/b", "a\\\\b", "a:b", "a\\u0001b"})
        JAGE_CHECK(parse_error(R"({"sprite_mode": "multiple", "sprites": [{"name": ")" + std::string(bad) + R"(", "rect": [0, 0, 8, 8]}]})").find("sprites[0].name must be") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "single", "pivot": [0.5, 1001]})").find("pivot") != std::string::npos);
    // over kMaxSprites entries: refused by count, before any entry is read
    std::string many = R"({"sprite_mode": "multiple", "sprites": [)";
    for (std::size_t i = 0; i <= a::kMaxSprites; ++i) many += i == 0 ? "0" : ",0";
    many += "]}";
    JAGE_CHECK(parse_error(many).find("sprites holds 65537 sprites, more than 65536") != std::string::npos);
    std::string many_table = R"({"sprites": {"version": 1, "mode": "multiple", "pixels_per_unit": 100, "entries": [)";
    for (std::size_t i = 0; i <= a::kMaxSprites; ++i) many_table += i == 0 ? "0" : ",0";
    many_table += "]}}";
    a::SpriteImport refused;
    JAGE_CHECK(!a::read_sprite_table(parse(many_table), refused, error) && error.find("65537 sprites") != std::string::npos);
    JAGE_CHECK(parse_error(R"({"sprite_mode": "sheet"})").find("sprite_mode") != std::string::npos);
    jage::jobs::stop();
}

JAGE_TEST(sprite, a_texture_without_sprite_keys_keeps_its_import_and_derivation_keys) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-rekey", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/tex")));
    const std::vector<std::uint8_t> png = a::encode_png(sheet());
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/plain.png"), png) && p::write_file(p::join(root, "assets/tex/hero.png"), png) && p::write_file(p::join(root, "assets/tex/twin.png"), png));
    const a::Importer* imp = a::importer_for("tex/plain.png");
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        imp = a::importer_for("tex/plain.png");
        set_settings(db, "tex/plain.png", R"({"filter_mode": "point"})");
        set_settings(db, "tex/hero.png", R"({"filter_mode": "point", "sprite_mode": "single"})");
        set_settings(db, "tex/twin.png", R"({"filter_mode": "point", "sprite_mode": "single"})");
        JAGE_CHECK(imp != nullptr && imp->name == "texture" && imp->key_version != nullptr);
        if (imp == nullptr) { jage::jobs::stop(); return; }
        const auto plain = db.find_path("tex/plain.png");
        const auto hero = db.find_path("tex/hero.png");
        JAGE_CHECK(plain != nullptr && plain->imported && hero != nullptr && hero->imported);
        if (plain == nullptr || hero == nullptr) { jage::jobs::stop(); return; }
        // without sprite keys: no key_version, the key of before, the metadata of before
        const j::Value plain_settings = parse(R"({"filter_mode": "point"})"), hero_settings = parse(R"({"filter_mode": "point", "sprite_mode": "single"})");
        const jage::core::Sha256 content = jage::core::sha256(png);
        JAGE_CHECK(a::import_key_version(*imp, &plain_settings) == 0 && plain->key_version == 0 && plain->subassets.empty() && plain->metadata.find("sprites") == nullptr);
        JAGE_CHECK(a::import_key(*imp, content, plain_settings, "tex/plain.png") == key_without_key_version(*imp, content, plain_settings));
        JAGE_CHECK(j::write(plain->metadata) == j::write(parse(R"({"width": 64, "height": 32, "format": "rgba8", "channels": 4, "srgb": true, "opaque": false, "role": "color", "filter_mode": "point"})")));
        // the intermediate is the image as before, so every derivation key of it is the same
        std::vector<std::uint8_t> inter;
        a::Image decoded;
        std::string error;
        JAGE_CHECK(p::read_file(p::join(plain->intermediate_dir, "image.bin"), inter) && a::decode_image(png, decoded, error));
        decoded.srgb = true;
        JAGE_CHECK(inter == a::serialize_image(decoded, a::TextureRole::Color));
        // with them: kSpriteTableVersion joins the key and the record
        JAGE_CHECK(a::import_key_version(*imp, &hero_settings) == a::kSpriteTableVersion && hero->key_version == a::kSpriteTableVersion);
        JAGE_CHECK(a::import_key(*imp, content, hero_settings, "tex/hero.png") != key_without_key_version(*imp, content, hero_settings));
        // a Single sprite is named after its path: the same bytes at two paths import apart, under two names
        const auto twin = db.find_path("tex/twin.png");
        JAGE_CHECK(a::import_key(*imp, content, hero_settings, "tex/hero.png") != a::import_key(*imp, content, hero_settings, "tex/twin.png"));
        JAGE_CHECK(twin != nullptr && twin->imported && twin->intermediate_dir != hero->intermediate_dir && twin->subassets.size() == 1 && hero->subassets.size() == 1);
        if (twin != nullptr && twin->subassets.size() == 1 && hero->subassets.size() == 1) JAGE_CHECK(twin->subassets[0].name == "sprite:twin" && hero->subassets[0].name == "sprite:hero");
        JAGE_CHECK(db.save());
    }
    // the plain texture's record has no key_version, as an index from before the field: a reopen imports nothing
    std::string index;
    JAGE_CHECK(p::read_text(p::join(root, "cache/index.json"), index));
    const std::size_t plain_at = index.find("\"tex/plain.png\""), plain_end = index.find('}', plain_at);
    JAGE_CHECK(plain_at != std::string::npos && plain_end != std::string::npos && index.substr(plain_at, plain_end - plain_at).find("key_version") == std::string::npos);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 0);
    }
    // an index whose sprite texture imported under another key_version imports that texture again, and only it
    JAGE_CHECK(p::read_text(p::join(root, "cache/index.json"), index));
    const std::size_t hero_at = index.find("\"tex/hero.png\"");
    const std::size_t at = hero_at == std::string::npos ? std::string::npos : index.find("\"key_version\"", hero_at);
    JAGE_CHECK(at != std::string::npos);
    const std::size_t digit = index.find('1', at);
    JAGE_CHECK(digit != std::string::npos && digit < at + 16);
    if (digit != std::string::npos) index[digit] = '7';
    JAGE_CHECK(p::write_text(p::join(root, "cache/index.json"), index));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 1);
        const auto hero = db.find_path("tex/hero.png");
        JAGE_CHECK(hero != nullptr && hero->imported && hero->key_version == a::kSpriteTableVersion);
    }
    jage::jobs::stop();
}

JAGE_TEST(sprite, alpha_slicing_merges_bridges_and_orders_by_first_contact) {
    a::Image img;
    img.width = 10; img.height = 7;
    img.pixels.resize(10 * 7 * 4);
    const auto set = [&](std::uint32_t x, std::uint32_t y, std::uint8_t v) { img.pixels[(y * img.width + x) * 4 + 3] = v; };
    for (std::uint32_t y = 0; y <= 4; ++y) {
        set(2, y, 128); set(5, y, 255);
    }
    for (std::uint32_t x = 1; x <= 5; ++x) set(x, 4, 255);
    set(1, 5, 255); set(5, 5, 255);
    set(8, 0, 255); set(9, 1, 255); set(0, 6, 127);
    std::vector<a::SpriteDef> sprites;
    std::string error;
    a::SpriteAlpha options;
    options.threshold = 128;
    options.pivot = {0.25f, 0.0f};
    JAGE_CHECK(a::slice_sprite_alpha(img, "piece", options, sprites, error));
    JAGE_CHECK(sprites.size() == 2);
    if (sprites.size() != 2) return;
    JAGE_CHECK(sprites[0].name == "piece_0" && sprites[0].rect == (a::SpriteRect{1, 1, 5, 6}));
    JAGE_CHECK(sprites[1].name == "piece_1" && sprites[1].rect == (a::SpriteRect{8, 5, 2, 2}));
    JAGE_CHECK(sprites[1].pivot.x == 0.25f && sprites[1].pivot.y == 0);
    options.diagonals = false;
    JAGE_CHECK(a::slice_sprite_alpha(img, "piece", options, sprites, error) && sprites.size() == 3);
    if (sprites.size() != 3) return;
    JAGE_CHECK(sprites[1].rect == (a::SpriteRect{8, 6, 1, 1}) && sprites[2].rect == (a::SpriteRect{9, 5, 1, 1}));
    options.threshold = 127;
    JAGE_CHECK(a::slice_sprite_alpha(img, "piece", options, sprites, error) && sprites.size() == 4);
    JAGE_CHECK(!a::slice_sprite_alpha(img, "bad/name", options, sprites, error) && sprites.empty());
    img.pixels.pop_back();
    JAGE_CHECK(!a::slice_sprite_alpha(img, "piece", options, sprites, error) && sprites.empty());
}

JAGE_TEST(sprite, alpha_slicing_compares_16_bit_and_float_opacity_without_rounding_up) {
    a::Image img;
    img.width = 2; img.height = 1;
    std::string error;
    std::vector<a::SpriteDef> sprites;
    a::SpriteAlpha options;
    options.threshold = 255;
    img.format = a::PixelFormat::RGBA16;
    img.pixels.assign(16, 255);
    img.pixels[6] = 254;
    JAGE_CHECK(a::slice_sprite_alpha(img, "icon", options, sprites, error) && sprites.size() == 1 && sprites[0].rect == (a::SpriteRect{1, 0, 1, 1}));
    img.format = a::PixelFormat::RGBA32F;
    img.pixels.resize(32);
    const float pixels[] = {1, 1, 1, 1, 1, 1, 1, 0.999f};
    std::memcpy(img.pixels.data(), pixels, sizeof(pixels));
    JAGE_CHECK(a::slice_sprite_alpha(img, "icon", options, sprites, error) && sprites.size() == 1 && sprites[0].rect == (a::SpriteRect{0, 0, 1, 1}));
}

JAGE_TEST(sprite, alpha_slicing_honours_the_exact_table_limit_and_refuses_an_empty_sheet) {
    a::Image img;
    img.width = 513; img.height = 512;
    img.pixels.resize(img.row_bytes() * img.height);
    std::string error;
    std::vector<a::SpriteDef> sprites;
    JAGE_CHECK(!a::slice_sprite_alpha(img, "bits", {}, sprites, error) && sprites.empty());
    for (std::uint32_t y = 0; y < 512; y += 2)
        for (std::uint32_t x = 0; x < 512; x += 2) img.pixels[(y * img.width + x) * 4 + 3] = 255;
    JAGE_CHECK(a::slice_sprite_alpha(img, "bits", {}, sprites, error) && sprites.size() == a::kMaxSprites);
    img.pixels[512 * 4 + 3] = 255;
    JAGE_CHECK(!a::slice_sprite_alpha(img, "bits", {}, sprites, error) && sprites.empty());
}

JAGE_TEST(sprite, a_renamed_entry_keeps_its_references) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-rename", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites")));
    const a::Image img = sheet();
    JAGE_CHECK(write_png(p::join(root, "assets/sprites/sheet.png"), img));
    a::AssetId texture;
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("sprites/sheet.png");
        JAGE_CHECK(r != nullptr);
        if (r == nullptr) { jage::jobs::stop(); return; }
        texture = r->id;
        // sprite.slice's grid: 16 x 16 cells in row order from the top-left, the transparent last cell left out
        a::SpriteGrid grid;
        grid.cell_width = grid.cell_height = 16;
        std::vector<a::SpriteDef> cells;
        std::string error;
        JAGE_CHECK(a::slice_sprite_grid(img, "sheet", grid, cells, error) && cells.size() == 7);
        if (cells.size() != 7) { jage::jobs::stop(); return; }
        JAGE_CHECK(cells[0].name == "sheet_0" && cells[0].rect == (a::SpriteRect{0, 16, 16, 16}) && cells[3].rect == (a::SpriteRect{48, 16, 16, 16}) && cells[4].rect == (a::SpriteRect{0, 0, 16, 16}) && cells[6].name == "sheet_6");
        grid.skip_empty = false;
        std::vector<a::SpriteDef> all;
        JAGE_CHECK(a::slice_sprite_grid(img, "sheet", grid, all, error) && all.size() == 8 && all[7].name == "sheet_7");
        // a 1 x 1 grid over a texture of 268 435 456 texels: refused by its count, before a cell is made (the image holds no texels)
        a::Image large;
        large.width = large.height = 16384;
        a::SpriteGrid tiny;
        tiny.cell_width = tiny.cell_height = 1;
        tiny.skip_empty = false;
        JAGE_CHECK(!a::slice_sprite_grid(large, "large", tiny, all, error) && all.empty() && error.find("268435456 cells, more than 65536") != std::string::npos);
        grid.offset_x = 60;
        JAGE_CHECK(!a::slice_sprite_grid(img, "sheet", grid, all, error) && error.find("no cell fits") != std::string::npos);
        j::Value settings(j::Object{});
        a::write_sprite_settings(a::SpriteMode::Multiple, cells, settings);
        JAGE_CHECK(db.set_entry_settings(texture, std::move(settings)));
        db.scan();
        const auto sliced = db.find_path("sprites/sheet.png");
        JAGE_CHECK(sliced != nullptr && sliced->subassets.size() == 7);
        JAGE_CHECK(db.save());
    }
    // a scene saved against sheet_1
    const a::AssetId old_id = a::AssetId::sub(texture, "sprite:sheet_1"), new_id = a::AssetId::sub(texture, "sprite:hero_idle"), last_id = a::AssetId::sub(texture, "sprite:hero_stand");
    JAGE_CHECK(p::create_directories(p::join(root, "scenes/Main/objects")));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/Main/objects/aaaaab.json"), "{\"id\": \"aaaaab\", \"components\": {\"SpriteRenderer\": {\"sprite\": \"" + old_id.str() + "\"}}}\n"));
    const auto rename = [&](a::Database& db, std::string_view from, std::string_view to, std::string& error) {
        const a::ManifestEntry* e = db.manifest().find(texture);
        if (e == nullptr) { error = "no entry"; return false; }
        j::Value settings = e->settings;
        if (!a::rename_sprite_in_settings(settings, from, to, error)) return false;
        const bool ok = db.rename_subasset(texture, std::move(settings), a::sprite_subasset_name(from), a::sprite_subasset_name(to));
        db.scan();
        return ok;
    };
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        std::string error;
        JAGE_CHECK(rename(db, "sheet_1", "hero_idle", error));
        JAGE_CHECK(!rename(db, "sheet_2", "hero_idle", error) && error.find("hero_idle already") != std::string::npos);
        JAGE_CHECK(!rename(db, "sheet_9", "x", error) && error.find("no sprite sheet_9") != std::string::npos);
        // sheet_1 is the alias that reaches hero_idle: another sprite may not take the name, or the scene would move to it
        JAGE_CHECK(!rename(db, "sheet_2", "sheet_1", error));
        JAGE_CHECK(db.resolve_id(old_id) == new_id && db.manifest().find(texture) != nullptr && db.manifest().find(texture)->aliases.size() == 1);
        a::SpriteInfo still;
        JAGE_CHECK(a::read_sprite(db, a::AssetId::sub(texture, "sprite:sheet_2"), still) && still.def.name == "sheet_2");
        const a::ManifestEntry* e = db.manifest().find(texture);
        JAGE_CHECK(e != nullptr && e->aliases.size() == 1);
        if (e == nullptr || e->aliases.size() != 1) { jage::jobs::stop(); return; }
        JAGE_CHECK(e->aliases[0].name == "sprite:sheet_1" && e->aliases[0].id == old_id && e->aliases[0].of == "sprite:hero_idle");
        // the old id reaches the renamed sprite, its rect unchanged
        a::SpriteInfo info;
        JAGE_CHECK(db.resolve_id(old_id) == new_id && a::read_sprite(db, old_id, info) && info.id == new_id && info.def.name == "hero_idle" && info.def.rect == (a::SpriteRect{16, 16, 16, 16}));
        const std::vector<a::AliasedReference> refs = a::aliased_references(db);
        JAGE_CHECK(refs.size() == 1 && refs[0].document == "scenes/Main" && refs[0].old_name == "sprite:sheet_1" && refs[0].new_name == "sprite:hero_idle");
        JAGE_CHECK(db.save());
    }
    // over a reopen, a changed source and a second rename the old id keeps reaching the sprite
    a::Image changed = img;
    changed.pixels[0] = 1;
    JAGE_CHECK(write_png(p::join(root, "assets/sprites/sheet.png"), changed));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        std::string error;
        JAGE_CHECK(rename(db, "hero_idle", "hero_stand", error));
        const a::ManifestEntry* e = db.manifest().find(texture);
        JAGE_CHECK(e != nullptr && e->aliases.size() == 2 && e->aliases[0].of == "sprite:hero_stand" && e->aliases[1].name == "sprite:hero_idle" && e->aliases[1].id == new_id);
        a::SpriteInfo info;
        JAGE_CHECK(db.resolve_id(old_id) == last_id && db.resolve_id(new_id) == last_id && a::read_sprite(db, old_id, info) && info.def.name == "hero_stand");
        JAGE_CHECK(db.save());
    }
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        a::SpriteInfo info;
        const a::ManifestEntry* e = db.manifest().find(texture);
        JAGE_CHECK(a::read_sprite(db, old_id, info) && info.id == last_id && e != nullptr && e->aliases.size() == 2);
        // A to B to A: the name comes back, its alias goes, and B stays an alias of A
        std::string error;
        const a::AssetId three = a::AssetId::sub(texture, "sprite:sheet_3"), moved = a::AssetId::sub(texture, "sprite:tmp_3");
        JAGE_CHECK(rename(db, "sheet_3", "tmp_3", error) && db.resolve_id(three) == moved);
        JAGE_CHECK(rename(db, "tmp_3", "sheet_3", error));
        e = db.manifest().find(texture);
        JAGE_CHECK(e != nullptr && e->aliases.size() == 3 && db.resolve_id(three) == three && db.resolve_id(moved) == three);
        JAGE_CHECK(e != nullptr && std::ranges::none_of(e->aliases, [](const a::SubAssetAlias& alias) { return alias.name == "sprite:sheet_3"; }));
        JAGE_CHECK(a::read_sprite(db, moved, info) && info.id == three && info.def.name == "sheet_3");
    }
    jage::jobs::stop();
}

// A built client's sprite table reads back to its own bytes, and each value past its bounds is refused naming what it breaks.
JAGE_TEST(sprite, the_build_table_reads_back_and_refuses_what_leaves_its_bounds) {
    a::SpriteBuildTable t;
    t.profile = "mobile-astc";
    a::SpriteBuildAtlas atlas;
    atlas.id = a::AssetId{0xa1};
    atlas.path = "sprites/main.spriteatlas.json";
    atlas.layer_size = 512;
    atlas.layer_count = 2;
    atlas.key.bytes.fill(0x3c);
    t.atlases.push_back(atlas);
    a::SpriteBuildSprite member;
    member.id = a::AssetId{0xb1}; member.atlas = atlas.id; member.texture = a::AssetId{0xc1};
    member.layer = 1; member.x = 4; member.y = 8; member.width = 30; member.height = 20; member.trim_x = 1; member.trim_y = 2;
    member.untrimmed_width = 32; member.untrimmed_height = 24; member.page_width = member.page_height = 512;
    member.border[0] = 2; member.border[2] = 3; member.pivot = {0.25f, 0.1f}; member.pixels_per_unit = 0.3f;
    a::SpriteBuildSprite loose;
    loose.id = a::AssetId{0xb2}; loose.texture = a::AssetId{0xc2}; loose.single = true;
    loose.width = loose.untrimmed_width = 64; loose.height = loose.untrimmed_height = 32; loose.page_width = 64; loose.page_height = 32;
    loose.texture_key.bytes.fill(0x07); loose.has_texture_key = true;
    t.sprites = {member, loose};
    const std::string text = a::sprite_build_table_json(t);
    a::SpriteBuildTable back;
    std::string error;
    JAGE_CHECK(a::parse_sprite_build_table(text, back, error) && a::sprite_build_table_json(back) == text);
    JAGE_CHECK(back.sprites.size() == 2 && back.sprites[0].pivot.y == 0.1f && back.sprites[0].pixels_per_unit == 0.3f && back.sprite(a::AssetId{0xc2}) == &back.sprites[1] && back.sprite(a::AssetId{0xc1}) == nullptr);
    const auto expect_refused = [&](const std::string& bad, std::string_view why, std::string_view what) {
        a::SpriteBuildTable out;
        std::string e;
        const bool read = a::parse_sprite_build_table(bad, out, e);
        if (read || e.find(why) == std::string::npos) std::printf("    %s: %s\n", std::string(what).c_str(), read ? "read" : e.c_str());
        JAGE_CHECK(!read && e.find(why) != std::string::npos);
    };
    // a value of the table changed: written as the build writes it, refused as a player reads it
    const auto refused = [&](const std::function<void(a::SpriteBuildTable&)>& change, std::string_view why, std::string_view what) {
        a::SpriteBuildTable bad = t;
        change(bad);
        expect_refused(a::sprite_build_table_json(bad), why, what);
    };
    // the text changed where the writer could never write it
    const auto edited = [&](std::string_view from, std::string_view to, std::string_view why) {
        std::string bad = text;
        const std::size_t at = bad.find(from);
        JAGE_CHECK(at != std::string::npos);
        if (at == std::string::npos) return;
        bad.replace(at, from.size(), to);
        expect_refused(bad, why, from);
    };
    edited("\"format\": 1", "\"format\": 2", "this player reads format 1");
    edited("\"key\": \"3c3c", "\"key\": \"3c3", "'key'");
    edited("\"id\": \"00000000000000b2\"", "\"id\": \"00000000000000B2\"", "'id'");
    refused([](a::SpriteBuildTable& x) { x.profile = "tv"; }, "'profile'", "profile");
    refused([](a::SpriteBuildTable& x) { x.atlases[0].path = "../main.spriteatlas.json"; }, "'path'", "a path above assets/");
    refused([](a::SpriteBuildTable& x) { x.atlases[0].path = "sprites/main.png"; }, "'path'", "a path of no atlas");
    refused([](a::SpriteBuildTable& x) { x.atlases[0].layer_size = 300; }, "'layer_size'", "a layer size of no power of two");
    refused([](a::SpriteBuildTable& x) { x.atlases[0].layer_count = 257; }, "'layer_count'", "257 layers");
    refused([](a::SpriteBuildTable& x) { x.sprites[0].layer = 2; }, "outside the layers", "a layer past the count");
    refused([](a::SpriteBuildTable& x) { x.sprites[0].x = 500; }, "leaves its page", "a rect past the layer");
    refused([](a::SpriteBuildTable& x) { x.sprites[0].width = 0; }, "leaves its page", "an empty rect");
    refused([](a::SpriteBuildTable& x) { x.sprites[0].trim_x = 3; }, "'trim'", "a trim past the size");
    refused([](a::SpriteBuildTable& x) { x.sprites[0].border[0] = 20; x.sprites[0].border[2] = 13; }, "'border'", "a border wider than the size");
    refused([](a::SpriteBuildTable& x) { x.sprites[1].pixels_per_unit = 0; }, "'pixels_per_unit'", "no pixels per unit");
    refused([](a::SpriteBuildTable& x) { x.sprites[1].pivot.y = 2000; }, "'pivot'", "a pivot far outside");
    refused([](a::SpriteBuildTable& x) { x.sprites[0].atlas = a::AssetId{0xa2}; }, "which the table lacks", "an atlas the table lacks");
    refused([](a::SpriteBuildTable& x) { x.sprites[1].id = a::AssetId{0xb0}; }, "ascending order", "sprites out of order");
    refused([](a::SpriteBuildTable& x) { x.sprites[1].trim_y = 1; x.sprites[1].height = 31; }, "loose sprite", "a trimmed loose sprite");
    refused([](a::SpriteBuildTable& x) { x.sprites[1].page_width = 32; }, "leaves its page", "a loose rect past its texture");
    // a Single texture's id stands for one sprite: a second Single row of the texture, or a texture id that is a sprite's, is refused
    refused([](a::SpriteBuildTable& x) { a::SpriteBuildSprite twin = x.sprites[1]; twin.id = a::AssetId{0xb3}; x.sprites.push_back(twin); }, "two Single sprites", "two Single rows of one texture");
    refused([](a::SpriteBuildTable& x) { x.sprites[1].texture = a::AssetId{0xb1}; }, "has the id of sprite", "a Single texture id that is another sprite's");
}

// A UI image source names a sprite (D329 section 8.6): find_sprite takes <path>#<name>, a Single texture's path, a sprite's id and an
// alias's id; a missing name, path or id finds none.
JAGE_TEST(sprite, a_ui_source_finds_its_sprite) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-find", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    JAGE_CHECK(write_png(p::join(root, "assets/ui/sheet.png"), sheet()) && write_png(p::join(root, "assets/ui/icon.png"), sheet()));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto texture = db.find_path("ui/sheet.png");
    const auto icon = db.find_path("ui/icon.png");
    JAGE_CHECK(texture != nullptr && icon != nullptr);
    if (texture == nullptr || icon == nullptr) { jage::jobs::stop(); return; }
    std::vector<a::SpriteDef> cells(2);
    cells[0].name = "panel"; cells[0].rect = a::SpriteRect{0, 0, 16, 16};
    cells[1].name = "gem"; cells[1].rect = a::SpriteRect{16, 0, 16, 16};
    j::Value settings(j::Object{});
    a::write_sprite_settings(a::SpriteMode::Multiple, cells, settings);
    j::Value single(j::Object{});
    single.as_object().emplace_back("sprite_mode", j::Value("single"));
    JAGE_CHECK(db.set_entry_settings(texture->id, std::move(settings)) && db.set_entry_settings(icon->id, std::move(single)));
    db.scan();
    const a::AssetId gem = a::AssetId::sub(texture->id, "sprite:gem"), panel = a::AssetId::sub(texture->id, "sprite:panel");
    JAGE_CHECK(a::find_sprite(db, "ui/sheet.png#gem") == gem && a::find_sprite(db, "ui/sheet.png#panel") == panel);
    JAGE_CHECK(a::find_sprite(db, "ui/icon.png") == icon->id);
    JAGE_CHECK(a::find_sprite(db, gem.str()) == gem);
    // a sheet's own path names no one sprite; a missing name, path or id none either
    JAGE_CHECK(!a::find_sprite(db, "ui/sheet.png").valid() && !a::find_sprite(db, "ui/sheet.png#ruby").valid() && !a::find_sprite(db, "ui/none.png#gem").valid());
    JAGE_CHECK(!a::find_sprite(db, a::AssetId::sub(texture->id, "sprite:ruby").str()).valid());
    // renamed, the old name's alias finds the sprite by its old id and by its old name
    const a::ManifestEntry* e = db.manifest().find(texture->id);
    j::Value renamed = e != nullptr ? e->settings : j::Value();
    std::string error;
    JAGE_CHECK(a::rename_sprite_in_settings(renamed, "gem", "ruby", error) && db.rename_subasset(texture->id, std::move(renamed), "sprite:gem", "sprite:ruby"));
    db.scan();
    const a::AssetId ruby = a::AssetId::sub(texture->id, "sprite:ruby");
    JAGE_CHECK(a::find_sprite(db, gem.str()) == gem && a::find_sprite(db, "ui/sheet.png#gem") == ruby && a::find_sprite(db, "ui/sheet.png#ruby") == ruby);
    jage::jobs::stop();
}
