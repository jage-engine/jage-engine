#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "exporters/windows_runtime.hpp"
#include "program_identity.hpp"
#include "exporting_pe.hpp"
#include "player_key_fixture.hpp"
#include "jage/build/build.hpp"
#include "jage/build/engine_mark.hpp"
#include "jage/build/player_key.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;

namespace {

using Bytes = std::vector<std::uint8_t>;

template <typename T>
void put(Bytes& out, std::size_t at, T value) {
    if (out.size() < at + sizeof(T)) out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
}

void put_text(Bytes& out, std::size_t at, std::string_view text) {
    if (out.size() < at + text.size() + 1) out.resize(at + text.size() + 1);
    std::memcpy(out.data() + at, text.data(), text.size());
}

// an ELF file with two note segments: another owner's note, and it again before JAGE's own
Bytes elf(bool wide, std::string_view mark) {
    Bytes f(wide ? 64 : 52);
    std::memcpy(f.data(), "\x7F" "ELF", 4);
    f[4] = wide ? 2 : 1;
    f[5] = 1;
    const std::size_t headers = f.size(), size = wide ? 56 : 32, notes = headers + 2 * size;
    if (wide) put<std::uint64_t>(f, 32, headers); else put<std::uint32_t>(f, 28, static_cast<std::uint32_t>(headers));
    put<std::uint16_t>(f, wide ? 54 : 42, static_cast<std::uint16_t>(size));
    put<std::uint16_t>(f, wide ? 56 : 44, 2);
    Bytes n;
    put<std::uint32_t>(n, 0, 4); put<std::uint32_t>(n, 4, 3); put<std::uint32_t>(n, 8, 3);
    put_text(n, 12, "GNU"); put_text(n, 16, "id"); n.resize(20);
    const std::size_t other = n.size();
    put<std::uint32_t>(n, 20, 5); put<std::uint32_t>(n, 24, static_cast<std::uint32_t>(mark.size() + 1)); put<std::uint32_t>(n, 28, 1);
    put_text(n, 32, "JAGE"); n.resize(40); put_text(n, 40, mark);
    f.resize(notes);
    f.insert(f.end(), n.begin(), n.end());
    for (std::size_t i = 0; i < 2; ++i) {
        const std::size_t h = headers + i * size, bytes = i == 0 ? other : n.size();
        put<std::uint32_t>(f, h, 4);
        if (wide) { put<std::uint64_t>(f, h + 8, notes); put<std::uint64_t>(f, h + 32, bytes); put<std::uint64_t>(f, h + 48, 4); }
        else { put<std::uint32_t>(f, h + 4, static_cast<std::uint32_t>(notes)); put<std::uint32_t>(f, h + 16, static_cast<std::uint32_t>(bytes)); put<std::uint32_t>(f, h + 28, 4); }
    }
    return f;
}

// the identity of a game with an image for two sizes of its icon
b::detail::ProgramIdentity game_identity() {
    b::detail::ProgramIdentity id{"F\xC3\xA4hre 2", "Mole & Co", "1.4.2-beta", "\xC2\xA9 2027 Mole & Co", "F\xC3\xA4hre 2.exe", {}};
    id.icons = {{16, Bytes(301, 0x16)}, {256, Bytes(1207, 0x25)}};
    return id;
}

}  // namespace

// The binaries of this build carry the mark in the host's own form: a Mach-O section, an ELF note or a version resource.
JAGE_TEST(engine_mark, the_players_of_this_build_name_the_engine) {
    for (const std::string& file : {std::string(JAGE_CLI_BINARY), p::join(JAGE_PLAYER_RUNTIME_DIR, p::file_name(JAGE_CLI_BINARY).ends_with(".exe") ? "jage-player.exe" : "jage-player")}) {
        p::MappedFile binary;
        b::EngineMark mark;
        if (!binary.open(file)) { std::printf("    not built: %s\n", file.c_str()); JAGE_CHECK(file != JAGE_CLI_BINARY); continue; }
        JAGE_CHECK(b::read_engine_mark(binary.bytes(), mark) && mark.engine == "JAGE Engine" && mark.version == jage::core::version_string());
    }
    JAGE_CHECK(jage::core::engine_mark() == "JAGE Engine " + std::string(jage::core::version_string()));
}

JAGE_TEST(engine_mark, every_platforms_file_names_the_engine_and_a_cut_one_reads_nothing) {
    const std::string plist = "<?xml version=\"1.0\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"\">\n<plist><dict>\n\t<key>JAGEEngine</key>\n\t<string>JAGE Engine</string>\n\t"
                              "<key>JAGEEngineVersion</key>\n\t<string>1.2.3+abc</string>\n</dict></plist>\n";
    for (const Bytes& whole : {elf(true, "JAGE Engine 1.2.3+abc"), elf(false, "JAGE Engine 1.2.3+abc"), exporting_pe::engine_program("1.2.3+abc"), Bytes(plist.begin(), plist.end())}) {
        b::EngineMark mark;
        JAGE_CHECK(b::read_engine_mark(whole, mark) && mark.engine == "JAGE Engine" && mark.version == "1.2.3+abc");
        for (std::size_t cut = 0; cut < whole.size(); ++cut) (void)b::read_engine_mark(std::span(whole).first(cut), mark);
        JAGE_CHECK(!b::read_engine_mark(std::span(whole).first(whole.size() / 3), mark));
    }
    b::EngineMark mark;
    JAGE_CHECK(!b::read_engine_mark(elf(true, "Other Engine 1"), mark));
}

// The build writes the icon and the version block: read back with the test's own reader, every image byte for byte and every text.
JAGE_TEST(engine_mark, a_windows_program_shows_the_game_and_names_its_engine) {
    namespace pe = exporting_pe;
    const pe::Bytes engine = pe::engine_program("1.2.3+abc");
    const b::detail::ProgramIdentity id = game_identity();
    std::string error;
    pe::Bytes game = engine;
    JAGE_CHECK(b::detail::write_program_identity(game, id, error) && error.empty());
    const pe::Shown shown = pe::shown(game);
    JAGE_CHECK(pe::fault(game) == "" && shown.icons == (std::map<std::uint32_t, pe::Bytes>{{16, id.icons[0].png}, {256, id.icons[1].png}}));
    const std::map<std::string, std::string> texts = {{"Comments", "JAGE Engine 1.2.3+abc"}, {"CompanyName", id.company}, {"FileDescription", id.product}, {"FileVersion", id.version}, {"InternalName", "F\xC3\xA4hre 2"},
                                                      {"LegalCopyright", id.copyright}, {"OriginalFilename", id.file}, {"ProductName", id.product}, {"ProductVersion", id.version}};
    JAGE_CHECK(shown.texts == texts && shown.table == "000904B0" && shown.numbers[0] == 1 && shown.numbers[1] == 4 && shown.numbers[2] == 2 && shown.numbers[3] == 0);
    // the manifest stays, the code before the section and the base relocations behind it too, which the header finds at their new address
    JAGE_CHECK(shown.others == pe::shown(engine).others && shown.others.size() == 1 && shown.others.at(24) == pe::Bytes(pe::kManifest.begin(), pe::kManifest.end()));
    const std::size_t reloc = pe::kSections + 80;
    JAGE_CHECK(std::equal(engine.begin() + pe::kRaw, engine.begin() + pe::kRaw + 0x400, game.begin() + pe::kRaw) && pe::get<std::uint32_t>(game, pe::kDirectory + 40) == pe::get<std::uint32_t>(game, reloc + 12));
    JAGE_CHECK(pe::get<std::uint32_t>(game, pe::kDirectory + 44) == 12 && game[pe::get<std::uint32_t>(game, reloc + 20)] == 7 && game[pe::get<std::uint32_t>(game, reloc + 20) + 12] == 0);
    // the same bytes from the same input, and from the written game again, whose engine is read from its comment
    pe::Bytes again = engine, twice = game;
    JAGE_CHECK(b::detail::write_program_identity(again, id, error) && again == game && b::detail::write_program_identity(twice, id, error) && twice == game);
    b::EngineMark mark;
    b::detail::ProgramIdentity read;
    JAGE_CHECK(b::read_engine_mark(game, mark) && mark.engine == "JAGE Engine" && mark.version == "1.2.3+abc" && !b::detail::read_program_identity(engine, read));
    JAGE_CHECK(b::detail::read_program_identity(game, read) && read.product == id.product && read.company == id.company && read.version == id.version && read.copyright == id.copyright && read.file == id.file);
    JAGE_CHECK(read.icons.size() == 2 && read.icons[0].size == 16 && read.icons[0].png == id.icons[0].png && read.icons[1].size == 256 && read.icons[1].png == id.icons[1].png);
}

// Resources with more behind them than the base relocations stay where they are, which a new section at the end takes over from; the last section grows in its place.
JAGE_TEST(engine_mark, a_programs_resources_are_written_wherever_their_section_stands) {
    namespace pe = exporting_pe;
    const b::detail::ProgramIdentity id = game_identity();
    std::string error;
    for (const pe::Behind behind : {pe::Behind::DataAndRelocations, pe::Behind::Nothing}) {
        const pe::Bytes engine = pe::engine_program("1.2.3+abc", behind);
        const bool added = behind == pe::Behind::DataAndRelocations;
        pe::Bytes game = engine;
        JAGE_CHECK(pe::fault(engine) == "sum" && b::detail::write_program_identity(game, id, error) && pe::fault(game) == "");
        const pe::Shown shown = pe::shown(game);
        JAGE_CHECK(shown.icons.size() == 2 && shown.icons.at(256) == id.icons[1].png && shown.texts.at("ProductName") == id.product && shown.texts.at("Comments") == "JAGE Engine 1.2.3+abc" && shown.others == pe::shown(engine).others);
        const std::uint16_t sections = pe::get<std::uint16_t>(engine, 0x86);
        JAGE_CHECK(pe::get<std::uint16_t>(game, 0x86) == sections + (added ? 1 : 0));
        // every section before the written one keeps its header and its bytes, and the relocations their address
        const std::uint32_t first = pe::get<std::uint32_t>(engine, pe::kSections + 20), kept = added ? static_cast<std::uint32_t>(engine.size()) : pe::get<std::uint32_t>(engine, pe::kSections + 40 + 20);
        JAGE_CHECK(std::equal(engine.begin() + pe::kSections, engine.begin() + pe::kSections + 40 * (added ? sections : 1), game.begin() + pe::kSections));
        JAGE_CHECK(std::equal(engine.begin() + first, engine.begin() + kept, game.begin() + first) && pe::get<std::uint32_t>(game, pe::kDirectory + 40) == pe::get<std::uint32_t>(engine, pe::kDirectory + 40));
        // written again it is the same file: the second time the section stands at the end
        pe::Bytes twice = game;
        JAGE_CHECK(b::detail::write_program_identity(twice, id, error) && twice == game);
    }
}

// A program without resources gets a section of its own; what stands behind its last one stays at the end.
JAGE_TEST(engine_mark, a_program_without_resources_gets_a_section_for_them) {
    namespace pe = exporting_pe;
    const b::detail::ProgramIdentity id = game_identity();
    std::string error;
    pe::Bytes plain = pe::program({{"NvOptimusEnablement", 0}});
    const pe::Bytes behind = {'b', 'e', 'h', 'i', 'n', 'd'};
    plain.insert(plain.end(), behind.begin(), behind.end());
    pe::Bytes game = plain;
    JAGE_CHECK(b::detail::write_program_identity(game, id, error) && pe::fault(game) == "" && pe::get<std::uint16_t>(game, 0x86) == 2);
    const pe::Shown shown = pe::shown(game);
    JAGE_CHECK(shown.icons.size() == 2 && shown.texts.at("ProductName") == id.product && !shown.texts.contains("Comments") && pe::exported(game) == pe::exported(plain));
    JAGE_CHECK(std::equal(behind.begin(), behind.end(), game.end() - static_cast<std::ptrdiff_t>(behind.size())));
    // no room for one more section in the header
    pe::Bytes full = plain;
    full[pe::kSections + 40] = 1;
    const pe::Bytes before = full;
    JAGE_CHECK(!b::detail::write_program_identity(full, id, error) && full == before && error.find("no room for the section") != std::string::npos);
}

// A signed program would lose its signature and a damaged one cannot be read: both are refused in one sentence and stay as they are.
JAGE_TEST(engine_mark, a_signed_and_a_damaged_windows_program_are_refused) {
    namespace pe = exporting_pe;
    const b::detail::ProgramIdentity id = game_identity();
    const pe::Bytes whole = pe::engine_program("1.2.3+abc");
    std::string error;
    const auto refused = [&](const pe::Bytes& program, std::string_view why) {
        pe::Bytes f = program;
        error.clear();
        return !b::detail::write_program_identity(f, id, error) && f == program && error.find(why) != std::string::npos;
    };
    const auto changed = [&](std::size_t at, std::uint32_t value) { pe::Bytes f = whole; pe::put(f, at, value); return f; };
    JAGE_CHECK(refused(changed(pe::kDirectory + 36, 0x1F00), "it is signed already"));
    for (std::size_t cut = 0; cut < whole.size(); ++cut) JAGE_CHECK(refused(pe::Bytes(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(cut)), "the file is damaged"));
    JAGE_CHECK(refused(changed(0x80, 0x4550 + 1), "its header") && refused(changed(pe::kSections + 40 + 12, 0x1000), "its section table") && refused(changed(pe::kSections + 40 + 20, 0x7FFFFE00), "its section table"));
    // bytes of a section in front of the end of the headers, no section with bytes at all, and a last one that leaves no address below 4 GB
    pe::Bytes early = pe::program({}), empty = early, high = early;
    pe::put<std::uint32_t>(early, pe::kDirectory + 16, pe::kAddress); pe::put<std::uint32_t>(early, pe::kSections + 20, 0);
    pe::put<std::uint32_t>(empty, pe::kSections + 16, 0);
    pe::put<std::uint32_t>(high, pe::kSections + 8, 0xFFFFFFFFU - pe::kAddress - 0x10);
    for (const pe::Bytes& f : {early, empty, high}) JAGE_CHECK(refused(f, "its section table does not read as that of a Windows program"));
    const std::size_t resources = pe::get<std::uint32_t>(whole, pe::kSections + 40 + 20);
    JAGE_CHECK(refused(changed(resources + 12, 0xFFFFFFFF), "its table of resources") && refused(changed(resources + 20, 0x80000000), "its table of resources") && refused(changed(resources + 184, 0x7FFFFFFF), "its table of resources"));
}

// A player that names no runtime of its own gets the Direct3D 12 of Windows; every other export stays where it was.
JAGE_TEST(engine_mark, a_windows_player_loses_the_names_of_the_direct3d_runtime_alone) {
    namespace pe = exporting_pe;
    using Names = std::vector<std::pair<std::string, std::uint16_t>>;
    std::string error;
    const auto stripped = [&](const Names& names) {
        pe::Bytes f = pe::program(names);
        const std::size_t size = f.size();
        JAGE_CHECK(b::detail::use_system_direct3d(f, error) && f.size() == size);
        return f;
    };
    // the two alone: no name, no address and no table is left
    const pe::Bytes alone = stripped({{"D3D12SDKPath", 0}, {"D3D12SDKVersion", 1}});
    JAGE_CHECK(pe::exported(pe::program({{"D3D12SDKPath", 0}, {"D3D12SDKVersion", 1}})).size() == 2 && pe::exported(alone).empty());
    JAGE_CHECK(pe::get<std::uint64_t>(alone, pe::kDirectory) == 0 && pe::get<std::uint32_t>(alone, pe::kRaw + 24) == 0 && pe::get<std::uint64_t>(alone, pe::kRaw + 0x40) == 0);
    // among others, one of them under an address the runtime's path has too
    const Names among = {{"AmdPowerXpressRequestHighPerformance", 2}, {"D3D12SDKPath", 0}, {"D3D12SDKVersion", 3}, {"D3D12SDKVersionText", 0}, {"NvOptimusEnablement", 1}};
    std::map<std::string, std::uint32_t> others = pe::exported(pe::program(among));
    JAGE_CHECK(others.size() == 5 && others.erase("D3D12SDKPath") == 1 && others.erase("D3D12SDKVersion") == 1);
    const pe::Bytes rest = stripped(among);
    JAGE_CHECK(pe::exported(rest) == others && pe::get<std::uint32_t>(rest, pe::kRaw + 0x40 + 3 * 4) == 0 && pe::get<std::uint32_t>(rest, pe::kRaw + 20) == 4);
    // none of them, no table, and a file that is no Windows program: not a byte changes
    JAGE_CHECK(stripped({{"NvOptimusEnablement", 0}}) == pe::program({{"NvOptimusEnablement", 0}}) && stripped({}) == pe::program({}));
    pe::Bytes other = {'s', 't', 'a', 'n', 'd', '-', 'i', 'n'};
    JAGE_CHECK(b::detail::use_system_direct3d(other, error) && other == pe::Bytes({'s', 't', 'a', 'n', 'd', '-', 'i', 'n'}));
    // a table that does not read is refused in one sentence, and nothing is changed
    const pe::Bytes whole = pe::program(among);
    for (const std::size_t field : {std::size_t{20}, std::size_t{24}, std::size_t{28}, std::size_t{32}, std::size_t{36}}) {
        pe::Bytes broken = whole;
        pe::put<std::uint32_t>(broken, pe::kRaw + field, field == 20 ? 0u : 0x7FFFFFF0u);
        const pe::Bytes before = broken;
        error.clear();
        JAGE_CHECK(!b::detail::use_system_direct3d(broken, error) && broken == before && error.find("exported names does not read") != std::string::npos);
    }
    for (std::size_t cut = 2; cut < whole.size(); ++cut) {
        pe::Bytes part(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(cut));
        const pe::Bytes before = part;
        JAGE_CHECK(!b::detail::use_system_direct3d(part, error) && part == before);
    }
    JAGE_CHECK(!b::detail::system_direct3d_draws("Windows 10.0.19045") && b::detail::system_direct3d_draws("Windows 10.0.20348") && b::detail::system_direct3d_draws("Windows 10.0.22000"));
    JAGE_CHECK(b::detail::system_direct3d_draws("macOS 27.2.1") && b::detail::system_direct3d_draws(""));
}

// A folder lists each file with a mark, a package its entries; the identity comes from the build's manifest.
JAGE_TEST(engine_mark, a_folder_and_a_package_are_read) {
    const jage::test::TempDir dir("engine-mark", false);
    const std::string game = p::join(dir.path(), "game");
    const std::string manifest = R"({"identity": {"product": "Tide", "version": "1.0", "platform": "linux", "profile": "game", "build": "0123456789abcdef", "engine": "1.2.3+abc"}})";
    const Bytes player = elf(true, "JAGE Engine 1.2.3+abc");
    JAGE_CHECK(p::create_directories(game) && p::write_text(p::join(game, "manifest.json"), manifest) && p::write_file(p::join(game, "jage-player"), player) && p::write_text(p::join(game, "readme.txt"), "a game"));
    b::GameInfo info;
    std::string error;
    JAGE_CHECK(b::read_game_info(game, info, error) && info.product == "Tide" && info.platform == "linux" && info.build == "0123456789abcdef" && info.engine == "1.2.3+abc");
    JAGE_CHECK(info.marks.size() == 1 && info.marks[0].file == "jage-player" && info.marks[0].version == "1.2.3+abc");
    const std::vector<b::ZipEntry> entries = {{"assets/manifest.json", Bytes(manifest.begin(), manifest.end()), true}, {"lib/arm64-v8a/libjage_player.so", player}, {"lib/armeabi-v7a/libjage_player.so", elf(false, "JAGE Engine 1.2.3+abc")}};
    Bytes apk;
    const std::string packages = p::join(dir.path(), "packages");
    JAGE_CHECK(b::write_zip(entries, apk, error) && p::create_directories(packages) && p::write_file(p::join(packages, "Tide.apk"), apk));
    for (const std::string& path : {packages, p::join(packages, "Tide.apk")}) {
        JAGE_CHECK(b::read_game_info(path, info, error) && info.build == "0123456789abcdef" && info.marks.size() == 2);
        JAGE_CHECK(info.marks[0].file == "Tide.apk/lib/arm64-v8a/libjage_player.so" && info.marks[1].file == "Tide.apk/lib/armeabi-v7a/libjage_player.so" && info.marks[1].version == "1.2.3+abc");
    }
    JAGE_CHECK(p::create_directories(p::join(dir.path(), "none")) && !b::read_game_info(p::join(dir.path(), "none"), info, error) && error.ends_with("it holds neither a build's manifest nor an engine mark"));
}

namespace {
std::string test_key(std::uint8_t fill) {
    b::SigningKey key;
    key.seed.fill(fill);
    return key.public_hex();
}
}  // namespace

// A player takes one release key into its slot: the same file for the same key, nothing but the key's bytes changed, and no second key.
JAGE_TEST(release_key, a_slot_takes_one_key_and_a_file_without_one_none) {
    const Bytes engine = player_key_fixture::elf_player(1, 5000);
    const std::string own = test_key(7);
    std::string held, error;
    JAGE_CHECK(b::read_player_key(engine, held) && held.empty());
    Bytes game = engine, again = engine;
    JAGE_CHECK(b::write_player_key(game, own, error) && b::write_player_key(again, own, error) && game == again && game.size() == engine.size());
    std::size_t changed = 0;
    for (std::size_t i = 0; i < game.size(); ++i) {
        if (game[i] == engine[i]) continue;
        JAGE_CHECK(i >= 156 && i < 188);
        ++changed;
    }
    JAGE_CHECK(changed > 24 && b::read_player_key(game, held) && held == own);
    JAGE_CHECK(!b::write_player_key(game, test_key(8), error) && error.find("holds the release key " + own + " already") != std::string::npos && game == again);
    // a second program of the same build takes the key of the first, a screensaver's that of its application
    Bytes saver = engine, plain = engine;
    JAGE_CHECK(b::copy_player_key(game, saver, error) && saver == game && b::copy_player_key(game, saver, error) && saver == game);
    JAGE_CHECK(b::copy_player_key(engine, plain, error) && plain == engine);
    // the key everybody has, no key and a cut one are none a player takes
    const std::vector<std::string> none_taken = {b::SigningKey::development().public_hex(), std::string(64, '0'), own.substr(1), std::string()};
    for (const std::string& key : none_taken) {
        Bytes other = engine;
        JAGE_CHECK(!b::write_player_key(other, key, error) && error.find("not the development key") != std::string::npos && other == engine);
    }
    const std::vector<Bytes> slotless = {Bytes(5000, 0x5a), elf(true, "JAGE Engine 1.2.3+abc"), player_key_fixture::elf_player(2), exporting_pe::engine_program("1.2.3+abc")};
    for (Bytes none : slotless) {
        const Bytes before = none;
        JAGE_CHECK(!b::read_player_key(none, held) && !b::write_player_key(none, own, error) && error.find("no place for a game's own release key") != std::string::npos && none == before);
    }
    for (std::size_t cut = 0; cut < 260; ++cut) (void)b::read_player_key(std::span(engine).first(cut), held);
}

// The host's own program form, on a program of this build: it starts with a key in its slot, on a Mac with the signature of the changed page.
JAGE_TEST(release_key, a_program_of_this_host_starts_with_a_key_in_its_slot) {
    const jage::test::TempDir dir("release-key-program", false);
    const std::string own = test_key(7), name(p::file_name(JAGE_CLI_BINARY)), copy = p::join(dir.path(), name);
    Bytes bytes;
    std::string held, error;
    JAGE_CHECK(p::create_directories(dir.path()) && p::read_file(JAGE_CLI_BINARY, bytes) && b::read_player_key(bytes, held) && held.empty());
    Bytes again = bytes;
    const bool written = b::write_player_key(bytes, own, error);
    if (!written) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(written && b::write_player_key(again, own, error) && bytes == again && b::read_player_key(bytes, held) && held == own);
    JAGE_CHECK(p::write_file(copy, bytes) && p::set_executable(copy));
    // the libraries beside the program, linked by name
    std::vector<p::FileInfo> beside;
    JAGE_CHECK(p::list_directory(p::parent_path(JAGE_CLI_BINARY), beside));
    for (const p::FileInfo& f : beside) {
        if (f.directory || (!f.name.ends_with(".dll") && !f.name.ends_with(".dylib") && f.name.find(".so") == std::string::npos)) continue;
        Bytes library;
        JAGE_CHECK(p::read_file(p::join(p::parent_path(JAGE_CLI_BINARY), f.name), library) && p::write_file(p::join(dir.path(), f.name), library));
    }
    p::ProcessResult r;
    const std::vector<std::string_view> args = {"version"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, copy, args, r) && r.exit_code == 0 && r.stdout_text.find(jage::core::version_string()) != std::string::npos);
#if defined(__APPLE__)
    const std::vector<std::string_view> verify = {"--verify", "--strict", copy};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/codesign", verify, r) && r.exit_code == 0);
#endif
}
