// Both glyph list readers on any bytes; the first byte picks the reader (manual 10, "Glyph lists").
#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/glyph_list.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    if (input.empty()) return 0;
    const std::span<const std::uint8_t> rest = input.subspan(1);
    std::string error;
    if ((input[0] & 1) == 0) {
        std::vector<jage::assets::GlyphUse> list;
        if (!jage::assets::read_glyph_list(rest, list, error)) { JAGE_FUZZ_REQUIRE(!error.empty()); return 0; }
        for (std::size_t i = 1; i < list.size(); ++i) JAGE_FUZZ_REQUIRE(list[i - 1] < list[i]);
        const jage::fuzz::Bytes written = jage::assets::write_glyph_list(list);
        JAGE_FUZZ_REQUIRE(written.size() == rest.size() && std::equal(written.begin(), written.end(), rest.begin()));
        return 0;
    }
    jage::assets::GlyphUserList user;
    if (!jage::assets::read_glyph_user_list(rest, user, error)) { JAGE_FUZZ_REQUIRE(!error.empty()); return 0; }
    JAGE_FUZZ_REQUIRE(user.records.size() <= jage::assets::kGlyphUserListBound);
    for (std::size_t i = 0; i < user.records.size(); ++i) {
        JAGE_FUZZ_REQUIRE(user.records[i].last_start != 0 && user.records[i].last_start <= user.start);
        if (i > 0) JAGE_FUZZ_REQUIRE(user.records[i - 1].use < user.records[i].use);
    }
    const jage::fuzz::Bytes written = jage::assets::write_glyph_user_list(user);
    JAGE_FUZZ_REQUIRE(written.size() == rest.size() && std::equal(written.begin(), written.end(), rest.begin()));
    // a start over what it read keeps the bound
    jage::assets::record_glyph_start(user, std::vector<jage::assets::GlyphUse>{{1, 1}, {1, 2}});
    JAGE_FUZZ_REQUIRE(user.records.size() <= jage::assets::kGlyphUserListBound);
    for (std::size_t i = 0; i < user.records.size(); ++i) {
        JAGE_FUZZ_REQUIRE(user.records[i].last_start != 0 && user.records[i].last_start <= user.start);
        if (i > 0) JAGE_FUZZ_REQUIRE(user.records[i - 1].use < user.records[i].use);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::vector<jage::assets::GlyphUse> list{{1, 5}, {1, 9}, {7, 2}};
    jage::fuzz::Bytes a{0};
    const jage::fuzz::Bytes la = jage::assets::write_glyph_list(list);
    a.insert(a.end(), la.begin(), la.end());
    jage::assets::GlyphUserList user;
    jage::assets::record_glyph_start(user, list);
    jage::assets::record_glyph_start(user, std::vector<jage::assets::GlyphUse>{{3, 4}});
    jage::fuzz::Bytes b{1};
    const jage::fuzz::Bytes lb = jage::assets::write_glyph_user_list(user);
    b.insert(b.end(), lb.begin(), lb.end());
    return {a, b};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_glyph_list, run, seeds);
