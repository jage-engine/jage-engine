#include <cstring>
#include <string>
#include <vector>

#include "exporters/windows_runtime.hpp"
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

void wide_text(Bytes& out, std::string_view text) {
    for (const char c : text) { out.push_back(static_cast<std::uint8_t>(c)); out.push_back(0); }
    out.insert(out.end(), 2, 0);
    out.resize((out.size() + 3) / 4 * 4);
}

// a string of a version resource: its length, its value's length in units, its type, the key and the value
void version_text(Bytes& out, std::string_view key, std::string_view value) {
    const std::size_t at = out.size();
    out.resize(at + 6);
    for (const char c : key) { out.push_back(static_cast<std::uint8_t>(c)); out.push_back(0); }
    out.resize((out.size() + 2 + 3) / 4 * 4);
    wide_text(out, value);
    put<std::uint16_t>(out, at, static_cast<std::uint16_t>(out.size() - at)); put<std::uint16_t>(out, at + 2, static_cast<std::uint16_t>(value.size() + 1)); put<std::uint16_t>(out, at + 4, 1);
}

// a PE file of one section that holds an icon and a version resource with the strings of a player
Bytes pe(std::string_view version) {
    Bytes f(0x200);
    f[0] = 'M'; f[1] = 'Z';
    put<std::uint32_t>(f, 0x3C, 0x80);
    put<std::uint32_t>(f, 0x80, 0x00004550);
    put<std::uint16_t>(f, 0x86, 1);      // sections
    put<std::uint16_t>(f, 0x94, 240);    // optional header
    put<std::uint16_t>(f, 0x98, 0x20B);  // PE32+
    put<std::uint32_t>(f, 0x98 + 128, 0x1000);
    const std::size_t section = 0x98 + 240;
    put<std::uint32_t>(f, section + 12, 0x1000); put<std::uint32_t>(f, section + 16, 0x400); put<std::uint32_t>(f, section + 20, 0x200);
    Bytes r(0x80);
    const auto entry = [&](std::size_t at, std::uint16_t ids, std::size_t index, std::uint32_t id, std::uint32_t to) { put<std::uint16_t>(r, at + 14, ids); put<std::uint32_t>(r, at + 16 + index * 8, id); put<std::uint32_t>(r, at + 20 + index * 8, to); };
    entry(0x00, 2, 0, 3, 0x80000028); entry(0x00, 2, 1, 16, 0x80000028);
    entry(0x28, 1, 0, 1, 0x80000040);
    entry(0x40, 1, 0, 0x409, 0x58);
    put<std::uint32_t>(r, 0x58, 0x1080);
    Bytes strings;
    version_text(strings, "FileDescription", "JAGE Engine     "); version_text(strings, "ProductName", "JAGE Engine"); version_text(strings, "ProductVersion", version);
    put<std::uint32_t>(r, 0x5C, static_cast<std::uint32_t>(strings.size()));
    r.insert(r.end(), strings.begin(), strings.end());
    f.insert(f.end(), r.begin(), r.end());
    f.resize(0x600);
    return f;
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
    for (const Bytes& whole : {elf(true, "JAGE Engine 1.2.3+abc"), elf(false, "JAGE Engine 1.2.3+abc"), pe("1.2.3+abc"), Bytes(plist.begin(), plist.end())}) {
        b::EngineMark mark;
        JAGE_CHECK(b::read_engine_mark(whole, mark) && mark.engine == "JAGE Engine" && mark.version == "1.2.3+abc");
        for (std::size_t cut = 0; cut < whole.size(); ++cut) (void)b::read_engine_mark(std::span(whole).first(cut), mark);
        JAGE_CHECK(!b::read_engine_mark(std::span(whole).first(whole.size() / 3), mark));
    }
    b::EngineMark mark;
    JAGE_CHECK(!b::read_engine_mark(elf(true, "Other Engine 1"), mark));
}

// The value stands behind the 40 bytes of its header and key; the strings behind it stay where they are.
JAGE_TEST(engine_mark, a_windows_player_is_described_by_the_games_name) {
    const Bytes engine = pe("1.2.3+abc");
    const std::size_t text = 0x200 + 0x80 + 40;
    const auto unit = [](const Bytes& f, std::size_t at) { return static_cast<std::uint16_t>(f[at] | f[at + 1] << 8); };
    Bytes game = engine;
    JAGE_CHECK(b::name_program(game, "F\xC3\xA4hre \xF0\x9F\x9A\xA2") && game.size() == engine.size());
    const std::uint16_t want[] = {'F', 0xE4, 'h', 'r', 'e', ' ', 0xD83D, 0xDEA2, 0, 0};
    for (std::size_t i = 0; i < std::size(want); ++i) JAGE_CHECK(unit(game, text + i * 2) == want[i]);
    JAGE_CHECK(unit(game, text - 38) == 9);
    b::EngineMark mark;
    JAGE_CHECK(b::read_engine_mark(game, mark) && mark.engine == "JAGE Engine" && mark.version == "1.2.3+abc");
    // sixteen units of room: a longer name is cut, never through a pair
    game = engine;
    JAGE_CHECK(b::name_program(game, "123456789012345\xF0\x9F\x9A\xA2") && unit(game, text + 28) == '5' && unit(game, text + 30) == 0 && unit(game, text - 38) == 16);
    Bytes none = elf(true, "JAGE Engine 1.2.3+abc");
    JAGE_CHECK(!b::name_program(none, "Tide"));
    for (std::size_t cut = 0; cut < engine.size(); ++cut) { Bytes part(engine.begin(), engine.begin() + static_cast<std::ptrdiff_t>(cut)); (void)b::name_program(part, "Tide"); }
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
    const std::vector<Bytes> slotless = {Bytes(5000, 0x5a), elf(true, "JAGE Engine 1.2.3+abc"), player_key_fixture::elf_player(2), pe("1.2.3+abc")};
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
