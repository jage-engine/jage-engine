#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/crash_view.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;

void known_function_of_this_program();
volatile int g_known_function_ran = 0;
void known_function_of_this_program() { g_known_function_ran = 4711; }

namespace {

// Bytes of a file a test lays out by hand, little-endian.
struct Laid {
    std::string b;
    template <class T>
    Laid& put(std::size_t at, T v) {
        if (b.size() < at + sizeof v) b.resize(at + sizeof v);
        std::memcpy(b.data() + at, &v, sizeof v);
        return *this;
    }
    Laid& text(std::size_t at, std::string_view s) {
        if (b.size() < at + s.size() + 1) b.resize(at + s.size() + 1);
        std::memcpy(b.data() + at, s.data(), s.size());
        return *this;
    }
};
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr std::string_view kId = "000102030405060708090a0b0c0d0e0f";

// __TEXT at 0x100000000, first at 0x1000, a debugger's entry at 0x1008, second at 0x1100
std::string mach_o() {
    Laid f;
    f.put<u32>(0, 0xFEEDFACF).put<u32>(16, 3);
    f.put<u32>(32, 0x19).put<u32>(36, 72).text(40, "__TEXT").put<u64>(56, 0x100000000);
    f.put<u32>(104, 0x1B).put<u32>(108, 24);
    for (std::size_t i = 0; i < 16; ++i) f.put<u8>(112 + i, static_cast<u8>(i));
    f.put<u32>(128, 2).put<u32>(132, 24).put<u32>(136, 160).put<u32>(140, 3).put<u32>(144, 208).put<u32>(148, 64);
    f.put<u32>(160, 1).put<u8>(164, 0x0F).put<u64>(168, 0x100001000);
    f.put<u32>(176, 1).put<u8>(180, 0x24).put<u64>(184, 0x100001008);
    f.put<u32>(192, 32).put<u8>(196, 0x0E).put<u64>(200, 0x100001100);
    f.text(209, "__ZN4jage5firstEi").text(240, "_second");
    f.b.resize(272);
    return f.b;
}

// Loaded from 0x400000, first at 0x401000 with 0x20 bytes, second at 0x401100 with 0x80
std::string elf() {
    Laid f;
    f.put<u32>(0, 0x464C457F).put<u8>(4, 2).put<u8>(5, 1).put<u64>(32, 64).put<u64>(40, 128).put<u16>(56, 1).put<u16>(60, 4);
    f.put<u32>(64, 1).put<u64>(80, 0x400000);
    const auto section = [&](std::size_t i, u32 kind, u64 offset, u64 size, u32 link) { f.put<u32>(128 + i * 64 + 4, kind).put<u64>(128 + i * 64 + 24, offset).put<u64>(128 + i * 64 + 32, size).put<u32>(128 + i * 64 + 40, link); };
    section(1, 7, 400, 32, 0);
    section(2, 2, 440, 72, 3);
    section(3, 3, 520, 64, 0);
    f.put<u32>(400, 4).put<u32>(404, 16).put<u32>(408, 3).text(412, "GNU");
    for (std::size_t i = 0; i < 16; ++i) f.put<u8>(416 + i, static_cast<u8>(i));
    f.put<u32>(464, 1).put<u8>(468, 2).put<u16>(470, 5).put<u64>(472, 0x401000).put<u64>(480, 0x20);
    f.put<u32>(488, 32).put<u8>(492, 2).put<u16>(494, 5).put<u64>(496, 0x401100).put<u64>(504, 0x80);
    f.text(521, "_ZN4jage5firstEi").text(552, "second");
    f.b.resize(584);
    return f.b;
}

// One section at 0x1000. An object file has the static function first at 0x1000 with 0x20 bytes, the public ones are second at 0x1100 and an operator.
std::string pdb() {
    constexpr std::size_t kBlock = 512;
    Laid about, dbi, publics, functions, sections;
    about.put<u32>(8, 1);
    constexpr u8 guid[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (std::size_t i = 0; i < 16; ++i) about.put<u8>(12 + i, guid[i]);
    // the module's record: its symbols in stream 5; then one contribution, then the streams of the debug header
    dbi.put<u32>(8, 7).put<u16>(20, 4).put<u32>(24, 72).put<u32>(28, 32).put<u32>(48, 22);
    dbi.put<u16>(64 + 34, 5).text(64 + 64, "a.o").text(64 + 68, "a.o");
    dbi.put<u32>(136, 0xF12EBA2D).put<u16>(140, 1).put<u32>(144, 0).put<u32>(148, 0x100).put<u16>(156, 0);
    dbi.put<u16>(168 + 10, 6);
    dbi.b.resize(190);
    const auto record = [](Laid& to, std::size_t at, u16 kind, std::size_t size) { to.put<u16>(at, static_cast<u16>(size - 2)).put<u16>(at + 2, kind).b.resize(at + size); return at + 4; };
    functions.put<u32>(0, 4);
    std::size_t at = record(functions, 4, 0x110F, 52);
    functions.put<u32>(at + 12, 0x20).put<u32>(at + 28, 0).put<u16>(at + 32, 1).text(at + 35, "jage::first");
    dbi.put<u32>(64 + 36, static_cast<u32>(functions.b.size()));
    at = record(publics, 0, 0x110E, 40);
    publics.put<u32>(at, 2).put<u32>(at + 4, 0x100).put<u16>(at + 8, 1).text(at + 10, "?second@jage@@YAXXZ");
    at = record(publics, 40, 0x110E, 40);
    publics.put<u32>(at, 2).put<u32>(at + 4, 0x200).put<u16>(at + 8, 1).text(at + 10, "??HA@@QAE@XZ");
    sections.text(0, ".text").put<u32>(8, 0x1000).put<u32>(12, 0x1000);
    sections.b.resize(40);
    const std::string streams[] = {"", about.b, "", dbi.b, publics.b, functions.b, sections.b};
    Laid file, directory;
    file.text(0, "Microsoft C/C++ MSF 7.00\r\n\x1A" "DS").put<u32>(32, kBlock).put<u32>(52, 3);
    directory.put<u32>(0, 7);
    std::size_t entry = 4 + 7 * 4, block = 5;
    for (std::size_t i = 0; i < 7; ++i) {
        directory.put<u32>(4 + i * 4, static_cast<u32>(streams[i].size()));
        if (streams[i].empty()) continue;
        directory.put<u32>(entry, static_cast<u32>(block));
        entry += 4;
        file.b.resize(std::max(file.b.size(), (block + 1) * kBlock));
        std::memcpy(file.b.data() + block * kBlock, streams[i].data(), streams[i].size());
        ++block;
    }
    file.put<u32>(44, static_cast<u32>(directory.b.size())).put<u32>(3 * kBlock, 4);
    std::memcpy(file.b.data() + 4 * kBlock, directory.b.data(), directory.b.size());
    return file.b;
}

// The first frame is where the fault was, the others where a call returns to: 0x1100 is the end of what lies before second.
p::CrashReport report_with(std::string id) {
    p::CrashReport r;
    r.modules = {{"game", std::move(id)}};
    r.frames = {{0, 0x1000}, {0, 0x1005}, {0, 0x1110}, {0, 0x500}, {-1, 0x1000}};
    return r;
}

}  // namespace

JAGE_TEST(crash_view, frames_are_named_from_mach_o_elf_and_pdb_files_whose_id_is_the_modules) {
    const jage::test::TempDir dir("crash-view");
    const std::string pdb_id = std::string(kId) + "00000007";
    const struct { std::string file, bytes, id, first; } cases[] = {
        {"game.dSYM/Contents/Resources/DWARF/game", mach_o(), std::string(kId), "first"}, {"arm64/game.so.dbg", elf(), std::string(kId), "first"}, {"game.pdb", pdb(), pdb_id, "jage::first"}};
    for (const auto& c : cases) {
        const std::string folder = dir.child(std::to_string(&c - cases)), path = p::join(folder, c.file);
        JAGE_CHECK(p::create_directories(p::parent_path(path)) && p::write_text(path, c.bytes));
        const std::string from[] = {folder};
        const std::vector<std::string> names = p::name_crash_frames(report_with(c.id), from);
        JAGE_CHECK(names.size() == 5 && names[3].empty() && names[4].empty());
        JAGE_CHECK(names[0].find(c.first) != std::string::npos && names[0].ends_with(" + 0x0") && names[1].ends_with(" + 0x5"));
        JAGE_CHECK(names[2].find("second") != std::string::npos && names[2].ends_with(" + 0x10"));
        // another build's file, and one cut short, name nothing and end nothing
        std::string other = c.id;
        other[0] = 'f';
        for (const std::string& n : p::name_crash_frames(report_with(other), from)) JAGE_CHECK(n.empty());
        for (std::size_t size = 0; size < c.bytes.size(); size += 13) {
            JAGE_CHECK(p::write_text(path, std::string_view(c.bytes).substr(0, size)));
            JAGE_CHECK(p::name_crash_frames(report_with(c.id), from).size() == 5);
        }
    }
}

JAGE_TEST(crash_view, a_frame_of_the_running_program_is_named_without_a_symbol_file) {
    p::CrashReport r;
    p::CrashModule module;
    std::uint64_t offset = 0;
    const bool found = p::crash_module_of(reinterpret_cast<const void*>(&known_function_of_this_program), module, offset);
#if defined(__EMSCRIPTEN__)
    JAGE_CHECK(!found);  // a wasm function has a table index and no address
#else
    JAGE_CHECK(found);
    r.modules = {module};
    r.frames = {{0, offset}};
    const std::vector<std::string> names = p::name_crash_frames(r, {});
#if defined(_WIN32)
    JAGE_CHECK(names.size() == 1);  // its names are in a PDB, which a release build of the tests has none of
#else
    JAGE_CHECK(names.size() == 1 && names[0].find("known_function_of_this_program") != std::string::npos);
#endif
#endif
}

JAGE_TEST(crash_view, reports_of_several_folders_are_listed_newest_first_and_found_by_name_alone) {
    const jage::test::TempDir dir("crash-list");
    const std::string folders[] = {dir.child("client"), dir.child("client-2")};
    const std::string text = "jage-crash 2\nrole game\ncommand -\nbuild b1\nengine 1\nplatform x\nproject Harbour\nprocess 7 1700000000000\ntime 1700000100\nreason unknown\nmemory 1 1\nlog-left-out 0\nend\n";
    for (const std::string& f : folders) JAGE_CHECK(p::create_directories(f));
    JAGE_CHECK(p::write_text(p::join(folders[0], "20261224T120000Z-game-7.new.txt"), text) && p::write_text(p::join(folders[0], "20261222T120000Z-game-5.txt"), "cut"));
    JAGE_CHECK(p::write_text(p::join(folders[1], "20261223T120000Z-game-6.txt"), text) && p::write_text(p::join(folders[1], "notes.md"), text));
    const jage::core::json::Value list = p::crash_list_json(folders);
    const auto& reports = list.find("reports")->as_array();
    JAGE_CHECK(reports.size() == 3 && reports[0].find("name")->as_string() == "20261224T120000Z-game-7.new.txt" && reports[1].find("project")->as_string() == "Harbour");
    JAGE_CHECK(reports.size() == 3 && reports[2].find("error") != nullptr && reports[0].find("time")->as_string() == "2023-11-14T22:15:00Z");
    std::string path, error;
    JAGE_CHECK(p::find_crash_report(folders, "last", path, error) && path == p::join(folders[0], "20261224T120000Z-game-7.new.txt") && p::exists(path));
    JAGE_CHECK(p::find_crash_report(folders, "20261223T120000Z-game-6.txt", path, error));
    JAGE_CHECK(!p::find_crash_report(folders, "../client/20261222T120000Z-game-5.txt", path, error) && !p::find_crash_report(folders, "notes.md", path, error));
}
