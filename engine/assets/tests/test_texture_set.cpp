// Texture sets: the table of map names, the set file, the packed mask and the textures its maps become.
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture_names.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace j = jage::core::json;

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
