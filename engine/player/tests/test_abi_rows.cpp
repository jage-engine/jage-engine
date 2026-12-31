#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/font_subset.hpp"
#include "jage/core/version.hpp"
#include "jage/renderer/cloth.hpp"
#include "jage/player/determinism_probe.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/player.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"

// Linked by jage_player_link as the built players are: a row no linked group provides answers the absent stub there.
JAGE_TEST(abi_rows, only_the_two_optional_shape_calls_are_absent_from_the_engine_player) {
    volatile auto entry = &jage::player::main_entry;
    JAGE_CHECK(entry != nullptr);
    const std::vector<std::string_view> rows = jage::scripting::unprovided_rows();
    std::string named = "expected only character_skeleton and character_vertices, absent rows:";
    for (std::string_view r : rows) named += " " + std::string(r);
    const std::vector<std::string_view> optional{"character_skeleton", "character_vertices"};
    jage::test::check(rows == optional, named);
}

// Bug: a built game lost its camera rigs without a word, their library was not in the player's link.
JAGE_TEST(abi_rows, every_type_a_game_can_name_is_registered_in_the_players_link) {
    if (jage::core::profile() == jage::core::Profile::Server) return;
    std::string surface;
    JAGE_CHECK(jage::platform::read_text(JAGE_COMPONENT_SURFACE, surface));
    constexpr std::string_view kMark = "[Jage.Schema(\"";
    constexpr std::string_view kOfTheFramework = "SessionTelemetry";  // jage_framework registers it, which the framework's own player links
    std::string missing = "types of the generated C# surface the player does not register:";
    const std::size_t none = missing.size();
    std::size_t seen = 0;
    for (std::size_t at = surface.find(kMark); at != std::string::npos; at = surface.find(kMark, at + 1), ++seen) {
        const std::size_t from = at + kMark.size();
        const std::string name = surface.substr(from, surface.find('"', from) - from);
        if (name != kOfTheFramework && jage::schema::find_type(name) == nullptr) missing += " " + name;
    }
    JAGE_CHECK(seen > 200);
    jage::test::check(missing.size() == none, missing);
}

// The built player never links HarfBuzz: only the jage tool opts into the font subsetter.
JAGE_TEST(abi_rows, the_players_link_carries_no_font_subsetter) {
    JAGE_CHECK(!jage::assets::font_subsetter_available());
    JAGE_CHECK(jage::assets::font_subsetter_version() == "none");
    std::vector<std::uint8_t> out;
    std::string error;
    const std::uint8_t sample[4] = {0, 1, 0, 0};
    const std::uint32_t glyphs[1] = {'A'};
    JAGE_CHECK(!jage::assets::subset_font(sample, glyphs, out, error) && !error.empty());
}

// The on-device determinism probe runs all five groups cleanly in the player's link and matches across 1 and 4 workers.
JAGE_TEST(abi_rows, determinism_probe_matches_across_worker_counts) {
    const jage::player::DeterminismProbeReport rep = jage::player::run_determinism_probe();
    JAGE_CHECK(rep.ok && rep.entries.size() == 5);
    for (const jage::player::DeterminismProbeEntry& e : rep.entries)
        jage::test::check(e.ok && e.hash != 0, e.group + ": " + e.error);
}

JAGE_TEST(abi_rows, the_client_player_registers_the_cloth_solver) {
    jage::assets::MeshPrimitive sheet;
    sheet.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    sheet.indices = {0, 1, 2};
    jage::renderer::ClothSurface surface;
    JAGE_CHECK(surface.bind(sheet, {}) == (jage::core::profile() != jage::core::Profile::Server));
}
